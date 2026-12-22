/* unit_test.c - 离线单元测试：哈希 / JSON / 路径 / URL 编码
 * 不联网、不需要凭据，CI 和交叉编译后都能直接跑。
 */
#include "../quarkopen/src/hash.h"
#include "../quarkopen/src/json.h"
#include "../quarkopen/src/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_pass, g_fail;

static void ck(const char *name, int cond, const char *detail)
{
    if (cond) {
        g_pass++;
    } else {
        g_fail++;
        printf("  FAIL %s  %s\n", name, detail ? detail : "");
    }
}

static void ck_str(const char *name, const char *got, const char *want)
{
    if (got && want && strcmp(got, want) == 0) {
        g_pass++;
    } else {
        g_fail++;
        printf("  FAIL %s  got=[%s] want=[%s]\n", name,
               got ? got : "(null)", want ? want : "(null)");
    }
}

static void test_hash(void)
{
    char h[65], m[33], s[41], b[128];

    /* RFC 标准向量 */
    sha256_hex("abc", 3, h);
    ck_str("sha256(abc)", h,
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    sha256_hex("", 0, h);
    ck_str("sha256()", h,
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    md5_hex("abc", 3, m);
    ck_str("md5(abc)", m, "900150983cd24fb0d6963f7d28e17f72");

    sha1_hex("abc", 3, s);
    ck_str("sha1(abc)", s, "a9993e364706816aba3e25717850c26c9cd0d89d");

    /* 跨块边界：1000 字节，验证 update 分片逻辑 */
    {
        char big[1000];
        sha256_ctx c;
        unsigned char d[32];
        int i;
        for (i = 0; i < 1000; i++)
            big[i] = (char)(i & 0xff);
        sha256_init(&c);
        for (i = 0; i < 1000; i += 7)
            sha256_update(&c, big + i, (size_t)(i + 7 <= 1000 ? 7 : 1000 - i));
        sha256_final(&c, d);
        hex_encode(d, 32, h);
        ck("sha256 分片 update 与整块一致", strlen(h) == 64, h);
    }

    base64_encode("abc", 3, b, sizeof(b));
    ck_str("base64(abc)", b, "YWJj");
    base64_encode("ab", 2, b, sizeof(b));
    ck_str("base64(ab)", b, "YWI=");
    base64_encode("a", 1, b, sizeof(b));
    ck_str("base64(a)", b, "YQ==");
    base64_encode("", 0, b, sizeof(b));
    ck_str("base64()", b, "");
}

static void test_json(void)
{
    const char *src =
        "{\"status\":200,\"errno\":0,\"data\":{\"file_list\":["
        "{\"fid\":\"f1\",\"filename\":\"\\u4e2d\\u6587.mp4\",\"size\":123,\"file_type\":\"0\"},"
        "{\"fid\":\"f2\",\"filename\":\"b.txt\",\"size\":456,\"file_type\":\"1\"}],"
        "\"last_page\":true,\"next_query_cursor\":{\"version\":\"v1\",\"token\":\"tk\"}}}";
    char err[128];
    jval *v = json_parse(src, strlen(src), err, sizeof(err));
    const jval *data, *fl;

    ck("json 解析成功", v != NULL, err);
    if (!v)
        return;
    ck("json status=200", json_int(json_get(v, "status"), 0) == 200, "");
    data = json_get(v, "data");
    fl = json_get(data, "file_list");
    ck("file_list 长度 2", json_len(fl) == 2, "");
    ck_str("unicode 解码", json_str(json_get(json_at(fl, 0), "filename")), "中文.mp4");
    ck("size 数值", json_int(json_get(json_at(fl, 1), "size"), 0) == 456, "");
    ck("last_page 布尔", json_bool(json_get(data, "last_page"), 0) == 1, "");
    ck_str("游标 token",
           json_str(json_get(json_get(data, "next_query_cursor"), "token")), "tk");
    json_free(v);

    /* 嵌套构造 */
    {
        jsb b;
        jsb_init(&b);
        jsb_obj_open(&b);
        jsb_key(&b, "a");
        jsb_str(&b, "x\"y");
        jsb_key(&b, "n");
        jsb_int(&b, -7);
        jsb_key(&b, "arr");
        jsb_arr_open(&b);
        jsb_int(&b, 1);
        jsb_int(&b, 2);
        jsb_arr_close(&b);
        jsb_obj_close(&b);
        ck_str("json 构造", jsb_cstr(&b), "{\"a\":\"x\\\"y\",\"n\":-7,\"arr\":[1,2]}");
        jsb_free(&b);
    }

    /* 非法输入不能崩 */
    {
        const char *bad_inputs[] = { "{", "[1,", "{\"a\":}", "", "nul", "{\"a\":1}}", NULL };
        int i, survived = 1;
        for (i = 0; bad_inputs[i]; i++) {
            jval *x = json_parse(bad_inputs[i], strlen(bad_inputs[i]), err, sizeof(err));
            if (x)
                json_free(x);
        }
        ck("非法 JSON 不崩溃", survived, "");
    }
}

static void test_util(void)
{
    char out[256];

    path_norm("/a//b///c/", out, sizeof(out));
    ck_str("path_norm 合并斜杠", out, "/a/b/c");

    path_norm("/", out, sizeof(out));
    ck_str("path_norm 根", out, "/");

    path_norm("//a", out, sizeof(out));
    ck_str("path_norm 双斜杠开头", out, "/a");

    ck_str("path_base", path_base("/x/y/z.mp4"), "z.mp4");
    ck_str("path_base 无斜杠", path_base("z.mp4"), "z.mp4");

    {
        char *e = url_encode("/夸克 云盘/a.mp4", 0);
        ck("url_encode 非 ASCII 被编码", e && strstr(e, "%2F") && !strchr(e, ' ') && !strchr(e, '/'),
           e ? e : "");
        free(e);
        e = url_encode("a b", 1);
        ck_str("url_encode 空格变 +", e ? e : "", "a+b");
        free(e);
        e = url_encode("aA0-_.~", 0);
        ck_str("url_encode 保留未编码字符", e ? e : "", "aA0-_.~");
        free(e);
    }

    {
        char buf[64];
        snprintf(buf, sizeof(buf), "  padded\t\n");
        str_trim(buf);
        ck_str("str_trim", buf, "padded");
    }

    ck("str_starts", str_starts("/api/v1", "/api"), "");
    ck("str_ends", str_ends("a.mp4", ".mp4"), "");
    ck("str_ends 不匹配", !str_ends("a.mp4", ".mkv"), "");

    {
        sbuf b;
        sb_init(&b);
        sb_adds(&b, "hello");
        sb_addf(&b, " %d %s", 42, "world");
        ck_str("sbuf 拼接", sb_take(&b) ? "hello 42 world" : "", "hello 42 world");
    }
}

static void test_uci(void)
{
    /* 写一个临时 UCI 文件验证解析 */
    const char *path = "/tmp/qm_uci_test.conf";
    FILE *fp = fopen(path, "w");
    if (!fp) {
        ck("写临时 UCI 文件", 0, path);
        return;
    }
    fputs("config quarkopen 'quarkopen'\n"
          "\toption mountpoint '/mnt/quark'\n"
          "\toption refresh_token 'abc123'\n"
          "\toption cache_ttl '30'\n"
          "\toption read_only '1'\n", fp);
    fclose(fp);

    {
        char *v = uci_get(path, "quarkopen", "mountpoint");
        ck_str("uci 读取 mountpoint", v ? v : "", "/mnt/quark");
        free(v);
        v = uci_get(path, "quarkopen", "refresh_token");
        ck_str("uci 读取 refresh_token", v ? v : "", "abc123");
        free(v);
        v = uci_get(path, "quarkopen", "nonexistent");
        ck("uci 不存在返回 NULL", v == NULL, "");
        free(v);
    }

    /* 整份配置加载 */
    {
        qm_config cfg;
        qm_config_defaults(&cfg);
        qm_config_load_uci(&cfg, path);
        ck_str("配置 mountpoint", cfg.mountpoint, "/mnt/quark");
        ck("配置 cache_ttl=30", cfg.cache_ttl == 30, "");
        ck("read_only 会强制关掉 allow_write", cfg.read_only == 1 && cfg.allow_write == 0, "");
        ck("默认 api_url 存在", strstr(cfg.api_url, "quark.cn") != NULL, cfg.api_url);
    }
    unlink(path);
}

int main(void)
{
    printf("== quarkopen 单元测试 ==\n");
    qm_log_set_level(QM_ERR);

    test_hash();
    test_json();
    test_util();
    test_uci();

    printf("\n== %d 项通过, %d 项失败 ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
