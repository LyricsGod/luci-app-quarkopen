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
#include <sys/wait.h>
#include <unistd.h>

#ifndef QM_VERSION
#define QM_VERSION "1.0.0"
#endif
#define QM_PIDFILE "/var/run/quarkopen.pid"

static qm_config g_cfg;
static volatile sig_atomic_t g_stop = 0;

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

static void save_token_state(qquark *q)
{
    const char *path = g_cfg.state_file[0] ? g_cfg.state_file : "/etc/quarkopen/state.json";
    FILE *fp;
    char dir[256];
    char *slash;

    if (!q->refresh_token[0] || !q->access_token[0])
        return;
    snprintf(dir, sizeof(dir), "%s", path);
    slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdir_p(dir, 0700);
    }
    fp = fopen(path, "w");
    if (!fp) {
        LOGW("无法写入 token 状态 %s: %s", path, strerror(errno));
        return;
    }
    fprintf(fp,
            "{\n  \"refresh_token\": \"%s\",\n  \"access_token\": \"%s\",\n"
            "  \"app_id\": \"%s\",\n  \"sign_key\": \"%s\",\n  \"user_id\": \"%s\"\n}\n",
            q->refresh_token, q->access_token, q->app_id, q->sign_key, q->user_id);
    fclose(fp);
    chmod(path, 0600);
    LOGD("token 已保存到 %s", path);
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
        return;
    fseek(fp, 0, SEEK_END);
    len = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (len <= 0 || len > 65536) {
        fclose(fp);
        return;
    }
    buf = (char *)malloc((size_t)len + 1);
    if (!buf) {
        fclose(fp);
        return;
    }
    if (fread(buf, 1, (size_t)len, fp) != (size_t)len) {
        free(buf);
        fclose(fp);
        return;
    }
    buf[len] = '\0';
    fclose(fp);
    jv = json_parse(buf, (size_t)len, err, sizeof(err));
    free(buf);
    if (!jv)
        return;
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
    snprintf(hdrs, sizeof(hdrs), "User-Agent: %s\r\nCookie: %s",
             g_cfg.user_agent, link.cookie ? link.cookie : "");

    if (http_get_stream(link.url, hdrs, dl_write_cb, &ctx, NULL,
                        err, sizeof(err)) != 0) {
        fprintf(stderr, "下载失败: %s\n", err);
        close(fd);
        unlink(local);
        quark_link_free(&link);
        qfile_free(&f);
        quark_free(q);
        return 1;
    }
    close(fd);
    printf("已保存 %s (%lld 字节)\n", local, ctx.got);
    quark_link_free(&link);
    qfile_free(&f);
    quark_free(q);
    return 0;
}

/* ------------------------------------------------------------ 挂载 */
static pid_t read_pidfile(void)
{
    FILE *fp = fopen(QM_PIDFILE, "r");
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
    FILE *fp = fopen(QM_PIDFILE, "w");
    if (!fp)
        return -1;
    fprintf(fp, "%d\n", (int)getpid());
    fclose(fp);
    return 0;
}

/* /proc/mounts 每行格式：
 *     设备名  挂载点  文件系统类型  选项  0 0
 * 必须取第二个字段做比较——取第一个字段会把设备名当成挂载点，
 * 结果永远判成"未挂载"（daemon 误报超时、stop 卸载不掉）。
 */
static int is_mounted(const char *mp)
{
    FILE *fp;
    char line[2048];
    int found = 0;
    size_t mplen;

    if (!mp || !*mp)
        return 0;
    fp = fopen("/proc/mounts", "r");
    if (!fp)
        return 0;
    mplen = strlen(mp);
    while (fgets(line, sizeof(line), fp)) {
        char *dev = line;
        char *mnt = strchr(dev, ' ');
        if (!mnt)
            continue;
        mnt++;
        /* 挂载点字段以空格结束 */
        {
            char *end = strchr(mnt, ' ');
            size_t len;
            if (!end)
                continue;
            len = (size_t)(end - mnt);
            if (len == mplen && strncmp(mnt, mp, mplen) == 0) {
                found = 1;
                break;
            }
        }
    }
    fclose(fp);
    return found;
}

static int do_mount_foreground(void)
{
    qquark *q;
    char err[512];
    int rc;

    q = quark_new();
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
    rc = qm_fs_run(&g_cfg, q);
    unlink(QM_PIDFILE);
    cache_shutdown();
    save_token_state(q);
    quark_free(q);
    return rc == 0 ? 0 : 1;
}

static int cmd_run(int background)
{
    if (!is_mounted(g_cfg.mountpoint)) {
        /* 无需先建挂载点，qm_fs_run 会建 */
    } else {
        fprintf(stderr, "%s 已挂载，先 quarkopen stop\n", g_cfg.mountpoint);
        return 1;
    }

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
             * 注意 /proc/mounts 里挂载点的记录可能比 mount() 稍晚可见，
             * 而且从父进程读 /proc/mounts 有缓存；这里放宽到 30 秒，
             * 并额外用子进程是否存活 + 挂载点能否 stat 双条件判定。 */
            int i;
            for (i = 0; i < 300; i++) {
                if (is_mounted(g_cfg.mountpoint)) {
                    printf("已挂载 %s (pid=%d)\n", g_cfg.mountpoint, (int)pid);
                    return 0;
                }
                /* 子进程已经退出说明挂载失败，不用再等 */
                if (kill(pid, 0) != 0)
                    break;
                sleep_ms(100);
            }
            if (is_mounted(g_cfg.mountpoint)) {
                printf("已挂载 %s (pid=%d)\n", g_cfg.mountpoint, (int)pid);
                return 0;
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
    } else {
        printf("%s 未挂载\n", g_cfg.mountpoint);
    }
    if (pid > 0) {
        kill(pid, SIGTERM);
        for (i = 0; i < 50; i++) {
            if (kill(pid, 0) != 0)
                break;
            sleep_ms(100);
        }
        if (kill(pid, 0) == 0)
            kill(pid, SIGKILL);
        unlink(QM_PIDFILE);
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
    printf("  cachepurge          清空缓存\n");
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
        cache_init(&g_cfg);
        if (!cache_available()) {
            printf("缓存未启用\n");
            return 1;
        }
        freed = cache_purge();
        printf("已清空缓存，释放 %.1f MB\n", (double)freed / 1048576.0);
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
            /* 格式： "<路径> <层数>"，层数可省 */
            path = raw;
            str_trim(path);
            layers_str = strrchr(path, ' ');
            if (layers_str) {
                *layers_str++ = '\0';
                str_trim(path);
                if (*layers_str >= '0' && *layers_str <= '9')
                    layers = atoi(layers_str);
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
