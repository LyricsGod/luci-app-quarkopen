/* util.h - 日志、字符串、路径、时间、配置 */
#ifndef QM_UTIL_H
#define QM_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* ------------------------------------------------------------ 日志 */
typedef enum { QM_ERR = 0, QM_WARN, QM_INFO, QM_DBG } qm_level;

void qm_log_set_level(qm_level lv);
void qm_log_set_file(const char *path);
/* 设置日志文件及大小上限（KB，0=不限） */
void qm_log_set_file_ex(const char *path, int max_kb);
qm_level qm_log_level(void);
void qm_logf(qm_level lv, const char *fmt, ...);

#define LOGE(...) qm_logf(QM_ERR, __VA_ARGS__)
#define LOGW(...) qm_logf(QM_WARN, __VA_ARGS__)
#define LOGI(...) qm_logf(QM_INFO, __VA_ARGS__)
#define LOGD(...) qm_logf(QM_DBG, __VA_ARGS__)

/* ------------------------------------------------------------ 字符串 */
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
char *str_printf(const char *fmt, ...);
int str_starts(const char *s, const char *pfx);
int str_ends(const char *s, const char *sfx);
void str_trim(char *s);
/* URL 百分号编码；space_as_plus=0 时空格编成 %20 */
char *url_encode(const char *s, int space_as_plus);

/* 动态字符串缓冲 */
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} sbuf;

void sb_init(sbuf *b);
void sb_free(sbuf *b);
void sb_add(sbuf *b, const char *s, size_t n);
void sb_adds(sbuf *b, const char *s);
void sb_addf(sbuf *b, const char *fmt, ...);
void sb_reset(sbuf *b);
char *sb_take(sbuf *b);

/* ------------------------------------------------------------ 路径 */
void path_join(char *out, size_t cap, const char *a, const char *b);
const char *path_base(const char *p);
/* 规范化：合并多余 /，去掉尾 /，结果始终以 / 开头 */
void path_norm(const char *in, char *out, size_t cap);
int mkdir_p(const char *path, mode_t mode);

/* ------------------------------------------------------------ 时间 */
int64_t now_ms(void);
/* 进程内时长计时（TTL / 冷却 / 直链过期等）：CLOCK_MONOTONIC，不受 NTP 校时跳变影响。
 * now_ms() 仍是墙上时间（CLOCK_REALTIME），只用于落盘时间戳，不要拿它做时长。 */
int64_t mono_ms(void);
void sleep_ms(int ms);

/* ------------------------------------------------------------ 配置 */
#define QM_MAX_REFRESH_PATHS 32

typedef struct {
    /* 账号 */
    char refresh_token[512];
    char access_token[1024];
    char app_id[128];
    char sign_key[256];
    char api_url[256];
    char online_api_url[256];
    int use_online_api;
    /* 挂载 */
    char mountpoint[256];
    char root_folder_id[64];
    int allow_other;
    int read_only;
    int allow_write;
    int debug;
    int cache_ttl;
    int attr_timeout;
    int dir_cache_size;
    int read_ahead_kb;
    int mem_cache_mb;
    /* 缓存 */
    char cache_dir[256];        /* 缓存根目录，必须在大容量盘上 */
    int cache_max_mb;           /* 缓存总容量上限（MB），0=不限 */
    int cache_min_free_mb;      /* 磁盘保留空间（MB），低于此值停止写缓存 */
    int cache_evict_mb;         /* 触发淘汰时一次性释放的缓存量（MB），避免逐块抖动 */
    int dir_cache_persist;      /* 目录缓存是否落盘 */
    int dir_cache_ttl_hours;    /* 目录缓存有效期（小时），到期全量刷新 */
    int dir_cache_poll_min;     /* 目录轮询间隔（分钟），0=不轮询 */
    int file_cache_enable;      /* 文件块缓存开关 */
    int file_cache_mb;          /* 单个文件缓存上限（MB），0=不限制单文件 */
    int file_cache_block_kb;    /* 缓存块大小（KB） */
    int prefetch_blocks;        /* 顺序读时后台预读后续块数，0=关闭（借鉴 rclone downloader） */
    int fuse_workers;           /* FUSE 请求处理线程数 */
    int prefetch_workers;       /* 顺序预读并发线程数 */
    char log_file[256];
    char log_level[16];
    int log_max_kb;             /* 日志文件大小上限（KB），0=不限，超限自动截断保留新日志 */
    char state_file[256];
    char user_agent[160];
    int max_upload_mb;
    /* 刷新路径（定时 invalidate） */
    char refresh_paths[QM_MAX_REFRESH_PATHS][192];
    int refresh_count;
    int refresh_layers;
} qm_config;

void qm_config_defaults(qm_config *c);
int qm_config_load_uci(qm_config *c, const char *path);
int qm_config_load_env(qm_config *c);
void qm_config_dump(const qm_config *c);

/* 简单 UCI 读取：返回 malloc 字符串，不存在返回 NULL */
char *uci_get(const char *file, const char *section, const char *option);

/* 读取 UCI list（同一 option 出现多次）：逐条回调。
 * 返回读到的条目数。 */
typedef void (*uci_list_cb)(const char *value, void *user);
int uci_get_list(const char *file, const char *section, const char *option,
                 uci_list_cb cb, void *user);

#endif
