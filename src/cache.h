/* cache.h - 磁盘缓存：目录缓存持久化 + 文件块缓存 + 容量控制
 *
 * 设计目标：尽量减少网盘请求。
 *
 *  目录缓存  <cache_dir>/dirs/<md5(fid)>.idx
 *            每条记录：fid, parent_fid, name, size, is_dir, updated_at, created_at
 *            带写入时间戳，超过 dir_cache_ttl_hours 视为过期，整体重拉。
 *
 *  文件缓存  <cache_dir>/files_<N>MB/<md5(fid)>/<blockIndex>.blk
 *            按固定块（默认 8MB）落盘，读文件时优先命中本地块。
 *            目录名带块大小，改块大小自动隔离旧缓存；每块用单调递增
 *            访问序号记录访问顺序，LRU 淘汰（不依赖会被截断的 mtime）。
 *
 *  容量控制  总占用超过 cache_max_mb 或磁盘剩余低于 cache_min_free_mb 时，
 *            按最久未访问顺序删块，直到回到阈值以下。
 */
#ifndef QM_CACHE_H
#define QM_CACHE_H

#include <stddef.h>
#include <stdint.h>

#include "quark.h"
#include "util.h"

/* ------------------------------------------------------------ 生命周期 */
/* 初始化缓存目录结构；成功返回 0 */
int cache_init(const qm_config *cfg);
void cache_shutdown(void);

/* 缓存是否可用（未启用或目录不可写时为 0） */
int cache_available(void);

/* ------------------------------------------------------------ 目录缓存 */
/* 读目录缓存；命中返回 0 并填充 list（调用方负责 qfile_list_free）。
 * 未命中或已过期返回 -1。 */
int cache_dir_get(const char *fid, qfile_list *list);

/* 同 cache_dir_get，同时返回所读缓存文件的磁盘签名（mtime_ns + 文件大小）。
 * 签名用于回填内存缓存时记录版本，主进程据此判断独立进程是否重写过
 * 该目录的磁盘缓存（cacherefresh / refreshlayers）。sig 可为 NULL。 */
int cache_dir_get_sig(const char *fid, qfile_list *list,
                      int64_t *mtime_ns, int64_t *size);

/* 取目录缓存文件的磁盘签名。返回 0 表示文件存在并已填充签名，
 * -1 表示缓存未启用或文件不存在。 */
int cache_dir_signature(const char *fid, int64_t *mtime_ns, int64_t *size);

/* 写目录缓存（dir_cache_persist 关闭时只更新内存计数） */
void cache_dir_put(const char *fid, const qfile_list *list);

/* 把单个条目插入/更新到某个目录的磁盘缓存（写穿）。
 * 目录缓存不存在时不创建（避免用不完整列表覆盖真实目录内容）。
 * 返回 0 表示已更新，-1 表示未命中缓存或未启用。 */
int cache_dir_upsert(const char *fid, const qfile *f);

/* 让某个目录缓存失效；fid 为 NULL 时全部失效 */
void cache_dir_invalidate(const char *fid);

/* 全量失效（手动刷新 / TTL 到期轮询时用） */
void cache_dir_invalidate_all(void);

/* ------------------------------------------------------------ 文件块缓存 */
/* 块大小（字节） */
size_t cache_block_size(void);

/* 读一个块。命中返回实际读到的字节数（>0），未命中返回 -1。
 * offset 会对齐到块边界。 */
int cache_file_read(const char *fid, int64_t offset, char *buf, size_t want);

/* 同 cache_file_read，但带文件总大小：会校验磁盘上的块大小是否等于期望值
 * （整块 = block_size，末块 = file_size - 块起点），不符则删除坏块并按未命中处理。
 * file_size < 0 表示未知（不做校验）。 */
int cache_file_read_ex(const char *fid, int64_t offset, char *buf, size_t want,
                       int64_t file_size);

/* 某个块是否已完整缓存（供后台预读做二次检查，避免重复下载） */
int cache_file_has(const char *fid, int64_t block_index);

/* 同 cache_file_has，带文件总大小做完整性校验（残缺块不算命中，会被删除）。 */
int cache_file_has_ex(const char *fid, int64_t block_index, int64_t file_size);

/* 把一个块写入缓存。返回 0 成功；-1 表示未写（容量不足或未启用）。 */
int cache_file_write(const char *fid, int64_t block_index, const char *data, size_t len);

/* 同 cache_file_write，带文件总大小：只接受大小等于期望值的完整块，
 * 半截块直接拒绝（返回 -1），避免残缺块被当成完整块长期命中。 */
int cache_file_write_ex(const char *fid, int64_t block_index, const char *data, size_t len,
                        int64_t file_size);

/* 让某文件的全部块失效 */
void cache_file_invalidate(const char *fid);

/* ------------------------------------------------------------ 容量管理 */
/* 触发一次淘汰，使占用回到阈值内。返回删除的字节数。 */
int64_t cache_evict(void);
/* 腾出至少 need 字节（给即将写入的数据用） */
int64_t cache_evict_for(int64_t need);

/* 统计：当前占用字节数 / 文件数 */
void cache_stats(int64_t *bytes, int *files, int64_t *dir_entries);

/* 手动清空全部缓存；返回释放的字节数 */
int64_t cache_purge(void);

/* 只释放文件块缓存（所有 files_* 目录），保留目录缓存（.idx）；返回释放的字节数 */
int64_t cache_purge_blocks(void);

/* 只清空目录缓存（.idx）并同步清掉内存目录缓存，文件块缓存保留；返回释放的字节数 */
int64_t cache_purge_dirs(void);

/* ------------------------------------------------------------ 后台维护 */
/* 启动轮询线程：按 dir_cache_poll_min 周期刷新目录缓存，
 * 按 dir_cache_ttl_hours 做全量失效。需要在 cache_init 后调用。 */
int cache_start_poller(qquark *q);
void cache_stop_poller(void);

/* ------------------------------------------------------------ 全盘重建 */
/* 重建进度 */
typedef struct {
    int running;            /* 是否正在跑 */
    int dirs_done;          /* 已缓存目录数 */
    int dirs_total_est;     /* 估算总数（动态增长） */
    int files_seen;         /* 遍历到的文件数 */
    int failed;             /* 失败目录数 */
    int unchanged;          /* 未变化、直接复用缓存的目录数 */
    int changed;            /* 有变化、已更新的目录数 */
    int64_t started_ms;     /* 开始时间 */
    int64_t finished_ms;    /* 结束时间（0 表示未结束） */
    char current[256];      /* 当前正在处理的路径，便于观察 */
    char last_error[256];
    char op_name[32];       /* 操作类型："全盘重建" / "按层刷新" */
    char op_path[256];      /* 操作的起始路径 */
    int  op_depth;          /* 层数，0=不限 */
} cache_rebuild_stat;

/* 递归遍历整个网盘，重建所有目录缓存。
 * 同步执行，返回 0 成功。root_fid 为起点（一般传 "0"）。
 * 会先清空旧缓存。进度可通过 cache_rebuild_status() 查询。
 *
 * 夸克 API 有速率限制（errno=429），遍历太快会被限流，
 * 所以内部带节流与退避重试。interval_ms 为每个目录之间的最小间隔。 */
int cache_rebuild_all(qquark *q, const char *root_fid, char *err, size_t errcap);
void cache_rebuild_set_interval(int ms);

/* 按层级刷新：从 start_fid 开始，最多往下 max_depth 层（含起点那一层）。
 * max_depth=0 表示不限层数。与全盘重建的区别：不清空旧缓存，只更新范围内。
 * start_path 用于显示进度，一般传 "/" 或该目录的实际路径。 */
int cache_refresh_layers(qquark *q, const char *start_fid, const char *start_path,
                         int max_depth, char *err, size_t errcap);

/* 读取当前重建进度 */
void cache_rebuild_status(cache_rebuild_stat *out);

/* 请求中止正在进行的重建（线程安全） */
void cache_rebuild_cancel(void);

/* 后台启动重建，立即返回；已在跑则返回 -1 */
int cache_rebuild_async(qquark *q, const char *root_fid);

#endif
