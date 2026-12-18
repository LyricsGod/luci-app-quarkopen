/* cache.c - 磁盘缓存实现 */
#include "cache.h"
#include "hash.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DIR_SUBDIR  "dirs"
#define FILE_SUBDIR "files"
#define DIR_MAGIC   0x514D4443u  /* "QMDC" */
#define DIR_VERSION 2

static struct {
    int ready;
    int enabled;            /* cache_dir 可写 */
    int persist_dir;
    int ttl_hours;
    int poll_min;
    int max_mb;
    int min_free_mb;
    int evict_mb;           /* 满后一次性释放的水位（MB），0=只腾出所需空间 */
    int file_enable;
    int64_t block_size;
    char root[256];
    char dirs[320];
    char files[320];
    pthread_mutex_t lock;
    pthread_mutex_t stat_lock;   /* 保护 used_bytes/used_files/used_seq */
    /* 统计 */
    int64_t used_bytes;
    int used_files;
    int calib_tick;
    int64_t used_seq;
    cache_rebuild_stat rebuild;
    int rebuild_cancel;
    int rebuild_interval_ms;
    /* 轮询线程 */
    pthread_t poller;
    volatile int poller_run;
    int poller_started;
    qquark *q;
    int64_t last_full_refresh;   /* ms */
} C;

/* 目录缓存文件的读写锁：FUSE 线程池并发访问，且 upsert 需要读-改-写原子 */
static pthread_mutex_t g_dir_lock = PTHREAD_MUTEX_INITIALIZER;

/* 块索引（.index）读-改-写用的分段锁：同一 fid 目录串行，不同目录并行。
 * 之前完全无锁，而且所有线程共用同一个 .index.tmp，并发写会互相截断、
 * rename 互相覆盖，实测 1200 个块的索引只剩 44 条。 */
#define IDX_LOCKS 64
static pthread_mutex_t g_idx_locks[IDX_LOCKS];
static pthread_once_t g_idx_once = PTHREAD_ONCE_INIT;

static void idx_locks_init(void)
{
    int i;
    for (i = 0; i < IDX_LOCKS; i++)
        pthread_mutex_init(&g_idx_locks[i], NULL);
}

static pthread_mutex_t *idx_lock_for(const char *fid_dir)
{
    unsigned long h = 5381;
    const char *p;
    pthread_once(&g_idx_once, idx_locks_init);
    for (p = fid_dir; p && *p; p++)
        h = ((h << 5) + h) + (unsigned char)*p;
    return &g_idx_locks[h % IDX_LOCKS];
}

/* 临时文件名：带 pid + 线程号，避免多线程/多进程共用同一个 tmp 互相截断 */
static void tmp_name(char *out, size_t cap, const char *path)
{
    snprintf(out, cap, "%s.tmp.%d.%lu", path, (int)getpid(),
             (unsigned long)(uintptr_t)pthread_self());
}

/* 期望的块大小：整块 = block_size，末块 = file_size - 块起点。
 * file_size < 0 表示未知（返回 -1，不校验）；块号越界返回 0（不应存在）。 */
static int64_t block_expect_size(int64_t block_index, int64_t file_size)
{
    int64_t start;
    if (file_size < 0)
        return -1;
    if (block_index < 0 || block_index > file_size / C.block_size)
        return 0;
    start = block_index * C.block_size;
    if (start >= file_size)
        return 0;
    return (file_size - start) < C.block_size ? (file_size - start) : C.block_size;
}

static int64_t rm_rf_contents(const char *path);

/* 清掉崩溃留下的临时文件（*.tmp.*）和没删完的 *.purge.* 目录，避免占空间 */
static void rm_tmp_files(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        char full[640];
        struct stat st;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        if (lstat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (strstr(e->d_name, ".purge.")) {
                rm_rf_contents(full);
                rmdir(full);
            } else {
                rm_tmp_files(full);
            }
        } else if (strstr(e->d_name, ".tmp.")) {
            unlink(full);
        }
    }
    closedir(d);
}

static int dir_get_nolock(const char *fid, qfile_list *list,
                          int64_t *mtime_ns, int64_t *size);
static void dir_put_nolock(const char *fid, const qfile_list *list);
static int64_t rm_rf_contents(const char *path);

/* ------------------------------------------------------------ 工具 */
static void hexmd5(const char *s, char out[33])
{
    md5_hex(s, strlen(s), out);
}

/* 把 fid 映射成稳定的文件名 */
static void fid_name(const char *fid, char *out, size_t cap)
{
    char h[33];
    hexmd5(fid ? fid : "", h);
    snprintf(out, cap, "%s", h);
}

/* 递归删除目录下的所有内容（保留目录本身） */
static int64_t rm_rf_contents(const char *path)
{
    DIR *d;
    struct dirent *e;
    int64_t freed = 0;

    d = opendir(path);
    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL) {
        char full[512];
        struct stat st;

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        if (lstat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            freed += rm_rf_contents(full);
            rmdir(full);
        } else {
            freed += (int64_t)st.st_size;
            unlink(full);
        }
    }
    closedir(d);
    return freed;
}

/* 统计目录占用与文件数；suffix 非空时只统计该后缀的文件 */
static void scan_usage_ext(const char *path, int64_t *bytes, int *files, const char *suffix)
{
    DIR *d;
    struct dirent *e;

    d = opendir(path);
    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        char full[512];
        struct stat st;

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        if (lstat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            scan_usage_ext(full, bytes, files, suffix);
        } else if (!suffix || strstr(e->d_name, suffix)) {
            *bytes += (int64_t)st.st_size;
            (*files)++;
        }
    }
    closedir(d);
}

static void scan_usage(const char *path, int64_t *bytes, int *files)
{
    scan_usage_ext(path, bytes, files, ".blk");
}

/* ------------------------------------------------------------ 生命周期 */
int cache_init(const qm_config *cfg)
{
    struct statvfs sv;

    memset(&C, 0, sizeof(C));
    pthread_mutex_init(&C.lock, NULL);
    pthread_mutex_init(&C.stat_lock, NULL);
    C.ttl_hours = cfg->dir_cache_ttl_hours;
    C.poll_min = cfg->dir_cache_poll_min;
    C.max_mb = cfg->cache_max_mb;
    C.min_free_mb = cfg->cache_min_free_mb;
    C.evict_mb = cfg->cache_evict_mb;
    C.persist_dir = cfg->dir_cache_persist;
    C.file_enable = cfg->file_cache_enable;
    C.block_size = (int64_t)(cfg->file_cache_block_kb > 0 ? cfg->file_cache_block_kb : 1024) * 1024;
    if (C.block_size < 4096)
        C.block_size = 4096;

    if (!cfg->cache_dir[0]) {
        LOGI("缓存：未配置目录，缓存功能关闭");
        return 0;
    }
    snprintf(C.root, sizeof(C.root), "%s", cfg->cache_dir);
    snprintf(C.dirs, sizeof(C.dirs), "%s/%s", C.root, DIR_SUBDIR);
    /* 文件块目录带块大小后缀：块大小改变后块号含义变了，必须隔离。
     * 整 MB 的块大小沿用旧的 files_<N>MB 目录名（兼容已有缓存）；
     * 非整 MB 的用字节数命名——之前一律按整 MB 取整，512KB 和 256KB
     * 会落进同一个 files_0MB，改块大小后读到的是错误偏移的数据。 */
    if (C.block_size % (1024 * 1024) == 0)
        snprintf(C.files, sizeof(C.files), "%s/%s_%lldMB", C.root, FILE_SUBDIR,
                 (long long)(C.block_size / (1024 * 1024)));
    else
        snprintf(C.files, sizeof(C.files), "%s/%s_%lldB", C.root, FILE_SUBDIR,
                 (long long)C.block_size);

    if (mkdir_p(C.root, 0755) != 0 || mkdir_p(C.dirs, 0755) != 0 ||
        mkdir_p(C.files, 0755) != 0) {
        LOGE("缓存：无法创建目录 %s（%s），缓存功能关闭", C.root, strerror(errno));
        return 0;
    }

    /* 检查可写 */
    {
        char probe[400];
        FILE *fp;
        snprintf(probe, sizeof(probe), "%s/.probe", C.root);
        fp = fopen(probe, "w");
        if (!fp) {
            LOGE("缓存：目录不可写 %s（%s），缓存功能关闭", C.root, strerror(errno));
            return 0;
        }
        fclose(fp);
        unlink(probe);
    }

    if (statvfs(C.root, &sv) == 0) {
        int64_t free_mb = (int64_t)sv.f_bavail * sv.f_frsize / (1024 * 1024);
        int64_t total_mb = (int64_t)sv.f_blocks * sv.f_frsize / (1024 * 1024);

        /* 内存盘（tmpfs）不能当缓存盘：写满会吃光内存，
         * 而且重启就没了。这类文件系统总容量通常极小，用这个特征识别。 */
        if (total_mb < 64) {
            LOGE("缓存：%s 所在分区只有 %lld MB（疑似内存盘），拒绝启用缓存。"
                 "请把 cache_dir 改到大容量硬盘上。",
                 C.root, (long long)total_mb);
            return 0;
        }
        LOGI("缓存：目录 %s，分区共 %lld MB，可用 %lld MB，上限 %d MB，保留 %d MB",
             C.root, (long long)total_mb, (long long)free_mb, C.max_mb, C.min_free_mb);
    }

    /* 上次崩溃可能留下写了一半的临时文件 */
    rm_tmp_files(C.dirs);
    rm_tmp_files(C.files);

    scan_usage(C.files, &C.used_bytes, &C.used_files);
    LOGI("缓存：已有 %lld MB / %d 个文件", (long long)(C.used_bytes / 1048576), C.used_files);

    C.enabled = 1;
    C.ready = 1;
    C.last_full_refresh = mono_ms();
    return 0;
}

void cache_shutdown(void)
{
    int waited = 0;
    cache_stop_poller();
    /* 后台重建线程是 detach 的：先请求中止，再等它退出，
     * 否则它会在 C / q 被释放后继续使用（use-after-free）。 */
    cache_rebuild_cancel();
    while (waited < 100) {           /* 最多等 5 秒 */
        int running;
        pthread_mutex_lock(&C.lock);
        running = C.rebuild.running;
        pthread_mutex_unlock(&C.lock);
        if (!running)
            break;
        sleep_ms(50);
        waited++;
    }
    C.ready = 0;
    C.enabled = 0;
}

int cache_available(void) { return C.enabled; }

size_t cache_block_size(void) { return (size_t)C.block_size; }

/* ------------------------------------------------------------ 目录缓存 */
typedef struct __attribute__((packed)) {
    char fid[QF_FID_MAX];
    char parent_fid[QF_FID_MAX];
    int64_t size;
    int64_t updated_at;
    int64_t created_at;
    int32_t is_dir;
    int32_t name_len;
} dir_rec_hdr;

typedef struct {
    uint32_t magic;
    uint32_t version;
    int64_t written_ms;
    int32_t count;
    int32_t reserved;
} dir_file_hdr;

static void dir_cache_path(const char *fid, char *out, size_t cap)
{
    char name[64];
    fid_name(fid, name, sizeof(name));
    snprintf(out, cap, "%s/%s.idx", C.dirs, name);
}

/* 缓存文件的磁盘签名：mtime(ns) + 大小。独立进程（cacherefresh/refreshlayers）
 * 写盘后签名会变化，主进程据此丢弃过期的内存目录缓存。 */
int cache_dir_signature(const char *fid, int64_t *mtime_ns, int64_t *size)
{
    char path[512];
    struct stat st;

    if (mtime_ns)
        *mtime_ns = 0;
    if (size)
        *size = 0;
    if (!C.enabled || !C.persist_dir)
        return -1;
    if (!fid)
        fid = "0";
    dir_cache_path(fid, path, sizeof(path));
    if (stat(path, &st) != 0)
        return -1;
    if (mtime_ns)
        *mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
    if (size)
        *size = (int64_t)st.st_size;
    return 0;
}

int cache_dir_get(const char *fid, qfile_list *list)
{
    int rc;
    pthread_mutex_lock(&g_dir_lock);
    rc = dir_get_nolock(fid, list, NULL, NULL);
    pthread_mutex_unlock(&g_dir_lock);
    return rc;
}

int cache_dir_get_sig(const char *fid, qfile_list *list,
                      int64_t *mtime_ns, int64_t *size)
{
    int rc;
    pthread_mutex_lock(&g_dir_lock);
    rc = dir_get_nolock(fid, list, mtime_ns, size);
    pthread_mutex_unlock(&g_dir_lock);
    return rc;
}

static int dir_get_nolock(const char *fid, qfile_list *list,
                          int64_t *mtime_ns, int64_t *size)
{
    char path[512];
    FILE *fp;
    dir_file_hdr hdr;
    int i;
    struct stat st;

    if (mtime_ns)
        *mtime_ns = 0;
    if (size)
        *size = 0;
    if (!list)
        return -1;
    /* 无论后续从哪条失败路径返回，调用方拿到的都是合法的空列表。
     * 之前 memset 放在 TTL 检查之后，文件不存在/头损坏/过期时直接返回，
     * 调用方若没初始化 qfile_list，接着 free 的就是栈上的垃圾指针（段错误）。 */
    memset(list, 0, sizeof(*list));

    if (!C.enabled || !C.persist_dir)
        return -1;
    if (!fid)
        fid = "0";
    dir_cache_path(fid, path, sizeof(path));

    fp = fopen(path, "rb");
    if (!fp)
        return -1;
    /* 用同一个 fd 取签名，保证签名与读到的内容来自同一个文件版本 */
    if (fstat(fileno(fp), &st) == 0) {
        if (mtime_ns)
            *mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
        if (size)
            *size = (int64_t)st.st_size;
    }
    if (fread(&hdr, sizeof(hdr), 1, fp) != 1 || hdr.magic != DIR_MAGIC ||
        hdr.version != DIR_VERSION || hdr.count < 0 || hdr.count > 100000) {
        fclose(fp);
        unlink(path);
        return -1;
    }

    /* TTL 检查 */
    if (C.ttl_hours > 0) {
        int64_t age_ms = now_ms() - hdr.written_ms;
        /* 时钟被回调（written_ms 在"未来"）时 age 为负，之前的比较恒假，
         * 过期缓存会永久生效；按已过期处理。 */
        if (age_ms < 0 || age_ms > (int64_t)C.ttl_hours * 3600 * 1000) {
            LOGD("目录缓存过期: fid=%s 龄期 %lldh", fid, (long long)(age_ms / 3600000));
            fclose(fp);
            unlink(path);
            return -1;
        }
    }

    for (i = 0; i < hdr.count; i++) {
        dir_rec_hdr rh;
        qfile *dst;
        char *nm;

        if (fread(&rh, sizeof(rh), 1, fp) != 1)
            break;
        if (rh.name_len < 0 || rh.name_len >= QF_NAME_MAX)
            break;
        nm = (char *)malloc((size_t)rh.name_len + 1);
        if (!nm)
            break;
        if (fread(nm, 1, (size_t)rh.name_len, fp) != (size_t)rh.name_len) {
            free(nm);
            break;
        }
        nm[rh.name_len] = '\0';

        if (list->count == list->cap) {
            int ncap = list->cap ? list->cap * 2 : 32;
            qfile *ni = (qfile *)realloc(list->items, sizeof(qfile) * (size_t)ncap);
            if (!ni) {
                free(nm);
                break;
            }
            list->items = ni;
            list->cap = ncap;
        }
        dst = &list->items[list->count++];
        memset(dst, 0, sizeof(*dst));
        snprintf(dst->fid, sizeof(dst->fid), "%s", rh.fid);
        snprintf(dst->parent_fid, sizeof(dst->parent_fid), "%s", rh.parent_fid);
        snprintf(dst->name, sizeof(dst->name), "%s", nm);
        dst->size = rh.size;
        dst->is_dir = rh.is_dir ? 1 : 0;
        dst->updated_at = rh.updated_at;
        dst->created_at = rh.created_at;
        dst->thumb = NULL;
        free(nm);
    }
    fclose(fp);
    /* 读到的条目数必须与头部声明一致：截断/损坏的文件不能当命中，
     * 否则目录里会凭空少文件（掉电、SIGKILL、磁盘满都会留下这种文件）。 */
    if (list->count != hdr.count) {
        LOGD("目录缓存条目数不符: fid=%s 头=%d 实读=%d，丢弃", fid, hdr.count, list->count);
        qfile_list_free(list);
        unlink(path);
        return -1;
    }
    LOGD("目录缓存命中: fid=%s 共 %d 项", fid, list->count);
    return 0;
}

void cache_dir_put(const char *fid, const qfile_list *list)
{
    pthread_mutex_lock(&g_dir_lock);
    dir_put_nolock(fid, list);
    pthread_mutex_unlock(&g_dir_lock);
    /* 磁盘刷新后同步内存：内存优先链路下，不同步会导致刷新不生效。
     * 放在 g_dir_lock 外调用，避免与 quark.c 的 g_cache_lock 形成锁嵌套。 */
    quark_cache_replace(fid, list);
}

/* 单个条目写入目录缓存：读出现有列表，按名字替换或追加，再原子写回。
 * 目录缓存不存在时不创建——此时没有完整列表，写进去会覆盖真实内容。
 * 这是 mkdir / 上传成功后"乐观更新"用的，服务端会返回新条目的 fid，
 * 不必再回查列表（回查在服务端有延迟时既慢又容易触发限流）。 */
int cache_dir_upsert(const char *fid, const qfile *f)
{
    qfile_list l;
    int i, found = 0, rc = -1;

    if (!C.enabled || !C.persist_dir || !f || !f->name[0])
        return -1;
    if (!fid)
        fid = "0";

    pthread_mutex_lock(&g_dir_lock);
    memset(&l, 0, sizeof(l));
    if (dir_get_nolock(fid, &l, NULL, NULL) == 0) {
        for (i = 0; i < l.count; i++) {
            if (strcmp(l.items[i].name, f->name) == 0) {
                char *old_thumb = l.items[i].thumb;
                l.items[i] = *f;
                l.items[i].thumb = old_thumb; /* 保留旧缩略图指针，避免复制归属问题 */
                found = 1;
                break;
            }
        }
        if (!found) {
            if (l.count == l.cap) {
                int ncap = l.cap ? l.cap * 2 : 32;
                qfile *ni = (qfile *)realloc(l.items, sizeof(qfile) * (size_t)ncap);
                if (ni) {
                    l.items = ni;
                    l.cap = ncap;
                }
            }
            if (l.count < l.cap) {
                memset(&l.items[l.count], 0, sizeof(qfile));
                l.items[l.count] = *f;
                l.items[l.count].thumb = NULL;
                l.count++;
                found = 1;
            }
        }
        if (found) {
            dir_put_nolock(fid, &l);
            rc = 0;
        }
        qfile_list_free(&l);
    }
    pthread_mutex_unlock(&g_dir_lock);
    return rc;
}

static void dir_put_nolock(const char *fid, const qfile_list *list)
{
    char path[512];
    char tmp[600];
    FILE *fp;
    dir_file_hdr hdr;
    int i;

    if (!C.enabled || !C.persist_dir || !list)
        return;
    if (!fid)
        fid = "0";
    dir_cache_path(fid, path, sizeof(path));
    /* 临时名带 pid+线程号：守护进程与 cacherefresh/refreshlayers 独立进程
     * 可能同时写同一个目录，共用 .tmp 会互相截断出半截文件。 */
    tmp_name(tmp, sizeof(tmp), path);

    fp = fopen(tmp, "wb");
    if (!fp) {
        LOGD("目录缓存写入失败 %s: %s", tmp, strerror(errno));
        return;
    }
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = DIR_MAGIC;
    hdr.version = DIR_VERSION;
    hdr.written_ms = now_ms();
    hdr.count = list->count;
    if (fwrite(&hdr, sizeof(hdr), 1, fp) != 1) {
        fclose(fp);
        unlink(tmp);
        return;
    }
    for (i = 0; i < list->count; i++) {
        const qfile *f = &list->items[i];
        dir_rec_hdr rh;
        size_t nl = strlen(f->name);

        if (nl >= QF_NAME_MAX)
            nl = QF_NAME_MAX - 1;
        memset(&rh, 0, sizeof(rh));
        snprintf(rh.fid, sizeof(rh.fid), "%s", f->fid);
        snprintf(rh.parent_fid, sizeof(rh.parent_fid), "%s", f->parent_fid);
        rh.size = f->size;
        rh.updated_at = f->updated_at;
        rh.created_at = f->created_at;
        rh.is_dir = f->is_dir ? 1 : 0;
        rh.name_len = (int32_t)nl;
        if (fwrite(&rh, sizeof(rh), 1, fp) != 1)
            break;
        if (fwrite(f->name, 1, nl, fp) != nl)
            break;
    }
    fflush(fp);
    fsync(fileno(fp));   /* rename 之前落盘，避免掉电后留下头正确、内容不全的 .idx */
    fclose(fp);
    if (rename(tmp, path) != 0) {
        LOGD("目录缓存 rename 失败: %s", strerror(errno));
        unlink(tmp);
        return;
    }
    LOGD("目录缓存写入: fid=%s 共 %d 项", fid, list->count);
}

void cache_dir_invalidate(const char *fid)
{
    char path[512];
    if (!C.enabled)
        return;
    if (!fid) {
        cache_dir_invalidate_all();
        return;
    }
    dir_cache_path(fid, path, sizeof(path));
    pthread_mutex_lock(&g_dir_lock);
    unlink(path);
    pthread_mutex_unlock(&g_dir_lock);
    /* 同步清掉内存对应目录，否则内存优先链路仍返回旧内容 */
    quark_cache_invalidate(fid);
}

void cache_dir_invalidate_all(void)
{
    if (!C.enabled)
        return;
    pthread_mutex_lock(&g_dir_lock);
    rm_rf_contents(C.dirs);
    pthread_mutex_unlock(&g_dir_lock);
    /* 全量失效同步清内存 */
    quark_cache_flush_all();
    LOGI("目录缓存已全部清空");
}

/* ------------------------------------------------------------ 文件块缓存 */
/* 从块文件名解析出所属 fid 目录与块序号。
 * 路径形如 <files>/<md5>/<idx>.blk */
static int parse_block_path(const char *path, char *fid_dir, size_t dcap, int64_t *idx)
{
    const char *slash = strrchr(path, '/');
    const char *base;
    char *end = NULL;

    if (!slash || !idx)
        return -1;
    base = slash + 1;
    *idx = strtoll(base, &end, 10);
    if (end == base)
        return -1;
    if (fid_dir && dcap) {
        size_t n = (size_t)(slash - path);
        if (n >= dcap)
            n = dcap - 1;
        memcpy(fid_dir, path, n);
        fid_dir[n] = '\0';
    }
    return 0;
}

/* 每个 fid 目录下维护一个 .index 文件，记录各块的写入序号。
 * 文件系统时间戳精度不可靠（同一秒写入无法区分先后，部分文件系统还会
 * 截断纳秒），所以 LRU 顺序必须自己记，不能依赖 mtime。 */
static void index_path_for(const char *fid_dir, char *out, size_t cap)
{
    snprintf(out, cap, "%s/.index", fid_dir);
}

static int64_t index_lookup(const char *fid_dir, int64_t block_idx)
{
    char ip[640];
    FILE *fp;
    long long b, seq;
    int64_t found = -1;
    pthread_mutex_t *lk = idx_lock_for(fid_dir);

    index_path_for(fid_dir, ip, sizeof(ip));
    pthread_mutex_lock(lk);
    fp = fopen(ip, "r");
    if (fp) {
        while (fscanf(fp, "%lld %lld", &b, &seq) == 2) {
            if (b == (long long)block_idx) {
                found = (int64_t)seq;
                break;
            }
        }
        fclose(fp);
    }
    pthread_mutex_unlock(lk);
    return found;
}

static void index_store(const char *fid_dir, int64_t block_idx, int64_t seq)
{
    char ip[640], tmp[700];
    FILE *fp, *out;
    long long b, s;
    int replaced = 0;
    pthread_mutex_t *lk = idx_lock_for(fid_dir);

    index_path_for(fid_dir, ip, sizeof(ip));
    tmp_name(tmp, sizeof(tmp), ip);

    /* 读-改-写整段持锁：同一 fid 目录串行，tmp 名带 pid+线程号 */
    pthread_mutex_lock(lk);
    out = fopen(tmp, "w");
    if (!out) {
        pthread_mutex_unlock(lk);
        return;
    }
    fp = fopen(ip, "r");
    if (fp) {
        while (fscanf(fp, "%lld %lld", &b, &s) == 2) {
            if (b == (long long)block_idx) {
                fprintf(out, "%lld %lld\n", b, (long long)seq);
                replaced = 1;
            } else {
                fprintf(out, "%lld %lld\n", b, s);
            }
        }
        fclose(fp);
    }
    if (!replaced)
        fprintf(out, "%lld %lld\n", (long long)block_idx, (long long)seq);
    fclose(out);
    rename(tmp, ip);
    pthread_mutex_unlock(lk);
}


static void file_cache_dir(const char *fid, char *out, size_t cap)
{
    char name[64];
    fid_name(fid, name, sizeof(name));
    snprintf(out, cap, "%s/%s", C.files, name);
}

static void file_block_path(const char *fid, int64_t idx, char *out, size_t cap)
{
    char d[512];
    file_cache_dir(fid, d, sizeof(d));
    snprintf(out, cap, "%s/%lld.blk", d, (long long)idx);
}

int cache_file_has_ex(const char *fid, int64_t block_index, int64_t file_size)
{
    char path[640];
    struct stat st;
    int64_t expect;

    if (!C.enabled || !C.file_enable || !fid)
        return 0;
    file_block_path(fid, block_index, path, sizeof(path));
    if (stat(path, &st) != 0 || st.st_size <= 0)
        return 0;
    expect = block_expect_size(block_index, file_size);
    if (expect >= 0 && (int64_t)st.st_size != expect) {
        /* 残缺块（写到一半崩溃、块大小改过）：删掉，按未命中处理。
         * 之前只判 size>0，半截块会被当成完整块长期命中。 */
        LOGD("块大小不符，丢弃: fid=%s blk=%lld 实际 %lld 期望 %lld",
             fid, (long long)block_index, (long long)st.st_size, (long long)expect);
        unlink(path);
        return 0;
    }
    return 1;
}

int cache_file_has(const char *fid, int64_t block_index)
{
    return cache_file_has_ex(fid, block_index, -1);
}

int cache_file_read_ex(const char *fid, int64_t offset, char *buf, size_t want,
                       int64_t file_size)
{
    int64_t idx, boff, expect;
    char path[640];
    int fd;
    ssize_t n;
    struct stat st;

    if (!C.enabled || !C.file_enable || !fid || !buf || want == 0)
        return -1;

    idx = offset / C.block_size;
    boff = offset % C.block_size;
    file_block_path(fid, idx, path, sizeof(path));

    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    if (fstat(fd, &st) != 0) {
        close(fd);
        return -1;
    }
    expect = block_expect_size(idx, file_size);
    if (expect >= 0 && (int64_t)st.st_size != expect) {
        close(fd);
        unlink(path);
        return -1;
    }
    if (lseek(fd, (off_t)boff, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    n = read(fd, buf, want);
    close(fd);
    if (n <= 0)
        return -1;

    /* 刷新访问序号，保证 LRU 反映真实使用顺序。
     * 索引是整文件读-改-写，热点块没必要每次命中都重写：
     * 已记录的序号落后不到 16 就跳过，显著降低读路径上的写放大。 */
    {
        char fdir[600];
        int64_t idx2 = 0;
        if (parse_block_path(path, fdir, sizeof(fdir), &idx2) == 0) {
                int64_t seq, cur;
                pthread_mutex_lock(&C.stat_lock);
                seq = ++C.used_seq;
                pthread_mutex_unlock(&C.stat_lock);
                cur = index_lookup(fdir, idx2);
                if (cur < 0 || cur + 16 < seq)
                index_store(fdir, idx2, seq);
        }
    }

    LOGD("文件缓存命中: fid=%s off=%lld 读到 %zd 字节",
         fid, (long long)offset, n);
    if (n > INT_MAX)
        n = INT_MAX;
    return (int)n;
}

int cache_file_read(const char *fid, int64_t offset, char *buf, size_t want)
{
    return cache_file_read_ex(fid, offset, buf, want, -1);
}

/* 容量判断的唯一口径：容量上限 + 磁盘保留空间。
 * capacity_ok 与 cache_evict_for 必须用同一套阈值，否则会出现
 * "判断说放不下、淘汰说没触发"，缓存里有数据却既不淘汰也不写入。 */
static int over_limit(int64_t used_bytes, int64_t need, int64_t free_mb, int64_t freed_bytes)
{
    if (C.max_mb > 0 && used_bytes + need > (int64_t)C.max_mb * 1024 * 1024)
        return 1;
    if (C.min_free_mb > 0 && free_mb >= 0 &&
        free_mb - (need + freed_bytes) / 1048576 < C.min_free_mb)
        return 1;
    return 0;
}

/* 当前可用空间（MB）；未启用保留空间或 statvfs 失败时返回 -1 */
static int64_t disk_free_mb(void)
{
    struct statvfs sv;
    if (C.min_free_mb <= 0)
        return -1;
    if (statvfs(C.root, &sv) != 0)
        return -1;
    return (int64_t)sv.f_bavail * sv.f_frsize / (1024 * 1024);
}

/* 纯容量判断，无副作用（会被循环里反复调用） */
static int capacity_ok(size_t need)
{
    int64_t used;

    pthread_mutex_lock(&C.stat_lock);
    used = C.used_bytes;
    pthread_mutex_unlock(&C.stat_lock);

    return !over_limit(used, (int64_t)need, disk_free_mb(), 0);
}

/* 定期用实际磁盘占用校准估算值，防止漂移。
 * 注意不能放在 capacity_ok 里：那会在重试循环中被反复调用，
 * 每次都触发全盘扫描，既慢又让判断结果来回跳。 */
static void calibrate_maybe(void)
{
    int64_t b = 0;
    int f = 0;
    int do_scan = 0;

    pthread_mutex_lock(&C.stat_lock);
    if (++C.calib_tick >= 16) {
        C.calib_tick = 0;
        do_scan = 1;
    }
    pthread_mutex_unlock(&C.stat_lock);

    if (!do_scan)
        return;
    scan_usage(C.files, &b, &f);
    pthread_mutex_lock(&C.stat_lock);
    C.used_bytes = b;
    C.used_files = f;
    pthread_mutex_unlock(&C.stat_lock);
}

int cache_file_write_ex(const char *fid, int64_t block_index, const char *data, size_t len,
                        int64_t file_size)
{
    char dir[512], path[640], tmp[700];
    int fd;
    int64_t expect;
    struct stat old;
    int64_t old_size = 0;
    int had_old = 0;

    if (!C.enabled || !C.file_enable || !fid || !data || len == 0)
        return -1;

    /* 只接受大小等于期望值的完整块：半截块一旦落盘就会被当成完整块长期命中 */
    expect = block_expect_size(block_index, file_size);
    if (expect == 0)
        return -1;                  /* 块号越界 */
    if (expect > 0 && (int64_t)len != expect) {
        LOGD("拒绝写入不完整的块: fid=%s blk=%lld %zu/%lld 字节",
             fid, (long long)block_index, len, (long long)expect);
        return -1;
    }

    /* 容量不足时先淘汰，给本次写入腾出空间。
     * 注意：capacity_ok 用的是写入前的 used_bytes，这里必须先把
     * 本次要写的字节数算进去，否则淘汰量不够，新块刚写完就被下次淘汰掉。 */
    calibrate_maybe();
    if (!capacity_ok(len)) {
        int guard = 0;
        /* 腾空间：每次淘汰后重新判断，最多 8 轮（每轮至少删 1 块） */
        while (!capacity_ok(len) && guard++ < 8) {
            int64_t before, after;
            pthread_mutex_lock(&C.stat_lock);
            before = C.used_bytes;
            pthread_mutex_unlock(&C.stat_lock);
            cache_evict_for((int64_t)len);
            pthread_mutex_lock(&C.stat_lock);
            after = C.used_bytes;
            pthread_mutex_unlock(&C.stat_lock);
            if (after >= before)
                break;              /* 没东西可删了 */
        }
        if (!capacity_ok(len)) {
            LOGD("缓存已满且无法腾出空间，跳过写入 %zu 字节", len);
            return -1;
        }
    }

    file_cache_dir(fid, dir, sizeof(dir));
    if (mkdir_p(dir, 0755) != 0)
        return -1;
    file_block_path(fid, block_index, path, sizeof(path));
    tmp_name(tmp, sizeof(tmp), path);

    /* 先写临时文件再 rename：读者永远看不到写了一半的块。
     * 之前是 open(O_TRUNC)+write 原地写，并发读会读到半截块。 */
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    {
        const char *p = data;
        size_t left = len;
        while (left > 0) {
            ssize_t w = write(fd, p, left);
            if (w <= 0) {
                if (w < 0 && errno == EINTR)
                    continue;
                close(fd);
                unlink(tmp);
                return -1;
            }
            p += w;
            left -= (size_t)w;
        }
    }
    close(fd);

    if (stat(path, &old) == 0 && old.st_size > 0) {
        had_old = 1;
        old_size = (int64_t)old.st_size;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }

    /* 记录写入序号（全局单调递增），LRU 淘汰按它排序。
     * 不能依赖文件时间戳：同一秒内写入的多个块时间戳相同，
     * 部分文件系统还会截断纳秒，排序结果不可靠。 */
    {
        char fdir[600];
        int64_t idx2 = 0;
        if (parse_block_path(path, fdir, sizeof(fdir), &idx2) == 0) {
                int64_t seq;
                pthread_mutex_lock(&C.stat_lock);
                seq = ++C.used_seq;
                pthread_mutex_unlock(&C.stat_lock);
                index_store(fdir, idx2, seq);
        }
    }

    pthread_mutex_lock(&C.stat_lock);
    C.used_bytes += (int64_t)len - old_size;   /* 覆盖写要扣掉旧块大小，否则统计漂移 */
    if (C.used_bytes < 0)
        C.used_bytes = 0;
    if (!had_old)
        C.used_files++;
    pthread_mutex_unlock(&C.stat_lock);
    LOGD("文件缓存写入: fid=%s blk=%lld %zu 字节", fid, (long long)block_index, len);
    return 0;
}

int cache_file_write(const char *fid, int64_t block_index, const char *data, size_t len)
{
    return cache_file_write_ex(fid, block_index, data, len, -1);
}

void cache_file_invalidate(const char *fid)
{
    char d[512];
    if (!C.enabled || !fid)
        return;
    file_cache_dir(fid, d, sizeof(d));
    rm_rf_contents(d);
    rmdir(d);
}

/* ------------------------------------------------------------ 容量管理 */
typedef struct {
    char path[640];
    int64_t atime;
    int64_t size;
} lru_ent;

typedef struct {
    lru_ent *v;
    int n;
    int cap;
} lru_list;

static void lru_push(lru_list *l, const char *path, int64_t atime, int64_t size)
{
    if (l->n == l->cap) {
        int ncap = l->cap ? l->cap * 2 : 256;
        lru_ent *nv = (lru_ent *)realloc(l->v, sizeof(lru_ent) * (size_t)ncap);
        if (!nv)
            return;
        l->v = nv;
        l->cap = ncap;
    }
    snprintf(l->v[l->n].path, sizeof(l->v[l->n].path), "%s", path);
    l->v[l->n].atime = atime;
    l->v[l->n].size = size;
    l->n++;
}

static int lru_cmp(const void *a, const void *b)
{
    const lru_ent *x = (const lru_ent *)a;
    const lru_ent *y = (const lru_ent *)b;
    if (x->atime < y->atime) return -1;
    if (x->atime > y->atime) return 1;
    return 0;
}

/* 递归收集所有块文件，连同它们的 LRU 序号 */
static void collect_blocks(const char *path, lru_list *l)
{
    DIR *d = opendir(path);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        char full[640];
        struct stat st;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        if (lstat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            collect_blocks(full, l);
        } else if (strstr(e->d_name, ".blk")) {
            char fdir[600];
            int64_t idx = 0, seq;
            if (parse_block_path(full, fdir, sizeof(fdir), &idx) == 0 &&
                (seq = index_lookup(fdir, idx)) >= 0) {
                lru_push(l, full, seq, (int64_t)st.st_size);
            } else {
                lru_push(l, full, (int64_t)st.st_mtime, (int64_t)st.st_size);
            }
        }
    }
    closedir(d);
}

int64_t cache_evict_for(int64_t need)
{
    lru_list l;
    int64_t freed = 0;
    int64_t actual_bytes = 0;
    int actual_files = 0;
    int removed = 0;
    int64_t free_mb;
    int64_t left_bytes;
    int i;

    if (!C.enabled)
        return 0;

    /* 以磁盘实际占用为准重新扫描。
     * C.used_bytes 是增量累加的估算值，和真实占用会漂移
     * （进程重启、外部删除、写入失败都会导致不一致），
     * 用它判断淘汰会删错对象，所以每次淘汰都重新统计。 */
    memset(&l, 0, sizeof(l));
    collect_blocks(C.files, &l);
    for (i = 0; i < l.n; i++)
        actual_bytes += l.v[i].size;
    actual_files = l.n;
    pthread_mutex_lock(&C.stat_lock);
    C.used_bytes = actual_bytes;
    C.used_files = actual_files;
    pthread_mutex_unlock(&C.stat_lock);

    if (l.n == 0) {
        free(l.v);
        return 0;
    }
    qsort(l.v, (size_t)l.n, sizeof(lru_ent), lru_cmp);

    {
        int64_t limit_bytes = (int64_t)C.max_mb * 1024 * 1024;
        int64_t evict_bytes = (int64_t)C.evict_mb * 1024 * 1024;

        /* 满后一次性释放 evict_mb（默认 5GB），而不是每次只删刚够的
         * 一两个块。逐块删除会让缓存长期贴在上限附近：每写入一块就要
         * 重新全盘扫描 + 淘汰一块，造成频繁删除和 I/O 抖动，播放/扫描
         * 期间还可能把刚取回的块立刻淘汰。批量释放留出缓冲区。 */
        if (evict_bytes < 0)
            evict_bytes = 0;
        if (evict_bytes > 0 && C.max_mb > 0 && evict_bytes > limit_bytes / 2)
            evict_bytes = limit_bytes / 2;  /* 至少保留一半容量，避免一次删空 */

        /* 与 capacity_ok 用同一个 over_limit 口径（之前两处阈值不一致：
         * 判断用 free-need<min_free，淘汰用 free<min_free，结果缓存里
         * 有数据可淘汰却既不淘汰也不写入）。 */
        free_mb = disk_free_mb();
        if (!over_limit(actual_bytes, need, free_mb, 0)) {
            free(l.v);
            return 0;
        }

        for (i = 0; i < l.n; i++) {
            if (!over_limit(actual_bytes - freed, need, free_mb, freed) &&
                freed >= evict_bytes)
                break;
            if (unlink(l.v[i].path) == 0) {
                freed += l.v[i].size;
                removed++;
            }
        }
    }
    left_bytes = actual_bytes - freed;
    if (left_bytes < 0)
        left_bytes = 0;
    pthread_mutex_lock(&C.stat_lock);
    C.used_bytes = left_bytes;
    C.used_files = actual_files - removed;
    if (C.used_files < 0)
        C.used_files = 0;
    pthread_mutex_unlock(&C.stat_lock);
    free(l.v);

    if (freed > 0)
        LOGI("缓存淘汰：释放 %lld MB，当前 %lld MB",
             (long long)(freed / 1048576), (long long)(left_bytes / 1048576));
    return freed;
}

int64_t cache_evict(void)
{
    return cache_evict_for(0);
}

void cache_stats(int64_t *bytes, int *files, int64_t *dir_entries)
{
    int64_t b = 0;
    int f = 0;

    if (C.enabled)
        scan_usage(C.files, &b, &f);
    if (bytes)
        *bytes = b;
    if (files)
        *files = f;
    if (dir_entries) {
        int64_t db = 0;
        int df = 0;
        if (C.enabled)
            scan_usage_ext(C.dirs, &db, &df, ".idx");
        *dir_entries = df;
    }
}

/* 把一个目录整体改名再删：并发的 cache_file_write 不会在"删到一半"的目录里
 * 写文件（要么写进新建的同名目录，要么 open 失败），避免边删边写。
 * 返回释放的字节数；目录不存在返回 0。 */
static int64_t purge_dir(const char *dir)
{
    char old[512];
    int64_t freed;

    if (!dir || !*dir)
        return 0;
    snprintf(old, sizeof(old), "%s.purge.%lld", dir, (long long)now_ms());
    if (rename(dir, old) == 0) {
        mkdir_p(dir, 0755);
        freed = rm_rf_contents(old);
        rmdir(old);
    } else {
        freed = rm_rf_contents(dir);
    }
    return freed;
}

/* 只释放文件块缓存：所有 files_* 目录（当前块大小的 + 以前用别的块大小建的）。 */
int64_t cache_purge_blocks(void)
{
    char names[64][256];      /* d_name 最长 255 */
    int n = 0, i;
    int64_t freed = 0;
    DIR *d;
    struct dirent *e;
    size_t pfx = strlen(FILE_SUBDIR) + 1;   /* "files_" */

    if (!C.enabled)
        return 0;
    pthread_mutex_lock(&C.lock);
    /* 先把名字收集齐再删：边 readdir 边 rename 的行为未定义 */
    d = opendir(C.root);
    if (d) {
        while ((e = readdir(d)) != NULL && n < 64) {
            if (strncmp(e->d_name, FILE_SUBDIR "_", pfx) != 0)
                continue;
            snprintf(names[n], sizeof(names[0]), "%s", e->d_name);
            n++;
        }
        closedir(d);
    }
    for (i = 0; i < n; i++) {
        char full[600];
        size_t rl = strlen(C.root);
        size_t nl = strlen(names[i]);
        if (rl + 1 + nl + 1 > sizeof(full))
            continue;               /* 名字超长：不可能是正常块目录 */
        memcpy(full, C.root, rl);
        full[rl] = '/';
        memcpy(full + rl + 1, names[i], nl + 1);
        freed += purge_dir(full);
    }
    mkdir_p(C.files, 0755);
    pthread_mutex_lock(&C.stat_lock);
    C.used_bytes = 0;
    C.used_files = 0;
    pthread_mutex_unlock(&C.stat_lock);
    pthread_mutex_unlock(&C.lock);
    LOGI("文件块缓存已释放 %lld MB", (long long)(freed / 1048576));
    return freed;
}

/* 只清空目录缓存（.idx）并同步清掉内存目录缓存；文件块缓存保留。 */
int64_t cache_purge_dirs(void)
{
    int64_t freed;

    if (!C.enabled)
        return 0;
    pthread_mutex_lock(&C.lock);
    freed = purge_dir(C.dirs);
    pthread_mutex_unlock(&C.lock);
    /* 同步清空内存目录缓存，否则清空后仍从内存返回旧目录 */
    quark_cache_flush_all();
    LOGI("目录缓存已清空，释放 %lld MB", (long long)(freed / 1048576));
    return freed;
}

int64_t cache_purge(void)
{
    int64_t freed = cache_purge_blocks();
    freed += cache_purge_dirs();
    LOGI("缓存已清空，释放 %lld MB", (long long)(freed / 1048576));
    return freed;
}

/* ------------------------------------------------------------ 后台维护 */
static void *poller_main(void *arg)
{
    qquark *q = (qquark *)arg;
    int tick = 0;

    LOGI("缓存轮询线程启动：周期 %d 分钟，TTL %d 小时", C.poll_min, C.ttl_hours);
    while (C.poller_run) {
        int i;
        for (i = 0; i < 30 && C.poller_run; i++)
            sleep_ms(1000);   /* 每 30 秒醒一次检查 */
        if (!C.poller_run)
            break;
        tick += 30;

        /* TTL 到期：全量失效 */
        if (C.ttl_hours > 0) {
            int64_t last, age;
            pthread_mutex_lock(&C.lock);
            last = C.last_full_refresh;
            pthread_mutex_unlock(&C.lock);
            age = mono_ms() - last;
            if (age > (int64_t)C.ttl_hours * 3600 * 1000) {
                LOGI("目录缓存 TTL(%dh) 到期，全量刷新", C.ttl_hours);
                cache_dir_invalidate_all();
                pthread_mutex_lock(&C.lock);
                C.last_full_refresh = mono_ms();
                pthread_mutex_unlock(&C.lock);
            }
        }

        /* 周期轮询：只刷根目录，避免频繁打 API */
        if (C.poll_min > 0 && tick >= C.poll_min * 60) {
            tick = 0;
            if (q) {
                qfile_list l;
                char err[256];
                cache_dir_invalidate("0");
                if (quark_list(q, "0", &l, err, sizeof(err)) == 0) {
                    cache_dir_put("0", &l);
                    qfile_list_free(&l);
                    LOGD("轮询：已刷新根目录缓存");
                }
            }
            /* 顺带做一次容量检查 */
            cache_evict();
        }
    }
    LOGI("缓存轮询线程退出");
    return NULL;
}

int cache_start_poller(qquark *q)
{
    if (!C.enabled)
        return -1;
    if (C.poll_min <= 0 && C.ttl_hours <= 0)
        return 0;              /* 不需要轮询 */
    if (C.poller_started)
        return 0;
    C.q = q;
    C.poller_run = 1;
    if (pthread_create(&C.poller, NULL, poller_main, q) != 0) {
        LOGE("缓存轮询线程创建失败");
        C.poller_run = 0;
        return -1;
    }
    C.poller_started = 1;
    return 0;
}

void cache_stop_poller(void)
{
    if (!C.poller_started)
        return;
    C.poller_run = 0;
    pthread_join(C.poller, NULL);
    C.poller_started = 0;
}

/* ------------------------------------------------------------ 全盘重建 */

/* 广度优先队列：存 fid + 路径 + 层级（depth 用于限制刷新层数） */
typedef struct {
    char fid[QF_FID_MAX];
    char path[512];
    int depth;
} bfq_item;

typedef struct {
    bfq_item *v;
    int head;
    int tail;
    int cap;
} bfq;

static int bfq_push(bfq *q, const char *fid, const char *path, int depth)
{
    if (q->tail == q->cap) {
        int ncap = q->cap ? q->cap * 2 : 256;
        bfq_item *nv = (bfq_item *)realloc(q->v, sizeof(bfq_item) * (size_t)ncap);
        if (!nv)
            return -1;
        q->v = nv;
        q->cap = ncap;
    }
    snprintf(q->v[q->tail].fid, QF_FID_MAX, "%s", fid);
    snprintf(q->v[q->tail].path, sizeof(q->v[q->tail].path), "%s", path ? path : "/");
    q->v[q->tail].depth = depth;
    q->tail++;
    return 0;
}

static bfq_item *bfq_pop(bfq *q)
{
    if (q->head >= q->tail)
        return NULL;
    return &q->v[q->head++];
}

/* 重建结果落盘：进程退出后 cachestatus 和 LuCI 仍能读到 */
static void rebuild_state_path(char *out, size_t cap)
{
    snprintf(out, cap, "%s/.rebuild", C.root);
}

static void rebuild_state_save(const cache_rebuild_stat *st)
{
    char path[512], tmp[600];
    FILE *fp;

    if (!C.enabled)
        return;
    rebuild_state_path(path, sizeof(path));
    tmp_name(tmp, sizeof(tmp), path);
    fp = fopen(tmp, "w");
    if (!fp)
        return;
    fprintf(fp,
            "running %d\n"
            "dirs_done %d\n"
            "files_seen %d\n"
            "failed %d\n"
            "unchanged %d\n"
            "changed %d\n"
            "started_ms %lld\n"
            "finished_ms %lld\n"
            "current %s\n"
            "op_name %s\n"
            "op_path %s\n"
            "op_depth %d\n"
            "last_error %s\n",
            st->running, st->dirs_done, st->files_seen, st->failed,
            st->unchanged, st->changed,
            (long long)st->started_ms, (long long)st->finished_ms,
            st->current[0] ? st->current : "-",
            st->op_name[0] ? st->op_name : "-",
            st->op_path[0] ? st->op_path : "-",
            st->op_depth,
            st->last_error[0] ? st->last_error : "-");
    fclose(fp);
    rename(tmp, path);
}

static void rebuild_state_load(cache_rebuild_stat *st)
{
    char path[512];
    FILE *fp;
    char key[64], val[512];

    memset(st, 0, sizeof(*st));
    if (!C.enabled)
        return;
    rebuild_state_path(path, sizeof(path));
    fp = fopen(path, "r");
    if (!fp)
        return;
    while (fscanf(fp, "%63s %511[^\n]\n", key, val) == 2) {
        if (strcmp(key, "running") == 0) st->running = atoi(val);
        else if (strcmp(key, "dirs_done") == 0) st->dirs_done = atoi(val);
        else if (strcmp(key, "files_seen") == 0) st->files_seen = atoi(val);
        else if (strcmp(key, "failed") == 0) st->failed = atoi(val);
        else if (strcmp(key, "unchanged") == 0) st->unchanged = atoi(val);
        else if (strcmp(key, "changed") == 0) st->changed = atoi(val);
        else if (strcmp(key, "started_ms") == 0) st->started_ms = atoll(val);
        else if (strcmp(key, "finished_ms") == 0) st->finished_ms = atoll(val);
        else if (strcmp(key, "op_name") == 0) {
            if (strcmp(val, "-") != 0)
                snprintf(st->op_name, sizeof(st->op_name), "%.30s", val);
        }
        else if (strcmp(key, "op_path") == 0) {
            if (strcmp(val, "-") != 0)
                snprintf(st->op_path, sizeof(st->op_path), "%.250s", val);
        }
        else if (strcmp(key, "op_depth") == 0) {
            st->op_depth = atoi(val);
        }
        else if (strcmp(key, "current") == 0) {
            if (strcmp(val, "-") != 0)
                snprintf(st->current, sizeof(st->current), "%.250s", val);
        }
        else if (strcmp(key, "last_error") == 0) {
            if (strcmp(val, "-") != 0)
                snprintf(st->last_error, sizeof(st->last_error), "%.250s", val);
        }
    }
    fclose(fp);
}

/* 比对两份目录列表是否等价（用于增量刷新）。
 * 只比较对使用有影响的字段：条目数、每项的名字/大小/是否目录/修改时间。
 * thumb 不参与比较（缩略图 URL 会变，但不影响文件是否变化）。 */
static int dir_list_equal(const qfile_list *a, const qfile_list *b)
{
    int i;

    if (!a || !b)
        return 0;
    if (a->count != b->count)
        return 0;
    for (i = 0; i < a->count; i++) {
        const qfile *x = &a->items[i];
        const qfile *y = &b->items[i];
        if (strcmp(x->name, y->name) != 0)
            return 0;
        if (strcmp(x->fid, y->fid) != 0)
            return 0;
        if (x->size != y->size)
            return 0;
        if (x->is_dir != y->is_dir)
            return 0;
        if (x->updated_at != y->updated_at)
            return 0;
    }
    return 1;
}

/* 通用刷新：从 start_fid 开始，最多往下 max_depth 层（0=不限）。
 * start_path 用于显示与拼子路径，可传 "/" 或实际路径。 */
static int cache_refresh_range(qquark *q, const char *start_fid, const char *start_path,
                               int max_depth, int purge_first, const char *op_name,
                               char *err, size_t errcap)
{
    bfq queue;
    cache_rebuild_stat st;
    int rc = 0;

    if (!C.enabled) {
        if (err)
            snprintf(err, errcap, "缓存未启用");
        return -1;
    }
    if (!q) {
        if (err)
            snprintf(err, errcap, "未登录");
        return -1;
    }
    if (err && errcap)
        err[0] = '\0';       /* 成功路径不要留下调用方缓冲区里的旧错误 */

    if (C.rebuild_interval_ms <= 0)
        C.rebuild_interval_ms = 150;    /* 默认每个目录间隔 150ms，约 6-7 个/秒 */

    memset(&queue, 0, sizeof(queue));
    memset(&st, 0, sizeof(st));
    st.running = 1;
    st.started_ms = now_ms();
    snprintf(st.op_name, sizeof(st.op_name), "%s", op_name ? op_name : "");
    snprintf(st.op_path, sizeof(st.op_path), "%s", start_path && *start_path ? start_path : "/");
    st.op_depth = max_depth;
    snprintf(st.current, sizeof(st.current), "/");

    pthread_mutex_lock(&C.lock);
    C.rebuild = st;
    pthread_mutex_unlock(&C.lock);
    if (max_depth > 0)
        LOGI("%s开始：路径 %s，往下 %d 层", op_name ? op_name : "",
             start_path ? start_path : "/", max_depth);
    else
        LOGI("%s开始：路径 %s，不限层数", op_name ? op_name : "",
             start_path ? start_path : "/");

    /* 立刻落盘 running=1：cachestatus 是独立进程，
     * 不落盘就查不到"正在重建"，只会读到上次的结果。 */
    rebuild_state_save(&st);

    /* 全盘重建才清空旧缓存；按层/按目录刷新是增量更新，保留其它目录 */
    if (purge_first)
        cache_dir_invalidate_all();

    if (bfq_push(&queue, start_fid && *start_fid ? start_fid : "0",
                 start_path && *start_path ? start_path : "/", 0) != 0) {
        if (err)
            snprintf(err, errcap, "内存不足");
        rc = -1;
        goto done;
    }

    while (1) {
        bfq_item *item = bfq_pop(&queue);
        qfile_list list;
        char lerr[512];
        char cur_fid[QF_FID_MAX];
        char cur_path[512];
        int cur_depth;
        int i;

        if (!item)
            break;

        /* 必须先拷出来：bfq_push 内部 realloc 会让 queue.v 搬家，
         * item 指针随即失效，继续用 item->path 就是读已释放内存（段错误）。 */
        snprintf(cur_fid, sizeof(cur_fid), "%s", item->fid);
        snprintf(cur_path, sizeof(cur_path), "%s", item->path);
        cur_depth = item->depth;

        /* 检查是否被要求中止 */
        pthread_mutex_lock(&C.lock);
        if (C.rebuild_cancel) {
            pthread_mutex_unlock(&C.lock);
            snprintf(st.last_error, sizeof(st.last_error), "已手动中止");
            rc = -1;
            break;
        }
        snprintf(st.current, sizeof(st.current), "%.*s", (int)sizeof(st.current)-1, cur_path);
        pthread_mutex_unlock(&C.lock);

        /* ---- 增量刷新：先看缓存里有什么 ----
         * 按层刷新的目的是"发现变化"，不是重新拉一遍。
         * 有缓存就先用缓存里的条目继续往下遍历（保证层级遍历完整），
         * 同时请求一次 API 比对差异；只有真变了才写回缓存。
         * 全盘重建（purge_first=1）不做这个优化，必须全部重拉。 */
        memset(&list, 0, sizeof(list));
        if (!purge_first) {
            qfile_list cached;
            memset(&cached, 0, sizeof(cached));
            if (cache_dir_get(cur_fid, &cached) == 0) {
                /* 缓存里有这个目录 */
                qfile_list fresh;
                char flerr[512];
                int have_fresh = 0;

                memset(&fresh, 0, sizeof(fresh));
                if (quark_list(q, cur_fid, &fresh, flerr, sizeof(flerr)) == 0)
                    have_fresh = 1;

                if (have_fresh) {
                    /* 增量分支同样会打 API，一样要节流 */
                    if (C.rebuild_interval_ms > 0)
                        sleep_ms(C.rebuild_interval_ms);
                    if (dir_list_equal(&cached, &fresh)) {
                        /* 没变化：沿用缓存，不重写文件。
                         * 并且标记子目录"可跳过比对"——父目录没变，
                         * 子目录列表几乎不可能变，下一层直接用缓存。 */
                        st.unchanged++;
                        list = cached;
                        memset(&cached, 0, sizeof(cached));
                    } else {
                        /* 有变化：写入新结果 */
                        st.changed++;
                        cache_dir_put(cur_fid, &fresh);
                        list = fresh;
                        memset(&fresh, 0, sizeof(fresh));
                    }
                    qfile_list_free(&fresh);
                } else {
                    /* API 失败：退回用缓存，不中断遍历 */
                    LOGW("增量刷新：%s 取不到最新列表（%s），沿用缓存", cur_path, flerr);
                    list = cached;
                    memset(&cached, 0, sizeof(cached));
                }
                qfile_list_free(&cached);
                st.dirs_done++;
                st.dirs_total_est = st.dirs_done + (queue.tail - queue.head);
                goto enqueue_children;
            }
        }

        /* 缓存里没有（或全盘重建）：走原来的 API 拉取 */
        memset(&list, 0, sizeof(list));
        {
            int attempt;
            int ok = 0;
            for (attempt = 0; attempt < 5; attempt++) {
                if (attempt > 0) {
                    int wait_ms = 500 << (attempt - 1);   /* 500,1000,2000,4000 */
                    LOGD("重建：%s 第 %d 次重试，等待 %d ms", cur_path, attempt, wait_ms);
                    sleep_ms(wait_ms);
                    qfile_list_free(&list);
                    memset(&list, 0, sizeof(list));
                }
                if (quark_list(q, cur_fid, &list, lerr, sizeof(lerr)) == 0) {
                    ok = 1;
                    break;
                }
                /* 只有限流才重试，其它错误直接放弃 */
                if (!strstr(lerr, "429") && !strstr(lerr, "限流"))
                    break;
            }
            if (!ok) {
                LOGE("重建：列目录失败 %s (%s): %s", cur_path, cur_fid, lerr);
                st.failed++;
                snprintf(st.last_error, sizeof(st.last_error), "%.120s: %.120s", cur_path, lerr);
                /* 单个目录失败不中断整体，继续下一个 */
                continue;
            }
        }

        /* 节流：避免把夸克 API 打限流 */
        if (C.rebuild_interval_ms > 0)
            sleep_ms(C.rebuild_interval_ms);

        cache_dir_put(cur_fid, &list);
        st.changed++;
        st.dirs_done++;
        st.dirs_total_est = st.dirs_done + (queue.tail - queue.head);

enqueue_children:
        /* 把子目录入队；达到层级上限就不再往下走 */
        for (i = 0; i < list.count; i++) {
            const qfile *f = &list.items[i];
            if (!f->is_dir)
                continue;
            st.files_seen++;
            if (max_depth > 0 && cur_depth + 1 >= max_depth)
                continue;
            {
                char child[512];
                if (strcmp(cur_path, "/") == 0)
                    snprintf(child, sizeof(child), "/%.500s", f->name);
                else
                    snprintf(child, sizeof(child), "%.200s/%.200s", cur_path, f->name);
                if (bfq_push(&queue, f->fid, child, cur_depth + 1) != 0) {
                    st.failed++;
                    break;
                }
            }
        }
        qfile_list_free(&list);

        /* 每 50 个目录打印一次进度，避免日志刷屏 */
        if (st.dirs_done % 50 == 0) {
            LOGI("%s进度：已缓存 %d 个目录，队列剩余 %d，当前 %s",
                 op_name ? op_name : "", st.dirs_done, queue.tail - queue.head, cur_path);
        }

        pthread_mutex_lock(&C.lock);
        C.rebuild.dirs_done = st.dirs_done;
        C.rebuild.dirs_total_est = st.dirs_total_est;
        C.rebuild.files_seen = st.files_seen;
        C.rebuild.failed = st.failed;
        snprintf(C.rebuild.current, sizeof(C.rebuild.current), "%s", st.current);
        snprintf(C.rebuild.last_error, sizeof(C.rebuild.last_error), "%s", st.last_error);
        pthread_mutex_unlock(&C.lock);

        /* 每 10 个目录把进度写盘，供 cachestatus / LuCI 实时查看 */
        if (st.dirs_done % 10 == 0)
            rebuild_state_save(&st);
    }

done:
    free(queue.v);
    st.running = 0;
    st.finished_ms = now_ms();
    st.dirs_total_est = st.dirs_done;

    pthread_mutex_lock(&C.lock);
    C.rebuild = st;
    C.rebuild_cancel = 0;
    pthread_mutex_unlock(&C.lock);

    pthread_mutex_lock(&C.lock);
    C.last_full_refresh = mono_ms();
    pthread_mutex_unlock(&C.lock);
    rebuild_state_save(&st);

    if (rc == 0) {
            if (max_depth > 0)
            LOGI("%s完成：路径 %s，往下 %d 层，%d 个目录（更新 %d，未变 %d），"
                 "%d 个文件项，%d 个失败，耗时 %.1f 秒",
                 op_name ? op_name : "", start_path ? start_path : "/", max_depth,
                 st.dirs_done, st.changed, st.unchanged,
                 st.files_seen, st.failed,
                 (double)(st.finished_ms - st.started_ms) / 1000.0);
        else
            LOGI("%s完成：路径 %s，不限层数，%d 个目录（更新 %d，未变 %d），"
                 "%d 个文件项，%d 个失败，耗时 %.1f 秒",
                 op_name ? op_name : "", start_path ? start_path : "/",
                 st.dirs_done, st.changed, st.unchanged,
                 st.files_seen, st.failed,
                 (double)(st.finished_ms - st.started_ms) / 1000.0);
    } else {
        LOGW("%s中止：已缓存 %d 个目录，%s",
             op_name ? op_name : "", st.dirs_done, st.last_error);
        if (err && errcap)
            snprintf(err, errcap, "%s", st.last_error[0] ? st.last_error : "已中止");
    }
    return rc;
}

int cache_rebuild_all(qquark *q, const char *root_fid, char *err, size_t errcap)
{
    return cache_refresh_range(q, root_fid, "/", 0, 1, "全盘重建", err, errcap);
}

int cache_refresh_layers(qquark *q, const char *start_fid, const char *start_path,
                         int max_depth, char *err, size_t errcap)
{
    return cache_refresh_range(q, start_fid, start_path, max_depth, 0,
                               "按层刷新", err, errcap);
}

void cache_rebuild_set_interval(int ms)
{
    C.rebuild_interval_ms = ms > 0 ? ms : 0;
}

void cache_rebuild_status(cache_rebuild_stat *out)
{
    if (!out)
        return;
    pthread_mutex_lock(&C.lock);
    *out = C.rebuild;
    pthread_mutex_unlock(&C.lock);

    /* 本进程没跑过（比如命令行单独执行 cachestatus），
     * 就从落盘的结果里读，否则永远显示"尚未执行"。 */
    if (!out->running && out->finished_ms == 0) {
        cache_rebuild_stat disk;
        rebuild_state_load(&disk);
        if (disk.finished_ms != 0 || disk.dirs_done != 0)
            *out = disk;
    }
}

void cache_rebuild_cancel(void)
{
    pthread_mutex_lock(&C.lock);
    C.rebuild_cancel = 1;
    pthread_mutex_unlock(&C.lock);
}

/* 后台重建线程 */
typedef struct {
    qquark *q;
    char root[QF_FID_MAX];
} rebuild_arg;

static void *rebuild_thread(void *p)
{
    rebuild_arg *a = (rebuild_arg *)p;
    char err[256];

    cache_rebuild_all(a->q, a->root, err, sizeof(err));
    free(a);
    return NULL;
}

int cache_rebuild_async(qquark *q, const char *root_fid)
{
    rebuild_arg *a;
    pthread_t th;
    pthread_attr_t attr;

    if (!C.enabled || !q)
        return -1;

    pthread_mutex_lock(&C.lock);
    if (C.rebuild.running) {
        pthread_mutex_unlock(&C.lock);
        return -1;
    }
    C.rebuild.running = 1;
    C.rebuild_cancel = 0;
    pthread_mutex_unlock(&C.lock);

    a = (rebuild_arg *)calloc(1, sizeof(*a));
    if (!a) {
        pthread_mutex_lock(&C.lock);
        C.rebuild.running = 0;
        pthread_mutex_unlock(&C.lock);
        return -1;
    }
    a->q = q;
    snprintf(a->root, sizeof(a->root), "%s", root_fid && *root_fid ? root_fid : "0");

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, rebuild_thread, a) != 0) {
        pthread_attr_destroy(&attr);
        free(a);
        pthread_mutex_lock(&C.lock);
        C.rebuild.running = 0;
        pthread_mutex_unlock(&C.lock);
        return -1;
    }
    pthread_attr_destroy(&attr);
    return 0;
}
