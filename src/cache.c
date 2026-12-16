/* cache.c - 磁盘缓存实现 */
#include "cache.h"
#include "hash.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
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
    int poller_run;
    int poller_started;
    qquark *q;
    int64_t last_full_refresh;   /* ms */
} C;

/* 目录缓存文件的读写锁：FUSE 线程池并发访问，且 upsert 需要读-改-写原子 */
static pthread_mutex_t g_dir_lock = PTHREAD_MUTEX_INITIALIZER;

static int dir_get_nolock(const char *fid, qfile_list *list,
                          int64_t *mtime_ns, int64_t *size);
static void dir_put_nolock(const char *fid, const qfile_list *list);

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
    /* 文件块目录带块大小后缀：块大小改变后块号含义变了，
     * 必须隔离，否则新程序按 8MB 块号去读旧的 2MB 块会得到错误数据。 */
    snprintf(C.files, sizeof(C.files), "%s/%s_%dMB", C.root, FILE_SUBDIR,
             (int)(C.block_size / (1024 * 1024)));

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

    scan_usage(C.files, &C.used_bytes, &C.used_files);
    LOGI("缓存：已有 %lld MB / %d 个文件", (long long)(C.used_bytes / 1048576), C.used_files);

    C.enabled = 1;
    C.ready = 1;
    C.last_full_refresh = now_ms();
    return 0;
}

void cache_shutdown(void)
{
    cache_stop_poller();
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
        if (age_ms > (int64_t)C.ttl_hours * 3600 * 1000) {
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
    if (list->count == 0 && hdr.count > 0) {
        qfile_list_free(list);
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
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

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

    index_path_for(fid_dir, ip, sizeof(ip));
    fp = fopen(ip, "r");
    if (!fp)
        return -1;
    while (fscanf(fp, "%lld %lld", &b, &seq) == 2) {
        if (b == (long long)block_idx) {
            found = (int64_t)seq;
            break;
        }
    }
    fclose(fp);
    return found;
}

static void index_store(const char *fid_dir, int64_t block_idx, int64_t seq)
{
    char ip[640], tmp[680];
    FILE *fp, *out;
    long long b, s;
    int replaced = 0;

    index_path_for(fid_dir, ip, sizeof(ip));
    snprintf(tmp, sizeof(tmp), "%s.tmp", ip);

    out = fopen(tmp, "w");
    if (!out)
        return;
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

int cache_file_has(const char *fid, int64_t block_index)
{
    char path[640];
    struct stat st;

    if (!C.enabled || !C.file_enable || !fid)
        return 0;
    file_block_path(fid, block_index, path, sizeof(path));
    if (stat(path, &st) != 0 || st.st_size <= 0)
        return 0;
    return 1;
}

int cache_file_read(const char *fid, int64_t offset, char *buf, size_t want)
{
    int64_t idx, boff;
    char path[640];
    int fd;
    ssize_t n;

    if (!C.enabled || !C.file_enable || !fid || !buf || want == 0)
        return -1;

    idx = offset / C.block_size;
    boff = offset % C.block_size;
    file_block_path(fid, idx, path, sizeof(path));

    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    if (lseek(fd, (off_t)boff, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    n = read(fd, buf, want);
    close(fd);
    if (n <= 0)
        return -1;

    /* 刷新访问序号，保证 LRU 反映真实使用顺序 */
    {
        char fdir[600];
        int64_t idx2 = 0;
        if (parse_block_path(path, fdir, sizeof(fdir), &idx2) == 0)
            {
                int64_t seq;
                pthread_mutex_lock(&C.stat_lock);
                seq = ++C.used_seq;
                pthread_mutex_unlock(&C.stat_lock);
                index_store(fdir, idx2, seq);
            }
    }

    LOGD("文件缓存命中: fid=%s off=%lld 读到 %zd 字节",
         fid, (long long)offset, n);
    return (int)n;
}

/* 纯容量判断，无副作用（会被循环里反复调用） */
static int capacity_ok(size_t need)
{
    struct statvfs sv;
    int64_t used;

    pthread_mutex_lock(&C.stat_lock);
    used = C.used_bytes;
    pthread_mutex_unlock(&C.stat_lock);

    if (C.max_mb > 0 && used + (int64_t)need > (int64_t)C.max_mb * 1024 * 1024)
        return 0;
    if (C.min_free_mb > 0 && statvfs(C.root, &sv) == 0) {
        int64_t free_mb = (int64_t)sv.f_bavail * sv.f_frsize / (1024 * 1024);
        if (free_mb - (int64_t)(need / 1048576) < C.min_free_mb)
            return 0;
    }
    return 1;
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

int cache_file_write(const char *fid, int64_t block_index, const char *data, size_t len)
{
    char dir[512], path[640];
    int fd;

    if (!C.enabled || !C.file_enable || !fid || !data || len == 0)
        return -1;

    /* 容量不足时先淘汰，给本次写入腾出空间。
     * 注意：capacity_ok 用的是写入前的 used_bytes，这里必须先把
     * 本次要写的字节数算进去，否则淘汰量不够，新块刚写完就被下次淘汰掉。 */
    calibrate_maybe();
    if (!capacity_ok(len)) {
        int guard = 0;
        /* 腾空间：每次淘汰后重新判断，最多 8 轮（每轮至少删 1 块） */
        while (!capacity_ok(len) && guard++ < 8) {
            int64_t before = C.used_bytes;
            cache_evict_for((int64_t)len);
            if (C.used_bytes >= before)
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

    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    if (write(fd, data, len) != (ssize_t)len) {
        close(fd);
        unlink(path);
        return -1;
    }
    close(fd);

    /* 记录写入序号（全局单调递增），LRU 淘汰按它排序。
     * 不能依赖文件时间戳：同一秒内写入的多个块时间戳相同，
     * 部分文件系统还会截断纳秒，排序结果不可靠。 */
    {
        char fdir[600];
        int64_t idx2 = 0;
        if (parse_block_path(path, fdir, sizeof(fdir), &idx2) == 0)
            {
                int64_t seq;
                pthread_mutex_lock(&C.stat_lock);
                seq = ++C.used_seq;
                pthread_mutex_unlock(&C.stat_lock);
                index_store(fdir, idx2, seq);
            }
    }

    pthread_mutex_lock(&C.stat_lock);
    C.used_bytes += (int64_t)len;
    C.used_files++;
    pthread_mutex_unlock(&C.stat_lock);
    LOGD("文件缓存写入: fid=%s blk=%lld %zu 字节", fid, (long long)block_index, len);
    return 0;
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
    C.used_bytes = actual_bytes;
    C.used_files = actual_files;

    if (l.n == 0) {
        free(l.v);
        return 0;
    }
    qsort(l.v, (size_t)l.n, sizeof(lru_ent), lru_cmp);

    {
        int64_t limit_bytes = (int64_t)C.max_mb * 1024 * 1024;
        struct statvfs sv;
        int64_t free_mb = 0;
        int64_t evict_bytes = (int64_t)C.evict_mb * 1024 * 1024;
        int triggered;

        if (C.min_free_mb > 0 && statvfs(C.root, &sv) == 0)
            free_mb = (int64_t)sv.f_bavail * sv.f_frsize / (1024 * 1024);

        /* 满后一次性释放 evict_mb（默认 5GB），而不是每次只删刚够的
         * 一两个块。逐块删除会让缓存长期贴在上限附近：每写入一块就要
         * 重新全盘扫描 + 淘汰一块，造成频繁删除和 I/O 抖动，播放/扫描
         * 期间还可能把刚取回的块立刻淘汰。批量释放留出缓冲区。 */
        if (evict_bytes < 0)
            evict_bytes = 0;
        if (evict_bytes > 0 && C.max_mb > 0 && evict_bytes > limit_bytes / 2)
            evict_bytes = limit_bytes / 2;  /* 至少保留一半容量，避免一次删空 */

        triggered = 0;
        if (C.max_mb > 0 && actual_bytes + need > limit_bytes)
            triggered = 1;
        if (C.min_free_mb > 0 && free_mb < C.min_free_mb)
            triggered = 1;
        if (!triggered) {
            free(l.v);
            return 0;
        }

        for (i = 0; i < l.n; i++) {
            int over = 0;
            if (C.max_mb > 0 && actual_bytes - freed + need > limit_bytes)
                over = 1;
            if (C.min_free_mb > 0 && free_mb + freed / 1048576 < C.min_free_mb)
                over = 1;
            if (!over && freed >= evict_bytes)
                break;
            if (unlink(l.v[i].path) == 0) {
                freed += l.v[i].size;
                C.used_files--;
            }
        }
    }
    C.used_bytes = actual_bytes - freed;
    if (C.used_bytes < 0)
        C.used_bytes = 0;
    free(l.v);

    if (freed > 0)
        LOGI("缓存淘汰：释放 %lld MB，当前 %lld MB",
             (long long)(freed / 1048576), (long long)(C.used_bytes / 1048576));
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

int64_t cache_purge(void)
{
    int64_t freed = 0;
    if (!C.enabled)
        return 0;
    pthread_mutex_lock(&C.lock);
    freed = rm_rf_contents(C.files);
    rm_rf_contents(C.dirs);
    C.used_bytes = 0;
    C.used_files = 0;
    pthread_mutex_unlock(&C.lock);
    /* 同步清空内存目录缓存，否则清空后仍从内存返回旧目录 */
    quark_cache_flush_all();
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
            int64_t age = now_ms() - C.last_full_refresh;
            if (age > (int64_t)C.ttl_hours * 3600 * 1000) {
                LOGI("目录缓存 TTL(%dh) 到期，全量刷新", C.ttl_hours);
                cache_dir_invalidate_all();
                C.last_full_refresh = now_ms();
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
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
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

    C.last_full_refresh = now_ms();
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
