/* quark.h - 夸克网盘 Open API 客户端（对应 OpenList drivers/quark_open） */
#ifndef QM_QUARK_H
#define QM_QUARK_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#define QF_NAME_MAX 512
#define QF_FID_MAX 64

typedef struct {
    char fid[QF_FID_MAX];
    char parent_fid[QF_FID_MAX];
    char name[QF_NAME_MAX];
    int64_t size;
    int is_dir;
    int64_t updated_at; /* ms */
    int64_t created_at; /* ms */
    char *thumb;        /* 可能为 NULL */
} qfile;

typedef struct {
    qfile *items;
    int count;
    int cap;
} qfile_list;

typedef struct {
    char api_url[256];
    char online_api_url[256];
    char refresh_token[512];
    char access_token[1024];
    char app_id[128];
    char sign_key[256];
    char user_id[64];
    int use_online_api;
    char user_agent[160];
    int timeout;
} qquark;

typedef struct {
    char *url;
    char *cookie;
} qlink;

/* 网盘容量（/open/v1/user/get_vip_info） */
typedef struct {
    int64_t used;        /* 已用字节 */
    int64_t capacity;    /* 总容量字节 */
    int64_t expires_in;  /* 会员到期时间（毫秒时间戳） */
    char vip_type[32];   /* NORMAL / SVIP 等 */
} qcapacity;

/* ------------------------------------------------------- 生命周期 */
qquark *quark_new(void);
void quark_free(qquark *q);
/* 载入 token；返回 0 成功，失败写 err */
int quark_init(qquark *q, char *err, size_t errcap);
/* 校验登录并拿 user_id */
int quark_user_info(qquark *q, char *err, size_t errcap);
/* 查询网盘真实容量；成功返回 0 并写 out，失败写 err */
int quark_capacity(qquark *q, qcapacity *out, char *err, size_t errcap);
/* 用 refresh_token 换 access_token（在线 API） */
int quark_refresh_token(qquark *q, char *err, size_t errcap);

/* ------------------------------------------------------- 目录 / 文件 */
/* 返回 0 成功，list 需 qfile_list_free() */
int quark_list(qquark *q, const char *parent_fid, qfile_list *list, char *err, size_t errcap);
/* 统一目录读取：内存→磁盘→API 三级缓存，命中回填。
 * READDIR/LOOKUP 都应走这里；返回 0 成功，list 需 qfile_list_free()。 */
int quark_list_dir(qquark *q, const char *parent_fid, qfile_list *list, char *err, size_t errcap);
void qfile_list_free(qfile_list *l);
void qfile_free(qfile *f);
/* 在 parent 下按名字找，找到返回 1 并写 out */
int quark_find(qquark *q, const char *parent_fid, const char *name, qfile *out, char *err, size_t errcap);
/* 同上，但对服务端延迟做重试（建目录/上传后立刻查要用这个） */
int quark_find_retry(qquark *q, const char *parent_fid, const char *name, qfile *out,
                     char *err, size_t errcap);
/* 逐级解析绝对路径（"/a/b"）；存在返回 1，out 可为 NULL */
int quark_resolve(qquark *q, const char *path, qfile *out, char *err, size_t errcap);
/* 解析父目录 fid + 叶子名；成功返回 0 */
int quark_resolve_parent(qquark *q, const char *path, char *parent_fid, size_t pcap,
                         char *leaf, size_t lcap, char *err, size_t errcap);
/* 取下载直链；成功 0，link 需 quark_link_free() */
int quark_download_link(qquark *q, const char *fid, qlink *link, char *err, size_t errcap);
void quark_link_free(qlink *l);

/* ------------------------------------------------------- 写操作 */
int quark_mkdir(qquark *q, const char *parent_fid, const char *name,
                char *out_fid, size_t fidcap, char *err, size_t errcap);
int quark_rename(qquark *q, const char *fid, const char *new_name, char *err, size_t errcap);
int quark_move(qquark *q, const char *fid, const char *dst_parent_fid, char *err, size_t errcap);
int quark_delete(qquark *q, const char *fid, char *err, size_t errcap);
/* 上传本地文件到 parent_fid；成功 0 */
int quark_upload(qquark *q, const char *local_path, const char *parent_fid,
                 const char *name, char *out_fid, size_t fidcap, char *err, size_t errcap);

/* 会话缓存失效（目录列表变更后调用） */
void quark_cache_flush(qquark *q);
/* 用一份新列表整体替换内存目录缓存（磁盘缓存刷新后同步调用） */
void quark_cache_replace(const char *fid, const qfile_list *list);
/* 清空全部内存目录缓存（磁盘全量失效/TTL 到期后同步调用） */
void quark_cache_flush_all(void);
/* 写操作成功后乐观更新内存目录缓存（父目录缓存存在时才更新） */
void quark_cache_upsert(const char *parent_fid, const qfile *f);
void quark_cache_invalidate(const char *parent_fid);
/* 配置目录缓存：ttl 秒（0=不缓存）、limit 条数 */
void quark_cache_config(int ttl_sec, int limit);
/* 内存目录缓存字节上限（0=不限）；超限时从最旧的目录开始淘汰 */
void quark_cache_set_mem_limit(int64_t max_bytes);
/* 启动预热：把磁盘已缓存目录树加载进内存（只读磁盘，不打 API） */
int quark_prewarm_cache(void);

#endif
