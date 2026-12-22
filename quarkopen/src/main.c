/* main.c - quarkopen 主程序
 *
 * 用法：
 *   quarkopen run          前台运行并挂载（调试）
 *   quarkopen daemon       后台运行并挂载
 *   quarkopen stop         卸载并退出
 *   quarkopen status       查看状态
 *   quarkopen check        只校验登录
 *   quarkopen ls [path]    列出目录（不进 FUSE，直接打 API）
 *   quarkopen get <remote> <local>   直接下载一个文件
 */
#include "cache.h"
#include "fs.h"
#include "hash.h"
#include "http.h"
#include "json.h"
#include "quark.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef QM_VERSION
#define QM_VERSION "1.0.0"
#endif
#define QM_PIDFILE "/var/run/quarkopen.pid"

/* pidfile 路径。默认 /var/run/quarkopen.pid；测试/多实例可用 QM_PIDFILE 覆盖，
 * 否则沙箱里的测试实例退出时会 unlink 掉正在运行的守护进程的 pidfile。 */
static const char *pidfile_path(void)
{
    const char *p = getenv("QM_PIDFILE");
    return (p && *p) ? p : QM_PIDFILE;
}
/* statfs().f_type == 0x65735546 即说明该路径是一个 FUSE 挂载点 */
#ifndef FUSE_SUPER_MAGIC
#define FUSE_SUPER_MAGIC 0x65735546
#endif

static qm_config g_cfg;
static volatile sig_atomic_t g_stop = 0;

/* 信号处理函数只置标志（async-signal-safe），真正的收尾由 fs.c 主循环看到
 * g_stop 后退出 qm_fs_run，再回到 do_mount_foreground 做清理。 */
static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void apply_config_to_quark(qquark *q)
{
    snprintf(q->api_url, sizeof(q->api_url), "%s", g_cfg.api_url);
    snprintf(q->online_api_url, sizeof(q->online_api_url), "%s", g_cfg.online_api_url);
    snprintf(q->refresh_token, sizeof(q->refresh_token), "%s", g_cfg.refresh_token);
    snprintf(q->access_token, sizeof(q->access_token), "%s", g_cfg.access_token);
    snprintf(q->app_id, sizeof(q->app_id), "%s", g_cfg.app_id);
    snprintf(q->sign_key, sizeof(q->sign_key), "%s", g_cfg.sign_key);
    snprintf(q->user_agent, sizeof(q->user_agent), "%s", g_cfg.user_agent);
    q->use_online_api = g_cfg.use_online_api;
}

/* JSON 字符串转义：处理 " \ 以及 < 0x20 的控制字符，保证任何内容都输出合法 JSON。
 * 返回 malloc 字符串，失败返回 NULL。 */
static char *json_escape(const char *s)
{
    static const char hex[] = "0123456789abcdef";
    size_t n = 0;
    const unsigned char *p;
    char *out;
    char *o;

    if (!s)
        return xstrdup("");
    for (p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\')
            n += 2;
        else if (*p < 0x20)
            n += 6;                  /* \u00XX */
        else
            n += 1;
    }
    out = (char *)malloc(n + 1);
    if (!out)
        return NULL;
    o = out;
    for (p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') {
            *o++ = '\\';
            *o++ = (char)*p;
        } else if (*p < 0x20) {
            *o++ = '\\';
            *o++ = 'u';
            *o++ = '0';
            *o++ = '0';
            *o++ = hex[*p >> 4];
            *o++ = hex[*p & 15];
        } else {
            *o++ = (char)*p;
        }
    }
    *o = '\0';
    return out;
}

static void save_token_state(qquark *q)
{
    const char *path = g_cfg.state_file[0] ? g_cfg.state_file : "/etc/quarkopen/state.json";
    char tmp[300];
    char dir[256];
    char *slash;
    char *rt, *at, *aid, *sk, *uid;
    FILE *fp;
    int fd;
    int failed = 0;

    if (!q->refresh_token[0] || !q->access_token[0])
        return;

    /* 先转义，保证写出去的 JSON 一定合法（token 里出现 " 或 \ 也不会写坏文件） */
    rt = json_escape(q->refresh_token);
    at = json_escape(q->access_token);
    aid = json_escape(q->app_id);
    sk = json_escape(q->sign_key);
    uid = json_escape(q->user_id);
    if (!rt || !at || !aid || !sk || !uid) {
        LOGW("内存不足，token 状态未保存");
        goto out_free;
    }

    snprintf(dir, sizeof(dir), "%s", path);
    slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdir_p(dir, 0700);
    }

    /* 原子写：先写 path.tmp，fflush + fsync 落盘后 rename 覆盖正式文件。
     * open 一步到位就是 0600（不再先 0666 再 chmod，没有 chmod 竞态窗口）；
     * 任何时刻崩溃/断电，正式文件要么是旧的完整内容，要么是新的完整内容。 */
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        LOGW("无法写入 token 状态 %s: %s", tmp, strerror(errno));
        goto out_free;
    }
    /* 复用的旧 tmp 文件权限可能不是 0600；对已持有的 fd 补一次，不存在竞态 */
    (void)fchmod(fd, 0600);
    fp = fdopen(fd, "w");
    if (!fp) {
        LOGW("fdopen %s 失败: %s", tmp, strerror(errno));
        close(fd);
        unlink(tmp);
        goto out_free;
    }
    if (fprintf(fp,
                "{\n  \"refresh_token\": \"%s\",\n  \"access_token\": \"%s\",\n"
                "  \"app_id\": \"%s\",\n  \"sign_key\": \"%s\",\n  \"user_id\": \"%s\"\n}\n",
                rt, at, aid, sk, uid) < 0)
        failed = 1;
    if (fflush(fp) != 0)
        failed = 1;
    if (fsync(fileno(fp)) != 0)
        failed = 1;
    if (fclose(fp) != 0)
        failed = 1;
    if (failed) {
        LOGW("写入 token 状态 %s 失败: %s", tmp, strerror(errno));
        unlink(tmp);
        goto out_free;
    }
    if (rename(tmp, path) != 0) {
        LOGW("无法替换 token 状态 %s: %s", path, strerror(errno));
        unlink(tmp);
        goto out_free;
    }
    LOGD("token 已保存到 %s", path);

out_free:
    free(rt);
    free(at);
    free(aid);
    free(sk);
    free(uid);
}

static void load_token_state(qquark *q)
{
    const char *path = g_cfg.state_file[0] ? g_cfg.state_file : "/etc/quarkopen/state.json";
    FILE *fp;
    char *buf;
    long len;
    jval *jv;
    char err[128];

    fp = fopen(path, "r");
    if (!fp)
        return;                    /* 没有状态文件是正常情况（首次运行） */
    fseek(fp, 0, SEEK_END);
    len = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (len <= 0 || len > 65536) {
        LOGW("token 状态 %s 大小异常（%ld 字节），忽略", path, len);
        fclose(fp);
        return;
    }
    buf = (char *)malloc((size_t)len + 1);
    if (!buf) {
        LOGW("内存不足，无法读取 token 状态 %s", path);
        fclose(fp);
        return;
    }
    if (fread(buf, 1, (size_t)len, fp) != (size_t)len) {
        LOGW("读取 token 状态 %s 失败", path);
        free(buf);
        fclose(fp);
        return;
    }
    buf[len] = '\0';
    fclose(fp);
    err[0] = '\0';
    jv = json_parse(buf, (size_t)len, err, sizeof(err));
    free(buf);
    if (!jv) {
        LOGW("token 状态 %s 解析失败: %s", path, err[0] ? err : "未知错误");
        return;
    }
    {
        const char *rt = json_str(json_get(jv, "refresh_token"));
        const char *at = json_str(json_get(jv, "access_token"));
        const char *aid = json_str(json_get(jv, "app_id"));
        const char *sk = json_str(json_get(jv, "sign_key"));
        if (*rt)
            snprintf(q->refresh_token, sizeof(q->refresh_token), "%s", rt);
        if (*at)
            snprintf(q->access_token, sizeof(q->access_token), "%s", at);
        if (*aid)
            snprintf(q->app_id, sizeof(q->app_id), "%s", aid);
        if (*sk)
            snprintf(q->sign_key, sizeof(q->sign_key), "%s", sk);
    }
    json_free(jv);
}

/* ------------------------------------------------------------ 子命令 */
static int cmd_check(void)
{
    qquark *q = quark_new();
    char err[512];
    int rc;

    if (!q) {
        fprintf(stderr, "内存不足\n");
        return 1;
    }
    apply_config_to_quark(q);
    load_token_state(q);
    rc = quark_init(q, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "登录失败: %s\n", err);
        quark_free(q);
        return 1;
    }
    printf("登录成功 user_id=%s\n", q->user_id);
    save_token_state(q);
    quark_free(q);
    return 0;
}

static int cmd_ls(const char *path)
{
    qquark *q = quark_new();
    char err[512];
    qfile_list l;
    qfile f;
    int i;

    if (!q) {
        fprintf(stderr, "内存不足\n");
        return 1;
    }
    apply_config_to_quark(q);
    load_token_state(q);
    if (quark_init(q, err, sizeof(err)) != 0) {
        fprintf(stderr, "登录失败: %s\n", err);
        quark_free(q);
        return 1;
    }
    memset(&f, 0, sizeof(f));
    if (!path || !*path)
        path = "/";
    if (quark_resolve(q, path, &f, err, sizeof(err)) <= 0) {
        fprintf(stderr, "路径不存在: %s\n", path);
        quark_free(q);
        return 1;
    }
    if (!f.is_dir) {
        printf("%-10s %12lld  %s\n", "FILE", (long long)f.size, f.name);
        qfile_free(&f);
        quark_free(q);
        return 0;
    }
    memset(&l, 0, sizeof(l));
    if (quark_list(q, f.fid, &l, err, sizeof(err)) != 0) {
        fprintf(stderr, "列目录失败: %s\n", err);
        qfile_free(&f);
        quark_free(q);
        return 1;
    }
    for (i = 0; i < l.count; i++) {
        printf("%-10s %12lld  %s\n", l.items[i].is_dir ? "DIR" : "FILE",
               (long long)l.items[i].size, l.items[i].name);
    }
    printf("共 %d 项\n", l.count);
    qfile_list_free(&l);
    qfile_free(&f);
    quark_free(q);
    return 0;
}

typedef struct {
    int fd;
    long long got;
    long long total;
} dl_ctx;

/* get 命令的分块大小。整文件 GET（不带 Range，或开放式 Range: bytes=0-）
 * 会被 CDN 限速到 ~0.1MB/s，只有带明确范围的 Range 请求才能跑满带宽，
 * 所以这里按块请求（与 FUSE 读路径一致）。块大一些可以摊薄每个请求的固定开销：
 * 实测同一文件 8MB 块 16MB/s、32MB 块 34MB/s、64MB 块 43MB/s。 */
#define QM_GET_CHUNK (64 * 1024 * 1024)

static size_t dl_write_cb(char *data, size_t size, size_t nmemb, void *user)
{
    dl_ctx *c = (dl_ctx *)user;
    size_t n = size * nmemb;
    size_t written = 0;
    while (written < n) {
        ssize_t w = write(c->fd, data + written, n - written);
        if (w <= 0) {
            if (errno == EINTR)
                continue;
            return 0;
        }
        written += (size_t)w;
    }
    c->got += (long long)n;
    return n;
}

static int cmd_get(const char *remote, const char *local)
{
    qquark *q = quark_new();
    char err[512];
    qfile f;
    qlink link;
    int fd;
    char hdrs[1024];
    dl_ctx ctx;
    int64_t off = 0;
    int attempt = 0;
    int link_refreshed = 0;

    if (!q) {
        fprintf(stderr, "内存不足\n");
        return 1;
    }
    apply_config_to_quark(q);
    load_token_state(q);
    if (quark_init(q, err, sizeof(err)) != 0) {
        fprintf(stderr, "登录失败: %s\n", err);
        quark_free(q);
        return 1;
    }
    memset(&f, 0, sizeof(f));
    if (quark_resolve(q, remote, &f, err, sizeof(err)) <= 0) {
        fprintf(stderr, "路径不存在: %s\n", remote);
        quark_free(q);
        return 1;
    }
    if (f.is_dir) {
        fprintf(stderr, "是目录: %s\n", remote);
        qfile_free(&f);
        quark_free(q);
        return 1;
    }
    if (quark_download_link(q, f.fid, &link, err, sizeof(err)) != 0) {
        fprintf(stderr, "取直链失败: %s\n", err);
        qfile_free(&f);
        quark_free(q);
        return 1;
    }
    fd = open(local, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "无法写 %s: %s\n", local, strerror(errno));
        quark_link_free(&link);
        qfile_free(&f);
        quark_free(q);
        return 1;
    }
    ctx.fd = fd;
    ctx.got = 0;
    ctx.total = f.size;

    while (off < f.size) {
        int64_t end = off + QM_GET_CHUNK - 1;
        long status = 0;
        int rc;

        if (end >= f.size)
            end = f.size - 1;
        snprintf(hdrs, sizeof(hdrs),
                 "Range: bytes=%lld-%lld\r\nUser-Agent: %s\r\nCookie: %s",
                 (long long)off, (long long)end,
                 g_cfg.user_agent, link.cookie ? link.cookie : "");
        ctx.got = 0;
        rc = http_get_stream(link.url, hdrs, dl_write_cb, &ctx, &status,
                             err, sizeof(err));
        if (rc != 0) {
            /* 网络抖动：已经写入的部分算数，从新的偏移重试 */
            off += ctx.got;
            if (++attempt <= 4) {
                sleep_ms(500);
                continue;
            }
            fprintf(stderr, "下载失败: %s\n", err);
            goto get_fail;
        }
        if (status == 401 || status == 403 || status == 416 ||
            (status != 206 && !(status == 200 && off == 0))) {
            /* 直链失效或响应不是 Range 应答：丢掉本次写入的数据，重取直链再试 */
            if (link_refreshed >= 2) {
                fprintf(stderr, "下载失败: HTTP %ld\n", status);
                goto get_fail;
            }
            link_refreshed++;
            ftruncate(fd, (off_t)off);
            lseek(fd, (off_t)off, SEEK_SET);
            quark_link_free(&link);
            if (quark_download_link(q, f.fid, &link, err, sizeof(err)) != 0) {
                fprintf(stderr, "取直链失败: %s\n", err);
                goto get_fail;
            }
            continue;
        }
        if (ctx.got == 0) {
            fprintf(stderr, "下载失败: 服务端返回 0 字节（偏移 %lld）\n", (long long)off);
            goto get_fail;
        }
        off += ctx.got;
        attempt = 0;
    }
    close(fd);
    printf("已保存 %s (%lld 字节)\n", local, (long long)off);
    quark_link_free(&link);
    qfile_free(&f);
    quark_free(q);
    return 0;

get_fail:
    close(fd);
    unlink(local);
    quark_link_free(&link);
    qfile_free(&f);
    quark_free(q);
    return 1;
}

/* ------------------------------------------------------------ 挂载 */
static pid_t read_pidfile(void)
{
    FILE *fp = fopen(pidfile_path(), "r");
    long pid;
    if (!fp)
        return 0;
    if (fscanf(fp, "%ld", &pid) != 1)
        pid = 0;
    fclose(fp);
    return (pid_t)pid;
}

static int write_pidfile(void)
{
    FILE *fp = fopen(pidfile_path(), "w");
    if (!fp)
        return -1;
    fprintf(fp, "%d\n", (int)getpid());
    fclose(fp);
    return 0;
}

/* 是否是一个「活的」FUSE 挂载点。
 * 用 statfs() + FUSE_SUPER_MAGIC 判断，比解析 /proc/mounts 可靠：挂载点里的空格、
 * \040 转义、尾斜杠都不用自己处理（原来按空格切字段，遇到带空格的挂载点会判错）。
 * statfs 失败（ENOENT=目录不存在、ENOTCONN=守护进程没了的残留挂载）一律算未挂载；
 * 残留的死挂载由 is_dead_fuse() 单独识别并清理。 */
static int is_mounted(const char *mp)
{
    struct statfs st;

    if (!mp || !*mp)
        return 0;
    if (statfs(mp, &st) != 0)
        return 0;
    return (unsigned long)st.f_type == (unsigned long)FUSE_SUPER_MAGIC;
}

/* 无主 FUSE：内核里的挂载记录还在，但守护进程已经没了，stat() 会报 ENOTCONN（或 EIO）。
 * 这种残留挂载会让 is_mounted()（statfs 失败）判成"未挂载"，但直接 mount 会被 EBUSY
 * 拒绝而启动不了，必须先 umount2(MNT_DETACH) 摘掉。 */
static int is_dead_fuse(const char *mp)
{
    struct stat st;

    if (!mp || !*mp)
        return 0;
    if (stat(mp, &st) == 0)
        return 0;
    return errno == ENOTCONN || errno == EIO;
}

/* pidfile 归属校验：读 /proc/<pid>/cmdline，必须含 quarkopen 才认为是我们的守护进程。
 * 守护进程崩溃后 pidfile 会残留，pid 被复用时盲 kill 会打到无关进程上。
 * 读不到（进程已退出 / 僵尸）或不含 quarkopen 一律返回 0（调用方只清 pidfile，不 kill）。 */
static int pid_is_quarkopen(pid_t pid)
{
    char path[64];
    char buf[512];
    ssize_t n;
    ssize_t i;
    ssize_t start = 0;
    int fd;

    if (pid <= 0)
        return 0;
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    /* cmdline 用 \0 分隔各参数，逐段按 C 字符串找 quarkopen */
    for (i = 0; i <= n; i++) {
        if (i == n || buf[i] == '\0') {
            if (i > start && strstr(buf + start, "quarkopen") != NULL)
                return 1;
            start = i + 1;
        }
    }
    return 0;
}

static int do_mount_foreground(void)
{
    qquark *q;
    char err[512];
    int rc;

    q = quark_new();
    if (!q) {
        LOGE("内存不足");
        return 1;
    }
    apply_config_to_quark(q);
    load_token_state(q);
    if (quark_init(q, err, sizeof(err)) != 0) {
        LOGE("登录失败: %s", err);
        quark_free(q);
        return 1;
    }
    save_token_state(q);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    /* 初始化磁盘缓存；失败不影响挂载，只是退化成直连网盘 */
    cache_init(&g_cfg);
    if (cache_available())
        cache_start_poller(q);

    write_pidfile();
    rc = qm_fs_run(&g_cfg, q, &g_stop);
    unlink(pidfile_path());
    cache_shutdown();
    save_token_state(q);
    quark_free(q);
    return rc == 0 ? 0 : 1;
}

/* 挂载前把残留的无主 FUSE 摘掉，否则 mount() 会 EBUSY 起不来。
 * 返回 0=可以继续挂载，1=有活着的挂载或摘不掉，调用方应报错退出。 */
static int clear_stale_mount(const char *mp)
{
    if (is_mounted(mp)) {
        /* 已挂载：再探测是不是守护进程已经没了的死挂载 */
        if (!is_dead_fuse(mp)) {
            fprintf(stderr, "%s 已挂载，先 quarkopen stop\n", mp);
            return 1;
        }
        LOGW("%s 是无主 FUSE 残留挂载，自动 umount2(MNT_DETACH)", mp);
    } else if (is_dead_fuse(mp)) {
        /* statfs 失败（ENOTCONN）时 is_mounted 会判成"未挂载"，但内核里的挂载记录还在 */
        LOGW("%s 残留无主 FUSE 挂载，自动 umount2(MNT_DETACH)", mp);
    } else {
        return 0;                   /* 真的没挂载：无需先建挂载点，qm_fs_run 会建 */
    }
    if (umount2(mp, MNT_DETACH) != 0) {
        fprintf(stderr, "自动卸载残留挂载 %s 失败: %s\n", mp, strerror(errno));
        return 1;
    }
    return 0;
}

static int cmd_run(int background)
{
    if (clear_stale_mount(g_cfg.mountpoint) != 0)
        return 1;

    if (!background)
        return do_mount_foreground();

    {
        pid_t pid = fork();
        if (pid < 0) {
            fprintf(stderr, "fork 失败: %s\n", strerror(errno));
            return 1;
        }
        if (pid > 0) {
            /* 等子进程把挂载做完。
             * 判断子进程是否已退出必须用 waitpid：子进程退出后是僵尸，
             * kill(pid, 0) 对僵尸仍然返回 0，挂载失败时会白等满 30 秒。 */
            int i;
            int status = 0;
            for (i = 0; i < 300; i++) {
                if (is_mounted(g_cfg.mountpoint)) {
                    printf("已挂载 %s (pid=%d)\n", g_cfg.mountpoint, (int)pid);
                    return 0;         /* 成功：子进程继续跑，不能 waitpid 掉它 */
                }
                /* 子进程已经退出说明挂载失败，不用再等（waitpid 顺带回收僵尸） */
                if (waitpid(pid, &status, WNOHANG) > 0) {
                    printf("挂载失败（子进程退出码 %d），检查日志 %s\n",
                           WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                           g_cfg.log_file[0] ? g_cfg.log_file : "/var/log/quarkopen.log");
                    return 1;
                }
                sleep_ms(100);
            }
            if (is_mounted(g_cfg.mountpoint)) {
                printf("已挂载 %s (pid=%d)\n", g_cfg.mountpoint, (int)pid);
                return 0;
            }
            /* 超时：子进程可能还在登录/初始化。先非阻塞回收，已经退出就收掉；
             * 还活着再等 5 秒，仍不退出就报错返回——父进程退出后子进程由 init 接管，
             * 不做无界阻塞的 waitpid(pid, &status, 0)，免得 quarkopen daemon 卡死。 */
            if (waitpid(pid, &status, WNOHANG) == 0) {
                for (i = 0; i < 50; i++) {
                    if (waitpid(pid, &status, WNOHANG) > 0)
                        break;
                    sleep_ms(100);
                }
            }
            printf("挂载失败，检查日志 %s\n",
                   g_cfg.log_file[0] ? g_cfg.log_file : "/var/log/quarkopen.log");
            return 1;
        }
        setsid();
        if (chdir("/") != 0)
            LOGW("chdir / 失败");
        {
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) {
                dup2(fd, STDIN_FILENO);
                dup2(fd, STDOUT_FILENO);
                dup2(fd, STDERR_FILENO);
                if (fd > 2)
                    close(fd);
            }
        }
        _exit(do_mount_foreground());
    }
}

static int cmd_stop(void)
{
    pid_t pid = read_pidfile();
    int i;

    if (is_mounted(g_cfg.mountpoint)) {
        if (umount2(g_cfg.mountpoint, MNT_DETACH) != 0)
            LOGW("umount %s: %s", g_cfg.mountpoint, strerror(errno));
        else
            printf("已卸载 %s\n", g_cfg.mountpoint);
    } else if (is_dead_fuse(g_cfg.mountpoint)) {
        /* 守护进程崩了留下的残留挂载：statfs 已经失败，但内核里的挂载记录还在 */
        if (umount2(g_cfg.mountpoint, MNT_DETACH) == 0)
            printf("已清理残留挂载 %s\n", g_cfg.mountpoint);
        else
            LOGW("清理残留挂载 %s: %s", g_cfg.mountpoint, strerror(errno));
    } else {
        printf("%s 未挂载\n", g_cfg.mountpoint);
    }
    if (pid > 0) {
        if (!pid_is_quarkopen(pid)) {
            /* 守护进程已崩溃退出、pid 被别的进程复用：只清 pidfile，绝不能 kill */
            printf("pid=%d 不是 quarkopen 进程（可能已崩溃退出），只清理 pidfile\n", (int)pid);
            unlink(pidfile_path());
            return 0;
        }
        /* 卸载成功的话守护进程会自己退出；SIGTERM 让它走正常清理流程
         * （cache_shutdown / 落盘 token / 删 pidfile），不再依赖 SIGKILL。 */
        kill(pid, SIGTERM);
        for (i = 0; i < 50; i++) {
            if (kill(pid, 0) != 0)
                break;
            sleep_ms(100);
        }
        if (kill(pid, 0) == 0 && pid_is_quarkopen(pid)) {
            /* 5 秒兜底：发 SIGKILL 前再校验一次归属，避免这 5 秒里 pid 被复用 */
            kill(pid, SIGKILL);
            printf("进程未响应 SIGTERM，已强制结束 pid=%d\n", (int)pid);
        }
        unlink(pidfile_path());
        printf("已停止 pid=%d\n", (int)pid);
    }
    return 0;
}

static int cmd_status(void)
{
    pid_t pid = read_pidfile();
    printf("mountpoint : %s\n", g_cfg.mountpoint);
    printf("mounted    : %s\n", is_mounted(g_cfg.mountpoint) ? "yes" : "no");
    printf("pid        : %d\n", (int)pid);
    if (pid > 0)
        printf("running    : %s\n", kill(pid, 0) == 0 ? "yes" : "no");
    printf("read-write : %s\n", g_cfg.allow_write ? "yes" : "no");
    printf("token      : %s\n", g_cfg.refresh_token[0] ? "configured" : "missing");
    return 0;
}

static void usage(const char *prog)
{
    printf("quarkopen %s - 夸克网盘 Open API 直挂 FUSE\n\n", QM_VERSION);
    printf("用法: %s <命令> [参数]\n\n", prog);
    printf("  run                 前台运行并挂载\n");
    printf("  daemon              后台运行并挂载\n");
    printf("  stop                卸载并停止\n");
    printf("  status              查看状态\n");
    printf("  check               校验登录（打印 user_id）\n");
    printf("  ls [路径]           直接列目录（默认 /）\n");
    printf("  get <远端> <本地>   直接下载文件\n");
    printf("  cacheinfo           查看缓存占用\n");
    printf("  cachepurge [all|blocks|dirs]  清空缓存（默认 all；blocks=只释放文件块缓存，dirs=只清目录缓存）\n");
    printf("  cacherefresh        重建全盘目录缓存（递归遍历所有目录）\n");
    printf("  cachestatus         查看重建进度/结果\n");
    printf("  refreshlayers [层数] [路径]   按层级刷新（默认 2 层，根目录）\n");
    printf("  refreshsaved        刷新配置里保存的所有路径\n");
    printf("  version             版本\n");
    printf("\n配置: /etc/config/quarkopen，或环境变量 QM_*\n");
}

int main(int argc, char **argv)
{
    const char *cmd;
    const char *cfgfile;

    qm_config_defaults(&g_cfg);
    cfgfile = getenv("QM_CONFIG");
    qm_config_load_uci(&g_cfg, cfgfile);
    qm_config_load_env(&g_cfg);

    if (g_cfg.debug)
        qm_log_set_level(QM_DBG);
    else if (strcasecmp(g_cfg.log_level, "debug") == 0)
        qm_log_set_level(QM_DBG);
    else if (strcasecmp(g_cfg.log_level, "warn") == 0)
        qm_log_set_level(QM_WARN);
    else if (strcasecmp(g_cfg.log_level, "error") == 0)
        qm_log_set_level(QM_ERR);
    else
        qm_log_set_level(QM_INFO);
    qm_log_set_file_ex(g_cfg.log_file[0] ? g_cfg.log_file : NULL, g_cfg.log_max_kb);

    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }
    cmd = argv[1];

    http_global_init();

    if (strcmp(cmd, "run") == 0)
        return cmd_run(0);
    if (strcmp(cmd, "daemon") == 0 || strcmp(cmd, "start") == 0)
        return cmd_run(1);
    if (strcmp(cmd, "stop") == 0)
        return cmd_stop();
    if (strcmp(cmd, "status") == 0)
        return cmd_status();
    if (strcmp(cmd, "check") == 0)
        return cmd_check();
    if (strcmp(cmd, "ls") == 0)
        return cmd_ls(argc > 2 ? argv[2] : "/");
    if (strcmp(cmd, "get") == 0) {
        if (argc < 4) {
            fprintf(stderr, "用法: %s get <远端路径> <本地路径>\n", argv[0]);
            return 1;
        }
        return cmd_get(argv[2], argv[3]);
    }
    if (strcmp(cmd, "cacheinfo") == 0) {
        int64_t bytes = 0, dirent = 0;
        int files = 0;
        cache_init(&g_cfg);
        if (!cache_available()) {
            printf("缓存未启用（检查 cache_dir 配置）\n");
            return 1;
        }
        cache_stats(&bytes, &files, &dirent);
        printf("缓存目录 : %s\n", g_cfg.cache_dir);
        printf("容量上限 : %d MB\n", g_cfg.cache_max_mb);
        printf("保留空间 : %d MB\n", g_cfg.cache_min_free_mb);
        printf("满后释放 : %d MB\n", g_cfg.cache_evict_mb);
        printf("文件缓存 : %s\n", g_cfg.file_cache_enable ? "开启" : "关闭");
        printf("块大小   : %d KB\n", g_cfg.file_cache_block_kb);
        printf("目录缓存 : %s，TTL %d 小时，轮询 %d 分钟\n",
               g_cfg.dir_cache_persist ? "落盘" : "仅内存",
               g_cfg.dir_cache_ttl_hours, g_cfg.dir_cache_poll_min);
        printf("当前占用 : %.1f MB / %d 个文件块\n",
               (double)bytes / 1048576.0, files);
        printf("目录缓存 : %lld 个\n", (long long)dirent);
        return 0;
    }
    if (strcmp(cmd, "cachepurge") == 0) {
        int64_t freed;
        const char *what = argc > 2 ? argv[2] : "all";
        cache_init(&g_cfg);
        if (!cache_available()) {
            printf("缓存未启用\n");
            return 1;
        }
        if (strcmp(what, "blocks") == 0) {
            freed = cache_purge_blocks();
            printf("已释放文件块缓存 %.1f MB（目录缓存保留）\n", (double)freed / 1048576.0);
        } else if (strcmp(what, "dirs") == 0) {
            freed = cache_purge_dirs();
            printf("已清空目录缓存 %.1f MB（文件块缓存保留）\n", (double)freed / 1048576.0);
        } else if (strcmp(what, "all") == 0) {
            freed = cache_purge();
            printf("已清空缓存，释放 %.1f MB\n", (double)freed / 1048576.0);
        } else {
            fprintf(stderr, "用法: %s cachepurge [all|blocks|dirs]\n", argv[0]);
            return 1;
        }
        return 0;
    }
    if (strcmp(cmd, "cacherefresh") == 0) {
        qquark *q;
        char err[512];
        int rc;

        cache_init(&g_cfg);
        if (!cache_available()) {
            fprintf(stderr, "缓存未启用（检查 cache_dir 配置）\n");
            return 1;
        }
        q = quark_new();
        if (!q) {
            fprintf(stderr, "内存不足\n");
            return 1;
        }
        apply_config_to_quark(q);
        load_token_state(q);
        if (quark_init(q, err, sizeof(err)) != 0) {
            fprintf(stderr, "登录失败: %s\n", err);
            quark_free(q);
            return 1;
        }

        printf("开始重建全盘目录缓存（递归遍历所有目录）...\n");
        fflush(stdout);
        {
            int64_t t0 = now_ms();
            rc = cache_rebuild_all(q, g_cfg.root_folder_id, err, sizeof(err));
            int64_t elapsed = now_ms() - t0;
            cache_rebuild_stat st;
            cache_rebuild_status(&st);
            if (rc == 0) {
                printf("完成：%d 个目录，%d 个文件项，%d 个失败，耗时 %.1f 秒\n",
                       st.dirs_done, st.files_seen, st.failed, (double)elapsed / 1000.0);
            } else {
                printf("失败：%s（已缓存 %d 个目录）\n",
                       err[0] ? err : "未知错误", st.dirs_done);
            }
        }
        quark_free(q);
        return rc == 0 ? 0 : 1;
    }
    if (strcmp(cmd, "refreshlayers") == 0) {
        /* 按层级刷新：refreshlayers [层数] [路径]
         * 不带参数时用配置里的默认层数（2 层）和根目录 */
        qquark *q;
        char err[512];
        int layers = g_cfg.refresh_layers > 0 ? g_cfg.refresh_layers : 2;
        const char *path = "/";
        qfile start;
        int rc;

        if (argc > 2) layers = atoi(argv[2]);
        if (argc > 3) path = argv[3];
        if (layers < 0) layers = 0;

        cache_init(&g_cfg);
        if (!cache_available()) {
            fprintf(stderr, "缓存未启用\n");
            return 1;
        }
        q = quark_new();
        if (!q) {
            fprintf(stderr, "内存不足\n");
            return 1;
        }
        apply_config_to_quark(q);
        load_token_state(q);
        if (quark_init(q, err, sizeof(err)) != 0) {
            fprintf(stderr, "登录失败: %s\n", err);
            quark_free(q);
            return 1;
        }

        memset(&start, 0, sizeof(start));
        if (quark_resolve(q, path, &start, err, sizeof(err)) <= 0) {
            fprintf(stderr, "路径不存在: %s\n", path);
            quark_free(q);
            return 1;
        }
        if (!start.is_dir) {
            fprintf(stderr, "不是目录: %s\n", path);
            qfile_free(&start);
            quark_free(q);
            return 1;
        }

        printf("刷新 %s 往下 %d 层%s...\n", path, layers,
               layers == 0 ? "（不限层数）" : "");
        fflush(stdout);
        {
            int64_t t0 = now_ms();
            rc = cache_refresh_layers(q, start.fid, path, layers, err, sizeof(err));
            int64_t elapsed = now_ms() - t0;
            cache_rebuild_stat st;
            cache_rebuild_status(&st);
            if (rc == 0) {
                printf("完成：%d 个目录（更新 %d，未变 %d），%d 个文件项，%d 个失败，耗时 %.1f 秒\n",
                       st.dirs_done, st.changed, st.unchanged,
                       st.files_seen, st.failed, (double)elapsed / 1000.0);
            } else {
                printf("失败：%s（已刷新 %d 个目录）\n",
                       err[0] ? err : "未知错误", st.dirs_done);
            }
        }
        qfile_free(&start);
        quark_free(q);
        return rc == 0 ? 0 : 1;
    }
    if (strcmp(cmd, "refreshsaved") == 0) {
        /* 刷新配置里保存的所有路径（每个路径用它自己的层数）
         * 配置格式：list refresh_path '/动漫 2'  或  list refresh_path '/动漫' */
        qquark *q;
        char err[512];
        int i, ok_cnt = 0, fail_cnt = 0;

        cache_init(&g_cfg);
        if (!cache_available()) {
            fprintf(stderr, "缓存未启用\n");
            return 1;
        }
        if (g_cfg.refresh_count == 0) {
            fprintf(stderr, "配置里没有保存的刷新路径\n");
            return 1;
        }
        q = quark_new();
        if (!q) {
            fprintf(stderr, "内存不足\n");
            return 1;
        }
        apply_config_to_quark(q);
        load_token_state(q);
        if (quark_init(q, err, sizeof(err)) != 0) {
            fprintf(stderr, "登录失败: %s\n", err);
            quark_free(q);
            return 1;
        }

        for (i = 0; i < g_cfg.refresh_count; i++) {
            char raw[192];
            char *path, *layers_str;
            int layers = g_cfg.refresh_layers > 0 ? g_cfg.refresh_layers : 2;
            qfile start;
            int rc;

            snprintf(raw, sizeof(raw), "%s", g_cfg.refresh_paths[i]);
            /* 格式： "<路径> <层数>"，层数可省。
             * 只有最后一个空格之后「全是数字」才把它当层数切走，否则整串都是路径
             * （路径本身可能带空格，例如 "/my files"）。 */
            path = raw;
            str_trim(path);
            layers_str = strrchr(path, ' ');
            if (layers_str) {
                char *num = layers_str + 1;
                char *p2;
                int all_digits = (*num != '\0');
                for (p2 = num; *p2; p2++) {
                    if (*p2 < '0' || *p2 > '9') {
                        all_digits = 0;
                        break;
                    }
                }
                if (all_digits) {
                    long lv;
                    *layers_str = '\0';
                    str_trim(path);
                    lv = strtol(num, NULL, 10);
                    if (lv < 0)
                        lv = 0;
                    if (lv > 65536)
                        lv = 65536;     /* 防溢出：目录深度不可能这么大 */
                    layers = (int)lv;
                }
            }
            if (!*path)
                continue;

            memset(&start, 0, sizeof(start));
            if (quark_resolve(q, path, &start, err, sizeof(err)) <= 0) {
                printf("[%d/%d] %s  -> 路径不存在，跳过\n", i + 1, g_cfg.refresh_count, path);
                fail_cnt++;
                continue;
            }
            printf("[%d/%d] %s (%d 层)...\n", i + 1, g_cfg.refresh_count, path, layers);
            fflush(stdout);
            rc = cache_refresh_layers(q, start.fid, path, layers, err, sizeof(err));
            if (rc == 0) {
                cache_rebuild_stat st;
                cache_rebuild_status(&st);
                printf("       完成 %d 个目录\n", st.dirs_done);
                ok_cnt++;
            } else {
                printf("       失败: %s\n", err);
                fail_cnt++;
            }
            qfile_free(&start);
        }
        printf("\n全部完成：%d 个成功，%d 个失败\n", ok_cnt, fail_cnt);
        quark_free(q);
        return fail_cnt == 0 ? 0 : 1;
    }
    if (strcmp(cmd, "cachestatus") == 0) {
        cache_rebuild_stat st;
        cache_init(&g_cfg);
        if (!cache_available()) {
            printf("缓存未启用\n");
            return 1;
        }
        cache_rebuild_status(&st);
        if (!st.running && st.finished_ms == 0) {
            printf("尚未执行过缓存刷新\n");
            return 0;
        }
        {
            const char *op = st.op_name[0] ? st.op_name : "刷新";
            const char *pth = st.op_path[0] ? st.op_path : "/";
            if (st.running)
                printf("操作     : %s（进行中）\n", op);
            else
                printf("操作     : %s\n", op);
            printf("路径     : %s\n", pth);
            if (st.op_depth > 0)
                printf("层数     : 往下 %d 层\n", st.op_depth);
            else
                printf("层数     : 不限\n");
        }
        if (st.running) {
            printf("状态     : 正在运行\n");
            printf("已缓存   : %d 个目录\n", st.dirs_done);
            printf("已遍历   : %d 个文件项\n", st.files_seen);
            printf("失败     : %d 个\n", st.failed);
            printf("当前处理 : %s\n", st.current);
            printf("已用时   : %.1f 秒\n",
                   (double)(now_ms() - st.started_ms) / 1000.0);
        } else {
            printf("状态     : 已结束\n");
            printf("缓存目录 : %d 个（更新 %d，未变 %d）\n",
                   st.dirs_done, st.changed, st.unchanged);
            printf("文件项   : %d 个\n", st.files_seen);
            printf("失败     : %d 个\n", st.failed);
            printf("总耗时   : %.1f 秒\n",
                   (double)(st.finished_ms - st.started_ms) / 1000.0);
            if (st.last_error[0])
                printf("最后错误 : %s\n", st.last_error);
        }
        return 0;
    }
    if (strcmp(cmd, "version") == 0) {
        printf("quarkopen %s\n", QM_VERSION);
        return 0;
    }
    usage(argv[0]);
    return 1;
}
