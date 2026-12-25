/* quark.c - 夸克网盘 Open API 客户端
 *
 * 签名规则（与 OpenList drivers/quark_open/util.go 一致）：
 *   x-pan-tm    = 13 位毫秒时间戳
 *   x-pan-token = sha256( METHOD & PATH & tm & SignKey )
 *   req_id      = uuid4
 * 请求头：
 *   x-pan-client-id: AppID
 *   x-pan-tm / x-pan-token
 *   query: req_id, access_token
 */
#include "quark.h"
#include "cache.h"
#include "hash.h"
#include "http.h"
#include "json.h"
#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ERRNO_TOKEN_EXPIRED 11001
#define ERRNO_TOKEN_INVALID 14001

/* ------------------------------------------------------------ 目录缓存 */
typedef struct cache_ent {
    char fid[QF_FID_MAX];
    qfile_list list;
    int64_t ts;
    /* 这条内存项对应的磁盘 .idx 版本（mtime_ns + 文件大小）。
     * 独立进程刷新磁盘缓存后签名变化，主进程据此丢弃过期内存项。 */
    int64_t disk_mtime_ns;
    int64_t disk_size;
    struct cache_ent *next;
} cache_ent;

struct qcache {
    cache_ent *head;      /* 头 = 最近插入，尾 = 最旧（淘汰从尾部走） */
    int count;
    int limit;
    int ttl;
    int64_t bytes;        /* 当前占用字节数（估算），插入/替换/淘汰时维护 */
    int64_t max_bytes;    /* 字节上限，0 = 不限 */
};

static struct qcache g_cache = { NULL, 0, 256, 15, 0, 0 };
/* 多线程并发访问（FUSE 线程池）时保护 g_cache */
static pthread_mutex_t g_cache_lock = PTHREAD_MUTEX_INITIALIZER;

void qfile_free(qfile *f)
{
    free(f->thumb);
    f->thumb = NULL;
}

void qfile_list_free(qfile_list *l)
{
    int i;
    if (!l)
        return;
    for (i = 0; i < l->count; i++)
        qfile_free(&l->items[i]);
    free(l->items);
    l->items = NULL;
    l->count = l->cap = 0;
}

static qfile *qfile_list_push(qfile_list *l)
{
    if (l->count == l->cap) {
        int ncap = l->cap ? l->cap * 2 : 32;
        qfile *ni = (qfile *)realloc(l->items, sizeof(qfile) * (size_t)ncap);
        if (!ni)
            return NULL;
        l->items = ni;
        l->cap = ncap;
    }
    memset(&l->items[l->count], 0, sizeof(qfile));
    return &l->items[l->count++];
}

/* 一条内存项占用的字节数：条目数组 + 所有 thumb 字符串 + 结构体本身 */
static int64_t ent_bytes(const cache_ent *e)
{
    int64_t b = (int64_t)sizeof(cache_ent) +
                (int64_t)e->list.count * (int64_t)sizeof(qfile);
    int i;
    for (i = 0; i < e->list.count; i++) {
        if (e->list.items[i].thumb)
            b += (int64_t)strlen(e->list.items[i].thumb);
    }
    return b;
}

/* 从链表尾部（最旧）淘汰，直到条数与字节数都回到阈值以内。调用方必须持锁。 */
static void cache_trim_locked(void)
{
    while (g_cache.head) {
        int over = 0;
        cache_ent *p = g_cache.head, *prev = NULL;

        if (g_cache.limit > 0 && g_cache.count > g_cache.limit)
            over = 1;
        if (g_cache.max_bytes > 0 && g_cache.bytes > g_cache.max_bytes)
            over = 1;
        if (!over)
            break;

        while (p->next) {
            prev = p;
            p = p->next;
        }
        if (prev)
            prev->next = NULL;
        else
            g_cache.head = NULL;    /* 只剩一条也必须删，否则永远停在阈值之上 */
        g_cache.bytes -= ent_bytes(p);
        qfile_list_free(&p->list);
        free(p);
        g_cache.count--;
    }
    if (g_cache.bytes < 0)
        g_cache.bytes = 0;
}

/* 摘掉并释放**所有** fid 相同的项。调用方必须持锁，返回摘掉的条数。
 * 以前只摘第一条：并发首访同一目录会回填出多份，其余几份继续返回
 * 已删除的旧列表（内存 TTL 默认 72 小时）。 */
static int cache_drop_locked(const char *fid)
{
    cache_ent **pp = &g_cache.head;
    int dropped = 0;

    while (*pp) {
        cache_ent *e = *pp;
        if (strcmp(e->fid, fid) == 0) {
            *pp = e->next;
            g_cache.bytes -= ent_bytes(e);
            qfile_list_free(&e->list);
            free(e);
            g_cache.count--;
            dropped++;
            continue;   /* 不前进：后面可能还有同 fid 的重复项 */
        }
        pp = &e->next;
    }
    if (g_cache.bytes < 0)
        g_cache.bytes = 0;
    return dropped;
}

/* 调用方必须持锁 */
static void cache_flush_all_locked(void)
{
    cache_ent *e = g_cache.head;
    while (e) {
        cache_ent *n = e->next;
        qfile_list_free(&e->list);
        free(e);
        e = n;
    }
    g_cache.head = NULL;
    g_cache.count = 0;
    g_cache.bytes = 0;
}

static void cache_flush_all(void)
{
    pthread_mutex_lock(&g_cache_lock);
    cache_flush_all_locked();
    pthread_mutex_unlock(&g_cache_lock);
}

void quark_cache_flush(qquark *q)
{
    (void)q;
    cache_flush_all();
}

void quark_cache_config(int ttl_sec, int limit)
{
    /* 写 ttl/limit 也要持锁：别的线程正在读它们做 TTL 判定与淘汰 */
    pthread_mutex_lock(&g_cache_lock);
    g_cache.ttl = ttl_sec;
    g_cache.limit = limit;
    if (ttl_sec <= 0)
        cache_flush_all_locked();   /* 关掉缓存：已持锁，不能再走 cache_flush_all */
    else
        cache_trim_locked();        /* 上限调小时立刻淘汰到阈值以内 */
    pthread_mutex_unlock(&g_cache_lock);
}

/* 内存目录缓存字节上限（0 = 不限）；超限时从链表尾部（最旧）开始淘汰 */
void quark_cache_set_mem_limit(int64_t max_bytes)
{
    pthread_mutex_lock(&g_cache_lock);
    g_cache.max_bytes = max_bytes > 0 ? max_bytes : 0;
    cache_trim_locked();
    pthread_mutex_unlock(&g_cache_lock);
}

/* 注意：返回的指针在解锁后可能被别的线程 flush 掉。
 * 调用方（list_cached）必须在锁内把数据拷出来，不能长时间持有指针。 */
static cache_ent *cache_find_locked(const char *fid)
{
    cache_ent **pp = &g_cache.head;
    int64_t now = mono_ms();   /* 进程内时长：不受 NTP 跳变影响 */
    while (*pp) {
        cache_ent *e = *pp;
        if (strcmp(e->fid, fid) == 0) {
            if (g_cache.ttl > 0 && now - e->ts > (int64_t)g_cache.ttl * 1000) {
                /* 过期项：摘除并释放，返回 NULL 表示 miss。
                 * 以前只返回 NULL 不回收，过期条目会一直占着内存和链表。 */
                *pp = e->next;
                g_cache.bytes -= ent_bytes(e);
                qfile_list_free(&e->list);
                free(e);
                g_cache.count--;
                if (g_cache.bytes < 0)
                    g_cache.bytes = 0;
                return NULL; /* 过期，重新拉 */
            }
            return e;
        }
        pp = &e->next;
    }
    return NULL;
}

static void cache_put(const char *fid, const qfile_list *list,
                      int64_t disk_mtime_ns, int64_t disk_size)
{
    cache_ent *e = (cache_ent *)calloc(1, sizeof(cache_ent));
    int i;
    if (!e)
        return;
    snprintf(e->fid, sizeof(e->fid), "%s", fid);
    e->ts = mono_ms();
    e->disk_mtime_ns = disk_mtime_ns;
    e->disk_size = disk_size;
    for (i = 0; i < list->count; i++) {
        qfile *dst = qfile_list_push(&e->list);
        if (!dst)
            break;
        *dst = list->items[i];
        dst->thumb = list->items[i].thumb ? xstrdup(list->items[i].thumb) : NULL;
    }
    pthread_mutex_lock(&g_cache_lock);
    /* 同一 fid 已有项（并发首访同一目录时多个线程都会回填）：
     * 先把旧项全部摘掉释放，再头插新项——保证一个 fid 只有一份，
     * 同时保持"最近插入在最前、淘汰从尾部走"的顺序。
     * 直接头插会留下第二份，quark_cache_invalidate 只摘第一条，
     * 其余几份会继续返回已经失效的旧列表。 */
    cache_drop_locked(fid);
    e->next = g_cache.head;
    g_cache.head = e;
    g_cache.count++;
    g_cache.bytes += ent_bytes(e);
    /* 条数上限与字节上限都在锁内淘汰到阈值以下 */
    cache_trim_locked();
    pthread_mutex_unlock(&g_cache_lock);
}

static void cache_invalidate(const char *fid)
{
    pthread_mutex_lock(&g_cache_lock);
    cache_drop_locked(fid);   /* 删除**所有**同 fid 的项，不只第一条 */
    pthread_mutex_unlock(&g_cache_lock);
}

/* 在内存缓存里反查某个 fid 属于哪个父目录（找到返回 1）。调用方必须持锁。 */
static int cache_find_parent_locked(const char *fid, char *out, size_t cap)
{
    cache_ent *e;

    if (!fid || !*fid || !out || !cap)
        return 0;
    for (e = g_cache.head; e; e = e->next) {
        int i;
        for (i = 0; i < e->list.count; i++) {
            if (strcmp(e->list.items[i].fid, fid) == 0) {
                const char *pf = e->list.items[i].parent_fid;
                snprintf(out, cap, "%s", (pf && *pf) ? pf : e->fid);
                return 1;
            }
        }
    }
    return 0;
}

/* 写操作（rename/move/delete）后只失效受影响的父目录：内存 + 磁盘一起失效，
 * 不再清空整个内存缓存（大目录树重建一次要打很多 API）。
 * extra_parent 是调用方已知的第二个父目录（move 的目标目录）。
 * 内存缓存里反查不到父目录时返回 0，由调用方决定是否退回全量清空。 */
static int invalidate_parents_of(const char *fid, const char *extra_parent)
{
    char pfid[QF_FID_MAX];
    int found = 0;

    pfid[0] = '\0';
    if (fid && *fid) {
        pthread_mutex_lock(&g_cache_lock);
        found = cache_find_parent_locked(fid, pfid, sizeof(pfid));
        pthread_mutex_unlock(&g_cache_lock);
    }
    if (found && pfid[0]) {
        cache_dir_invalidate(pfid);   /* 内部 unlink .idx + quark_cache_invalidate */
        cache_invalidate(pfid);       /* 缓存未启用时上面会提前返回，这里兜底 */
    }
    if (extra_parent && *extra_parent) {
        cache_dir_invalidate(extra_parent);
        cache_invalidate(extra_parent);
    }
    return found;
}

/* 公开的失效接口：写操作完成后清除父目录的内存缓存 */
void quark_cache_invalidate(const char *parent_fid)
{
    cache_invalidate(parent_fid && *parent_fid ? parent_fid : "0");
}

/* 磁盘目录缓存刷新后，用新列表整体替换内存缓存。
 * 必须整体替换而不是失效——失效后若此时有并发 LOOKUP 命中旧内存项，
 * 会取到已经被磁盘删掉的文件。 */
void quark_cache_replace(const char *fid, const qfile_list *list)
{
    int64_t dm = 0, ds = 0;

    if (!fid)
        fid = "0";
    cache_invalidate(fid);
    if (list) {
        /* 磁盘文件刚写完，记录它的签名；之后独立进程再改写就能被识别 */
        if (cache_dir_signature(fid, &dm, &ds) != 0) {
            dm = 0;
            ds = 0;
        }
        cache_put(fid, list, dm, ds);
    }
}

/* 磁盘目录缓存全量失效后，同步清空内存缓存 */
void quark_cache_flush_all(void)
{
    cache_flush_all();
}

/* 写入成功后乐观更新内存目录缓存：父目录缓存存在时，直接按名字插入/替换
 * 条目，不必再回查整个列表；父目录没有缓存时什么都不做（下次访问会拉取）。
 * 避免用不完整的列表覆盖缓存。 */
void quark_cache_upsert(const char *parent_fid, const qfile *f)
{
    cache_ent *e;
    int i, found = 0;

    if (!f || !f->name[0])
        return;
    if (!parent_fid || !*parent_fid)
        parent_fid = "0";

    pthread_mutex_lock(&g_cache_lock);
    /* 父目录项已过期时 cache_find_locked 会把它摘除并释放，
     * 这里拿到 NULL 就按"父目录没有缓存则什么都不做"处理，
     * 绝不用不完整列表覆盖缓存。 */
    e = cache_find_locked(parent_fid);
    if (e) {
        for (i = 0; i < e->list.count; i++) {
            if (strcmp(e->list.items[i].name, f->name) == 0) {
                char *old_thumb = e->list.items[i].thumb;
                e->list.items[i] = *f;
                e->list.items[i].thumb = old_thumb;
                found = 1;
                break;
            }
        }
        if (!found) {
            qfile *dst = qfile_list_push(&e->list);
            if (dst) {
                *dst = *f;
                dst->thumb = NULL;
                g_cache.bytes += (int64_t)sizeof(qfile);   /* 新条目计入字节统计 */
            }
        }
        cache_trim_locked();   /* 字节超限时从尾部淘汰；之后不再使用 e */
    }
    pthread_mutex_unlock(&g_cache_lock);
}

/* ------------------------------------------------------------ 生命周期 */
qquark *quark_new(void)
{
    qquark *q = (qquark *)calloc(1, sizeof(qquark));
    if (!q)
        return NULL;
    snprintf(q->api_url, sizeof(q->api_url), "https://open-api-drive.quark.cn");
    snprintf(q->online_api_url, sizeof(q->online_api_url),
             "https://api.oplist.org/quarkyun/renewapi");
    snprintf(q->user_agent, sizeof(q->user_agent),
             "go-resty/3.0.0-beta.1 (https://resty.dev)");
    q->use_online_api = 1;
    q->timeout = 30;
    return q;
}

void quark_free(qquark *q)
{
    free(q);
}

/* ------------------------------------------------------------ 签名 */
static void gen_sign(const char *method, const char *path, const char *sign_key,
                     char tm_out[16], char token_out[65], char reqid_out[40])
{
    char raw[1024];
    char hex[65];
    unsigned char rnd[16];
    FILE *fp;
    int i;

    snprintf(tm_out, 16, "%lld", (long long)now_ms());
    snprintf(raw, sizeof(raw), "%s&%s&%s&%s", method, path, tm_out, sign_key ? sign_key : "");
    sha256_hex(raw, strlen(raw), hex);
    snprintf(token_out, 65, "%s", hex);

    /* uuid4 */
    fp = fopen("/dev/urandom", "rb");
    if (fp) {
        if (fread(rnd, 1, sizeof(rnd), fp) != sizeof(rnd))
            memset(rnd, 0x5a, sizeof(rnd));
        fclose(fp);
    } else {
        for (i = 0; i < 16; i++)
            rnd[i] = (unsigned char)(now_ms() >> ((i % 8) * 8));
    }
    rnd[6] = (unsigned char)((rnd[6] & 0x0F) | 0x40);
    rnd[8] = (unsigned char)((rnd[8] & 0x3F) | 0x80);
    snprintf(reqid_out, 40,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7],
             rnd[8], rnd[9], rnd[10], rnd[11], rnd[12], rnd[13], rnd[14], rnd[15]);
}

/* ------------------------------------------------------------ token 锁 */
/* g_fs.q 被 16 个 FUSE 线程 + 预读线程 + 缓存轮询线程共享：
 * quark_refresh_token 写 access_token/sign_key/app_id/refresh_token，
 * raw_request / quark_download_link 同时在读它们——不加锁就是数据竞争
 * （读到半截 token → 签名错、鉴权失败）。
 * 静态锁而不往 qquark 结构体里加字段，避免破坏 ABI。 */
static pthread_mutex_t g_token_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_token_cond = PTHREAD_COND_INITIALIZER;
/* single-flight：同一时刻只允许一个线程真正去换 token，其余线程等它完成 */
static int g_token_refreshing = 0;

/* 单次请求（不处理 token 过期）；返回 0 表示 HTTP 层成功，body 里可能仍是业务错误 */
static int raw_request(qquark *q, const char *method, const char *path, const char *body,
                       char **out_body, int *out_errno, char *out_info, size_t info_cap,
                       char *err, size_t errcap)
{
    char tm[16], token[65], reqid[40];
    char headers[1024];
    char *url;
    char *esc_reqid;
    http_resp resp;
    http_opts opt;
    jval *jv;
    char jerr[128];
    /* 锁内拷快照（大小与 qquark 字段一致），解锁后再用，避免与刷新线程竞争 */
    char at_buf[1024], sk_buf[256], aid_buf[128], ua_buf[160];
    int timeout_sec;
    int parse_failed = 0, empty_body = 0;

    pthread_mutex_lock(&g_token_lock);
    snprintf(at_buf, sizeof(at_buf), "%s", q->access_token);
    snprintf(sk_buf, sizeof(sk_buf), "%s", q->sign_key);
    snprintf(aid_buf, sizeof(aid_buf), "%s", q->app_id);
    snprintf(ua_buf, sizeof(ua_buf), "%s", q->user_agent);
    timeout_sec = q->timeout;
    pthread_mutex_unlock(&g_token_lock);

    gen_sign(method, path, sk_buf, tm, token, reqid);
    esc_reqid = url_encode(reqid, 0);
    url = str_printf("%s%s?req_id=%s&access_token=%s", q->api_url, path,
                     esc_reqid ? esc_reqid : "", at_buf);
    free(esc_reqid);
    if (!url) {
        snprintf(err, errcap, "oom");
        return -1;
    }

    snprintf(headers, sizeof(headers),
             "Accept: application/json, text/plain, */*\r\n"
             "User-Agent: %s\r\n"
             "Content-Type: application/json\r\n"
             "x-pan-tm: %s\r\n"
             "x-pan-token: %s\r\n"
             "x-pan-client-id: %s",
             ua_buf, tm, token, aid_buf);

    memset(&opt, 0, sizeof(opt));
    opt.follow = 1;
    opt.timeout_sec = timeout_sec;
    opt.extra_headers = headers;

    if (http_request(method, url, body, body ? strlen(body) : 0, &opt, &resp, err, errcap) != 0) {
        free(url);
        return -1;
    }
    free(url);

    if (out_errno)
        *out_errno = 0;
    if (out_info && info_cap)
        out_info[0] = '\0';

    if (resp.body && resp.len > 0) {
        jv = json_parse(resp.body, resp.len, jerr, sizeof(jerr));
        if (!jv) {
            LOGD("json parse failed (%s) status=%ld body=%.200s", jerr, resp.status, resp.body);
            parse_failed = 1;
            if (out_body)
                *out_body = xstrdup(resp.body);
        } else {
            long long status = json_int(json_get(jv, "status"), 0);
            long long errno_v = json_int(json_get(jv, "errno"), 0);
            const char *info = json_str(json_get(jv, "error_info"));
            if (out_errno)
                *out_errno = (int)errno_v;
            if (out_info && info_cap)
                snprintf(out_info, info_cap, "%s", info);
            if (out_body)
                *out_body = xstrdup(resp.body);
            if (status >= 400 && out_errno && *out_errno == 0)
                *out_errno = (int)status;
            json_free(jv);
        }
    } else {
        empty_body = 1;
    }

    /* HTTP 状态码兜底：网关/CDN 返回 429/502/503 且 body 是 HTML 时 json_parse 失败，
     * 以前 *out_errno 保持 0，quark_request 直接当成功返回，调用方解析失败就报错，
     * 下面退避重试的承诺永远不生效。这里把状态码带出去，让 is_retryable_errno
     * （429/5xx）真正生效；成功（2xx 且能解析）仍然返回 0。 */
    if (out_errno) {
        if (resp.status >= 400) {
            /* token 相关业务码优先保留，否则自动刷新逻辑会失效 */
            if (*out_errno != ERRNO_TOKEN_EXPIRED && *out_errno != ERRNO_TOKEN_INVALID)
                *out_errno = (int)resp.status;
        } else if ((parse_failed || empty_body) && *out_errno == 0) {
            *out_errno = 502;   /* 2xx 但没有可解析的 JSON：按网关错误处理 */
        }
    }
    if (parse_failed || empty_body || resp.status >= 400) {
        if (out_info && info_cap && !out_info[0])
            snprintf(out_info, info_cap, "http %ld", resp.status);
        if (err && errcap)
            snprintf(err, errcap, "http %ld", resp.status);
    }
    http_resp_free(&resp);
    return 0;
}

/* ---- 限流/临时错误退避 ----
 * 夸克 API 在高并发列目录（Jellyfin 扫描）时会返回 errno=429 限流，
 * 之前直接失败，FUSE 回 EIO，Jellyfin 就会把读不到的条目当成已删除
 * 从媒体库移除。这里对 429/5xx 及 HTTP 层临时错误做指数退避重试，
 * 并在全局记录一个冷却截止时间，让并发线程一起放缓，避免重试风暴。 */
static pthread_mutex_t g_retry_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_cooldown_until = 0;   /* ms，所有线程共享的退避截止时间 */

static int is_retryable_errno(int e)
{
    return e == 429 || (e >= 500 && e < 600) || e == 503 || e == 504;
}

static void retry_cooldown(int64_t ms)
{
    int64_t until = now_ms() + ms;
    pthread_mutex_lock(&g_retry_lock);
    if (until > g_cooldown_until)
        g_cooldown_until = until;
    pthread_mutex_unlock(&g_retry_lock);
}

static void retry_wait_cooldown(void)
{
    int64_t wait;
    for (;;) {
        pthread_mutex_lock(&g_retry_lock);
        wait = g_cooldown_until - now_ms();
        pthread_mutex_unlock(&g_retry_lock);
        if (wait <= 0)
            break;
        if (wait > 2000)
            wait = 2000;
        sleep_ms((int)wait);
    }
}

/* token 刷新 single-flight：只有第一个发现过期的线程真正去换 token，
 * 其余线程 pthread_cond_wait 等它完成后直接复用新 token，
 * 避免 16 个 FUSE 线程同时打在线换 token 接口把 refresh_token 换废。
 * 网络请求在锁外进行（quark_refresh_token 内部只在读写 q 字段时加锁）。 */
static int token_refresh_once(qquark *q, char *err, size_t errcap)
{
    char before[1024];
    int rc;

    pthread_mutex_lock(&g_token_lock);
    snprintf(before, sizeof(before), "%s", q->access_token);
    for (;;) {
        if (!g_token_refreshing)
            break;
        /* 别的线程正在刷新：等它完成再比较 token 是否已经换新 */
        pthread_cond_wait(&g_token_cond, &g_token_lock);
        if (strcmp(before, q->access_token) != 0) {
            /* 等待期间 token 已换新：直接复用，不再重复刷新 */
            pthread_mutex_unlock(&g_token_lock);
            return 0;
        }
        /* 唤醒但 token 没变（对方刷新失败）：自己再试一次 */
    }
    g_token_refreshing = 1;
    pthread_mutex_unlock(&g_token_lock);

    rc = quark_refresh_token(q, err, errcap);

    /* 无论成败都要唤醒等待者 */
    pthread_mutex_lock(&g_token_lock);
    g_token_refreshing = 0;
    pthread_cond_broadcast(&g_token_cond);
    pthread_mutex_unlock(&g_token_lock);
    return rc;
}

/* 带 token 自动续期 + 限流退避重试的请求；成功返回 0，body 为 malloc 字符串 */
static int quark_request(qquark *q, const char *method, const char *path, const char *body,
                         char **out_body, char *err, size_t errcap)
{
    int errno_v = 0;
    char info[512];
    int attempt;
    int token_retried = 0;
    int retry_count = 0;
    const int max_retries = 4;     /* 429/5xx/临时网络错误最多重试 4 次 */
    int64_t backoff_ms = 800;      /* 初始退避 0.8s，逐次翻倍，封顶 8s */

    for (attempt = 0; attempt < 2 + max_retries; attempt++) {
        int r;

        retry_wait_cooldown();     /* 别的线程刚被限流，先一起等冷却 */

        r = raw_request(q, method, path, body, out_body, &errno_v, info, sizeof(info),
                        err, errcap);
        if (r != 0) {
            /* HTTP 层错误（curl 超时/连接失败等）：重试 */
            if (retry_count < max_retries) {
                retry_count++;
                LOGW("请求 %s %s 临时失败，%lldms 后重试 (%d/%d): %s",
                     method, path, (long long)backoff_ms, retry_count, max_retries,
                     err && *err ? err : "http error");
                sleep_ms((int)backoff_ms);
                if (backoff_ms < 8000)
                    backoff_ms *= 2;
                if (backoff_ms > 8000)
                    backoff_ms = 8000;
                continue;
            }
            return -1;
        }

        if (errno_v == 0)
            return 0;

        /* token 过期/无效：刷新后重试一次 */
        if (errno_v == ERRNO_TOKEN_EXPIRED ||
            (errno_v == ERRNO_TOKEN_INVALID && strstr(info, "access_token"))) {
            if (!token_retried) {
                token_retried = 1;
                LOGI("access_token 过期，自动刷新");
                free(*out_body);
                *out_body = NULL;
                if (token_refresh_once(q, err, errcap) != 0)
                    return -1;
                continue;
            }
        }

        /* 429 限流 / 5xx：指数退避重试，并设置全局冷却让并发线程一起等待 */
        if (is_retryable_errno(errno_v) && retry_count < max_retries) {
            retry_count++;
            retry_cooldown(backoff_ms);
            LOGW("请求 %s %s 返回 errno=%d，%lldms 后重试 (%d/%d)",
                 method, path, errno_v, (long long)backoff_ms, retry_count, max_retries);
            free(*out_body);
            *out_body = NULL;
            sleep_ms((int)backoff_ms);
            if (backoff_ms < 8000)
                backoff_ms *= 2;
            if (backoff_ms > 8000)
                backoff_ms = 8000;
            continue;
        }

        snprintf(err, errcap, "errno=%d %s", errno_v, info);
        free(*out_body);
        *out_body = NULL;
        return -1;
    }
    snprintf(err, errcap, "请求重试次数耗尽");
    return -1;
}

/* ------------------------------------------------------------ token */
int quark_refresh_token(qquark *q, char *err, size_t errcap)
{
    http_resp resp;
    char *url;
    char *esc;
    jval *jv;
    char jerr[128];
    char rt_buf[512];
    char url_buf[256];
    int use_online;

    /* 读快照（refresh_token 可能正被并发写） */
    pthread_mutex_lock(&g_token_lock);
    snprintf(rt_buf, sizeof(rt_buf), "%s", q->refresh_token);
    snprintf(url_buf, sizeof(url_buf), "%s", q->online_api_url);
    use_online = q->use_online_api;
    pthread_mutex_unlock(&g_token_lock);

    if (!use_online || !url_buf[0]) {
        snprintf(err, errcap, "本地刷新未实现，请开启在线换 token 并填 api_url_address");
        return -1;
    }
    esc = url_encode(rt_buf, 0);
    url = str_printf("%s?refresh_ui=%s&server_use=true&driver_txt=quarkyun_oa",
                     url_buf, esc ? esc : "");
    free(esc);
    if (!url) {
        snprintf(err, errcap, "oom");
        return -1;
    }
    if (http_get(url, NULL, &resp, err, errcap) != 0) {
        free(url);
        return -1;
    }
    free(url);
    jv = json_parse(resp.body ? resp.body : "", resp.len, jerr, sizeof(jerr));
    http_resp_free(&resp);
    if (!jv) {
        snprintf(err, errcap, "换 token 响应解析失败: %s", jerr);
        return -1;
    }
    {
        const char *rt = json_str(json_get(jv, "refresh_token"));
        const char *at = json_str(json_get(jv, "access_token"));
        const char *aid = json_str(json_get(jv, "app_id"));
        const char *sk = json_str(json_get(jv, "sign_key"));
        const char *msg = json_str(json_get(jv, "text"));
        char app_id[128];
        char sign_key[256];

        if (!*rt || !*at) {
            snprintf(err, errcap, "换 token 失败: %s", *msg ? msg : "empty token");
            json_free(jv);
            return -1;
        }
        /* 写回 q 字段时持锁；网络请求已经在锁外做完了 */
        pthread_mutex_lock(&g_token_lock);
        snprintf(q->refresh_token, sizeof(q->refresh_token), "%s", rt);
        snprintf(q->access_token, sizeof(q->access_token), "%s", at);
        if (*aid)
            snprintf(q->app_id, sizeof(q->app_id), "%s", aid);
        if (*sk)
            snprintf(q->sign_key, sizeof(q->sign_key), "%s", sk);
        snprintf(app_id, sizeof(app_id), "%s", q->app_id);
        snprintf(sign_key, sizeof(sign_key), "%s", q->sign_key);
        pthread_mutex_unlock(&g_token_lock);

        json_free(jv);
        cache_flush_all();
        LOGI("token 已刷新，app_id=%s sign_key=%s",
             app_id[0] ? "set" : "empty", sign_key[0] ? "set" : "empty");
        return 0;
    }
}

int quark_init(qquark *q, char *err, size_t errcap)
{
    /* quark_new() 失败（calloc 返回 NULL）时调用方可能仍然进来，防御性挡一下 */
    if (!q) {
        snprintf(err, errcap, "quark 句柄为空（quark_new 失败）");
        return -1;
    }
    if (!q->refresh_token[0]) {
        snprintf(err, errcap, "缺少 refresh_token");
        return -1;
    }
    if (!q->app_id[0] || !q->sign_key[0]) {
        snprintf(err, errcap, "缺少 app_id / sign_key");
        return -1;
    }
    if (!q->access_token[0]) {
        if (quark_refresh_token(q, err, errcap) != 0)
            return -1;
    }
    return quark_user_info(q, err, errcap);
}

int quark_user_info(qquark *q, char *err, size_t errcap)
{
    char *body = NULL;
    jval *jv;
    char jerr[128];
    const char *uid;

    if (quark_request(q, "GET", "/open/v1/user/info", NULL, &body, err, errcap) != 0)
        return -1;
    jv = json_parse(body ? body : "", body ? strlen(body) : 0, jerr, sizeof(jerr));
    free(body);
    if (!jv) {
        snprintf(err, errcap, "user/info 解析失败: %s", jerr);
        return -1;
    }
    uid = json_str(json_get(json_get(jv, "data"), "user_id"));
    if (!*uid) {
        snprintf(err, errcap, "failed to get user ID");
        json_free(jv);
        return -1;
    }
    /* 上传路径会并发读 user_id，写回时持同一把锁 */
    pthread_mutex_lock(&g_token_lock);
    snprintf(q->user_id, sizeof(q->user_id), "%s", uid);
    pthread_mutex_unlock(&g_token_lock);
    LOGI("登录用户 user_id=%s", uid);
    json_free(jv);
    return 0;
}

/* 容量字段容忍 number / 字符串两种形态（实测是 number，文档里也出现过字符串） */
static int64_t json_bytes(const jval *v)
{
    if (!v)
        return 0;
    if (v->t == JNUM)
        return (int64_t)v->u.n;
    if (v->t == JSTR && v->u.s)
        return (int64_t)strtoll(v->u.s, NULL, 10);
    return 0;
}

/* 网盘容量：GET /open/v1/user/get_vip_info
 * 返回 data.used / data.capacity（字节），供 statfs 展示真实容量。 */
int quark_capacity(qquark *q, qcapacity *out, char *err, size_t errcap)
{
    char *body = NULL;
    jval *jv;
    char jerr[128];
    const jval *data;

    if (!q || !out) {
        snprintf(err, errcap, "容量查询参数为空");
        return -1;
    }
    memset(out, 0, sizeof(*out));

    if (quark_request(q, "GET", "/open/v1/user/get_vip_info", NULL, &body, err, errcap) != 0)
        return -1;

    jv = json_parse(body ? body : "", body ? strlen(body) : 0, jerr, sizeof(jerr));
    free(body);
    if (!jv) {
        snprintf(err, errcap, "get_vip_info 解析失败: %s", jerr);
        return -1;
    }

    data = json_get(jv, "data");
    out->used = json_bytes(json_get(data, "used"));
    out->capacity = json_bytes(json_get(data, "capacity"));
    out->expires_in = json_bytes(json_get(data, "expires_in"));
    snprintf(out->vip_type, sizeof(out->vip_type), "%s",
             json_str(json_get(data, "vip_type")));
    json_free(jv);

    if (out->capacity <= 0) {
        snprintf(err, errcap, "get_vip_info 未返回容量");
        return -1;
    }
    if (out->used < 0)
        out->used = 0;
    if (out->used > out->capacity)
        out->used = out->capacity;
    return 0;
}

/* ------------------------------------------------------------ 目录列表 */
static int parse_file_list(const char *body, qfile_list *list, int *last_page,
                           char *next_cursor, size_t cursor_cap, char *err, size_t errcap)
{
    jval *jv;
    char jerr[128];
    const jval *data, *fl;
    int i, n;

    jv = json_parse(body ? body : "", body ? strlen(body) : 0, jerr, sizeof(jerr));
    if (!jv) {
        snprintf(err, errcap, "file/list 解析失败: %s", jerr);
        return -1;
    }
    data = json_get(jv, "data");
    fl = json_get(data, "file_list");
    n = json_len(fl);
    for (i = 0; i < n; i++) {
        const jval *f = json_at(fl, i);
        qfile *dst = qfile_list_push(list);
        const char *ft, *thumb;
        if (!dst)
            break;
        snprintf(dst->fid, sizeof(dst->fid), "%s", json_str(json_get(f, "fid")));
        snprintf(dst->parent_fid, sizeof(dst->parent_fid), "%s", json_str(json_get(f, "parent_fid")));
        snprintf(dst->name, sizeof(dst->name), "%s", json_str(json_get(f, "filename")));
        dst->size = (int64_t)json_num(json_get(f, "size"), 0);
        ft = json_str(json_get(f, "file_type"));
        dst->is_dir = (strcmp(ft, "0") == 0);
        dst->updated_at = (int64_t)json_num(json_get(f, "updated_at"), 0);
        dst->created_at = (int64_t)json_num(json_get(f, "created_at"), 0);
        thumb = json_str(json_get(f, "thumbnail_url"));
        dst->thumb = *thumb ? xstrdup(thumb) : NULL;
    }
    if (last_page)
        *last_page = json_bool(json_get(data, "last_page"), 1);
    if (next_cursor && cursor_cap) {
        const jval *cur = json_get(data, "next_query_cursor");
        const char *tok = json_str(json_get(cur, "token"));
        const char *ver = json_str(json_get(cur, "version"));
        next_cursor[0] = '\0';
        if (*tok) {
            jsb b;
            int w;
            jsb_init(&b);
            jsb_obj_open(&b);
            jsb_key(&b, "version");
            jsb_str(&b, *ver ? ver : "v1");
            jsb_key(&b, "token");
            jsb_str(&b, tok);
            jsb_obj_close(&b);
            w = snprintf(next_cursor, cursor_cap, "%s", jsb_cstr(&b));
            jsb_free(&b);
            if (w < 0 || (size_t)w >= cursor_cap) {
                /* 被静默截断的 cursor 拿去做下一页查询会一直停在同一页，
                 * 这里按错误处理，不再闷头空转 200 轮 */
                snprintf(err, errcap, "cursor 过长");
                json_free(jv);
                return -1;
            }
        }
    }
    json_free(jv);
    return 0;
}

/* 分页去重：按 fid 的开放寻址哈希集合，槽里存的是 list 下标
 * （list 扩容时 items 指针会变，存下标比存指针安全）。 */
typedef struct {
    int *slot;      /* -1 = 空槽 */
    int cap;        /* 2 的幂 */
    int used;
} fid_set;

static unsigned long fid_hash(const char *s)
{
    unsigned long h = 1469598103934665603UL; /* FNV-1a */
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211UL;
    }
    return h;
}

static int fid_set_init(fid_set *s, int cap)
{
    int i;
    s->cap = 64;
    while (s->cap < cap)
        s->cap <<= 1;
    s->slot = (int *)malloc(sizeof(int) * (size_t)s->cap);
    if (!s->slot) {
        s->cap = 0;
        s->used = 0;
        return -1;
    }
    for (i = 0; i < s->cap; i++)
        s->slot[i] = -1;
    s->used = 0;
    return 0;
}

static void fid_set_free(fid_set *s)
{
    free(s->slot);
    s->slot = NULL;
    s->cap = 0;
    s->used = 0;
}

/* fid 是否已经登记过（list 里已有的项都登记过） */
static int fid_set_has(const fid_set *s, const qfile_list *l, const char *fid)
{
    unsigned long h;
    int i;
    if (!s->slot || s->cap <= 0)
        return 0;
    h = fid_hash(fid);
    for (i = 0; i < s->cap; i++) {
        int k = (int)((h + (unsigned long)i) & (unsigned long)(s->cap - 1));
        int idx = s->slot[k];
        if (idx < 0)
            return 0;
        if (idx < l->count && strcmp(l->items[idx].fid, fid) == 0)
            return 1;
    }
    return 0;
}

static int fid_set_insert(fid_set *s, const qfile_list *l, int idx)
{
    unsigned long h;
    int i;
    if (!s->slot || s->cap <= 0 || idx < 0 || idx >= l->count)
        return -1;
    h = fid_hash(l->items[idx].fid);
    for (i = 0; i < s->cap; i++) {
        int k = (int)((h + (unsigned long)i) & (unsigned long)(s->cap - 1));
        if (s->slot[k] < 0) {
            s->slot[k] = idx;
            s->used++;
            return 0;
        }
        if (s->slot[k] == idx)
            return 0;   /* 幂等 */
    }
    return -1;
}

/* 登记 list 的第 idx 项；装载率超过一半时按当前 list 整体重建 */
static int fid_set_add(fid_set *s, const qfile_list *l, int idx)
{
    if (!s->slot || (s->used + 1) * 2 > s->cap) {
        fid_set ns;
        int k;
        if (fid_set_init(&ns, s->cap ? s->cap * 2 : 64) != 0)
            return -1;
        for (k = 0; k < l->count; k++) {
            if (k == idx)
                continue;   /* 下面单独插入 */
            if (fid_set_insert(&ns, l, k) != 0) {
                fid_set_free(&ns);
                return -1;
            }
        }
        fid_set_free(s);
        *s = ns;
    }
    return fid_set_insert(s, l, idx);
}

int quark_list(qquark *q, const char *parent_fid, qfile_list *list, char *err, size_t errcap)
{
    char cursor[1024];
    char prev_cursor[1024];
    int last_page = 0;
    int round = 0;
    int idle_rounds = 0;   /* 连续多少轮没有新增条目 */
    fid_set seen;

    (void)q;
    memset(list, 0, sizeof(*list));
    cursor[0] = '\0';
    prev_cursor[0] = '\0';
    if (fid_set_init(&seen, 64) != 0) {
        snprintf(err, errcap, "oom");
        return -1;
    }

    do {
        jsb b;
        char *body = NULL;
        qfile_list page;
        int i;
        int added = 0;
        int page_n;

        snprintf(prev_cursor, sizeof(prev_cursor), "%s", cursor);
        jsb_init(&b);
        jsb_obj_open(&b);
        jsb_key(&b, "parent_fid");
        jsb_str(&b, parent_fid && *parent_fid ? parent_fid : "0");
        jsb_key(&b, "size");
        jsb_int(&b, 100);
        jsb_key(&b, "sort");
        jsb_str(&b, "file_name:asc");
        if (cursor[0]) {
            jval *cur;
            char jerr[64];
            cur = json_parse(cursor, strlen(cursor), jerr, sizeof(jerr));
            if (cur) {
                jsb_key(&b, "query_cursor");
                jsb_raw(&b, cursor);
                json_free(cur);
            }
        }
        jsb_obj_close(&b);

        if (quark_request(q, "POST", "/open/v1/file/list", jsb_cstr(&b), &body, err, errcap) != 0) {
            jsb_free(&b);
            fid_set_free(&seen);
            qfile_list_free(list);   /* 失败路径：list 保持清空（调用方依赖） */
            return -1;
        }
        jsb_free(&b);

        memset(&page, 0, sizeof(page));
        if (parse_file_list(body, &page, &last_page, cursor, sizeof(cursor), err, errcap) != 0) {
            free(body);
            qfile_list_free(&page);  /* 解析中途失败时 page 可能已填了一部分 */
            fid_set_free(&seen);
            qfile_list_free(list);
            return -1;
        }
        free(body);

        /* 追加前按 fid 去重：服务端分页重复/回退时不再产生重复条目，
         * 首次出现的顺序保持不变 */
        for (i = 0; i < page.count; i++) {
            qfile *dst;
            if (page.items[i].fid[0] && fid_set_has(&seen, list, page.items[i].fid))
                continue;
            dst = qfile_list_push(list);
            if (!dst)
                break;
            *dst = page.items[i];
            page.items[i].thumb = NULL; /* 转移所有权 */
            if (list->items[list->count - 1].fid[0])
                fid_set_add(&seen, list, list->count - 1);
            added++;
        }
        page_n = page.count;
        qfile_list_free(&page);
        round++;

        /* 无进展就停，不再空转 200 轮：
         *  - 本页没有任何条目（立刻停）；
         *  - 连续两轮都没有新增条目（全是重复 fid）；
         *  - 新 cursor 与本轮用的 cursor 相同（见下面的 while 条件）。 */
        if (page_n == 0)
            break;
        if (added == 0)
            idle_rounds++;
        else
            idle_rounds = 0;
    } while (!last_page && cursor[0] && round < 200 &&
             idle_rounds < 2 && strcmp(cursor, prev_cursor) != 0);

    fid_set_free(&seen);
    return 0;
}

/* ------------------------------------------------------------ 查找 / 解析 */
/* 目录缓存三级读取：内存 → 磁盘 → API。
 *
 * 之前 READDIR 只读磁盘 .idx、LOOKUP 只读内存，两套缓存割裂：
 * 扫描时 READDIR 命中磁盘但仍要读文件解析，LOOKUP 又要单独打 API。
 * 现在统一走这里：内存 miss 时先查磁盘缓存，命中就回填内存，
 * 两级都 miss 才打 API。大内存机器把 dir_cache_size 调大后，
 * 绝大多数目录访问都直接在内存命中，无需任何磁盘 I/O 或 API 调用。 */
static int list_cached(qquark *q, const char *fid, qfile_list *out, char *err, size_t errcap)
{
    int hit = 0;
    int stale = 0;
    int i;
    int64_t snap_mtime = 0, snap_size = 0;   /* 锁内取的磁盘签名快照 */

    memset(out, 0, sizeof(*out));

    /* 第一级：内存缓存。锁内只做内存拷贝和签名快照，
     * cache_dir_signature 是一次 stat，放到锁外做，避免持锁做磁盘 I/O
     * （16 个 FUSE 线程同时列目录时会把整棵缓存链表堵住）。 */
    pthread_mutex_lock(&g_cache_lock);
    {
        cache_ent *e = cache_find_locked(fid);
        if (e) {
            snap_mtime = e->disk_mtime_ns;
            snap_size = e->disk_size;
            for (i = 0; i < e->list.count; i++) {
                qfile *dst = qfile_list_push(out);
                if (!dst)
                    break;
                *dst = e->list.items[i];
                dst->thumb = e->list.items[i].thumb ? xstrdup(e->list.items[i].thumb) : NULL;
            }
            hit = 1;
        }
    }
    pthread_mutex_unlock(&g_cache_lock);

    if (hit) {
        /* 解锁后再 stat 比较：磁盘缓存被独立进程（cacherefresh/refreshlayers）
         * 重写时内存项已过期，放弃命中、下面从磁盘重载。
         * 文件暂时不存在（全盘重建先清空目录）时保留内存项，
         * 避免重建期间访问退化成直接打 API——这一条语义保持不变。 */
        int64_t dm = 0, ds = 0;
        int have_disk = (cache_dir_signature(fid, &dm, &ds) == 0);

        if (have_disk && snap_size > 0 && (dm != snap_mtime || ds != snap_size)) {
            LOGD("内存目录缓存过期: fid=%s（磁盘已更新），改为重载", fid);
            qfile_list_free(out);
            memset(out, 0, sizeof(*out));
            hit = 0;
            stale = 1;
        } else if (have_disk && snap_size == 0) {
            /* 该项是 API 拉取后写入内存的，磁盘文件随后落盘：补记签名 */
            pthread_mutex_lock(&g_cache_lock);
            {
                cache_ent *e2 = cache_find_locked(fid);
                if (e2 && e2->disk_size == 0) {
                    e2->disk_mtime_ns = dm;
                    e2->disk_size = ds;
                }
            }
            pthread_mutex_unlock(&g_cache_lock);
        }
    }
    if (stale)
        cache_invalidate(fid);   /* 丢掉过期内存项，避免与新回填项重复 */
    if (hit)
        return 0;

    /* 第二级：磁盘目录缓存（.idx）。命中后回填内存，后续访问零磁盘 I/O。 */
    {
        int64_t dm = 0, ds = 0;
        if (cache_dir_get_sig(fid, out, &dm, &ds) == 0 && out->count > 0) {
            cache_put(fid, out, dm, ds);   /* 回填内存，记录磁盘版本 */
            return 0;
        }
    }
    /* cache_dir_get 失败时可能已部分填充，清掉再走 API */
    qfile_list_free(out);
    memset(out, 0, sizeof(*out));

    /* 第三级：打 API */
    if (quark_list(q, fid, out, err, errcap) != 0)
        return -1;
    /* 磁盘落盘并同步内存（cache_dir_put 内部会 quark_cache_replace） */
    cache_dir_put(fid, out);
    return 0;
}

int quark_list_dir(qquark *q, const char *parent_fid, qfile_list *list, char *err, size_t errcap)
{
    return list_cached(q, parent_fid && *parent_fid ? parent_fid : "0", list, err, errcap);
}

/* 启动预热：把磁盘上已缓存的目录树加载进内存，让首次访问就是内存命中。
 * 只从磁盘缓存读，绝不打 API——缓存里没有的目录就跳过该分支。
 * 这样大内存机器重启后也能立刻享受内存级速度，无需等访问逐个回填。 */
int quark_prewarm_cache(void)
{
    typedef struct { char fid[QF_FID_MAX]; } qjob;
    qjob *q = NULL;
    int cap = 256, head = 0, tail = 0, n = 0;
    int loaded = 0;
    qfile_list l;

    q = (qjob *)calloc((size_t)cap, sizeof(qjob));
    if (!q)
        return 0;
    snprintf(q[tail++].fid, sizeof(q[0].fid), "0");
    n = 1;

    while (head < tail) {
        char fid[QF_FID_MAX];
        int i;
        snprintf(fid, sizeof(fid), "%s", q[head++].fid);

        memset(&l, 0, sizeof(l));
        /* 内存已有就跳过；否则从磁盘读并回填内存 */
        pthread_mutex_lock(&g_cache_lock);
        i = (cache_find_locked(fid) != NULL);
        pthread_mutex_unlock(&g_cache_lock);
        if (i)
            continue;

        {
            int64_t dm = 0, ds = 0;
            if (cache_dir_get_sig(fid, &l, &dm, &ds) != 0 || l.count == 0) {
                qfile_list_free(&l);
                continue;
            }
            cache_put(fid, &l, dm, ds);   /* 回填内存，记录磁盘版本 */
        }
        loaded++;

        /* 子目录入队 */
        for (i = 0; i < l.count; i++) {
            if (!l.items[i].is_dir || !l.items[i].fid[0])
                continue;
            if (tail >= cap) {
                qjob *nq = (qjob *)realloc(q, sizeof(qjob) * (size_t)(cap * 2));
                if (!nq)
                    break;
                q = nq;
                cap *= 2;
            }
            snprintf(q[tail].fid, sizeof(q[0].fid), "%s", l.items[i].fid);
            tail++;
            n++;
        }
        qfile_list_free(&l);
    }
    free(q);
    LOGI("目录缓存预热完成：从磁盘加载 %d 个目录到内存", loaded);
    return loaded;
}

int quark_find(qquark *q, const char *parent_fid, const char *name, qfile *out,
               char *err, size_t errcap)
{
    qfile_list l;
    int i, found = 0;

    memset(&l, 0, sizeof(l));
    if (list_cached(q, parent_fid && *parent_fid ? parent_fid : "0", &l, err, errcap) != 0)
        return -1;
    for (i = 0; i < l.count; i++) {
        if (strcmp(l.items[i].name, name) == 0) {
            if (out) {
                *out = l.items[i];
                l.items[i].thumb = NULL; /* 转移 thumb 所有权，避免重复释放 */
            }
            found = 1;
            break;
        }
    }
    qfile_list_free(&l);
    return found;
}

/* 建目录/上传之后立刻查，服务端列表可能有几秒延迟，这里重试 */
int quark_find_retry(qquark *q, const char *parent_fid, const char *name, qfile *out,
                     char *err, size_t errcap)
{
    int attempt;
    const char *pf = (parent_fid && *parent_fid) ? parent_fid : "0";
    for (attempt = 0; attempt < 6; attempt++) {
        int r;
        /* 前几次强制绕过缓存，拿服务端最新列表。
         * 只清内存没用：磁盘 .idx（TTL 默认 72h）会立刻命中第 0 轮写入的旧列表，
         * 6 轮重试读的是同一份脏缓存。这里内存 + 磁盘一起失效。 */
        if (attempt > 0) {
            cache_dir_invalidate(pf);   /* 内部 unlink .idx + quark_cache_invalidate */
            cache_invalidate(pf);       /* 缓存未启用时上面会提前返回，这里兜底 */
        }
        r = quark_find(q, parent_fid, name, out, err, errcap);
        if (r != 0)
            return r;
        sleep_ms(attempt == 0 ? 200 : 600);
    }
    return 0;
}

int quark_resolve(qquark *q, const char *path, qfile *out, char *err, size_t errcap)
{
    char norm[1024];
    char cur[QF_FID_MAX];
    char *save = NULL;
    char *tok;
    char *dup;
    int found = 1;

    path_norm(path, norm, sizeof(norm));
    if (strcmp(norm, "/") == 0) {
        if (out) {
            memset(out, 0, sizeof(*out));
            snprintf(out->fid, sizeof(out->fid), "0");
            snprintf(out->name, sizeof(out->name), "/");
            out->is_dir = 1;
        }
        return 1;
    }
    snprintf(cur, sizeof(cur), "0");
    dup = xstrdup(norm);
    tok = strtok_r(dup, "/", &save);
    while (tok) {
        qfile f;
        memset(&f, 0, sizeof(f));
        if (quark_find(q, cur, tok, &f, err, errcap) <= 0) {
            found = 0;
            free(dup);
            /* 失败路径：out 里可能已经写了前面几级组件（带 thumb），
             * 这里释放并清零——既不泄漏，调用方之后再 qfile_free(out) 也不会重复释放 */
            if (out) {
                qfile_free(out);
                memset(out, 0, sizeof(*out));
            }
            return 0;
        }
        snprintf(cur, sizeof(cur), "%s", f.fid);
        if (out) {
            qfile_free(out);   /* 释放上一级组件留下的 thumb，否则每级都泄漏一份 */
            *out = f;
        } else {
            qfile_free(&f);
        }
        tok = strtok_r(NULL, "/", &save);
    }
    free(dup);
    return found;
}

int quark_resolve_parent(qquark *q, const char *path, char *parent_fid, size_t pcap,
                         char *leaf, size_t lcap, char *err, size_t errcap)
{
    char norm[1024];
    char *slash;
    char dir[1024];
    qfile f;

    path_norm(path, norm, sizeof(norm));
    slash = strrchr(norm, '/');
    if (!slash || !slash[1]) {
        snprintf(err, errcap, "无效路径: %s", path ? path : "");
        return -1;
    }
    snprintf(leaf, lcap, "%s", slash + 1);
    *slash = '\0';
    if (!norm[0])
        snprintf(dir, sizeof(dir), "/");
    else
        snprintf(dir, sizeof(dir), "%s", norm);

    if (strcmp(dir, "/") == 0) {
        snprintf(parent_fid, pcap, "0");
        return 0;
    }
    memset(&f, 0, sizeof(f));
    if (quark_resolve(q, dir, &f, err, errcap) <= 0) {
        snprintf(err, errcap, "父目录不存在: %s", dir);
        return -1;
    }
    snprintf(parent_fid, pcap, "%s", f.fid);
    qfile_free(&f);
    return 0;
}

/* ------------------------------------------------------------ 下载 */
int quark_download_link(qquark *q, const char *fid, qlink *link, char *err, size_t errcap)
{
    jsb b;
    char *body = NULL;
    jval *jv;
    char jerr[128];
    const char *url;

    memset(link, 0, sizeof(*link));
    jsb_init(&b);
    jsb_obj_open(&b);
    jsb_key(&b, "fid");
    jsb_str(&b, fid);
    jsb_obj_close(&b);
    if (quark_request(q, "POST", "/open/v1/file/get_download_url", jsb_cstr(&b), &body,
                      err, errcap) != 0) {
        jsb_free(&b);
        return -1;
    }
    jsb_free(&b);
    jv = json_parse(body ? body : "", body ? strlen(body) : 0, jerr, sizeof(jerr));
    free(body);
    if (!jv) {
        snprintf(err, errcap, "get_download_url 解析失败: %s", jerr);
        return -1;
    }
    url = json_str(json_get(json_get(jv, "data"), "download_url"));
    if (!*url) {
        snprintf(err, errcap, "接口未返回 download_url");
        json_free(jv);
        return -1;
    }
    link->url = xstrdup(url);
    {
        /* 拼 Cookie 同样用锁内快照：token 可能正被刷新线程改写 */
        char aid_buf[128], at_buf[1024];
        pthread_mutex_lock(&g_token_lock);
        snprintf(aid_buf, sizeof(aid_buf), "%s", q->app_id);
        snprintf(at_buf, sizeof(at_buf), "%s", q->access_token);
        pthread_mutex_unlock(&g_token_lock);
        link->cookie = str_printf("x_pan_client_id=%s; x_pan_access_token=%s",
                                  aid_buf, at_buf);
    }
    json_free(jv);
    return 0;
}

void quark_link_free(qlink *l)
{
    if (!l)
        return;
    free(l->url);
    free(l->cookie);
    l->url = l->cookie = NULL;
}

/* ------------------------------------------------------------ 写操作 */
static int simple_post(qquark *q, const char *path, const char *body,
                       char *err, size_t errcap, const char *invalidate_fid)
{
    char *resp_body = NULL;
    if (quark_request(q, "POST", path, body, &resp_body, err, errcap) != 0)
        return -1;
    free(resp_body);
    if (invalidate_fid)
        cache_invalidate(invalidate_fid);
    return 0;
}

int quark_mkdir(qquark *q, const char *parent_fid, const char *name,
                char *out_fid, size_t fidcap, char *err, size_t errcap)
{
    jsb b;
    char *resp_body = NULL;
    char jerr[128];
    jval *jv;
    int rc;

    if (out_fid && fidcap)
        out_fid[0] = '\0';
    jsb_init(&b);
    jsb_obj_open(&b);
    jsb_key(&b, "dir_path");
    jsb_str(&b, name);
    jsb_key(&b, "pdir_fid");
    jsb_str(&b, parent_fid);
    jsb_obj_close(&b);
    rc = quark_request(q, "POST", "/open/v1/dir", jsb_cstr(&b), &resp_body, err, errcap);
    jsb_free(&b);
    if (rc != 0)
        return -1;

    /* 创建目录的响应里带新目录的 fid（data.fid），直接拿来用；
     * 没有就留空，由调用方决定是否回查。 */
    if (resp_body) {
        jv = json_parse(resp_body, strlen(resp_body), jerr, sizeof(jerr));
        if (jv) {
            const char *fid = json_str(json_get(json_get(jv, "data"), "fid"));
            if (out_fid && fidcap && *fid)
                snprintf(out_fid, fidcap, "%s", fid);
            json_free(jv);
        }
        free(resp_body);
    }
    return 0;
}

int quark_rename(qquark *q, const char *fid, const char *new_name, char *err, size_t errcap)
{
    jsb b;
    int rc;
    jsb_init(&b);
    jsb_obj_open(&b);
    jsb_key(&b, "fid");
    jsb_str(&b, fid);
    jsb_key(&b, "file_name");
    jsb_str(&b, new_name);
    jsb_key(&b, "conflict_mode");
    jsb_str(&b, "REUSE");
    jsb_obj_close(&b);
    rc = simple_post(q, "/open/v1/file/rename", jsb_cstr(&b), err, errcap, NULL);
    jsb_free(&b);
    /* 只失效该条目所属的父目录（内存 + 磁盘），不再清空整个内存缓存。
     * quark_rename 的签名里没有 parent_fid，只能从内存缓存反查；
     * 反查不到时退回全量清空——保守做法，宁可多清一次也不能留着脏目录。 */
    if (!invalidate_parents_of(fid, NULL))
        cache_flush_all();
    return rc;
}

int quark_move(qquark *q, const char *fid, const char *dst_parent_fid, char *err, size_t errcap)
{
    jsb b;
    int rc;
    jsb_init(&b);
    jsb_obj_open(&b);
    jsb_key(&b, "action_type");
    jsb_int(&b, 1);
    jsb_key(&b, "fid_list");
    jsb_arr_open(&b);
    jsb_str(&b, fid);
    jsb_arr_close(&b);
    jsb_key(&b, "to_pdir_fid");
    jsb_str(&b, dst_parent_fid);
    jsb_obj_close(&b);
    rc = simple_post(q, "/open/v1/file/move", jsb_cstr(&b), err, errcap, NULL);
    jsb_free(&b);
    /* 源目录从内存缓存反查，目标目录 dst_parent_fid 是已知的；
     * 源目录反查不到时退回全量清空。 */
    if (!invalidate_parents_of(fid, dst_parent_fid && *dst_parent_fid ? dst_parent_fid : "0"))
        cache_flush_all();
    return rc;
}

int quark_delete(qquark *q, const char *fid, char *err, size_t errcap)
{
    jsb b;
    int rc;
    jsb_init(&b);
    jsb_obj_open(&b);
    jsb_key(&b, "action_type");
    jsb_int(&b, 1);
    jsb_key(&b, "fid_list");
    jsb_arr_open(&b);
    jsb_str(&b, fid);
    jsb_arr_close(&b);
    jsb_obj_close(&b);
    rc = simple_post(q, "/open/v1/file/delete", jsb_cstr(&b), err, errcap, NULL);
    jsb_free(&b);
    /* 同 rename：签名里没有 parent_fid，从内存缓存反查，反查不到才全量清空 */
    if (!invalidate_parents_of(fid, NULL))
        cache_flush_all();
    return rc;
}

/* ------------------------------------------------------------ 上传 */
/* proof 计算：与 OpenList generateProof 一致
 *   proof_seed1 = md5(user_id + x_pan_token)
 *   proof_seed2 = md5(size)
 *   proof_codeN = base64( file[index .. index+8) )，index = int(md5(seed)[:16],16) % size
 */
static char *proof_code(const char *local_path, int64_t size, const char *seed)
{
    char md5hex[33];
    char pre[17];
    unsigned long long idx;
    unsigned char buf[8];
    char b64[32];
    FILE *fp;
    size_t n;

    if (size <= 0)
        return xstrdup("");
    md5_hex(seed, strlen(seed), md5hex);
    memcpy(pre, md5hex, 16);
    pre[16] = '\0';
    idx = strtoull(pre, NULL, 16) % (unsigned long long)size;
    fp = fopen(local_path, "rb");
    if (!fp)
        return NULL;
    if (fseeko(fp, (off_t)idx, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    n = fread(buf, 1, sizeof(buf), fp);
    fclose(fp);
    if (n == 0)
        return xstrdup("");
    base64_encode(buf, n, b64, sizeof(b64));
    return xstrdup(b64);
}

/* 从响应头里取 ETag（大小写不敏感），返回值需 free。
 * 只在**行首**匹配 etag:——整行子串匹配会把
 * "x-oss-request-id: ...etag:..." 之类的头误当成 ETag，
 * upload_finish 拿到假 ETag 会直接失败。 */
static char *extract_etag(const char *headers)
{
    const char *p = headers;
    if (!p)
        return xstrdup("");
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t linelen = eol ? (size_t)(eol - p) : strlen(p);
        if (linelen >= 5 && strncasecmp(p, "etag:", 5) == 0) {
            const char *v = p + 5;
            const char *end = p + linelen;
            while (v < end && (*v == ' ' || *v == '\t'))
                v++;
            while (end > v && (end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'))
                end--;
            /* 原样保留，OSS 的 ETag 带双引号，upload_finish 要原值 */
            return xstrndup(v, (size_t)(end - v));
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    return xstrdup("");
}

int quark_upload(qquark *q, const char *local_path, const char *parent_fid,
                 const char *name, char *out_fid, size_t fidcap, char *err, size_t errcap)
{
    FILE *fp;
    int64_t size;
    md5_ctx md5;
    sha1_ctx sha1;
    unsigned char md5d[16], sha1d[20];
    char md5hex[33];
    char sha1hex[41];
    char *proof1 = NULL, *proof2 = NULL;
    char tm[16], token[65], reqid[40];
    jsb b;
    char *body = NULL;
    char *resp_body = NULL;
    jval *jv;
    char jerr[128];
    const jval *data;
    int64_t part_size;
    int64_t fid_ok;
    const char *task_id;
    const char *pre_fid = "";
    int i, nparts;
    struct part {
        int number;
        int64_t size;
        char *url;
        char *signature;
    } *parts = NULL;
    char xoss_date[64] = "";
    char xoss_sha[64] = "";
    char sk_buf[256];    /* sign_key 快照（刷新线程可能正在改写） */
    char uid_buf[64];    /* user_id 快照 */

    (void)fid_ok;
    if (out_fid && fidcap)
        out_fid[0] = '\0';

    fp = fopen(local_path, "rb");
    if (!fp) {
        snprintf(err, errcap, "打不开本地文件: %s", local_path);
        return -1;
    }
    fseeko(fp, 0, SEEK_END);
    size = (int64_t)ftello(fp);
    fseeko(fp, 0, SEEK_SET);

    /* 一次读完算 md5 + sha1（upload_pre 两个都必须给真实值，否则报
     * "Bad Parameter: [sha1 is null]"） */
    md5_init(&md5);
    sha1_init(&sha1);
    {
        /* 64KB 放堆上：FUSE 线程栈只有 128KB，栈上开这么大的缓冲很容易踩栈 */
        char *buf = (char *)malloc(65536);
        size_t n;
        if (!buf) {
            fclose(fp);
            snprintf(err, errcap, "oom");
            return -1;
        }
        while ((n = fread(buf, 1, 65536, fp)) > 0) {
            md5_update(&md5, buf, n);
            sha1_update(&sha1, buf, n);
        }
        free(buf);
    }
    fclose(fp);
    md5_final(&md5, md5d);
    hex_encode(md5d, 16, md5hex);
    sha1_final(&sha1, sha1d);
    hex_encode(sha1d, 20, sha1hex);

    if (!q->user_id[0] && quark_user_info(q, err, errcap) != 0)
        return -1;

    /* 锁内拷快照：sign_key / user_id 可能正被刷新线程改写，
     * upload_pre 的签名和 proof_seed1 都必须用同一份值，否则签名对不上 */
    pthread_mutex_lock(&g_token_lock);
    snprintf(sk_buf, sizeof(sk_buf), "%s", q->sign_key);
    snprintf(uid_buf, sizeof(uid_buf), "%s", q->user_id);
    pthread_mutex_unlock(&g_token_lock);

    /* upload_pre 的签名 token 同时用于 proof_seed1 */
    gen_sign("POST", "/open/v1/file/upload_pre", sk_buf, tm, token, reqid);
    {
        char seed1[512];
        char seed2[64];
        snprintf(seed1, sizeof(seed1), "%s%s", uid_buf, token);
        snprintf(seed2, sizeof(seed2), "%lld", (long long)size);
        proof1 = proof_code(local_path, size, seed1);
        proof2 = proof_code(local_path, size, seed2);
        if (!proof1 || !proof2) {
            free(proof1);
            free(proof2);
            snprintf(err, errcap, "读取 proof 失败");
            return -1;
        }

        jsb_init(&b);
        jsb_obj_open(&b);
        jsb_key(&b, "file_name");
        jsb_str(&b, name);
        jsb_key(&b, "size");
        jsb_int(&b, (long long)size);
        jsb_key(&b, "format_type");
        jsb_str(&b, "");
        jsb_key(&b, "md5");
        jsb_str(&b, md5hex);
        jsb_key(&b, "sha1");
        jsb_str(&b, sha1hex);
        jsb_key(&b, "l_created_at");
        jsb_int(&b, (long long)now_ms());
        jsb_key(&b, "l_updated_at");
        jsb_int(&b, (long long)now_ms());
        jsb_key(&b, "pdir_fid");
        jsb_str(&b, parent_fid);
        jsb_key(&b, "same_path_reuse");
        jsb_bool(&b, 1);
        jsb_key(&b, "proof_version");
        jsb_str(&b, "v1");
        jsb_key(&b, "proof_seed1");
        jsb_str(&b, "");
        jsb_key(&b, "proof_seed2");
        jsb_str(&b, "");
        jsb_key(&b, "proof_code1");
        jsb_str(&b, proof1);
        jsb_key(&b, "proof_code2");
        jsb_str(&b, proof2);
        jsb_obj_close(&b);
    }
    free(proof1);
    free(proof2);

    /* proof_seed 要单独算成 md5 hex，上面 jsb 里先留空再替换不方便，重新构造 */
    {
        char seed1[512], seed2[64], h1[33], h2[33];
        char *body2;
        snprintf(seed1, sizeof(seed1), "%s%s", uid_buf, token);
        snprintf(seed2, sizeof(seed2), "%lld", (long long)size);
        md5_hex(seed1, strlen(seed1), h1);
        md5_hex(seed2, strlen(seed2), h2);
        body2 = xstrdup(jsb_cstr(&b));
        jsb_free(&b);
        /* 用字符串替换填 seed 值 */
        {
            char *p;
            p = strstr(body2, "\"proof_seed1\":\"\"");
            if (p) {
                char *nb = str_printf("%.*s\"proof_seed1\":\"%s\"%s",
                                      (int)(p - body2), body2, h1, p + strlen("\"proof_seed1\":\"\""));
                free(body2);
                body2 = nb;
            }
            p = body2 ? strstr(body2, "\"proof_seed2\":\"\"") : NULL;
            if (p) {
                char *nb = str_printf("%.*s\"proof_seed2\":\"%s\"%s",
                                      (int)(p - body2), body2, h2, p + strlen("\"proof_seed2\":\"\""));
                free(body2);
                body2 = nb;
            }
        }
        body = body2;
    }

    if (!body) {
        snprintf(err, errcap, "oom");
        return -1;
    }
    if (quark_request(q, "POST", "/open/v1/file/upload_pre", body, &resp_body, err, errcap) != 0) {
        free(body);
        return -1;
    }
    free(body);

    jv = json_parse(resp_body ? resp_body : "", resp_body ? strlen(resp_body) : 0, jerr, sizeof(jerr));
    free(resp_body);
    if (!jv) {
        snprintf(err, errcap, "upload_pre 解析失败: %s", jerr);
        return -1;
    }
    data = json_get(jv, "data");
    if (json_bool(json_get(data, "finish"), 0)) {
        const char *fid = json_str(json_get(data, "fid"));
        if (out_fid && fidcap)
            snprintf(out_fid, fidcap, "%s", fid);
        LOGI("秒传成功: %s", name);
        json_free(jv);
        return 0;
    }
    pre_fid = json_str(json_get(data, "fid"));
    task_id = json_str(json_get(data, "task_id"));
    part_size = (int64_t)json_num(json_get(data, "part_size"), 4 * 1024 * 1024);
    if (part_size <= 0)
        part_size = 4 * 1024 * 1024;
    {
        const jval *ch = json_get(data, "common_headers");
        snprintf(xoss_date, sizeof(xoss_date), "%s", json_str(json_get(ch, "X-Oss-Date")));
        snprintf(xoss_sha, sizeof(xoss_sha), "%s", json_str(json_get(ch, "X-Oss-Content-Sha256")));
    }
    if (!*task_id) {
        snprintf(err, errcap, "upload_pre 未返回 task_id");
        json_free(jv);
        return -1;
    }

    nparts = (int)((size + part_size - 1) / part_size);
    if (nparts <= 0)
        nparts = 1;
    parts = (struct part *)calloc((size_t)nparts, sizeof(struct part));
    if (!parts) {
        snprintf(err, errcap, "oom");
        json_free(jv);
        return -1;
    }
    for (i = 0; i < nparts; i++) {
        parts[i].number = i + 1;
        parts[i].size = (i == nparts - 1) ? (size - (int64_t)i * part_size) : part_size;
    }

    /* 申请上传地址 */
    {
        jsb ub;
        char *ubody;
        char *ub_resp = NULL;
        jval *uj;
        const jval *ud, *urls;
        int un;

        jsb_init(&ub);
        jsb_obj_open(&ub);
        jsb_key(&ub, "task_id");
        jsb_str(&ub, task_id);
        jsb_key(&ub, "part_info_list");
        jsb_arr_open(&ub);
        for (i = 0; i < nparts; i++) {
            jsb_obj_open(&ub);
            jsb_key(&ub, "part_number");
            jsb_int(&ub, parts[i].number);
            jsb_key(&ub, "part_size");
            jsb_int(&ub, (long long)parts[i].size);
            jsb_obj_close(&ub);
        }
        jsb_arr_close(&ub);
        jsb_obj_close(&ub);
        ubody = xstrdup(jsb_cstr(&ub));
        jsb_free(&ub);

        if (quark_request(q, "POST", "/open/v1/file/get_upload_urls", ubody, &ub_resp,
                          err, errcap) != 0) {
            free(ubody);
            free(parts);
            json_free(jv);
            return -1;
        }
        free(ubody);
        uj = json_parse(ub_resp ? ub_resp : "", ub_resp ? strlen(ub_resp) : 0, jerr, sizeof(jerr));
        free(ub_resp);
        if (!uj) {
            snprintf(err, errcap, "get_upload_urls 解析失败: %s", jerr);
            free(parts);
            json_free(jv);
            return -1;
        }
        ud = json_get(uj, "data");
        urls = json_get(ud, "upload_urls");
        un = json_len(urls);
        for (i = 0; i < un && i < nparts; i++) {
            const jval *u = json_at(urls, i);
            const jval *si = json_get(u, "signature_info");
            parts[i].url = xstrdup(json_str(json_get(u, "upload_url")));
            parts[i].signature = xstrdup(json_str(json_get(si, "signature")));
        }
        {
            /* 注意：必须复制出来，ud 所属的 json 树下面马上就 free 了 */
            const jval *ch = json_get(ud, "common_headers");
            const char *d = json_str(json_get(ch, "X-Oss-Date"));
            const char *sc = json_str(json_get(ch, "X-Oss-Content-Sha256"));
            if (*d)
                snprintf(xoss_date, sizeof(xoss_date), "%s", d);
            if (*sc)
                snprintf(xoss_sha, sizeof(xoss_sha), "%s", sc);
        }
        json_free(uj);
    }

    /* 逐片 PUT */
    {
        char **etags = (char **)calloc((size_t)nparts, sizeof(char *));
        FILE *rf = fopen(local_path, "rb");
        if (!rf || !etags) {
            snprintf(err, errcap, "打开源文件失败");
            if (rf) fclose(rf);
            free(etags);
            for (i = 0; i < nparts; i++) { free(parts[i].url); free(parts[i].signature); }
            free(parts);
            json_free(jv);
            return -1;
        }
        for (i = 0; i < nparts; i++) {
            char *buf;
            size_t n;
            http_resp r;
            char hdrs[1024];
            char put_err[256];

            if (!parts[i].url) {
                snprintf(err, errcap, "第 %d 片缺少上传地址", i + 1);
                fclose(rf);
                goto upload_fail;
            }
            buf = (char *)malloc((size_t)parts[i].size);
            if (!buf) {
                snprintf(err, errcap, "oom");
                fclose(rf);
                goto upload_fail;
            }
            n = fread(buf, 1, (size_t)parts[i].size, rf);
            if (n != (size_t)parts[i].size || ferror(rf)) {
                /* 短读（源文件被截断/改动）不能再发：0 字节或半截分片会让
                 * upload_finish 拿到错的 ETag，且错误信息很难定位 */
                snprintf(err, errcap, "读取第 %d 片失败（读到 %zu/%lld 字节）",
                         i + 1, n, (long long)parts[i].size);
                free(buf);
                fclose(rf);
                goto upload_fail;
            }
            snprintf(hdrs, sizeof(hdrs),
                     "Authorization: %s\r\nX-Oss-Date: %s\r\nX-Oss-Content-Sha256: %s\r\n"
                     "Accept-Encoding: gzip\r\nUser-Agent: Go-http-client/1.1",
                     parts[i].signature ? parts[i].signature : "",
                     xoss_date, xoss_sha);
            /* 必须用流式 PUT：POSTFIELDS 会被 curl 加上 Content-Type，
             * 破坏 OSS 预签名，直接 403 SignatureDoesNotMatch */
            memset(&r, 0, sizeof(r));   /* 失败路径也要安全地 http_resp_free */
            put_err[0] = '\0';
            if (http_put_stream(parts[i].url, hdrs, buf, n, &r, put_err, sizeof(put_err)) != 0) {
                snprintf(err, errcap, "上传第 %d 片失败: %s", i + 1,
                         put_err[0] ? put_err : "未知错误");
                http_resp_free(&r);      /* 失败时 r 里可能已经有 body/headers */
                free(buf);
                fclose(rf);
                goto upload_fail;
            }
            if (r.status >= 400) {
                snprintf(err, errcap, "上传第 %d 片 HTTP %ld", i + 1, r.status);
                http_resp_free(&r);
                free(buf);
                fclose(rf);
                goto upload_fail;
            }
            etags[i] = extract_etag(r.headers);
            http_resp_free(&r);
            free(buf);
            LOGD("uploaded part %d/%d (%lld bytes)", i + 1, nparts, (long long)parts[i].size);
        }
        fclose(rf);

        /* upload_finish */
        {
            jsb fb;
            char *fbody, *fresp = NULL;
            jval *fj;
            jsb_init(&fb);
            jsb_obj_open(&fb);
            jsb_key(&fb, "task_id");
            jsb_str(&fb, task_id);
            jsb_key(&fb, "part_info_list");
            jsb_arr_open(&fb);
            for (i = 0; i < nparts; i++) {
                jsb_obj_open(&fb);
                jsb_key(&fb, "part_number");
                jsb_int(&fb, parts[i].number);
                jsb_key(&fb, "part_size");
                jsb_int(&fb, (long long)parts[i].size);
                jsb_key(&fb, "etag");
                jsb_str(&fb, etags[i] ? etags[i] : "");
                jsb_obj_close(&fb);
            }
            jsb_arr_close(&fb);
            jsb_obj_close(&fb);
            fbody = xstrdup(jsb_cstr(&fb));
            jsb_free(&fb);

            if (quark_request(q, "POST", "/open/v1/file/upload_finish", fbody, &fresp,
                              err, errcap) != 0) {
                free(fbody);
                goto upload_fail;
            }
            free(fbody);
            fj = json_parse(fresp ? fresp : "", fresp ? strlen(fresp) : 0, jerr, sizeof(jerr));
            free(fresp);
            if (!fj) {
                snprintf(err, errcap, "upload_finish 解析失败: %s", jerr);
                goto upload_fail;
            }
            if (!json_bool(json_get(json_get(fj, "data"), "finish"), 0)) {
                snprintf(err, errcap, "upload_finish 未完成");
                json_free(fj);
                goto upload_fail;
            }
            {
                const char *fid = json_str(json_get(json_get(fj, "data"), "fid"));
                if (out_fid && fidcap) {
                    if (*fid)
                        snprintf(out_fid, fidcap, "%s", fid);
                    else if (*pre_fid)
                        snprintf(out_fid, fidcap, "%s", pre_fid);
                }
            }
            json_free(fj);
        }
        for (i = 0; i < nparts; i++)
            free(etags[i]);
        free(etags);
        for (i = 0; i < nparts; i++) { free(parts[i].url); free(parts[i].signature); }
        free(parts);
        json_free(jv);
        LOGI("上传完成: %s (%lld bytes)", name, (long long)size);
        return 0;

    upload_fail:
        for (i = 0; i < nparts; i++)
            free(etags[i]);
        free(etags);
    }

    for (i = 0; i < nparts; i++) { free(parts[i].url); free(parts[i].signature); }
    free(parts);
    json_free(jv);
    return -1;
}
