/* fs.c - FUSE 文件系统实现（直连 /dev/fuse，不依赖 libfuse）
 *
 * 设计要点：
 *  - 节点表：nodeid -> 路径 + fid。LOOKUP 时按需生成，FORGET 时回收。
 *  - 目录列表：走 quark_list + 15s 缓存；READDIR 用 fuse_dirent 打包。
 *  - 文件读：get_download_url 拿直链，带 Range 头按块读，块大小 = read_ahead。
 *  - 写：CREATE 落到本地临时文件，RELEASE 时整文件上传（夸克 Open API 无随机写）。
 */
#include "fs.h"
#include "cache.h"
#include "fuse_kernel.h"
#include "hash.h"
#include "http.h"
#include "json.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#define MAX_NAME 512
#define MAX_PATH 4096
#define MAX_BUF (1024 * 1024)
#define MAX_OPEN 512

/* --------------------------------------------------------------- 节点表 */
typedef struct node {
    uint64_t id;
    char fid[QF_FID_MAX];
    char path[MAX_PATH];
    int is_dir;
    int64_t size;
    int64_t mtime_ms;
    int64_t ctime_ms;
    int nlookup;
    struct node *next;
} node;

/* 节点快照：各 op 只在锁内拷贝快照，锁外不持有 node 指针。
 * 之前 node_find 直接返回指针且节点表完全无锁，FORGET 并发 free 时
 * 其它线程正在遍历/使用该节点（use-after-free），nodeid 也会重复。 */
typedef struct {
    uint64_t id;
    char fid[QF_FID_MAX];
    char path[MAX_PATH];
    int is_dir;
    int64_t size;
    int64_t mtime_ms;
    int64_t ctime_ms;
} node_snap;

/* 打开的文件句柄 */
typedef struct {
    int used;
    int refcnt;         /* 在途请求引用计数，归零才真正释放资源 */
    uint64_t node_id;
    int is_dir;
    /* 读路径 */
    char *dl_url;      /* 直链，可能过期后重取 */
    int64_t dl_expire; /* ms */
    int dl_loading;    /* 正在取直链（single-flight，避免惊群） */
    pthread_mutex_t dlock;
    pthread_cond_t dcond;
    int64_t size;
    /* 顺序预读状态（借鉴 rclone chunkedreader/downloader） */
    int64_t last_block;     /* 上一次 READ 落在的块号，-1=未知 */
    int     seq_count;      /* 连续顺序读次数；拖动进度条会清零 */
    int64_t prefetch_upto;  /* 已发起预读到的最大块号，避免重复预读 */
    pthread_mutex_t pflock; /* 保护预读状态 */
    /* 写路径（本地暂存） */
    char tmp_path[256];
    int fd;
    int dirty;
    int writable;
} fh_ent;

typedef struct {
    const qm_config *cfg;
    qquark *q;
    int fuse_fd;
    uint64_t next_id;
    node *nodes;
    pthread_mutex_t lock;
    fh_ent fhs[MAX_OPEN];
    int64_t uid;
    int64_t gid;
} qfs;

static qfs g_fs;
static pthread_mutex_t g_write_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_reply_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- 请求队列（线程池）----
 * 线程数可配置；数组按最大上限静态分配，实际创建数由配置决定。 */
#define QM_NWORKERS_MAX  64
#define QM_QUEUE_MAX     512

typedef struct {
    char *data;
    size_t len;
} fuse_req;

typedef struct {
    fuse_req *v;
    int head, tail, count, cap;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_cond_t cond_space;
    int stop;
} req_queue;

static req_queue g_q;
static pthread_t g_workers[QM_NWORKERS_MAX];
static int g_workers_started = 0;
static int g_nworkers = 8;        /* 实际创建的 FUSE 工作线程数 */

static void dispatch(const struct fuse_in_header *ih, const char *buf, size_t msglen);

/* ---- 块加载锁表 ----
 * 同一块（fid+块号）可能被多个并发 READ 同时未命中，
 * 若不串行化，每个线程都会取一遍网盘并重复写缓存（实测同一块写两次），
 * 浪费一倍请求且拖慢播放。用哈希锁槽让同一块串行加载、不同块仍并行。 */
#define QM_BLOCK_LOCKS 64
static pthread_mutex_t g_block_locks[QM_BLOCK_LOCKS];
static int g_block_locks_init = 0;

static void block_locks_init(void)
{
    int i;
    if (g_block_locks_init)
        return;
    for (i = 0; i < QM_BLOCK_LOCKS; i++)
        pthread_mutex_init(&g_block_locks[i], NULL);
    g_block_locks_init = 1;
}

static pthread_mutex_t *block_lock_for(const char *fid, int64_t idx)
{
    unsigned long h = 5381;
    const char *p;
    for (p = fid; p && *p; p++)
        h = ((h << 5) + h) + (unsigned char)*p;
    h ^= (unsigned long)idx;
    return &g_block_locks[h % QM_BLOCK_LOCKS];
}

/* ---- 后台顺序预读队列（借鉴 rclone downloader / vfs-read-ahead）----
 * 检测顺序播放后，把后续若干块丢进这个队列，由多个 worker 并发取回写缓存。
 * 实测单路网盘只有 ~5MB/s，而 4 路并发可达 ~19MB/s，因此用多线程预读
 * 才能真正喂饱 4K 播放；块锁保证同一块不被两个 worker 重复下载。
 * 任务全部是值拷贝（fid / 直链字符串），不持有 fh_ent/node 指针，
 * 播放结束释放句柄也不受影响。队列满则丢弃，绝不阻塞播放 READ。 */
#define QM_PREFETCH_QUEUE 64
#define QM_PREFETCH_WORKERS_MAX 32
typedef struct {
    char   fid[QF_FID_MAX];
    char  *dl_url;     /* strdup，任务自己释放 */
    int64_t block_idx;
    int64_t file_size;
} prefetch_job;

typedef struct {
    prefetch_job *v;
    int head, tail, count, cap;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_cond_t space;
    int stop;
} prefetch_queue;

static prefetch_queue g_pfq;
static pthread_t g_pf_threads[QM_PREFETCH_WORKERS_MAX];
static int g_pf_started = 0;
static int g_pf_nworkers = 4;     /* 实际创建的预读 worker 数 */

/* --------------------------------------------------------------- 工具 */
static int write_all(int fd, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n <= 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static void reply_err(uint64_t unique, int err)
{
    struct fuse_out_header oh;
    memset(&oh, 0, sizeof(oh));
    oh.len = sizeof(oh);
    oh.error = -err;
    oh.unique = unique;
    /* 必须与 reply_ok 一样先加锁再写：/dev/fuse 的回复是并发写的，
     * 不加锁会与其它线程的 writev 交错损坏回复；之前这里漏了 lock
     * 却还在末尾 unlock，属于解锁未持有的锁，会把别的线程的锁提前
     * 释放，最终导致 FUSE 请求丢失回复、Jellyfin 卡在 lookup 永不返回。 */
    pthread_mutex_lock(&g_reply_lock);
    if (write_all(g_fs.fuse_fd, &oh, sizeof(oh)) != 0)
        LOGD("reply_err write failed: %s", strerror(errno));
    pthread_mutex_unlock(&g_reply_lock);
}

static void reply_ok(uint64_t unique, const void *data, size_t len)
{
    struct fuse_out_header oh;
    struct iovec iov[2];
    int iovcnt = 0;
    memset(&oh, 0, sizeof(oh));
    oh.len = (uint32_t)(sizeof(oh) + len);
    oh.error = 0;
    oh.unique = unique;
    iov[iovcnt].iov_base = &oh;
    iov[iovcnt].iov_len = sizeof(oh);
    iovcnt++;
    if (data && len) {
        iov[iovcnt].iov_base = (void *)data;
        iov[iovcnt].iov_len = len;
        iovcnt++;
    }
    pthread_mutex_lock(&g_reply_lock);
    if (writev(g_fs.fuse_fd, iov, iovcnt) < 0)
        LOGD("writev reply failed: %s", strerror(errno));
    pthread_mutex_unlock(&g_reply_lock);
}

/* --------------------------------------------------------------- 节点 */
/* 以下 node_* 函数全部在 g_fs.lock 内访问 g_fs.nodes；nodeid 自增也在锁内。
 * 对外只暴露快照（node_snap），不暴露 node 指针。 */
static void node_snap_copy(node_snap *dst, const node *n)
{
    dst->id = n->id;
    snprintf(dst->fid, sizeof(dst->fid), "%s", n->fid);
    snprintf(dst->path, sizeof(dst->path), "%s", n->path);
    dst->is_dir = n->is_dir;
    dst->size = n->size;
    dst->mtime_ms = n->mtime_ms;
    dst->ctime_ms = n->ctime_ms;
}

/* 取节点快照；找不到返回 -1 */
static int node_get(uint64_t id, node_snap *out)
{
    node *n;
    int rc = -1;

    pthread_mutex_lock(&g_fs.lock);
    for (n = g_fs.nodes; n; n = n->next) {
        if (n->id == id) {
            node_snap_copy(out, n);
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_fs.lock);
    return rc;
}

/* 调用方必须持 g_fs.lock */
static node *node_add_locked(const char *path, const qfile *f, uint64_t *out_id)
{
    node *n = (node *)calloc(1, sizeof(node));
    if (!n)
        return NULL;
    n->id = g_fs.next_id++;
    snprintf(n->path, sizeof(n->path), "%s", path);
    snprintf(n->fid, sizeof(n->fid), "%s", f ? f->fid : "0");
    n->is_dir = f ? f->is_dir : 1;
    n->size = f ? f->size : 0;
    n->mtime_ms = f ? f->updated_at : now_ms();
    n->ctime_ms = f ? f->created_at : now_ms();
    n->nlookup = 1;
    n->next = g_fs.nodes;
    g_fs.nodes = n;
    if (out_id)
        *out_id = n->id;
    return n;
}

/* 根节点：固定 nodeid = FUSE_ROOT_ID */
static int node_add_root(const char *path, const qfile *f)
{
    int rc = -1;

    pthread_mutex_lock(&g_fs.lock);
    if (node_add_locked(path, f, NULL)) {
        g_fs.nodes->id = FUSE_ROOT_ID;
        g_fs.nodes->nlookup = 1;
        g_fs.next_id = FUSE_ROOT_ID + 1;
        rc = 0;
    }
    pthread_mutex_unlock(&g_fs.lock);
    return rc;
}

/* FORGET：锁内扣减 nlookup，归零才摘链释放。根节点永不回收。 */
static void node_forget(uint64_t id, uint64_t nlookup)
{
    node **pp;

    if (id == FUSE_ROOT_ID)
        return;
    pthread_mutex_lock(&g_fs.lock);
    pp = &g_fs.nodes;
    while (*pp) {
        if ((*pp)->id == id) {
            node *n = *pp;
            if (nlookup >= (uint64_t)n->nlookup) {
                *pp = n->next;
                free(n);
            } else {
                n->nlookup -= (int)nlookup;
            }
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_fs.lock);
}

/* 用 (path, qfile) 生成或复用 nodeid。只有 LOOKUP/MKDIR/CREATE 才调，nlookup++。 */
static uint64_t node_get_or_create(const char *path, const qfile *f)
{
    node *n;
    uint64_t id = 0;

    pthread_mutex_lock(&g_fs.lock);
    for (n = g_fs.nodes; n; n = n->next) {
        if (strcmp(n->path, path) == 0) {
            if (f) {
                snprintf(n->fid, sizeof(n->fid), "%s", f->fid);
                n->size = f->size;
                n->is_dir = f->is_dir;
                n->mtime_ms = f->updated_at;
                n->ctime_ms = f->created_at;
            }
            n->nlookup++;
            id = n->id;
            break;
        }
    }
    if (!id && node_add_locked(path, f, &id) == NULL)
        id = 0;
    pthread_mutex_unlock(&g_fs.lock);
    return id;
}

/* 只查不建、不改 nlookup（READDIR 用）；没有返回 0 */
static uint64_t node_find_by_path(const char *path)
{
    node *n;
    uint64_t id = 0;

    pthread_mutex_lock(&g_fs.lock);
    for (n = g_fs.nodes; n; n = n->next) {
        if (strcmp(n->path, path) == 0) {
            id = n->id;
            break;
        }
    }
    pthread_mutex_unlock(&g_fs.lock);
    return id;
}

/* 更新大小；grow=1 时只增不减。节点不存在时忽略。 */
static void node_update_size(uint64_t id, int64_t size, int grow)
{
    node *n;

    pthread_mutex_lock(&g_fs.lock);
    for (n = g_fs.nodes; n; n = n->next) {
        if (n->id == id) {
            if (!grow || size > n->size)
                n->size = size;
            break;
        }
    }
    pthread_mutex_unlock(&g_fs.lock);
}

/* 上传成功后回填真实 fid / 大小 / 时间 */
static void node_update_file(uint64_t id, const char *fid, int64_t size)
{
    node *n;

    pthread_mutex_lock(&g_fs.lock);
    for (n = g_fs.nodes; n; n = n->next) {
        if (n->id == id) {
            if (fid && *fid)
                snprintf(n->fid, sizeof(n->fid), "%s", fid);
            if (size > 0)
                n->size = size;
            n->mtime_ms = now_ms();
            break;
        }
    }
    pthread_mutex_unlock(&g_fs.lock);
}

/* rename/move 成功后把节点表里的旧路径前缀换成新路径（含子节点） */
static void node_rename_prefix(const char *oldpath, const char *newpath)
{
    node *n;
    size_t olen = strlen(oldpath);

    pthread_mutex_lock(&g_fs.lock);
    for (n = g_fs.nodes; n; n = n->next) {
        if (strcmp(n->path, oldpath) == 0) {
            snprintf(n->path, sizeof(n->path), "%s", newpath);
        } else if (strncmp(n->path, oldpath, olen) == 0 && n->path[olen] == '/') {
            char buf[MAX_PATH];
            snprintf(buf, sizeof(buf), "%s%s", newpath, n->path + olen);
            snprintf(n->path, sizeof(n->path), "%s", buf);
        }
    }
    pthread_mutex_unlock(&g_fs.lock);
}

/* READDIR 用：条目还没有节点时给一个稳定的临时 ino（fid 的 63 位哈希，最高位置 1）。
 * 之前 READDIR 会为每个条目真建一个节点并 nlookup++，内核不会为这些 ino 发 FORGET，
 * 节点（4.2KB/个）永不回收，大媒体库直接 OOM，查找还是 O(n) 链表。
 * 非 READDIRPLUS 模式下内核只用 dirent 的 ino 做展示，stat 走的是按名 LOOKUP。 */
static uint64_t ino_for_fid(const char *fid)
{
    uint64_t h = 1469598103934665603ULL;   /* FNV-1a 64 */
    const unsigned char *p;
    for (p = (const unsigned char *)fid; p && *p; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    return h | (1ULL << 63);
}

static void fill_attr(struct fuse_attr *a, const node_snap *n)
{
    memset(a, 0, sizeof(*a));
    a->ino = n->id;
    a->size = (uint64_t)n->size;
    a->blocks = (uint64_t)((n->size + 511) / 512);
    a->atime = a->mtime = a->ctime = (uint64_t)(n->mtime_ms / 1000);
    a->atimensec = a->mtimensec = a->ctimensec = 0;
    a->mode = (n->is_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644));
    a->nlink = n->is_dir ? 2 : 1;
    a->uid = (uint32_t)g_fs.uid;
    a->gid = (uint32_t)g_fs.gid;
    a->blksize = 4096;
}

static void fill_entry(struct fuse_entry_out *e, const node_snap *n)
{
    memset(e, 0, sizeof(*e));
    e->nodeid = n->id;
    e->generation = 0;
    e->entry_valid = (uint64_t)g_fs.cfg->attr_timeout;
    e->attr_valid = (uint64_t)g_fs.cfg->attr_timeout;
    fill_attr(&e->attr, n);
}

/* --------------------------------------------------------------- 句柄 */
static fh_ent *fh_alloc(void)
{
    int i;
    fh_ent *ret = NULL;
    pthread_mutex_lock(&g_fs.lock);
    for (i = 0; i < MAX_OPEN; i++) {
        if (!g_fs.fhs[i].used) {
            memset(&g_fs.fhs[i], 0, sizeof(fh_ent));
            g_fs.fhs[i].used = 1;
            g_fs.fhs[i].refcnt = 1;       /* "打开"本身持有一份引用 */
            g_fs.fhs[i].fd = -1;
            g_fs.fhs[i].last_block = -1;
            pthread_mutex_init(&g_fs.fhs[i].dlock, NULL);
            pthread_cond_init(&g_fs.fhs[i].dcond, NULL);
            pthread_mutex_init(&g_fs.fhs[i].pflock, NULL);
            ret = &g_fs.fhs[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_fs.lock);
    return ret;
}

/* 取句柄并加引用；用完必须 fh_put。
 * 之前 fh_get/fh_free 都不持锁，RELEASE 与在途 READ 会互相踩：
 * dl_url 被 free 后还在用、mutex 被 destroy 后还有线程在等。 */
static fh_ent *fh_get(uint64_t fh)
{
    fh_ent *f = NULL;

    if (fh == 0 || fh > (uint64_t)MAX_OPEN)
        return NULL;
    pthread_mutex_lock(&g_fs.lock);
    if (g_fs.fhs[fh - 1].used) {
        f = &g_fs.fhs[fh - 1];
        f->refcnt++;
    }
    pthread_mutex_unlock(&g_fs.lock);
    return f;
}

/* RELEASE 专用：标记句柄已关闭（后续 fh_get 拿不到）并加一份引用，
 * 保证在途请求处理完之前资源不被释放。 */
static fh_ent *fh_get_for_release(uint64_t fh)
{
    fh_ent *f = NULL;

    if (fh == 0 || fh > (uint64_t)MAX_OPEN)
        return NULL;
    pthread_mutex_lock(&g_fs.lock);
    if (g_fs.fhs[fh - 1].used) {
        f = &g_fs.fhs[fh - 1];
        f->used = 0;
    }
    pthread_mutex_unlock(&g_fs.lock);
    return f;
}

static uint64_t fh_id(fh_ent *f)
{
    return (uint64_t)(f - g_fs.fhs) + 1;
}

/* 真正释放句柄资源（调用方持 g_fs.lock，且 refcnt 已归零） */
static void fh_destroy_locked(fh_ent *f)
{
    free(f->dl_url);
    f->dl_url = NULL;
    if (f->fd >= 0)
        close(f->fd);
    f->fd = -1;
    if (f->tmp_path[0])
        unlink(f->tmp_path);
    pthread_mutex_destroy(&f->dlock);
    pthread_cond_destroy(&f->dcond);
    pthread_mutex_destroy(&f->pflock);
    memset(f, 0, sizeof(*f));
    f->fd = -1;
}

/* 放掉一次引用；归零才真正释放 */
static void fh_put(fh_ent *f)
{
    if (!f)
        return;
    pthread_mutex_lock(&g_fs.lock);
    if (f->refcnt > 0 && --f->refcnt == 0)
        fh_destroy_locked(f);
    pthread_mutex_unlock(&g_fs.lock);
}

/* --------------------------------------------------------------- 路径解析 */
/* 由父节点 + 名字拼绝对路径 */
static void child_path(const node_snap *parent, const char *name, char *out, size_t cap)
{
    if (strcmp(parent->path, "/") == 0)
        snprintf(out, cap, "/%.*s", (int)(MAX_NAME - 1), name);
    else
        snprintf(out, cap, "%.*s/%.*s", (int)(MAX_PATH / 2), parent->path,
                 (int)(MAX_NAME - 1), name);
}

/* --------------------------------------------------------------- 读数据 */
/* 取直链（single-flight）：网络调用放在 dlock 之外，别的线程不会被卡在锁上；
 * 同一时刻只有一个线程去取，其余等条件变量。之前是持 dlock 做 API 调用，
 * 直链过期时同一文件的所有并发 READ 全堵在一把锁上。 */
static int ensure_dl_url(fh_ent *f, const node_snap *n)
{
    qlink link;
    char err[512];
    int rc;

    pthread_mutex_lock(&f->dlock);
    for (;;) {
        if (f->dl_url && mono_ms() < f->dl_expire) {
            pthread_mutex_unlock(&f->dlock);
            return 0;
        }
        if (!f->dl_loading)
            break;
        pthread_cond_wait(&f->dcond, &f->dlock);
    }
    f->dl_loading = 1;
    pthread_mutex_unlock(&f->dlock);

    rc = quark_download_link(g_fs.q, n->fid, &link, err, sizeof(err));

    pthread_mutex_lock(&f->dlock);
    f->dl_loading = 0;
    if (rc != 0) {
        LOGE("取直链失败 %s: %s", n->path, err);
        free(f->dl_url);
        f->dl_url = NULL;
    } else {
        char *u = link.url ? str_printf("%s", link.url) : NULL;
        if (u && link.cookie) {
            char *u2 = str_printf("%s\n%s", u, link.cookie);
            free(u);
            u = u2;
        }
        free(f->dl_url);
        f->dl_url = u;
        f->dl_expire = mono_ms() + 5 * 60 * 1000;   /* 进程内时长用单调时钟，不受 NTP 跳变影响 */
        quark_link_free(&link);
        if (!u)
            rc = -1;
    }
    pthread_cond_broadcast(&f->dcond);
    pthread_mutex_unlock(&f->dlock);
    return rc == 0 ? 0 : -1;
}

/* 直链失效（过期、被限流、返回登录页）：丢掉它，下次读重新取 */
static void dl_url_invalidate(fh_ent *f)
{
    pthread_mutex_lock(&f->dlock);
    free(f->dl_url);
    f->dl_url = NULL;
    f->dl_expire = 0;
    pthread_mutex_unlock(&f->dlock);
}

typedef struct {
    char *buf;
    size_t want;
    size_t got;
    int overflow;       /* 服务端返回的数据超过请求范围（Range 被忽略） */
} range_ctx;

static size_t range_cb(char *data, size_t size, size_t nmemb, void *user)
{
    range_ctx *c = (range_ctx *)user;
    size_t n = size * nmemb;
    if (c->got + n > c->want) {
        /* 多出来的数据不是我们要的文件内容：中止传输。
         * 之前是截断后照样返回 size*nmemb，curl 会把整个文件下完，
         * 而缓冲区里是文件开头——被当成该偏移的块写进缓存。 */
        c->overflow = 1;
        return 0;
    }
    memcpy(c->buf + c->got, data, n);
    c->got += n;
    return n;
}

/* 响应体看起来是不是 HTML/XML 错误页（直链过期被重定向到登录页等） */
static int looks_like_html(const char *buf, size_t n)
{
    size_t i = 0;
    while (i < n && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n'))
        i++;
    if (n - i < 5)
        return 0;
    return strncasecmp(buf + i, "<html", 5) == 0 ||
           strncasecmp(buf + i, "<!doc", 5) == 0 ||
           strncasecmp(buf + i, "<?xml", 5) == 0 ||
           strncasecmp(buf + i, "<body", 5) == 0;
}

/* 从给定直链按 Range 取数据（不走缓存、不依赖 fh_ent/node）。
 * dl_url 格式：URL 或 "URL\ncookie"。预读线程持有它的副本来调用，
 * 因此不会因播放结束释放句柄而产生 use-after-free。
 * 返回值：>=0 读到的字节数；-1 失败；-2 直链失效（调用方应重取直链后重试）。 */
static int fetch_range_url(const char *dl_url, const char *path,
                           int64_t offset, size_t size, char *buf)
{
    char hdrs[1024];
    char *url_copy;
    char *cookie = NULL;
    char *nl;
    range_ctx ctx;
    long status = 0;
    char err[256];

    url_copy = xstrdup(dl_url ? dl_url : "");
    if (!url_copy || !*url_copy) {
        free(url_copy);
        return -1;
    }
    nl = strchr(url_copy, '\n');
    if (nl) {
        *nl = '\0';
        cookie = nl + 1;
    }
    snprintf(hdrs, sizeof(hdrs), "Range: bytes=%lld-%lld\r\nUser-Agent: %s%s%s",
             (long long)offset, (long long)(offset + (int64_t)size - 1),
             g_fs.cfg->user_agent,
             cookie ? "\r\nCookie: " : "", cookie ? cookie : "");

    memset(&ctx, 0, sizeof(ctx));
    ctx.buf = buf;
    ctx.want = size;
    if (http_get_stream(url_copy, hdrs, range_cb, &ctx, &status, err, sizeof(err)) != 0) {
        LOGE("读 %s 失败: %s", path ? path : "?", err);
        free(url_copy);
        return -1;
    }
    free(url_copy);
    if (status == 416)
        return 0;
    if (status == 401 || status == 403) {
        LOGE("读 %s HTTP %ld（直链失效）", path ? path : "?", status);
        return -2;
    }
    /* 必须是对 Range 的 206；只有偏移 0 且长度正好的 200 才接受。
     * 之前只挡 status>=400，200 的登录页/整文件响应会被当成文件数据。 */
    if (status != 206 && !(status == 200 && offset == 0)) {
        LOGE("读 %s HTTP %ld（非 206 响应，拒绝当成文件数据）", path ? path : "?", status);
        return -2;
    }
    if (ctx.overflow) {
        LOGE("读 %s 服务端忽略 Range（返回超过请求范围的数据）", path ? path : "?");
        return -2;
    }
    if (ctx.got > 0 && looks_like_html(buf, ctx.got)) {
        LOGE("读 %s 收到 HTML 错误页（直链过期？）", path ? path : "?");
        return -2;
    }
    if (ctx.got > INT_MAX)
        ctx.got = INT_MAX;
    return (int)ctx.got;
}

/* 读文件区间；返回读到的字节数，<0 出错 */
/* 直接从网盘按 Range 取数据（不走缓存）——普通 READ 路径 */
static int fetch_range(const node_snap *n, fh_ent *f, int64_t offset, size_t size, char *buf)
{
    char *url = NULL;
    int rc, attempt;

    for (attempt = 0; attempt < 2; attempt++) {
        if (ensure_dl_url(f, n) != 0)
            return -1;
        /* 直链只在 dlock 内拷副本再用：RELEASE 可能在别的线程释放它 */
        pthread_mutex_lock(&f->dlock);
        if (f->dl_url)
            url = str_printf("%s", f->dl_url);
        pthread_mutex_unlock(&f->dlock);
        if (!url)
            return -1;
        rc = fetch_range_url(url, n->path, offset, size, buf);
        free(url);
        url = NULL;
        if (rc != -2)
            return rc;
        dl_url_invalidate(f);     /* 直链失效：重取一次再试 */
    }
    return -1;
}

/* ---- 后台顺序预读线程（借鉴 rclone vfs-read-ahead + downloader）---- */
/* 入队；返回 0 成功，-1 队列满/已停止（任务已丢弃） */
static int prefetch_push(const char *fid, char *dl_url, int64_t block_idx, int64_t file_size)
{
    pthread_mutex_lock(&g_pfq.lock);
    if (g_pfq.stop || g_pfq.count >= g_pfq.cap) {
        pthread_mutex_unlock(&g_pfq.lock);
        free(dl_url);            /* 队列满 / 停止：直接丢弃，不阻塞播放 */
        return -1;
    }
    {
        prefetch_job *j = &g_pfq.v[g_pfq.tail];
        snprintf(j->fid, sizeof(j->fid), "%s", fid);
        j->dl_url = (char *)dl_url;   /* 接管所有权 */
        j->block_idx = block_idx;
        j->file_size = file_size;
        g_pfq.tail = (g_pfq.tail + 1) % g_pfq.cap;
        g_pfq.count++;
    }
    pthread_cond_signal(&g_pfq.cond);
    pthread_mutex_unlock(&g_pfq.lock);
    return 0;
}

static void *prefetch_thread(void *arg)
{
    (void)arg;
    while (1) {
        prefetch_job j;
        pthread_mutex_lock(&g_pfq.lock);
        while (g_pfq.count == 0 && !g_pfq.stop)
            pthread_cond_wait(&g_pfq.cond, &g_pfq.lock);
        if (g_pfq.stop && g_pfq.count == 0) {
            pthread_mutex_unlock(&g_pfq.lock);
            break;
        }
        j = g_pfq.v[g_pfq.head];
        /* 所有权转给本地副本 j，槽位必须清空：否则 prefetch_stop 遍历槽位
         * 会对每个已处理的任务再 free 一次（实测每次正常退出都段错误）。 */
        g_pfq.v[g_pfq.head].dl_url = NULL;
        g_pfq.head = (g_pfq.head + 1) % g_pfq.cap;
        g_pfq.count--;
        pthread_cond_signal(&g_pfq.space);
        pthread_mutex_unlock(&g_pfq.lock);

        /* 自包含任务：只用自己的字符串副本，不碰 fh_ent/node */
        {
            size_t bsz = cache_block_size();
            int64_t start = j.block_idx * (int64_t)bsz;
            int64_t remain = j.file_size - start;
            size_t take;
            char *block;
            pthread_mutex_t *bl;

            if (remain <= 0 || bsz == 0) { free(j.dl_url); continue; }
            take = (bsz < (size_t)remain) ? bsz : (size_t)remain;

            bl = block_lock_for(j.fid, j.block_idx);
            pthread_mutex_lock(bl);
            /* 二次检查：可能正常 READ 已经取过这块了 */
            if (cache_file_has_ex(j.fid, j.block_idx, j.file_size)) {
                pthread_mutex_unlock(bl);
                free(j.dl_url);
                LOGD("预读跳过(已缓存) fid=%s blk=%lld", j.fid, (long long)j.block_idx);
                continue;
            }
            block = (char *)malloc(take);
            if (block) {
                int got = fetch_range_url(j.dl_url, NULL, start, take, block);
                /* 只有拿到完整块才写缓存：半截块落盘会被当成完整块长期命中 */
                if (got > 0 && (size_t)got == take) {
                    cache_file_write_ex(j.fid, j.block_idx, block, (size_t)got, j.file_size);
                    LOGD("预读完成 fid=%s blk=%lld %d字节", j.fid, (long long)j.block_idx, got);
                } else {
                    LOGD("预读未写入 fid=%s blk=%lld got=%d/%zu", j.fid, (long long)j.block_idx,
                         got, take);
                }
                free(block);
            }
            pthread_mutex_unlock(bl);
            free(j.dl_url);
        }
    }
    return NULL;
}

static int prefetch_init(void)
{
    pthread_attr_t attr;
    g_pfq.cap = QM_PREFETCH_QUEUE;
    g_pfq.v = (prefetch_job *)calloc((size_t)g_pfq.cap, sizeof(prefetch_job));
    if (!g_pfq.v)
        return -1;
    pthread_mutex_init(&g_pfq.lock, NULL);
    pthread_cond_init(&g_pfq.cond, NULL);
    pthread_cond_init(&g_pfq.space, NULL);
    {
        int i;
        g_pf_nworkers = g_fs.cfg->prefetch_workers;
        if (g_pf_nworkers < 1) g_pf_nworkers = 1;
        if (g_pf_nworkers > QM_PREFETCH_WORKERS_MAX) g_pf_nworkers = QM_PREFETCH_WORKERS_MAX;
        /* 线程栈显式给 512KB：musl 默认只有 128KB，curl/TLS 握手 + 日志 + JSON 递归很吃栈 */
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 512 * 1024);
        for (i = 0; i < g_pf_nworkers; i++) {
            if (pthread_create(&g_pf_threads[i], &attr, prefetch_thread, NULL) != 0) {
                LOGE("预读 worker %d 创建失败", i);
                /* stop 必须在锁内置位并广播，否则已启动的 worker 可能丢唤醒，
                 * 下面的 join 会永久阻塞 */
                pthread_mutex_lock(&g_pfq.lock);
                g_pfq.stop = 1;
                pthread_cond_broadcast(&g_pfq.cond);
                pthread_mutex_unlock(&g_pfq.lock);
                while (--i >= 0)
                    pthread_join(g_pf_threads[i], NULL);
                pthread_attr_destroy(&attr);
                free(g_pfq.v);
                g_pfq.v = NULL;
                return -1;
            }
        }
        pthread_attr_destroy(&attr);
    }
    g_pf_started = 1;
    LOGI("顺序预读已启动：%d 个 worker，队列 %d", g_pf_nworkers, QM_PREFETCH_QUEUE);
    return 0;
}

static void prefetch_stop(void)
{
    int i;
    if (!g_pf_started)
        return;
    pthread_mutex_lock(&g_pfq.lock);
    g_pfq.stop = 1;
    pthread_cond_broadcast(&g_pfq.cond);
    pthread_mutex_unlock(&g_pfq.lock);
    for (i = 0; i < g_pf_nworkers; i++)
        pthread_join(g_pf_threads[i], NULL);
    /* 只释放仍在队列里的任务；已出队的槽位在出队时已清空 */
    pthread_mutex_lock(&g_pfq.lock);
    for (i = 0; i < g_pfq.count; i++)
        free(g_pfq.v[(g_pfq.head + i) % g_pfq.cap].dl_url);
    pthread_mutex_unlock(&g_pfq.lock);
    free(g_pfq.v);
    g_pf_started = 0;
    LOGI("顺序预读 worker 已停止");
}

/* 顺序读检测：连续同向读块达到 2 次后，预读后续 N 块。
 * 拖动进度条（块号跳跃）会重置计数，避免浪费流量。 */
static void prefetch_on_read(fh_ent *f, const node_snap *n, int64_t idx)
{
    int64_t delta;
    int i;
    int64_t start_idx;
    int want = g_fs.cfg->prefetch_blocks;

    if (want > QM_PREFETCH_QUEUE)
        want = QM_PREFETCH_QUEUE;     /* 配置没上限时别在读路径上空转 */

    if (!g_pf_started || !f || !n)
        return;
    if (want <= 0)
        return;
    if (!cache_available())
        return;

    pthread_mutex_lock(&f->pflock);
    delta = (f->last_block >= 0) ? (idx - f->last_block) : 0;
    if (delta == 1 || delta == 0) {
        f->seq_count++;
    } else {
        f->seq_count = 1;          /* 跳跃/倒退：视为新的顺序起点 */
        f->prefetch_upto = idx;
    }
    f->last_block = idx;

    if (f->seq_count < 2) {          /* 至少两次连续读才认定是顺序播放 */
        pthread_mutex_unlock(&f->pflock);
        return;
    }
    /* 预读必须超前于当前读取位置：从 idx+1 开始。
     * 之前用 prefetch_upto+1，首次触发时 prefetch_upto=0 导致从块1开始，
     * 与前台正在读的块重复，worker 二次检查发现已缓存就跳过，形同没预读。 */
    if (f->prefetch_upto >= idx) {
        /* 已预读到当前位置或更远：只补预读 idx 之后的、尚未覆盖的部分 */
        if (f->prefetch_upto - idx >= g_fs.cfg->prefetch_blocks / 2) {
            pthread_mutex_unlock(&f->pflock);
            return;   /* 还有足够缓冲，不必重复投递 */
        }
        start_idx = f->prefetch_upto + 1;
    } else {
        start_idx = idx + 1;         /* 缓冲已耗尽：从当前块之后重新预读 */
    }
    f->prefetch_upto = start_idx + want - 1;
    pthread_mutex_unlock(&f->pflock);

    /* 确保直链有效，并在 dlock 内一次性复制（dl_url 由 dlock 保护） */
    if (ensure_dl_url(f, n) != 0)
        return;
    pthread_mutex_lock(&f->dlock);
    {
        char *dl_copy = f->dl_url ? str_printf("%s", f->dl_url) : NULL;
        pthread_mutex_unlock(&f->dlock);
        if (!dl_copy)
            return;
        for (i = 0; i < want; i++) {
            char *url_copy = str_printf("%s", dl_copy);  /* 每块一份，任务各自释放 */
            if (!url_copy)
                break;
            if (prefetch_push(n->fid, url_copy, start_idx + i, n->size) != 0)
                break;               /* 队列满：后面的也不用再投递 */
        }
        free(dl_copy);
    }
    LOGD("触发顺序预读 fid=%s 从块 %lld 起 %d 块",
         n->fid, (long long)start_idx, want);
}

/* 读文件区间：先查磁盘块缓存，未命中再取网盘并回写。
 *
 * Jellyfin 播放视频是顺序读，拖动进度条是随机读。策略：
 *  - 按块（默认 8MB）缓存，命中直接返回本地数据；
 *  - 未命中时把整个块取下来（而不是只取请求的那一小段），
 *    这样紧接着的后续读几乎全命中，大幅减少 API 调用；
 *  - 检测到顺序播放后，后台预读后续块（prefetch_on_read）；
 *  - 块写入受 cache_max_mb / cache_min_free_mb 约束，超限自动淘汰。
 */
static int read_range(const node_snap *n, fh_ent *f, int64_t offset, size_t size, char *buf)
{
    size_t bsz = cache_block_size();
    int64_t idx = offset / (int64_t)bsz;
    int64_t block_start = idx * (int64_t)bsz;
    size_t in_block = (size_t)(offset - block_start);
    int got;

    /* 顺序读检测 + 后台预读（在真正读之前先触发，让预读与本次读并行） */
    prefetch_on_read(f, n, idx);

    if (!cache_available() || bsz == 0)
        return fetch_range(n, f, offset, size, buf);

    /* 1) 先试缓存：覆盖当前请求的整段 */
    got = cache_file_read_ex(n->fid, offset, buf, size, n->size);
    if (got > 0) {
        /* 命中的可能不足（块尾），剩余部分补齐 */
        if ((size_t)got < size && (int64_t)(offset + got) < n->size) {
            int more = read_range(n, f, offset + got, size - (size_t)got, buf + got);
            if (more > 0)
                got += more;
        }
        return got;
    }

    /* 2) 未命中：整块取下来写缓存，再从中切出请求的部分 */
    {
        int64_t remain = n->size - block_start;
        size_t take = bsz;
        char *block;

        if (remain <= 0)
            return 0;
        if ((int64_t)take > remain)
            take = (size_t)remain;

        /* 加块锁：同一块串行加载。锁内再做一次缓存检查——
         * 可能前面排队的线程已经把这块取回来了，直接读它的结果即可。 */
        {
            pthread_mutex_t *bl = block_lock_for(n->fid, idx);
            pthread_mutex_lock(bl);

            got = cache_file_read_ex(n->fid, offset, buf, size, n->size);
            if (got > 0) {
                /* 等待期间别的线程已加载好，直接用 */
                pthread_mutex_unlock(bl);
                if ((size_t)got < size && (int64_t)(offset + got) < n->size) {
                    int more = read_range(n, f, offset + got, size - (size_t)got, buf + got);
                    if (more > 0) got += more;
                }
                return got;
            }

            block = (char *)malloc(take);
            if (!block) {
                pthread_mutex_unlock(bl);
                return fetch_range(n, f, offset, size, buf);
            }

            got = fetch_range(n, f, block_start, take, block);
            if (got <= 0) {
                free(block);
                pthread_mutex_unlock(bl);
                return got;
            }

            /* 只有拿到完整块才写缓存（容量不足时 cache_file_write 内部会尝试淘汰）。
             * 半截块落盘会被 cache_file_has 当成完整块，预读跳过它、读路径反复回源。 */
            if ((size_t)got == take)
                cache_file_write_ex(n->fid, idx, block, (size_t)got, n->size);
            else
                LOGD("块不完整，不写缓存 fid=%s blk=%lld got=%d/%zu",
                     n->fid, (long long)idx, got, take);
            pthread_mutex_unlock(bl);
        }

        /* 从块里切出请求区间 */
        {
            size_t avail = (size_t)got > in_block ? (size_t)got - in_block : 0;
            size_t n_copy = avail < size ? avail : size;
            if (n_copy)
                memcpy(buf, block + in_block, n_copy);
            free(block);
            if (n_copy == 0)
                return 0;
            /* 块尾不足时继续往后取 */
            if (n_copy < size && (int64_t)(offset + n_copy) < n->size) {
                int more = read_range(n, f, offset + n_copy, size - n_copy, buf + n_copy);
                if (more > 0)
                    n_copy += (size_t)more;
            }
            return (int)n_copy;
        }
    }
}

/* --------------------------------------------------------------- 目录 */
/* 目录读取：优先磁盘缓存，未命中才打 API 并回写。
 * Jellyfin 扫描媒体库时会反复遍历目录，这层缓存收益最大。 */
static int list_dir_entries(const node_snap *n, qfile_list *out)
{
    char err[512];
    const char *fid = (n->fid[0] && strcmp(n->fid, "0") != 0) ? n->fid : "0";

    /* 统一走内存→磁盘→API 三级缓存，命中后回填内存 */
    if (quark_list_dir(g_fs.q, fid, out, err, sizeof(err)) != 0) {
        LOGE("列目录 %s 失败: %s", n->path, err);
        return -1;
    }
    return 0;
}

/* --------------------------------------------------------------- 上传 */
/* 上传成功后把节点里的假 fid（pending:...）换成真实 fid 与大小，
 * 否则后续 READ 拿着假 fid 去要直链，服务端回 21001 文件找不到。 */
static int upload_temp(fh_ent *f, const char *parent_fid, const char *name,
                       char *out_fid, size_t fidcap, int64_t *out_size)
{
    char err[512];
    char newfid[QF_FID_MAX] = "";
    int rc;

    pthread_mutex_lock(&g_write_lock);
    rc = quark_upload(g_fs.q, f->tmp_path, parent_fid && *parent_fid ? parent_fid : "0",
                      name, newfid, sizeof(newfid), err, sizeof(err));
    pthread_mutex_unlock(&g_write_lock);
    if (rc != 0) {
        LOGE("上传 %s 失败: %s", name, err);
        return -1;
    }

    if (out_fid && fidcap)
        snprintf(out_fid, fidcap, "%s", newfid);
    if (out_size) {
        struct stat st;
        *out_size = 0;
        if (stat(f->tmp_path, &st) == 0)
            *out_size = (int64_t)st.st_size;
    }

    /* 乐观更新父目录缓存：服务端已返回 fid，不必再回查列表。
     * 响应没带 fid 时退回失效缓存，让下次列目录重新拉取。 */
    if (!newfid[0]) {
        const char *pfid = parent_fid && *parent_fid ? parent_fid : "0";
        cache_dir_invalidate(pfid);
        quark_cache_invalidate(pfid);
        return 0;
    }
    if (newfid[0]) {
        qfile nf;
        memset(&nf, 0, sizeof(nf));
        snprintf(nf.fid, sizeof(nf.fid), "%s", newfid);
        snprintf(nf.parent_fid, sizeof(nf.parent_fid), "%s",
                 parent_fid && *parent_fid ? parent_fid : "0");
        snprintf(nf.name, sizeof(nf.name), "%s", name);
        nf.is_dir = 0;
        nf.size = out_size ? *out_size : 0;
        nf.updated_at = now_ms();
        nf.created_at = nf.updated_at;
        quark_cache_upsert(parent_fid && *parent_fid ? parent_fid : "0", &nf);
        cache_dir_upsert(parent_fid && *parent_fid ? parent_fid : "0", &nf);
    }
    return 0;
}

/* --------------------------------------------------------------- 各 opcode */
static void op_init(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_init_in *ii = (const struct fuse_init_in *)in;
    struct fuse_init_out io;

    if (inlen < 8) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    memset(&io, 0, sizeof(io));
    io.major = FUSE_KERNEL_VERSION;
    io.minor = FUSE_KERNEL_MINOR_VERSION;
    io.max_readahead = (uint32_t)((g_fs.cfg->read_ahead_kb > 0
                                   ? g_fs.cfg->read_ahead_kb : 256) * 1024);
    /* 只声明稳妥的 flag 组合。
     * FUSE_MAX_PAGES 会让内核改用 max_pages 字段解释缓冲上限，
     * 与 max_write 的换算一旦不匹配（这里 max_pages*4K == max_write 正好相等），
     * 内核可能判定缓冲非法，导致 read() 永远等不到请求。先不声明它。 */
    /* 最保守的 flag 组合：只声明 ASYNC_READ 和 BIG_WRITES。
     * PARALLEL_DIROPS 需要内核配合并发目录操作，AUTO_INVAL_DATA
     * 会触发额外的 notify，在排查期间先全部去掉，逐步定位。 */
    io.flags = FUSE_ASYNC_READ | FUSE_BIG_WRITES;
    io.max_background = 12;
    io.congestion_threshold = 9;
    io.max_write = 128 * 1024;
    io.time_gran = 1;
    io.max_pages = 0;

    if (ii->major > FUSE_KERNEL_VERSION) {
        /* 内核版本更高，按我们支持的版本回 */
        LOGI("内核 FUSE %u.%u，回退到 %d.%d", ii->major, ii->minor,
             FUSE_KERNEL_VERSION, FUSE_KERNEL_MINOR_VERSION);
    }
    LOGI("FUSE init: kernel %u.%u max_readahead=%u flags=0x%x",
         ii->major, ii->minor, ii->max_readahead, ii->flags);
    reply_ok(ih->unique, &io, sizeof(io));
}

static void op_lookup(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    char name[MAX_NAME];
    node_snap parent;
    char path[MAX_PATH];
    qfile f;
    char err[512];
    int found;
    struct fuse_entry_out eo;

    if (inlen < 1 || inlen >= sizeof(name)) {
        reply_err(ih->unique, ENAMETOOLONG);
        return;
    }
    memcpy(name, in, inlen);
    name[inlen] = '\0';

    if (node_get(ih->nodeid, &parent) != 0) {
        reply_err(ih->unique, ESTALE);
        return;
    }
    child_path(&parent, name, path, sizeof(path));

    /* . 和 .. 交给内核，不处理 */
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        reply_err(ih->unique, ENOENT);
        return;
    }

    memset(&f, 0, sizeof(f));
    /* 先走普通查找（命中缓存最快）；未命中再带重试用几次，
     * 因为刚 mkdir / 刚上传完，服务端列表会有几秒延迟 */
    found = quark_find(g_fs.q, parent.fid[0] ? parent.fid : "0", name, &f, err, sizeof(err));
    if (found < 0) {
        LOGW("lookup %s 出错: %s", path, err);
        reply_err(ih->unique, EIO);
        return;
    }
    if (found == 0) {
        reply_err(ih->unique, ENOENT);
        return;
    }
    {
        uint64_t id = node_get_or_create(path, &f);
        node_snap n;
        if (id == 0 || node_get(id, &n) != 0) {
            qfile_free(&f);
            reply_err(ih->unique, ENOMEM);
            return;
        }
        fill_entry(&eo, &n);
        qfile_free(&f);
    }
    reply_ok(ih->unique, &eo, sizeof(eo));
}

static void op_getattr(const struct fuse_in_header *ih)
{
    node_snap n;
    struct fuse_attr_out ao;

    if (node_get(ih->nodeid, &n) != 0) {
        LOGD("GETATTR node=%llu 不存在，回 ESTALE", (unsigned long long)ih->nodeid);
        reply_err(ih->unique, ESTALE);
        return;
    }
    memset(&ao, 0, sizeof(ao));
    ao.attr_valid = (uint64_t)g_fs.cfg->attr_timeout;
    fill_attr(&ao.attr, &n);
    LOGD("GETATTR node=%llu 回复 size=%zu valid=%llu",
         (unsigned long long)ih->nodeid, sizeof(ao), (unsigned long long)ao.attr_valid);
    reply_ok(ih->unique, &ao, sizeof(ao));
}

/* FUSE_STATX：现代 stat() 走 statx() 系统调用，内核 7.39 会发这个。
 * 不处理的话 dispatch 直接忽略（switch 无 default），内核收不到回复，
 * stat 就永久卡死在 fuse_dev_release —— 这是之前"扫描慢/卡死"的根因。 */
static void op_statx(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_statx_in *si = (const struct fuse_statx_in *)in;
    node_snap n;
    struct fuse_statx_out so;
    uint64_t tsec;
    uint32_t tnsec;

    if (inlen < sizeof(*si)) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    if (node_get(ih->nodeid, &n) != 0) {
        reply_err(ih->unique, ESTALE);
        return;
    }
    memset(&so, 0, sizeof(so));
    so.attr_valid = (uint64_t)g_fs.cfg->attr_timeout;
    so.attr_valid_nsec = 0;
    so.flags = 0;

    tsec = (uint64_t)(n.mtime_ms / 1000);
    tnsec = (uint32_t)((n.mtime_ms % 1000) * 1000000);

    so.stat.mask = si->sx_mask;
    so.stat.blksize = 4096;
    so.stat.nlink = n.is_dir ? 2 : 1;
    so.stat.uid = (uint32_t)g_fs.uid;
    so.stat.gid = (uint32_t)g_fs.gid;
    so.stat.mode = n.is_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
    so.stat.ino = n.id;
    so.stat.size = (uint64_t)n.size;
    so.stat.blocks = (uint64_t)((n.size + 511) / 512);
    so.stat.attributes = (1ULL << 0) | (1ULL << 1) | (1ULL << 2) | (1ULL << 3) |
                         (1ULL << 4) | (1ULL << 5) | (1ULL << 8);
    so.stat.attributes_mask = ~0ULL;
    so.stat.atime.tv_sec = (int64_t)tsec;
    so.stat.atime.tv_nsec = tnsec;
    so.stat.mtime.tv_sec = (int64_t)tsec;
    so.stat.mtime.tv_nsec = tnsec;
    so.stat.ctime.tv_sec = (int64_t)tsec;
    so.stat.ctime.tv_nsec = tnsec;
    so.stat.btime = so.stat.ctime;

    LOGD("STATX node=%llu mode=%o size=%llu",
         (unsigned long long)ih->nodeid, so.stat.mode, (unsigned long long)n.size);
    reply_ok(ih->unique, &so, sizeof(so));
}

static void op_opendir(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    node_snap n;
    fh_ent *f;
    struct fuse_open_out oo;

    (void)in;
    if (inlen < sizeof(struct fuse_open_in)) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    if (node_get(ih->nodeid, &n) != 0 || !n.is_dir) {
        reply_err(ih->unique, ENOTDIR);
        return;
    }
    f = fh_alloc();
    if (!f) {
        reply_err(ih->unique, EMFILE);
        return;
    }
    f->node_id = n.id;
    f->is_dir = 1;
    memset(&oo, 0, sizeof(oo));
    oo.fh = fh_id(f);
    oo.open_flags = FOPEN_KEEP_CACHE;
    reply_ok(ih->unique, &oo, sizeof(oo));
}

static void op_readdir(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_read_in *ri = (const struct fuse_read_in *)in;
    fh_ent *f;
    node_snap n;
    qfile_list l;
    char *buf;
    size_t off = 0;
    size_t bufsz;
    uint64_t idx;
    uint64_t total;

    if (inlen < sizeof(*ri)) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    f = fh_get(ri->fh);
    if (!f) {
        reply_err(ih->unique, EBADF);
        return;
    }
    if (node_get(f->node_id, &n) != 0) {
        fh_put(f);
        reply_err(ih->unique, ESTALE);
        return;
    }
    bufsz = ri->size ? ri->size : 4096;
    if (bufsz > MAX_BUF)
        bufsz = MAX_BUF;
    buf = (char *)calloc(1, bufsz);
    if (!buf) {
        fh_put(f);
        reply_err(ih->unique, ENOMEM);
        return;
    }

    memset(&l, 0, sizeof(l));
    if (list_dir_entries(&n, &l) != 0) {
        free(buf);
        fh_put(f);
        reply_err(ih->unique, EIO);
        return;
    }

    total = (uint64_t)l.count + 2;
    /* offset 编码：每条占一个序号（0 和 1 保留给 . 和 ..）。
     * 之前把 ri->offset 强转成 int，lseek 到 0x80000000 之后会变成负数，
     * l.items[idx-2] 变成野指针读。 */
    for (idx = ri->offset; idx < total; idx++) {
        const char *name;
        int is_dir = 0;
        size_t namelen, reclen;
        struct fuse_dirent *d;

        if (idx == 0) {
            name = ".";
            is_dir = 1;
        } else if (idx == 1) {
            name = "..";
            is_dir = 1;
        } else {
            name = l.items[idx - 2].name;
            is_dir = l.items[idx - 2].is_dir;
        }
        namelen = strlen(name);
        reclen = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + namelen);
        if (off + reclen > bufsz)
            break;
        d = (struct fuse_dirent *)(buf + off);
        /* 已有节点用真实 nodeid；没有的给一个由 fid 派生的稳定 ino。
         * 之前在这里为每个条目真建节点并 nlookup++，内核不会为这些 ino 发
         * FORGET，节点（4.2KB/个）永不回收，大媒体库直接 OOM。 */
        if (idx == 0 || idx == 1) {
            d->ino = n.id;
        } else {
            char cpath[MAX_PATH];
            child_path(&n, l.items[idx - 2].name, cpath, sizeof(cpath));
            d->ino = node_find_by_path(cpath);
            if (d->ino == 0)
                d->ino = l.items[idx - 2].fid[0] ? ino_for_fid(l.items[idx - 2].fid) : n.id;
        }
        d->off = (uint64_t)(idx + 1);
        d->namelen = (uint32_t)namelen;
        d->type = is_dir ? DT_DIR : DT_REG;
        memcpy(d->name, name, namelen);
        off += reclen;
    }
    qfile_list_free(&l);
    fh_put(f);
    if (off == 0 && ri->offset < (uint64_t)total && ri->size > 0) {
        free(buf);
        reply_err(ih->unique, EINVAL);
        return;
    }
    reply_ok(ih->unique, buf, off);
    free(buf);
}

static void op_open(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_open_in *oi = (const struct fuse_open_in *)in;
    node_snap n;
    fh_ent *f;
    struct fuse_open_out oo;
    int want_write;

    if (inlen < sizeof(*oi)) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    if (node_get(ih->nodeid, &n) != 0) {
        reply_err(ih->unique, ESTALE);
        return;
    }
    if (n.is_dir) {
        reply_err(ih->unique, EISDIR);
        return;
    }
    want_write = ((oi->flags & O_ACCMODE) != O_RDONLY) || (oi->flags & O_TRUNC);
    if (want_write && !g_fs.cfg->allow_write) {
        reply_err(ih->unique, EROFS);
        return;
    }
    f = fh_alloc();
    if (!f) {
        reply_err(ih->unique, EMFILE);
        return;
    }
    if (want_write) {
        /* 写打开必须像 CREATE 一样落本地临时文件：之前 op_open 不建临时文件，
         * 覆盖写（open(O_WRONLY|O_TRUNC)）时 op_setattr 把远端文件删掉后，
         * 后续所有 WRITE 都因为 fd<0 回 EBADF，远端原文件还没了。 */
        char tmpl[256];
        snprintf(tmpl, sizeof(tmpl), "/tmp/qmnt-%d-XXXXXX", (int)getpid());
        f->fd = mkstemp(tmpl);
        if (f->fd < 0) {
            snprintf(tmpl, sizeof(tmpl), "/var/tmp/qmnt-%d-XXXXXX", (int)getpid());
            f->fd = mkstemp(tmpl);
        }
        if (f->fd < 0) {
            LOGE("创建临时文件失败: %s", strerror(errno));
            fh_put(f);
            reply_err(ih->unique, EIO);
            return;
        }
        snprintf(f->tmp_path, sizeof(f->tmp_path), "%s", tmpl);
        f->writable = 1;
        f->dirty = 0;          /* 真的写了数据才在 RELEASE 时上传 */
    }
    f->node_id = n.id;
    f->size = n.size;
    memset(&oo, 0, sizeof(oo));
    oo.fh = fh_id(f);
    oo.open_flags = want_write ? FOPEN_DIRECT_IO : FOPEN_KEEP_CACHE;
    reply_ok(ih->unique, &oo, sizeof(oo));
}

static void op_read(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_read_in *ri = (const struct fuse_read_in *)in;
    fh_ent *f;
    node_snap n;
    char *buf;
    int got;

    if (inlen < sizeof(*ri)) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    f = fh_get(ri->fh);
    if (!f) {
        reply_err(ih->unique, EBADF);
        return;
    }
    if (node_get(f->node_id, &n) != 0) {
        fh_put(f);
        reply_err(ih->unique, ESTALE);
        return;
    }
    if (ri->size == 0 || (int64_t)ri->offset >= n.size) {
        fh_put(f);
        reply_ok(ih->unique, NULL, 0);
        return;
    }
    if (ri->size > MAX_BUF) {
        fh_put(f);
        reply_err(ih->unique, EINVAL);
        return;
    }
    buf = (char *)malloc(ri->size);
    if (!buf) {
        fh_put(f);
        reply_err(ih->unique, ENOMEM);
        return;
    }
    got = read_range(&n, f, (int64_t)ri->offset, ri->size, buf);
    fh_put(f);
    if (got < 0) {
        free(buf);
        reply_err(ih->unique, EIO);
        return;
    }
    reply_ok(ih->unique, buf, (size_t)got);
    free(buf);
}

static void op_release(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_release_in *ri = (const struct fuse_release_in *)in;
    fh_ent *f;
    int failed = 0;

    if (inlen < sizeof(*ri)) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    f = fh_get_for_release(ri->fh);
    if (f) {
        /* 写句柄：把本地临时文件上传 */
        if (f->dirty && f->tmp_path[0]) {
            node_snap n;
            if (node_get(f->node_id, &n) == 0 && n.path[0]) {
                char dirpath[MAX_PATH];
                char *slash;
                snprintf(dirpath, sizeof(dirpath), "%s", n.path);
                slash = strrchr(dirpath, '/');
                if (slash) {
                    char name[MAX_NAME];
                    snprintf(name, sizeof(name), "%s", slash + 1);
                    *slash = '\0';
                    if (!dirpath[0])
                        snprintf(dirpath, sizeof(dirpath), "/");
                    {
                        qfile pf;
                        char err[256];
                        char newfid[QF_FID_MAX] = "";
                        int64_t newsize = 0;
                        memset(&pf, 0, sizeof(pf));
                        if (quark_resolve(g_fs.q, dirpath, &pf, err, sizeof(err)) > 0) {
                            if (upload_temp(f, pf.fid, name, newfid, sizeof(newfid),
                                            &newsize) == 0) {
                                /* 回填真实 fid，让同一节点后续 READ 能取到直链 */
                                if (newfid[0])
                                    node_update_file(f->node_id, newfid, newsize);
                            } else {
                                failed = 1;
                            }
                            qfile_free(&pf);
                        } else {
                            LOGE("上传前解析父目录失败: %s", dirpath);
                            failed = 1;   /* 数据没上传：必须报错，不能静默丢数据还回成功 */
                        }
                    }
                } else {
                    failed = 1;
                }
            } else {
                failed = 1;
            }
        }
        fh_put(f);     /* 放掉"打开"那一份引用；在途请求也放完才真正释放 */
    }
    if (failed)
        reply_err(ih->unique, EIO);
    else
        reply_ok(ih->unique, NULL, 0);
}

static void op_releasedir(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_release_in *ri = (const struct fuse_release_in *)in;
    fh_ent *f;

    if (inlen < sizeof(*ri)) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    f = fh_get_for_release(ri->fh);
    if (f)
        fh_put(f);
    reply_ok(ih->unique, NULL, 0);
}

static void op_forget(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_forget_in *fi = (const struct fuse_forget_in *)in;

    if (inlen < sizeof(*fi))
        return;
    node_forget(ih->nodeid, fi->nlookup);
    /* FORGET 没有回复；根节点永不回收，否则后续请求全部 ESTALE */
}

static void op_batch_forget(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_batch_forget_in *bi = (const struct fuse_batch_forget_in *)in;
    const struct fuse_forget_one *items =
        (const struct fuse_forget_one *)(in + sizeof(*bi));
    uint32_t i;
    uint64_t need;

    if (inlen < sizeof(*bi))
        return;
    need = (uint64_t)sizeof(*bi) + (uint64_t)bi->count * sizeof(*items);
    if ((uint64_t)inlen < need)
        return;
    for (i = 0; i < bi->count; i++) {
        node_forget(items[i].nodeid, items[i].nlookup);
    }
    (void)ih;
}

/* ------------------------------------------------------------ 网盘容量
 *
 * statfs 必须回答「这块挂载点上有多少空间」。以前这里调 statvfs("/")，
 * 返回的是本地根分区（overlay，1.9G）的容量——于是 df 和 LuCI
 * 「状态 → 存储」把夸克网盘显示成 1.9G / 682M，与云盘实际容量无关。
 *
 * 现在改为向夸克查询真实容量：/open/v1/user/get_vip_info 返回 used/capacity
 * （字节）。结果缓存 60 秒，失败后 30 秒内不重试，避免 df / LuCI 轮询
 * 每次都打 API；失败时若有上次成功值就先用旧值，从未成功则回一个明确的
 * 占位大容量（1 PiB），绝不回落本地分区数字。 */
#define QM_CAP_TTL_MS       60000
#define QM_CAP_RETRY_MS     30000
#define QM_CAP_BSIZE        4096u
#define QM_CAP_PLACEHOLDER  (1024ULL * 1024 * 1024 * 1024 * 1024) /* 1 PiB */
#define QM_CAP_FILE         "/var/run/quarkopen.capacity.json"

static pthread_mutex_t g_cap_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_cap_ok;            /* 是否成功取到过容量 */
static int64_t g_cap_used;      /* 字节 */
static int64_t g_cap_total;     /* 字节 */
static int64_t g_cap_expires;   /* 会员到期（毫秒时间戳） */
static char g_cap_vip[32];      /* vip_type，如 NORMAL / SVIP / SVIP+ */
static int64_t g_cap_ok_mono;   /* 最近一次成功时刻（mono_ms） */
static int64_t g_cap_fail_mono; /* 最近一次失败时刻（mono_ms） */
static volatile int g_cap_stop; /* 后台刷新线程退出标志 */

/* 把容量/会员信息写到状态文件，供 LuCI 状态页显示（只读本地小文件，
 * 页面轮询不用再打 API）。放 /var/run（tmpfs）里，重启即清。 */
static void cap_write_file(void)
{
    char vip[64], tmp[160];
    size_t i, o = 0;
    FILE *fp;
    int64_t used, total, expires;

    pthread_mutex_lock(&g_cap_lock);
    if (!g_cap_ok) {
        pthread_mutex_unlock(&g_cap_lock);
        return;
    }
    /* vip_type 应为枚举字符串（NORMAL/SVIP/SVIP_PLUS 之类）。只保留安全
     * 可见字符再写入 JSON，避免任何异常文本破坏文件格式。 */
    for (i = 0; i < sizeof(g_cap_vip) && g_cap_vip[i] && o + 1 < sizeof(vip); i++) {
        unsigned char ch = (unsigned char)g_cap_vip[i];
        if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= 'a' && ch <= 'z') || ch == '_' || ch == '+' || ch == '-')
            vip[o++] = (char)ch;
    }
    vip[o] = '\0';
    used = g_cap_used;
    total = g_cap_total;
    expires = g_cap_expires;
    pthread_mutex_unlock(&g_cap_lock);

    snprintf(tmp, sizeof(tmp), "%s.tmp", QM_CAP_FILE);
    fp = fopen(tmp, "w");
    if (!fp)
        return;
    if (fprintf(fp,
                "{\"vip_type\":\"%s\",\"expires_in\":%lld,\"used\":%lld,\"capacity\":%lld}\n",
                vip, (long long)expires, (long long)used, (long long)total) < 0 ||
        fclose(fp) != 0) {
        unlink(tmp);
        return;
    }
    if (rename(tmp, QM_CAP_FILE) != 0)
        unlink(tmp);
}

/* 成功返回 0 并写 used/total；失败返回 -1，由调用方占位兜底 */
static int fs_capacity(int64_t *used, int64_t *total)
{
    int64_t now = mono_ms();
    qcapacity c;
    char err[256];
    int cooling = 0, served = 0;

    pthread_mutex_lock(&g_cap_lock);
    if (g_cap_ok && now - g_cap_ok_mono < QM_CAP_TTL_MS) {
        served = 1;
    } else if (g_cap_fail_mono && now - g_cap_fail_mono < QM_CAP_RETRY_MS) {
        cooling = 1;
        served = g_cap_ok;      /* 冷却期内：有旧值先顶一下 */
    }
    if (served) {
        *used = g_cap_used;
        *total = g_cap_total;
    }
    pthread_mutex_unlock(&g_cap_lock);
    if (served)
        return 0;
    if (cooling)
        return -1;

    /* 锁外查 API：网络可能要几百 ms，不能卡住其它 statfs 线程 */
    if (!g_fs.q || quark_capacity(g_fs.q, &c, err, sizeof(err)) != 0) {
        LOGW("容量查询失败: %s", g_fs.q ? err : "夸克句柄为空");
        pthread_mutex_lock(&g_cap_lock);
        g_cap_fail_mono = mono_ms();
        pthread_mutex_unlock(&g_cap_lock);
        return -1;
    }

    pthread_mutex_lock(&g_cap_lock);
    g_cap_used = c.used;
    g_cap_total = c.capacity;
    g_cap_expires = c.expires_in;
    snprintf(g_cap_vip, sizeof(g_cap_vip), "%s", c.vip_type);
    g_cap_ok_mono = mono_ms();
    g_cap_fail_mono = 0;
    g_cap_ok = 1;
    pthread_mutex_unlock(&g_cap_lock);
    cap_write_file();
    *used = c.used;
    *total = c.capacity;
    return 0;
}

/* 后台刷新线程：不依赖 df / LuCI 轮询就能把 vip_type、容量写进
 * QM_CAP_FILE，否则状态页只有等某人 statfs 过挂载点才有数据。
 * 每 20 秒唤醒一次，fs_capacity 的 60 秒 TTL 决定真正打 API 的频率。 */
static void *capacity_refresh_thread(void *arg)
{
    int i;

    (void)arg;
    for (i = 0; i < 20 && !g_cap_stop; i++)
        sleep_ms(100);
    while (!g_cap_stop) {
        int64_t used = 0, total = 0;
        (void)fs_capacity(&used, &total);
        for (i = 0; i < 20 && !g_cap_stop; i++)
            sleep_ms(1000);
    }
    return NULL;
}

static void op_statfs(const struct fuse_in_header *ih)
{
    struct fuse_statfs_out so;
    int64_t used = 0, total = 0;

    memset(&so, 0, sizeof(so));
    if (fs_capacity(&used, &total) == 0 && total > 0) {
        uint64_t blocks = (uint64_t)total / QM_CAP_BSIZE;
        uint64_t used_blocks = used > 0 ? (uint64_t)used / QM_CAP_BSIZE : 0;

        if (used_blocks > blocks)
            used_blocks = blocks;
        so.st.blocks = blocks;
        so.st.bfree = blocks - used_blocks;
        so.st.bavail = blocks - used_blocks;
    } else {
        /* 容量未知：给 1 PiB 占位，绝不回落成本地分区容量 */
        so.st.blocks = QM_CAP_PLACEHOLDER / QM_CAP_BSIZE;
        so.st.bfree = so.st.blocks;
        so.st.bavail = so.st.blocks;
    }
    so.st.bsize = QM_CAP_BSIZE;
    so.st.frsize = QM_CAP_BSIZE;
    so.st.namelen = 255;
    reply_ok(ih->unique, &so, sizeof(so));
}

static void op_access(const struct fuse_in_header *ih)
{
    reply_ok(ih->unique, NULL, 0);
}

static void op_flush(const struct fuse_in_header *ih)
{
    reply_ok(ih->unique, NULL, 0);
}

static void op_fsync(const struct fuse_in_header *ih)
{
    reply_ok(ih->unique, NULL, 0);
}

static void op_mkdir(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_mkdir_in *mi = (const struct fuse_mkdir_in *)in;
    const char *name = in + sizeof(*mi);
    size_t namelen = inlen - sizeof(*mi);
    node_snap parent;
    char err[512];
    char path[MAX_PATH];
    qfile f;
    struct fuse_entry_out eo;

    (void)mi;
    if (inlen < sizeof(*mi)) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    if (!g_fs.cfg->allow_write) {
        reply_err(ih->unique, EROFS);
        return;
    }
    if (node_get(ih->nodeid, &parent) != 0 || namelen == 0 || namelen >= MAX_NAME) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    {
        char nm[MAX_NAME];
        memcpy(nm, name, namelen);
        nm[namelen] = '\0';
        child_path(&parent, nm, path, sizeof(path));
        char newfid[QF_FID_MAX] = "";
        const char *pfid = parent.fid[0] ? parent.fid : "0";
        if (quark_mkdir(g_fs.q, pfid, nm, newfid, sizeof(newfid), err, sizeof(err)) != 0) {
            LOGE("mkdir %s 失败: %s", path, err);
            reply_err(ih->unique, EIO);
            return;
        }
        memset(&f, 0, sizeof(f));
        snprintf(f.fid, sizeof(f.fid), "%s", newfid);
        snprintf(f.parent_fid, sizeof(f.parent_fid), "%s", pfid);
        snprintf(f.name, sizeof(f.name), "%s", nm);
        f.is_dir = 1;
        f.updated_at = f.created_at = now_ms();
        if (newfid[0]) {
            /* 服务端返回了 fid：直接写入父目录缓存，不再回查列表 */
            quark_cache_upsert(pfid, &f);
            cache_dir_upsert(pfid, &f);
        } else {
            /* 响应没带 fid 时才回查（兼容旧行为） */
            cache_dir_invalidate(pfid);
            if (quark_find_retry(g_fs.q, pfid, nm, &f, err, sizeof(err)) <= 0) {
                LOGE("mkdir 成功但查不到 %s: %s", path, err);
                reply_err(ih->unique, EIO);
                return;
            }
        }
    }
    {
        uint64_t id = node_get_or_create(path, &f);
        node_snap n;
        qfile_free(&f);
        if (id == 0 || node_get(id, &n) != 0) {
            reply_err(ih->unique, ENOMEM);
            return;
        }
        fill_entry(&eo, &n);
    }
    reply_ok(ih->unique, &eo, sizeof(eo));
}

static void op_unlink(const struct fuse_in_header *ih, const char *in, size_t inlen, int isdir)
{
    node_snap parent;
    char nm[MAX_NAME];
    char path[MAX_PATH];
    qfile f;
    char err[512];

    if (!g_fs.cfg->allow_write) {
        reply_err(ih->unique, EROFS);
        return;
    }
    if (node_get(ih->nodeid, &parent) != 0 || inlen == 0 || inlen >= MAX_NAME) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    memcpy(nm, in, inlen);
    nm[inlen] = '\0';
    child_path(&parent, nm, path, sizeof(path));

    memset(&f, 0, sizeof(f));
    if (quark_find(g_fs.q, parent.fid[0] ? parent.fid : "0", nm, &f, err, sizeof(err)) <= 0) {
        reply_err(ih->unique, ENOENT);
        return;
    }
    if (isdir && !f.is_dir) {
        qfile_free(&f);
        reply_err(ih->unique, ENOTDIR);
        return;
    }
    if (!isdir && f.is_dir) {
        qfile_free(&f);
        reply_err(ih->unique, EISDIR);
        return;
    }
    if (quark_delete(g_fs.q, f.fid, err, sizeof(err)) != 0) {
        LOGE("删除 %s 失败: %s", path, err);
        qfile_free(&f);
        reply_err(ih->unique, EIO);
        return;
    }
    cache_dir_invalidate(parent.fid[0] ? parent.fid : "0");
    cache_file_invalidate(f.fid);
    qfile_free(&f);
    reply_ok(ih->unique, NULL, 0);
}

static void op_rename(const struct fuse_in_header *ih, const char *in, size_t inlen, int version2)
{
    const char *oldname;
    const char *newname;
    uint64_t newdir;
    node_snap parent, np;
    char oldpath[MAX_PATH], newpath[MAX_PATH];
    qfile f;
    char err[512];

    if (!g_fs.cfg->allow_write) {
        reply_err(ih->unique, EROFS);
        return;
    }
    {
        size_t hdr = version2 ? sizeof(struct fuse_rename2_in) : sizeof(struct fuse_rename_in);
        size_t l1, rest;

        if (inlen < hdr) {
            reply_err(ih->unique, EINVAL);
            return;
        }
        if (version2) {
            const struct fuse_rename2_in *r2 = (const struct fuse_rename2_in *)in;
            newdir = r2->newdir;
        } else {
            const struct fuse_rename_in *r1 = (const struct fuse_rename_in *)in;
            newdir = r1->newdir;
        }
        oldname = in + hdr;
        /* 两个名字都必须在请求缓冲区内以 NUL 结尾。之前用 sizeof(*in)（恒为 1）
         * 做长度校验，实际只校验了 oldname，newname 是越界读。 */
        l1 = strnlen(oldname, inlen - hdr);
        if (hdr + l1 + 1 >= inlen) {
            reply_err(ih->unique, EINVAL);
            return;
        }
        newname = oldname + l1 + 1;
        rest = inlen - (hdr + l1 + 1);
        if (strnlen(newname, rest) >= rest) {
            reply_err(ih->unique, EINVAL);
            return;
        }
    }
    if (node_get(ih->nodeid, &parent) != 0 || node_get(newdir, &np) != 0) {
        reply_err(ih->unique, ESTALE);
        return;
    }
    child_path(&parent, oldname, oldpath, sizeof(oldpath));
    child_path(&np, newname, newpath, sizeof(newpath));

    memset(&f, 0, sizeof(f));
    if (quark_find(g_fs.q, parent.fid[0] ? parent.fid : "0", oldname, &f, err, sizeof(err)) <= 0) {
        reply_err(ih->unique, ENOENT);
        return;
    }
    if (strcmp(oldpath, newpath) == 0) {
        qfile_free(&f);
        reply_ok(ih->unique, NULL, 0);
        return;
    }
    if (strcmp(parent.fid, np.fid) == 0) {
        if (quark_rename(g_fs.q, f.fid, newname, err, sizeof(err)) != 0) {
            LOGE("rename 失败: %s", err);
            qfile_free(&f);
            reply_err(ih->unique, EIO);
            return;
        }
    } else {
        if (quark_move(g_fs.q, f.fid, np.fid[0] ? np.fid : "0", err, sizeof(err)) != 0) {
            LOGE("move 失败: %s", err);
            qfile_free(&f);
            reply_err(ih->unique, EIO);
            return;
        }
        if (quark_rename(g_fs.q, f.fid, newname, err, sizeof(err)) != 0) {
            LOGE("move 后 rename 失败: %s", err);
            qfile_free(&f);
            reply_err(ih->unique, EIO);
            return;
        }
    }
    cache_dir_invalidate(parent.fid[0] ? parent.fid : "0");
    cache_dir_invalidate(np.fid[0] ? np.fid : "0");
    cache_file_invalidate(f.fid);
    /* 节点表按路径键：改名后必须同步，否则 op_release 还按旧路径上传、
     * op_setattr 会按旧路径删错文件。 */
    node_rename_prefix(oldpath, newpath);
    qfile_free(&f);
    reply_ok(ih->unique, NULL, 0);
}

static void op_create(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_create_in *ci = (const struct fuse_create_in *)in;
    const char *name = in + sizeof(*ci);
    size_t namelen = inlen - sizeof(*ci);
    node_snap parent;
    char nm[MAX_NAME];
    char path[MAX_PATH];
    fh_ent *f;
    struct fuse_create_out co;
    char tmpl[256];

    (void)ci;
    if (inlen < sizeof(*ci)) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    if (!g_fs.cfg->allow_write) {
        reply_err(ih->unique, EROFS);
        return;
    }
    if (node_get(ih->nodeid, &parent) != 0 || namelen == 0 || namelen >= MAX_NAME) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    memcpy(nm, name, namelen);
    nm[namelen] = '\0';
    child_path(&parent, nm, path, sizeof(path));

    f = fh_alloc();
    if (!f) {
        reply_err(ih->unique, EMFILE);
        return;
    }
    snprintf(tmpl, sizeof(tmpl), "/tmp/qmnt-%d-XXXXXX", (int)getpid());
    f->fd = mkstemp(tmpl);
    if (f->fd < 0) {
        snprintf(tmpl, sizeof(tmpl), "/var/tmp/qmnt-%d-XXXXXX", (int)getpid());
        f->fd = mkstemp(tmpl);
    }
    if (f->fd < 0) {
        LOGE("创建临时文件失败: %s", strerror(errno));
        fh_put(f);
        reply_err(ih->unique, EIO);
        return;
    }
    snprintf(f->tmp_path, sizeof(f->tmp_path), "%s", tmpl);
    f->writable = 1;
    f->dirty = 1;

    {
        uint64_t id;
        qfile fake;
        memset(&fake, 0, sizeof(fake));
        snprintf(fake.name, sizeof(fake.name), "%s", nm);
        fake.is_dir = 0;
        fake.size = 0;
        fake.updated_at = now_ms();
        fake.created_at = now_ms();
        /* fid 暂空，上传后才有 */
        snprintf(fake.fid, sizeof(fake.fid), "pending:%.20s", tmpl);
        id = node_get_or_create(path, &fake);
        if (id == 0) {
            /* 之前不检查：nodeid 0 会被当成功回复，RELEASE 时找不到节点，
             * 临时文件被 unlink，写入的数据静默丢失 */
            fh_put(f);
            reply_err(ih->unique, ENOMEM);
            return;
        }
        f->node_id = id;
    }

    memset(&co, 0, sizeof(co));
    {
        node_snap n;
        if (node_get(f->node_id, &n) == 0)
            fill_entry(&co.entry, &n);
    }
    co.open.fh = fh_id(f);
    co.open.open_flags = FOPEN_DIRECT_IO;
    reply_ok(ih->unique, &co, sizeof(co));
}

static void op_write(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_write_in *wi = (const struct fuse_write_in *)in;
    const char *data = in + sizeof(*wi);
    fh_ent *f;
    struct fuse_write_out wo;

    if (inlen < sizeof(*wi)) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    f = fh_get(wi->fh);
    if (!f || f->fd < 0) {
        fh_put(f);
        reply_err(ih->unique, EBADF);
        return;
    }
    /* 长度用 64 位算：32 位目标上 sizeof+size 会回绕，校验形同虚设 */
    if ((uint64_t)sizeof(*wi) + (uint64_t)wi->size > (uint64_t)inlen) {
        fh_put(f);
        reply_err(ih->unique, EINVAL);
        return;
    }
    if (lseek(f->fd, (off_t)wi->offset, SEEK_SET) < 0) {
        fh_put(f);
        reply_err(ih->unique, EIO);
        return;
    }
    if (write_all(f->fd, data, wi->size) != 0) {
        fh_put(f);
        reply_err(ih->unique, EIO);
        return;
    }
    f->dirty = 1;
    node_update_size(f->node_id, (int64_t)(wi->offset + wi->size), 1);
    fh_put(f);

    memset(&wo, 0, sizeof(wo));
    wo.size = wi->size;
    reply_ok(ih->unique, &wo, sizeof(wo));
}

static void op_setattr(const struct fuse_in_header *ih, const char *in, size_t inlen)
{
    const struct fuse_setattr_in *si = (const struct fuse_setattr_in *)in;
    node_snap n;
    struct fuse_attr_out ao;
    char err[512];

    if (inlen < sizeof(*si)) {
        reply_err(ih->unique, EINVAL);
        return;
    }
    if (node_get(ih->nodeid, &n) != 0) {
        reply_err(ih->unique, ESTALE);
        return;
    }
    /* 只支持 truncate 到 0 与改名之外的时间属性忽略 */
    if (si->valid & FUSE_SET_ATTR_SIZE) {
        if (si->size == 0) {
            qfile parentf;
            char dirpath[MAX_PATH];
            char *slash;
            char nm[MAX_NAME];
            memset(&parentf, 0, sizeof(parentf));
            snprintf(dirpath, sizeof(dirpath), "%s", n.path);
            slash = strrchr(dirpath, '/');
            if (!slash) {
                reply_err(ih->unique, EINVAL);
                return;
            }
            snprintf(nm, sizeof(nm), "%s", slash + 1);
            *slash = '\0';
            if (!dirpath[0])
                snprintf(dirpath, sizeof(dirpath), "/");
            if (quark_resolve(g_fs.q, dirpath, &parentf, err, sizeof(err)) > 0) {
                qfile f;
                memset(&f, 0, sizeof(f));
                if (quark_find(g_fs.q, parentf.fid, nm, &f, err, sizeof(err)) > 0) {
                    quark_delete(g_fs.q, f.fid, err, sizeof(err));
                    cache_file_invalidate(f.fid);   /* 旧块必须失效，否则读到已删文件的内容 */
                    qfile_free(&f);
                }
                qfile_free(&parentf);
            }
            node_update_size(ih->nodeid, 0, 0);
            n.size = 0;
        } else if ((int64_t)si->size != n.size) {
            /* 夸克 Open API 无随机写，非 0 截断做不到：必须回错误，
             * 之前只打日志却回成功，应用以为截断生效了 */
            LOGW("不支持把 %s 截断到 %lld（夸克 Open 无随机写）", n.path, (long long)si->size);
            reply_err(ih->unique, EOPNOTSUPP);
            return;
        }
    }
    memset(&ao, 0, sizeof(ao));
    ao.attr_valid = (uint64_t)g_fs.cfg->attr_timeout;
    fill_attr(&ao.attr, &n);
    reply_ok(ih->unique, &ao, sizeof(ao));
}

/* 处理单条 FUSE 请求。buf 指向该请求起始，msglen 为 ih->len */
/* ------------------------------------------------------------ 线程池 */
/* 入队；返回 0 成功，-1 线程池已停止（调用方要给该请求回错误，不能静默丢弃） */
static int qpush(fuse_req *r)
{
    pthread_mutex_lock(&g_q.lock);
    while (g_q.count >= g_q.cap && !g_q.stop)
        pthread_cond_wait(&g_q.cond_space, &g_q.lock);
    if (g_q.stop) {
        pthread_mutex_unlock(&g_q.lock);
        return -1;
    }
    g_q.v[g_q.tail] = *r;
    g_q.tail = (g_q.tail + 1) % g_q.cap;
    g_q.count++;
    pthread_cond_signal(&g_q.cond);
    pthread_mutex_unlock(&g_q.lock);
    return 0;
}

static int qpop(fuse_req *out)
{
    pthread_mutex_lock(&g_q.lock);
    while (g_q.count == 0 && !g_q.stop)
        pthread_cond_wait(&g_q.cond, &g_q.lock);
    if (g_q.stop && g_q.count == 0) {
        pthread_mutex_unlock(&g_q.lock);
        return -1;
    }
    *out = g_q.v[g_q.head];
    g_q.head = (g_q.head + 1) % g_q.cap;
    g_q.count--;
    pthread_cond_signal(&g_q.cond_space);
    pthread_mutex_unlock(&g_q.lock);
    return 0;
}

static void *worker_main(void *arg)
{
    fuse_req r;
    (void)arg;
    while (qpop(&r) == 0) {
        struct fuse_in_header *ih = (struct fuse_in_header *)r.data;
        if (r.len >= sizeof(*ih) && ih->len == r.len)
            dispatch(ih, r.data, r.len);
        free(r.data);
    }
    return NULL;
}

static int pool_init(void)
{
    int i;
    pthread_attr_t attr;

    g_q.cap = QM_QUEUE_MAX;
    g_q.v = (fuse_req *)calloc((size_t)g_q.cap, sizeof(fuse_req));
    if (!g_q.v)
        return -1;
    pthread_mutex_init(&g_q.lock, NULL);
    pthread_cond_init(&g_q.cond, NULL);
    pthread_cond_init(&g_q.cond_space, NULL);
    /* 配置值钳制到 [1, QM_NWORKERS_MAX] */
    g_nworkers = g_fs.cfg->fuse_workers;
    if (g_nworkers < 1) g_nworkers = 1;
    if (g_nworkers > QM_NWORKERS_MAX) g_nworkers = QM_NWORKERS_MAX;
    /* 线程栈显式给 512KB：musl 默认只有 128KB，op_* 的 4KB 路径缓冲 +
     * curl/TLS 握手 + 日志 + JSON 递归叠起来很吃紧 */
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    for (i = 0; i < g_nworkers; i++) {
        if (pthread_create(&g_workers[i], &attr, worker_main, NULL) != 0) {
            LOGE("工作线程创建失败 (%d)", i);
            /* stop 必须在锁内置位并广播，否则已启动的 worker 可能丢唤醒，
             * 下面的 join 会永久阻塞 */
            pthread_mutex_lock(&g_q.lock);
            g_q.stop = 1;
            pthread_cond_broadcast(&g_q.cond);
            pthread_cond_broadcast(&g_q.cond_space);
            pthread_mutex_unlock(&g_q.lock);
            while (--i >= 0)
                pthread_join(g_workers[i], NULL);
            pthread_attr_destroy(&attr);
            free(g_q.v);
            g_q.v = NULL;
            return -1;
        }
    }
    pthread_attr_destroy(&attr);
    g_workers_started = 1;
    LOGI("FUSE 线程池启动：%d 个工作线程，队列 %d", g_nworkers, QM_QUEUE_MAX);
    return 0;
}

static void pool_stop(void)
{
    int i;
    if (!g_workers_started)
        return;
    pthread_mutex_lock(&g_q.lock);
    g_q.stop = 1;
    pthread_cond_broadcast(&g_q.cond);
    pthread_cond_broadcast(&g_q.cond_space);
    pthread_mutex_unlock(&g_q.lock);
    for (i = 0; i < g_nworkers; i++)
        pthread_join(g_workers[i], NULL);
    g_workers_started = 0;
    free(g_q.v);
    LOGI("FUSE 线程池已停止");
}

static void dispatch(const struct fuse_in_header *ih, const char *buf, size_t msglen)
{
    const char *in = buf + sizeof(*ih);
    size_t inlen = msglen - sizeof(*ih);

    LOGD("op=%u unique=%llu node=%llu len=%u", ih->opcode,
         (unsigned long long)ih->unique, (unsigned long long)ih->nodeid, ih->len);

    switch (ih->opcode) {

        case FUSE_INIT:
            op_init(ih, in, inlen);
            break;
        case FUSE_LOOKUP:
            op_lookup(ih, in, inlen);
            break;
        case FUSE_GETATTR:
            op_getattr(ih);
            break;
        case FUSE_STATX:
            op_statx(ih, in, inlen);
            break;
        case FUSE_OPENDIR:
            op_opendir(ih, in, inlen);
            break;
        case FUSE_READDIR:
            op_readdir(ih, in, inlen);
            break;
        case FUSE_RELEASEDIR:
            op_releasedir(ih, in, inlen);
            break;
        case FUSE_OPEN:
            op_open(ih, in, inlen);
            break;
        case FUSE_READ:
            op_read(ih, in, inlen);
            break;
        case FUSE_RELEASE:
            op_release(ih, in, inlen);
            break;
        case FUSE_FORGET:
            op_forget(ih, in, inlen);
            break;
        case FUSE_BATCH_FORGET:
            op_batch_forget(ih, in, inlen);
            break;
        case FUSE_STATFS:
            op_statfs(ih);
            break;
        case FUSE_ACCESS:
            op_access(ih);
            break;
        case FUSE_FLUSH:
            op_flush(ih);
            break;
        case FUSE_FSYNC:
            op_fsync(ih);
            break;
        case FUSE_MKDIR:
            op_mkdir(ih, in, inlen);
            break;
        case FUSE_UNLINK:
            op_unlink(ih, in, inlen, 0);
            break;
        case FUSE_RMDIR:
            op_unlink(ih, in, inlen, 1);
            break;
        case FUSE_RENAME:
            op_rename(ih, in, inlen, 0);
            break;
        case FUSE_RENAME2:
            op_rename(ih, in, inlen, 1);
            break;
        case FUSE_CREATE:
            op_create(ih, in, inlen);
            break;
        case FUSE_WRITE:
            op_write(ih, in, inlen);
            break;
        case FUSE_SETATTR:
            op_setattr(ih, in, inlen);
            break;
        case FUSE_DESTROY:
            LOGI("收到 DESTROY");
            reply_ok(ih->unique, NULL, 0);
            break;
        case FUSE_INTERRUPT:
            /* 中断请求无需回复 */
            break;
        default:
            /* 未知 opcode 必须回 ENOSYS，否则内核等不到回复会卡死。
             * 之前没有这个分支，STATX(52) 之类的请求进来就静默丢掉了。 */
            LOGD("未实现 opcode %u，回 ENOSYS", ih->opcode);
            reply_err(ih->unique, ENOSYS);
            break;
    }
}

/* --------------------------------------------------------------- 主循环 */
int qm_fs_run(const qm_config *cfg, qquark *q, const volatile sig_atomic_t *stop)
{
    char opts[1024];
    int fd;
    char *buf;
    size_t bufsize = MAX_BUF;

    memset(&g_fs, 0, sizeof(g_fs));
    g_fs.cfg = cfg;
    g_fs.q = q;
    g_fs.next_id = FUSE_ROOT_ID + 1;
    g_fs.uid = getuid();
    g_fs.gid = getgid();
    pthread_mutex_init(&g_fs.lock, NULL);
    block_locks_init();
    /* 把 UCI 里的缓存参数真正接到驱动层。
     * 内存目录缓存的 TTL 跟随磁盘 TTL（小时级），而不是进程内 LOOKUP 的
     * cache_ttl（15 秒）——后者太短，Jellyfin 长时间扫描会反复回源。 */
    {
        int mem_ttl_sec = cfg->dir_cache_ttl_hours * 3600;
        if (mem_ttl_sec <= 0)
            mem_ttl_sec = cfg->cache_ttl;   /* 磁盘 TTL=0 时退回 cache_ttl */
        quark_cache_config(mem_ttl_sec, cfg->dir_cache_size);
        /* 内存目录缓存的字节上限（mem_cache_mb，0=不限）：只有条数上限时，
         * 大目录 × 4096 条会把路由器内存吃光 */
        quark_cache_set_mem_limit(cfg->mem_cache_mb > 0
                                  ? (int64_t)cfg->mem_cache_mb * 1024 * 1024 : 0);
    }

    mkdir_p(cfg->mountpoint, 0755);

    /* 测试钩子：QM_FUSE_FD 指向一个已打开的 FUSE 通道（socketpair），
     * 用于在无法 mount() 的环境里跑协议级联调。生产路径不用。 */
    {
        const char *testfd = getenv("QM_FUSE_FD");
        if (testfd && *testfd) {
            fd = atoi(testfd);
            g_fs.fuse_fd = fd;
            LOGI("测试模式：使用外部 fd=%d，跳过 mount()", fd);
            goto main_loop;
        }
    }

    fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        LOGE("打开 /dev/fuse 失败: %s（先确认内核 fuse 模块已加载：modprobe fuse）", strerror(errno));
        return -1;
    }

    snprintf(opts, sizeof(opts),
             "fd=%d,rootmode=40000,user_id=%d,group_id=%d%s",
             fd, (int)getuid(), (int)getgid(),
             cfg->allow_other ? ",allow_other" : "");
    /* default_permissions 会让内核在用户态外强制权限检查，
     * 与 allow_other 混用 + 多线程时可能导致 GETATTR 请求发不出来，
     * stat 卡死在 fuse_dev_release。rclone 也不用它，这里去掉。 */
    if (!cfg->allow_write)
        snprintf(opts + strlen(opts), sizeof(opts) - strlen(opts), ",ro");

    {
        unsigned long mflags = MS_NOSUID | MS_NODEV;
        if (!cfg->allow_write)
            mflags |= MS_RDONLY;
        if (mount("quark-open", cfg->mountpoint, "fuse", mflags, opts) != 0) {
            LOGE("mount %s 失败: %s", cfg->mountpoint, strerror(errno));
            close(fd);
            return -1;
        }
    }
    g_fs.fuse_fd = fd;
    LOGI("已挂载 %s (fd=%d)", cfg->mountpoint, fd);

main_loop:
    /* 根节点 */
    {
        qfile root;
        memset(&root, 0, sizeof(root));
        snprintf(root.fid, sizeof(root.fid), "0");
        snprintf(root.name, sizeof(root.name), "/");
        root.is_dir = 1;
        root.updated_at = now_ms();
        /* 根节点必须固定为 FUSE_ROOT_ID(1)，内核所有请求都从它出发 */
        if (node_add_root("/", &root) != 0) {
            LOGE("初始化根节点失败");
            close(fd);
            return -1;
        }
        LOGI("根节点 nodeid=%llu fid=0", (unsigned long long)FUSE_ROOT_ID);
    }

    /* 预热：把磁盘上已缓存的目录树加载进内存。
     * 放在线程池启动前做，避免并发访问正在填充的内存缓存。 */
    if (cache_available())
        quark_prewarm_cache();

    if (pool_init() != 0) {
        /* 之前只打一句"退化为单线程"就进主循环：g_q.stop 已置位，
         * 所有请求被静默丢弃且永不回复，挂载点看起来是死的。直接卸载退出。 */
        LOGE("线程池初始化失败，卸载退出");
        if (!getenv("QM_FUSE_FD"))
            umount2(cfg->mountpoint, MNT_DETACH);
        close(fd);
        return -1;
    }
    if (g_fs.cfg->prefetch_blocks > 0 && cache_available()) {
        if (prefetch_init() != 0)
            LOGE("预读线程启动失败，顺序预读不可用");
    } else {
        LOGI("顺序预读已关闭（prefetch_blocks=%d）", g_fs.cfg->prefetch_blocks);
    }

    /* 容量/会员信息后台刷新：让 LuCI 状态页随时能读到 vip_type 和容量。
     * 线程 detach，靠 g_cap_stop 收尾（进程退出时也自然结束）。 */
    {
        pthread_t cap_tid;
        pthread_attr_t attr;

        g_cap_stop = 0;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&cap_tid, &attr, capacity_refresh_thread, NULL) != 0)
            LOGW("容量刷新线程启动失败，仅靠 statfs 触发查询");
        pthread_attr_destroy(&attr);
    }

    buf = (char *)malloc(bufsize);
    if (!buf) {
        LOGE("oom");
        prefetch_stop();
        pool_stop();
        umount2(cfg->mountpoint, MNT_DETACH);
        close(fd);
        return -1;
    }

    while (1) {
        ssize_t n;
        size_t off = 0;
        struct pollfd pfd;
        int pr;

        /* 外部停止标志（SIGTERM/SIGINT）：poll 每 500ms 醒一次检查，
         * 之前信号处理函数置的标志没有任何读者，SIGTERM 被完全吞掉。 */
        if (stop && *stop) {
            LOGI("收到停止信号，退出");
            break;
        }
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = poll(&pfd, 1, 500);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            LOGE("poll /dev/fuse: %s", strerror(errno));
            break;
        }
        if (pr == 0)
            continue;
        n = read(fd, buf, bufsize);

        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (n < 0 && errno == ENODEV) {
                LOGI("FUSE 已卸载，退出");
                break;
            }
            if (n == 0) {
                LOGI("FUSE 通道已关闭，退出");
                break;
            }
            LOGE("read /dev/fuse: %s", strerror(errno));
            break;
        }

        /* /dev/fuse 每次 read 正好一个请求；但为了在测试通道
         * （socketpair 可能把多个请求合并）下也正确，这里按 len 逐条处理。 */
        while (off + sizeof(struct fuse_in_header) <= (size_t)n) {
            struct fuse_in_header *ih = (struct fuse_in_header *)(buf + off);
            size_t msglen = ih->len;

            if (msglen < sizeof(*ih) || off + msglen > (size_t)n) {
                LOGE("请求长度异常 len=%zu off=%zu total=%zd", msglen, off, n);
                reply_err(ih->unique, EINVAL);
                break;
            }
            /* 拷贝请求入队，工作线程并发处理 */
            {
                fuse_req *r = (fuse_req *)malloc(sizeof(fuse_req));
                char *copy = NULL;
                int queued = -1;
                int nomem = 0;
                if (r) {
                    r->data = (char *)malloc(msglen);
                    if (r->data) {
                        memcpy(r->data, buf + off, msglen);
                        r->len = msglen;
                        copy = r->data;
                        /* 队列里存的是结构体值拷贝，data 的所有权交给队列 */
                        queued = qpush(r);
                    } else {
                        nomem = 1;
                    }
                    free(r);
                } else {
                    nomem = 1;
                }
                /* 之前失败就静默丢弃：内核永远等不到这条请求的回复，
                 * 发起它的进程永久挂起（还持有 inode 锁） */
                if (queued != 0) {
                    free(copy);
                    reply_err(ih->unique, nomem ? ENOMEM : ENODEV);
                }
            }
            off += msglen;
        }
    }

    g_cap_stop = 1;
    unlink(QM_CAP_FILE);
    prefetch_stop();
    pool_stop();
    free(buf);
    if (!getenv("QM_FUSE_FD"))
        umount2(cfg->mountpoint, MNT_DETACH);
    close(fd);
    return 0;
}
