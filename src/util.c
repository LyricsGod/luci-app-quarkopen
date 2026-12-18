/* util.c */
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ 日志 */
static qm_level g_level = QM_INFO;
static FILE *g_logfp = NULL;
static int g_log_ready = 0;
static char g_log_path[256] = "";
static long g_log_max_bytes = 0;   /* 0=不限 */
/* 日志锁：qm_logf / 轮转 / qm_log_set_file_ex 可能来自不同线程。
 * 轮转会 fclose(g_logfp) 再重开，不加锁时别的线程可能正在往一个已关闭的 FILE* 里
 * fprintf（use-after-free）。所有碰 g_logfp 的路径都必须持锁。 */
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

/* 日志超限截断：保留文件后半部分（最新日志），避免无限增长。
 * 用临时文件重写，失败则跳过本次截断，不影响主流程。
 * 调用方必须已持有 g_log_lock。 */
static void log_truncate_if_needed_locked(void)
{
    struct stat st;
    FILE *fp;
    long keep;
    long total;
    char tmp[280];

    if (!g_logfp || !g_log_path[0] || g_log_max_bytes <= 0)
        return;
    if (fflush(g_logfp) != 0)
        return;
    if (stat(g_log_path, &st) != 0 || st.st_size <= g_log_max_bytes)
        return;

    total = (long)st.st_size;
    keep = g_log_max_bytes / 2;    /* 保留一半，减少频繁截断 */
    fp = fopen(g_log_path, "rb");
    if (!fp)
        return;
    if (fseek(fp, total - keep, SEEK_SET) != 0) {
        fclose(fp);
        return;
    }
    snprintf(tmp, sizeof(tmp), "%s.truncate.tmp", g_log_path);
    {
        FILE *out = fopen(tmp, "wb");
        if (out) {
            char buf[8192];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
                fwrite(buf, 1, n, out);
            fclose(out);
            fflush(g_logfp);
            fclose(g_logfp);
            rename(tmp, g_log_path);
            g_logfp = fopen(g_log_path, "a");
            if (g_logfp)
                setvbuf(g_logfp, NULL, _IOLBF, 0);
        }
    }
    fclose(fp);
}

void qm_log_set_level(qm_level lv) { g_level = lv; }

qm_level qm_log_level(void) { return g_level; }

void qm_log_set_file_ex(const char *path, int max_kb)
{
    pthread_mutex_lock(&g_log_lock);
    if (g_logfp && g_logfp != stderr) {
        fclose(g_logfp);
        g_logfp = NULL;
    }
    g_log_path[0] = '\0';
    g_log_max_bytes = max_kb > 0 ? (long)max_kb * 1024 : 0;
    if (path && *path) {
        snprintf(g_log_path, sizeof(g_log_path), "%s", path);
        g_logfp = fopen(path, "a");
        if (g_logfp)
            setvbuf(g_logfp, NULL, _IOLBF, 0);
    }
    g_log_ready = 1;
    pthread_mutex_unlock(&g_log_lock);
}

void qm_log_set_file(const char *path)
{
    qm_log_set_file_ex(path, 0);
}

void qm_logf(qm_level lv, const char *fmt, ...)
{
    static const char *names[] = { "E", "W", "I", "D" };
    static unsigned int tick = 0;
    char ts[32];
    time_t now = time(NULL);
    struct tm tmv;
    va_list ap;
    FILE *out;

    if (lv > g_level)
        return;

    /* 从读 g_logfp 到 fflush 全程持锁（轮转会 fclose + 重开 g_logfp）。 */
    pthread_mutex_lock(&g_log_lock);
    /* 每 16 条检查一次大小，避免每条都 stat */
    if ((++tick & 15) == 0)
        log_truncate_if_needed_locked();
    localtime_r(&now, &tmv);
    strftime(ts, sizeof(ts), "%m-%d %H:%M:%S", &tmv);

    out = (g_log_ready && g_logfp) ? g_logfp : stderr;
    fprintf(out, "%s [%s] ", ts, names[lv & 3]);
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
    fputc('\n', out);
    fflush(out);
    pthread_mutex_unlock(&g_log_lock);
}

/* ------------------------------------------------------------------ 字符串 */
char *xstrdup(const char *s)
{
    size_t n;
    char *p;
    if (!s)
        return NULL;
    n = strlen(s) + 1;
    p = (char *)malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}

char *xstrndup(const char *s, size_t n)
{
    char *p = (char *)malloc(n + 1);
    if (!p)
        return NULL;
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

char *str_printf(const char *fmt, ...)
{
    va_list ap;
    char *out = NULL;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0)
        return NULL;
    out = (char *)malloc((size_t)n + 1);
    if (!out)
        return NULL;
    va_start(ap, fmt);
    vsnprintf(out, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return out;
}

int str_starts(const char *s, const char *pfx)
{
    return s && pfx && strncmp(s, pfx, strlen(pfx)) == 0;
}

int str_ends(const char *s, const char *sfx)
{
    size_t ls, lf;
    if (!s || !sfx)
        return 0;
    ls = strlen(s);
    lf = strlen(sfx);
    return ls >= lf && memcmp(s + ls - lf, sfx, lf) == 0;
}

void str_trim(char *s)
{
    char *e;
    if (!s)
        return;
    while (*s && isspace((unsigned char)*s))
        memmove(s, s + 1, strlen(s));
    e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = '\0';
}

char *url_encode(const char *s, int space_as_plus)
{
    static const char *hex = "0123456789ABCDEF";
    size_t n = 0, o = 0;
    char *out;
    const unsigned char *p = (const unsigned char *)s;

    if (!s)
        return xstrdup("");
    for (; *p; p++)
        n += (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') ? 1 : 3;
    out = (char *)malloc(n + 1);
    if (!out)
        return NULL;
    p = (const unsigned char *)s;
    for (; *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            out[o++] = (char)*p;
        } else if (*p == ' ' && space_as_plus) {
            out[o++] = '+';
        } else {
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = '\0';
    return out;
}

/* ------------------------------------------------------------------ sbuf */
void sb_init(sbuf *b)
{
    b->cap = 256;
    b->len = 0;
    b->buf = (char *)malloc(b->cap);
    if (b->buf)
        b->buf[0] = '\0';
}

void sb_free(sbuf *b)
{
    free(b->buf);
    b->buf = NULL;
    b->len = b->cap = 0;
}

void sb_reset(sbuf *b)
{
    b->len = 0;
    if (b->buf)
        b->buf[0] = '\0';
}

static void sb_grow(sbuf *b, size_t extra)
{
    size_t ncap;
    char *nb;
    if (!b->buf)
        return;
    if (b->len + extra + 1 <= b->cap)
        return;
    /* 溢出保护：len+extra+1 回绕会让下面的翻倍循环死循环 */
    if (extra > SIZE_MAX - b->len - 1) {
        free(b->buf);
        b->buf = NULL;
        b->cap = 0;
        b->len = 0;
        return;
    }
    ncap = b->cap;
    while (b->len + extra + 1 > ncap)
        ncap *= 2;
    nb = (char *)realloc(b->buf, ncap);
    if (!nb) {
        /* realloc 失败：旧缓冲还在，但已经装不下这次写入。
         * 必须把失败向上传播——直接释放并置空，让 sb_add/sb_addf 里的
         * if (!b->buf) return 生效；否则旧代码会在没扩容的缓冲上越界写。 */
        free(b->buf);
        b->buf = NULL;
        b->cap = 0;
        b->len = 0;
        return;
    }
    b->buf = nb;
    b->cap = ncap;
}

void sb_add(sbuf *b, const char *s, size_t n)
{
    if (!s || !n)
        return;
    sb_grow(b, n);
    if (!b->buf)
        return;
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}

void sb_adds(sbuf *b, const char *s)
{
    if (s)
        sb_add(b, s, strlen(s));
}

void sb_addf(sbuf *b, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    sb_grow(b, (size_t)n);
    if (!b->buf)
        return;
    va_start(ap, fmt);
    vsnprintf(b->buf + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

char *sb_take(sbuf *b)
{
    /* 扩容失败（OOM）后 b->buf 已是 NULL，这里如实返回 NULL，调用方需容忍 */
    char *p = b->buf;
    b->buf = NULL;
    b->len = b->cap = 0;
    return p;
}

/* ------------------------------------------------------------------ 路径 */
void path_join(char *out, size_t cap, const char *a, const char *b)
{
    size_t la = strlen(a);
    int need_sep = la > 0 && a[la - 1] != '/';
    snprintf(out, cap, "%s%s%s", a, need_sep ? "/" : "", b);
}

const char *path_base(const char *p)
{
    const char *s;
    if (!p)
        return "";
    s = strrchr(p, '/');
    return s ? s + 1 : p;
}

void path_norm(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    int last_slash = 0;

    if (cap < 2) {
        if (cap)
            out[0] = '\0';
        return;
    }
    out[o++] = '/';
    last_slash = 1;
    if (in) {
        for (; *in; in++) {
            if (*in == '/') {
                if (last_slash)
                    continue;
                if (o + 1 >= cap)
                    break;
                out[o++] = '/';
                last_slash = 1;
            } else {
                if (o + 1 >= cap)
                    break;
                out[o++] = *in;
                last_slash = 0;
            }
        }
    }
    if (o > 1 && out[o - 1] == '/')
        o--;
    out[o] = '\0';
}

int mkdir_p(const char *path, mode_t mode)
{
    char tmp[512];
    size_t len, i;

    if (!path || !*path)
        return -1;
    snprintf(tmp, sizeof(tmp), "%s", path);
    len = strlen(tmp);
    if (len && tmp[len - 1] == '/')
        tmp[len - 1] = '\0';
    for (i = 1; i < strlen(tmp); i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST)
                return -1;
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

/* ------------------------------------------------------------------ 时间 */
int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 进程内时长计时：CLOCK_MONOTONIC，NTP 校时/回拨不会让它跳变。
 * TTL、冷却、直链过期这些「多久算过期」的判断一律用它，不要用 now_ms()。 */
int64_t mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return now_ms();     /* 理论上不会失败，兜底别返回 0 */
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------------ UCI */
static char *uci_unquote(char *v)
{
    size_t n;
    if (!v)
        return NULL;
    str_trim(v);
    n = strlen(v);
    if (n >= 2 && v[0] == '\'' && v[n - 1] == '\'') {
        v[n - 1] = '\0';
        return xstrdup(v + 1);
    }
    if (n >= 2 && v[0] == '"' && v[n - 1] == '"') {
        v[n - 1] = '\0';
        return xstrdup(v + 1);
    }
    return xstrdup(v);
}

char *uci_get(const char *file, const char *section, const char *option)
{
    FILE *fp;
    char *line = NULL;
    size_t line_cap = 0;
    int in_section = 0;
    char *result = NULL;

    fp = fopen(file, "r");
    if (!fp)
        return NULL;
    /* 用 getline 动态读整行：超长行（长 token / 长路径）不会被截成两行误解析 */
    while (getline(&line, &line_cap, fp) != -1) {
        char *p = line;
        char *kw;
        str_trim(p);
        if (!*p || *p == '#')
            continue;
        kw = strtok(p, " \t");
        if (!kw)
            continue;
        if (strcmp(kw, "config") == 0) {
            char *type = strtok(NULL, " \t");
            char *name = strtok(NULL, " \t");
            in_section = 0;
            if (!section)
                in_section = 1;
            else if (type && strcmp(type, section) == 0)
                in_section = 1;
            else if (name) {
                char *q = name;
                size_t n = strlen(q);
                if (n >= 2 && (q[0] == '\'' || q[0] == '"'))
                    q[n - 1] = '\0', q++;
                if (strcmp(q, section) == 0)
                    in_section = 1;
            }
            continue;
        }
        if (!in_section)
            continue;
        if (strcmp(kw, "option") == 0 || strcmp(kw, "list") == 0) {
            char *name = strtok(NULL, " \t");
            char *value;
            if (!name)
                continue;
            value = strtok(NULL, "");
            if (!value)
                continue;
            if (strcmp(name, option) == 0) {
                result = uci_unquote(value);
                break;
            }
        }
    }
    free(line);
    fclose(fp);
    return result;
}

/* 读取 UCI list：与 uci_get 相同的解析，但把所有匹配项都回调出去 */
int uci_get_list(const char *file, const char *section, const char *option,
                 uci_list_cb cb, void *user)
{
    FILE *fp;
    char *line = NULL;
    size_t line_cap = 0;
    int in_section = 0;
    int count = 0;

    fp = fopen(file, "r");
    if (!fp)
        return 0;
    while (getline(&line, &line_cap, fp) != -1) {
        char *p = line;
        char *kw;
        str_trim(p);
        if (!*p || *p == '#')
            continue;
        kw = strtok(p, " \t");
        if (!kw)
            continue;
        if (strcmp(kw, "config") == 0) {
            char *type = strtok(NULL, " \t");
            char *name = strtok(NULL, " \t");
            in_section = 0;
            if (!section)
                in_section = 1;
            else if (type && strcmp(type, section) == 0)
                in_section = 1;
            else if (name) {
                char *qq = name;
                size_t n = strlen(qq);
                if (n >= 2 && (qq[0] == '\'' || qq[0] == '"'))
                    qq[n - 1] = '\0', qq++;
                if (strcmp(qq, section) == 0)
                    in_section = 1;
            }
            continue;
        }
        if (!in_section)
            continue;
        if (strcmp(kw, "option") == 0 || strcmp(kw, "list") == 0) {
            char *nm = strtok(NULL, " \t");
            char *value;
            if (!nm)
                continue;
            value = strtok(NULL, "");
            if (!value)
                continue;
            if (strcmp(nm, option) == 0) {
                char *v = uci_unquote(value);
                if (v) {
                    if (cb)
                        cb(v, user);
                    free(v);
                    count++;
                }
            }
        }
    }
    free(line);
    fclose(fp);
    return count;
}

/* 配置文件里是否存在指定 section：1=有，0=没有，-1=文件打不开 */
static int uci_has_section(const char *file, const char *section)
{
    FILE *fp;
    char *line = NULL;
    size_t line_cap = 0;
    int found = 0;

    fp = fopen(file, "r");
    if (!fp)
        return -1;
    while (getline(&line, &line_cap, fp) != -1) {
        char *p = line;
        char *kw;
        char *type;
        char *name;
        str_trim(p);
        if (!*p || *p == '#')
            continue;
        kw = strtok(p, " \t");
        if (!kw || strcmp(kw, "config") != 0)
            continue;
        type = strtok(NULL, " \t");
        name = strtok(NULL, " \t");
        if (!section) {
            found = 1;
            break;
        }
        if (type && strcmp(type, section) == 0) {
            found = 1;
            break;
        }
        if (name) {
            char *q = name;
            size_t n = strlen(q);
            if (n >= 2 && (q[0] == '\'' || q[0] == '"'))
                q[n - 1] = '\0', q++;
            if (strcmp(q, section) == 0) {
                found = 1;
                break;
            }
        }
    }
    free(line);
    fclose(fp);
    return found;
}

/* ------------------------------------------------------------------ 配置 */
void qm_config_defaults(qm_config *c)
{
    memset(c, 0, sizeof(*c));
    snprintf(c->api_url, sizeof(c->api_url), "https://open-api-drive.quark.cn");
    snprintf(c->online_api_url, sizeof(c->online_api_url),
             "https://api.oplist.org/quarkyun/renewapi");
    c->use_online_api = 1;
    snprintf(c->mountpoint, sizeof(c->mountpoint), "/mnt/quark");
    snprintf(c->root_folder_id, sizeof(c->root_folder_id), "0");
    c->allow_other = 1;
    c->allow_write = 1;
    c->read_only = 0;
    c->cache_ttl = 15;
    c->attr_timeout = 60;
    c->dir_cache_size = 4096;   /* 内存目录缓存条数；大内存机器可调更大 */
    c->read_ahead_kb = 1024;
    c->mem_cache_mb = 64;
    snprintf(c->cache_dir, sizeof(c->cache_dir), "/mnt/nvme0n1p5/quark-cache");
    c->cache_max_mb = 4096;
    c->cache_min_free_mb = 512;
    c->cache_evict_mb = 5120;    /* 满后一次性释放 5GB，避免逐块淘汰抖动 */
    c->dir_cache_persist = 1;
    c->dir_cache_ttl_hours = 72;
    c->dir_cache_poll_min = 0;
    c->file_cache_enable = 1;
    c->file_cache_mb = 0;
    c->file_cache_block_kb = 8192;
    c->prefetch_blocks = 8;      /* 顺序播放时后台预读 8 块（共 64MB） */
    c->fuse_workers = 8;         /* FUSE 请求处理线程数 */
    c->prefetch_workers = 4;     /* 顺序预读并发线程数 */
    c->refresh_layers = 2;
    c->max_upload_mb = 0;
    snprintf(c->log_level, sizeof(c->log_level), "info");
    c->log_max_kb = 1024;       /* 日志上限 1MB，0=不限 */
    snprintf(c->user_agent, sizeof(c->user_agent),
             "go-resty/3.0.0-beta.1 (https://resty.dev)");
}

static void copy_opt(char *dst, size_t cap, char *src)
{
    if (src) {
        snprintf(dst, cap, "%s", src);
        free(src);
    }
}

static void collect_refresh_path(const char *value, void *user)
{
    qm_config *c = (qm_config *)user;
    if (c->refresh_count >= QM_MAX_REFRESH_PATHS)
        return;
    if (!value || !*value)
        return;
    snprintf(c->refresh_paths[c->refresh_count], sizeof(c->refresh_paths[0]), "%s", value);
    c->refresh_count++;
}

/* 解析整数配置：必须是纯数字（首尾空白允许），否则按 0 处理并告警。
 * 溢出 int 时先钳到 INT_MIN/INT_MAX，具体取值范围再由 qm_config_validate 钳。 */
static int parse_int_str(const char *name, const char *s)
{
    char *end = NULL;
    long n;

    if (!s || !*s) {
        LOGW("配置 %s 为空，按 0 处理", name);
        return 0;
    }
    errno = 0;
    n = strtol(s, &end, 10);
    if (end == s) {
        LOGW("配置 %s=%s 不是数字，按 0 处理", name, s);
        return 0;
    }
    while (end && *end && isspace((unsigned char)*end))
        end++;
    if (end && *end) {
        LOGW("配置 %s=%s 不是纯数字，按 0 处理", name, s);
        return 0;
    }
    if (errno == ERANGE || n > INT_MAX || n < INT_MIN) {
        LOGW("配置 %s=%s 超出 int 范围，已钳制", name, s);
        n = n > 0 ? INT_MAX : INT_MIN;
    }
    return (int)n;
}

/* 越界钳制（不拒绝启动，只告警） */
static void cfg_clamp(int *v, int lo, int hi, const char *name)
{
    if (*v < lo) {
        LOGW("配置 %s=%d 小于下限 %d，已钳制为 %d", name, *v, lo, lo);
        *v = lo;
    } else if (*v > hi) {
        LOGW("配置 %s=%d 超过上限 %d，已钳制为 %d", name, *v, hi, hi);
        *v = hi;
    }
}

/* 数值范围校验：越界一律钳制 + LOGW，保证传给 fs.c / cache.c 的值是安全区间。
 * 特别注意 cache_ttl / attr_timeout 必须 >= 0：fs.c 会把它们当 uint64 传给内核，
 * 负值会变成「永久缓存」。 */
static void qm_config_validate(qm_config *c)
{
    cfg_clamp(&c->cache_ttl, 0, 86400, "cache_ttl");
    cfg_clamp(&c->attr_timeout, 0, 86400, "attr_timeout");
    cfg_clamp(&c->dir_cache_size, 0, 1048576, "dir_cache_size");
    cfg_clamp(&c->read_ahead_kb, 0, 65536, "read_ahead_kb");
    cfg_clamp(&c->cache_max_mb, 0, INT_MAX, "cache_max_mb");
    cfg_clamp(&c->cache_min_free_mb, 0, INT_MAX, "cache_min_free_mb");
    cfg_clamp(&c->cache_evict_mb, 0, INT_MAX, "cache_evict_mb");
    cfg_clamp(&c->mem_cache_mb, 0, INT_MAX, "mem_cache_mb");
    cfg_clamp(&c->file_cache_mb, 0, INT_MAX, "file_cache_mb");
    cfg_clamp(&c->dir_cache_ttl_hours, 0, 8760, "dir_cache_ttl_hours");
    cfg_clamp(&c->dir_cache_poll_min, 0, 10080, "dir_cache_poll_min");
    cfg_clamp(&c->file_cache_block_kb, 64, 65536, "file_cache_block_kb");
    cfg_clamp(&c->prefetch_blocks, 0, 64, "prefetch_blocks");
    cfg_clamp(&c->fuse_workers, 1, 64, "fuse_workers");
    cfg_clamp(&c->prefetch_workers, 1, 32, "prefetch_workers");
    cfg_clamp(&c->log_max_kb, 0, 1048576, "log_max_kb");
    cfg_clamp(&c->refresh_layers, 0, 64, "refresh_layers");
    cfg_clamp(&c->max_upload_mb, 0, INT_MAX, "max_upload_mb");
}

int qm_config_load_uci(qm_config *c, const char *path)
{
    const char *sec = "quarkopen";
    char *v;

    if (!path)
        path = "/etc/config/quarkopen";

    v = uci_get(path, sec, "refresh_token");     copy_opt(c->refresh_token, sizeof(c->refresh_token), v);
    v = uci_get(path, sec, "access_token");      copy_opt(c->access_token, sizeof(c->access_token), v);
    v = uci_get(path, sec, "app_id");            copy_opt(c->app_id, sizeof(c->app_id), v);
    v = uci_get(path, sec, "sign_key");          copy_opt(c->sign_key, sizeof(c->sign_key), v);
    v = uci_get(path, sec, "api_url");           copy_opt(c->api_url, sizeof(c->api_url), v);
    v = uci_get(path, sec, "online_api_url");    copy_opt(c->online_api_url, sizeof(c->online_api_url), v);
    v = uci_get(path, sec, "mountpoint");        copy_opt(c->mountpoint, sizeof(c->mountpoint), v);
    v = uci_get(path, sec, "root_folder_id");    copy_opt(c->root_folder_id, sizeof(c->root_folder_id), v);
    v = uci_get(path, sec, "log_file");          copy_opt(c->log_file, sizeof(c->log_file), v);
    v = uci_get(path, sec, "log_level");         copy_opt(c->log_level, sizeof(c->log_level), v);
    v = uci_get(path, sec, "log_max_kb");
    if (v) { c->log_max_kb = parse_int_str("log_max_kb", v); free(v); }
    v = uci_get(path, sec, "state_file");        copy_opt(c->state_file, sizeof(c->state_file), v);
    v = uci_get(path, sec, "user_agent");        copy_opt(c->user_agent, sizeof(c->user_agent), v);

    v = uci_get(path, sec, "use_online_api");
    if (v) { c->use_online_api = parse_int_str("use_online_api", v); free(v); }
    v = uci_get(path, sec, "allow_other");
    if (v) { c->allow_other = parse_int_str("allow_other", v); free(v); }
    v = uci_get(path, sec, "allow_write");
    if (v) { c->allow_write = parse_int_str("allow_write", v); free(v); }
    v = uci_get(path, sec, "read_only");
    if (v) { c->read_only = parse_int_str("read_only", v); free(v); }
    v = uci_get(path, sec, "debug");
    if (v) { c->debug = parse_int_str("debug", v); free(v); }
    v = uci_get(path, sec, "cache_ttl");
    if (v) { c->cache_ttl = parse_int_str("cache_ttl", v); free(v); }
    v = uci_get(path, sec, "attr_timeout");
    if (v) { c->attr_timeout = parse_int_str("attr_timeout", v); free(v); }
    v = uci_get(path, sec, "dir_cache_size");
    if (v) { c->dir_cache_size = parse_int_str("dir_cache_size", v); free(v); }
    v = uci_get(path, sec, "read_ahead_kb");
    if (v) { c->read_ahead_kb = parse_int_str("read_ahead_kb", v); free(v); }
    v = uci_get(path, sec, "mem_cache_mb");
    if (v) { c->mem_cache_mb = parse_int_str("mem_cache_mb", v); free(v); }
    v = uci_get(path, sec, "cache_dir");         copy_opt(c->cache_dir, sizeof(c->cache_dir), v);
    v = uci_get(path, sec, "cache_max_mb");
    if (v) { c->cache_max_mb = parse_int_str("cache_max_mb", v); free(v); }
    v = uci_get(path, sec, "cache_min_free_mb");
    if (v) { c->cache_min_free_mb = parse_int_str("cache_min_free_mb", v); free(v); }
    v = uci_get(path, sec, "cache_evict_mb");
    if (v) { c->cache_evict_mb = parse_int_str("cache_evict_mb", v); free(v); }
    v = uci_get(path, sec, "dir_cache_persist");
    if (v) { c->dir_cache_persist = parse_int_str("dir_cache_persist", v); free(v); }
    v = uci_get(path, sec, "dir_cache_ttl_hours");
    if (v) { c->dir_cache_ttl_hours = parse_int_str("dir_cache_ttl_hours", v); free(v); }
    v = uci_get(path, sec, "dir_cache_poll_min");
    if (v) { c->dir_cache_poll_min = parse_int_str("dir_cache_poll_min", v); free(v); }
    v = uci_get(path, sec, "file_cache_enable");
    if (v) { c->file_cache_enable = parse_int_str("file_cache_enable", v); free(v); }
    v = uci_get(path, sec, "file_cache_mb");
    if (v) { c->file_cache_mb = parse_int_str("file_cache_mb", v); free(v); }
    v = uci_get(path, sec, "file_cache_block_kb");
    if (v) { c->file_cache_block_kb = parse_int_str("file_cache_block_kb", v); free(v); }
    v = uci_get(path, sec, "prefetch_blocks");
    if (v) { c->prefetch_blocks = parse_int_str("prefetch_blocks", v); free(v); }
    v = uci_get(path, sec, "fuse_workers");
    if (v) { c->fuse_workers = parse_int_str("fuse_workers", v); free(v); }
    v = uci_get(path, sec, "prefetch_workers");
    if (v) { c->prefetch_workers = parse_int_str("prefetch_workers", v); free(v); }
    v = uci_get(path, sec, "refresh_layers");
    if (v) { c->refresh_layers = parse_int_str("refresh_layers", v); free(v); }
    v = uci_get(path, sec, "max_upload_mb");
    if (v) { c->max_upload_mb = parse_int_str("max_upload_mb", v); free(v); }
    /* 保存的刷新路径（UCI list） */
    c->refresh_count = 0;
    uci_get_list(path, sec, "refresh_path", collect_refresh_path, c);

    /* 配置里根本没有 quarkopen section：所有 uci_get 都返回 NULL，全是默认值 */
    if (uci_has_section(path, sec) == 0)
        LOGW("配置 %s 里没有 quarkopen section，全部使用默认值", path);

    if (c->read_only)
        c->allow_write = 0;
    qm_config_validate(c);
    return 0;
}

int qm_config_load_env(qm_config *c)
{
    const char *v;
#define ENVS(env, field)                        \
    v = getenv(env);                            \
    if (v && *v) snprintf(c->field, sizeof(c->field), "%s", v)
#define ENVI(env, field)                        \
    v = getenv(env);                            \
    if (v && *v) c->field = parse_int_str(env, v)

    ENVS("QM_REFRESH_TOKEN", refresh_token);
    ENVS("QM_ACCESS_TOKEN", access_token);
    ENVS("QM_APP_ID", app_id);
    ENVS("QM_SIGN_KEY", sign_key);
    ENVS("QM_API_URL", api_url);
    ENVS("QM_ONLINE_API", online_api_url);
    ENVS("QM_MOUNTPOINT", mountpoint);
    ENVS("QM_ROOT_ID", root_folder_id);
    ENVS("QM_CACHE_DIR", cache_dir);
    ENVI("QM_CACHE_MAX_MB", cache_max_mb);
    ENVI("QM_CACHE_EVICT_MB", cache_evict_mb);
    ENVI("QM_FILE_CACHE", file_cache_enable);
    ENVS("QM_LOG_FILE", log_file);
    ENVS("QM_LOG_LEVEL", log_level);
    ENVI("QM_LOG_MAX_KB", log_max_kb);
    ENVI("QM_ALLOW_WRITE", allow_write);
    ENVI("QM_READ_ONLY", read_only);
    ENVI("QM_DEBUG", debug);
    ENVI("QM_CACHE_TTL", cache_ttl);
    if (c->read_only)
        c->allow_write = 0;
    qm_config_validate(c);
    return 0;
#undef ENVS
#undef ENVI
}

void qm_config_dump(const qm_config *c)
{
    LOGI("config: api=%s online=%s mountpoint=%s root=%s rw=%d cache_ttl=%d",
         c->api_url, c->use_online_api ? "yes" : "no", c->mountpoint,
         c->root_folder_id, c->allow_write, c->cache_ttl);
    LOGI("config: cache_dir=%s max=%dMB min_free=%dMB evict=%dMB dir_persist=%d ttl=%dh poll=%dmin "
         "file_cache=%d block=%dKB",
         c->cache_dir, c->cache_max_mb, c->cache_min_free_mb, c->cache_evict_mb, c->dir_cache_persist,
         c->dir_cache_ttl_hours, c->dir_cache_poll_min, c->file_cache_enable,
         c->file_cache_block_kb);
    if (c->refresh_count > 0) {
        int i;
        LOGI("config: 已保存 %d 个刷新路径", c->refresh_count);
        for (i = 0; i < c->refresh_count; i++)
            LOGI("  [%d] %s", i, c->refresh_paths[i]);
    }
    LOGI("config: token=%s app_id=%s sign_key=%s",
         c->refresh_token[0] ? "set" : "MISSING",
         c->app_id[0] ? "set" : "MISSING",
         c->sign_key[0] ? "set" : "MISSING");
}
