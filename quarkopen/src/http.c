/* http.c - dlopen 方式使用 libcurl，避免依赖 libcurl 开发头文件
 *
 * OpenWrt 固件里通常只有 libcurl.so.4 运行时库，没有 curl/curl.h。
 * 这里用 dlopen/dlsym 拿符号，CURLoption 常量按 curl.h 的稳定 ABI 手写。
 */
#include "http.h"
#include "util.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---- curl.h 中的稳定常量（ABI 不变） ---- */
#define CURLOPT_URL 10002
#define CURLOPT_WRITEFUNCTION 20011
#define CURLOPT_WRITEDATA 10001
#define CURLOPT_HEADERFUNCTION 20079
#define CURLOPT_HEADERDATA 10029
#define CURLOPT_FOLLOWLOCATION 52
#define CURLOPT_MAXREDIRS 68
#define CURLOPT_TIMEOUT 13
#define CURLOPT_TIMEOUT_MS 155
#define CURLOPT_CONNECTTIMEOUT 78
#define CURLOPT_HTTPHEADER 10023
#define CURLOPT_POSTFIELDS 10015
#define CURLOPT_POSTFIELDSIZE_LARGE 30120
#define CURLOPT_COPYPOSTFIELDS 10165
#define CURLOPT_CUSTOMREQUEST 10036
#define CURLOPT_NOBODY 44
#define CURLOPT_USERAGENT 10018
#define CURLOPT_SSL_VERIFYPEER 64
#define CURLOPT_SSL_VERIFYHOST 81
#define CURLOPT_NOSIGNAL 99
#define CURLOPT_ACCEPT_ENCODING 10102
#define CURLOPT_VERBOSE 41
#define CURLOPT_LOW_SPEED_LIMIT 19
#define CURLOPT_UPLOAD 46
#define CURLOPT_READFUNCTION 20012
#define CURLOPT_READDATA 10009
#define CURLOPT_INFILESIZE_LARGE 30115
#define CURLOPT_LOW_SPEED_TIME 20

typedef void CURL;
typedef void CURLM;
typedef struct curl_slist CURLslist;
typedef int CURLcode;

#define CURLE_OK 0

static struct {
    void *lib;
    CURL *(*easy_init)(void);
    void (*easy_cleanup)(CURL *);
    CURLcode (*easy_setopt)(CURL *, int, ...);
    CURLcode (*easy_perform)(CURL *);
    CURLcode (*easy_getinfo)(CURL *, int, ...);
    const char *(*easy_strerror)(CURLcode);
    CURLslist *(*slist_append)(CURLslist *, const char *);
    void (*slist_free_all)(CURLslist *);
    CURLcode (*global_init)(long);
    int ok;
} g_curl;

#define CURLINFO_RESPONSE_CODE 0x200002

static int curl_load(void)
{
    static const char *cands[] = {
        "libcurl.so.4", "libcurl.so", "libcurl-gnutls.so.4", "libcurl.so.5",
    };
    size_t i;

    if (g_curl.ok)
        return 0;
    for (i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        g_curl.lib = dlopen(cands[i], RTLD_NOW | RTLD_GLOBAL);
        if (g_curl.lib)
            break;
    }
    if (!g_curl.lib) {
        LOGE("dlopen libcurl failed: %s", dlerror());
        return -1;
    }
#define SYM(field, name)                                              \
    do {                                                              \
        *(void **)(&g_curl.field) = dlsym(g_curl.lib, name);           \
        if (!g_curl.field) {                                          \
            LOGE("libcurl missing symbol %s", name);                  \
            return -1;                                                \
        }                                                             \
    } while (0)
    SYM(easy_init, "curl_easy_init");
    SYM(easy_cleanup, "curl_easy_cleanup");
    SYM(easy_setopt, "curl_easy_setopt");
    SYM(easy_perform, "curl_easy_perform");
    SYM(easy_strerror, "curl_easy_strerror");
    SYM(slist_append, "curl_slist_append");
    SYM(slist_free_all, "curl_slist_free_all");
    *(void **)(&g_curl.easy_getinfo) = dlsym(g_curl.lib, "curl_easy_getinfo");
    *(void **)(&g_curl.global_init) = dlsym(g_curl.lib, "curl_global_init");
#undef SYM
    if (g_curl.global_init)
        g_curl.global_init(3 /* CURL_GLOBAL_ALL */);
    g_curl.ok = 1;
    return 0;
}

void http_global_init(void) { curl_load(); }

void http_global_cleanup(void)
{
    if (g_curl.lib) {
        dlclose(g_curl.lib);
        g_curl.lib = NULL;
        g_curl.ok = 0;
    }
}

void http_resp_free(http_resp *r)
{
    if (!r)
        return;
    free(r->body);
    free(r->headers);
    r->body = NULL;
    r->headers = NULL;
    r->headers_len = 0;
    r->len = 0;
    r->status = 0;
}

typedef struct {
    http_resp *resp;
    http_write_cb cb;
    void *user;
    size_t cap;
    size_t hcap;
} sink_ctx;

static size_t header_write(char *data, size_t size, size_t nmemb, void *user)
{
    sink_ctx *s = (sink_ctx *)user;
    size_t n = size * nmemb;

    if (!s->resp)
        return n;
    if (s->resp->headers_len + n + 1 > s->hcap) {
        size_t ncap = s->hcap ? s->hcap : 1024;
        char *nb;
        while (s->resp->headers_len + n + 1 > ncap)
            ncap *= 2;
        nb = (char *)realloc(s->resp->headers, ncap);
        if (!nb)
            return 0;   /* 返回 n 会让 curl 以为写成功，继续传；直接中止本次传输 */
        s->resp->headers = nb;
        s->hcap = ncap;
    }
    memcpy(s->resp->headers + s->resp->headers_len, data, n);
    s->resp->headers_len += n;
    s->resp->headers[s->resp->headers_len] = '\0';
    return n;
}

static size_t sink_write(char *data, size_t size, size_t nmemb, void *user)
{
    sink_ctx *s = (sink_ctx *)user;
    size_t n = size * nmemb;

    if (s->cb)
        return s->cb(data, size, nmemb, s->user);
    if (!s->resp)
        return n;
    if (s->resp->len + n + 1 > s->cap) {
        size_t ncap = s->cap ? s->cap : 8192;
        char *nb;
        while (s->resp->len + n + 1 > ncap)
            ncap *= 2;
        nb = (char *)realloc(s->resp->body, ncap);
        if (!nb)
            return 0;
        s->resp->body = nb;
        s->cap = ncap;
    }
    memcpy(s->resp->body + s->resp->len, data, n);
    s->resp->len += n;
    s->resp->body[s->resp->len] = '\0';
    return n;
}

int http_request(const char *method, const char *url, const char *body, size_t body_len,
                 const http_opts *opts, http_resp *resp, char *err, size_t errcap)
{
    CURL *h;
    CURLslist *hdrs = NULL;
    CURLcode rc;
    sink_ctx sink;
    http_opts def;
    long status = 0;
    int have_ct = 0;

    if (err && errcap)
        err[0] = '\0';
    if (curl_load() != 0) {
        if (err)
            snprintf(err, errcap, "libcurl not available");
        return -1;
    }
    if (!opts) {
        memset(&def, 0, sizeof(def));
        def.follow = 1;
        def.timeout_sec = 60;
        opts = &def;
    }
    if (resp) {
        resp->body = NULL;
        resp->len = 0;
        resp->status = 0;
        resp->headers = NULL;
        resp->headers_len = 0;
    }
    h = g_curl.easy_init();
    if (!h) {
        if (err)
            snprintf(err, errcap, "curl_easy_init failed");
        return -1;
    }

    memset(&sink, 0, sizeof(sink));
    sink.resp = resp;
    sink.cb = NULL;

    g_curl.easy_setopt(h, CURLOPT_URL, url);
    g_curl.easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    g_curl.easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
    g_curl.easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
    g_curl.easy_setopt(h, CURLOPT_FOLLOWLOCATION, opts->follow ? 1L : 0L);
    g_curl.easy_setopt(h, CURLOPT_MAXREDIRS, 5L);
    g_curl.easy_setopt(h, CURLOPT_TIMEOUT, (long)(opts->timeout_sec > 0 ? opts->timeout_sec : 60));
    g_curl.easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 15L);
    g_curl.easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    if (opts->no_body)
        g_curl.easy_setopt(h, CURLOPT_NOBODY, 1L);
    if (opts->extra_headers && *opts->extra_headers) {
        /* 按 \r\n 拆成 slist */
        char *dup = xstrdup(opts->extra_headers);
        char *save = NULL;
        char *line = dup ? strtok_r(dup, "\r\n", &save) : NULL;
        while (line) {
            str_trim(line);
            if (*line) {
                hdrs = g_curl.slist_append(hdrs, line);
                if (strncasecmp(line, "content-type:", 13) == 0)
                    have_ct = 1;
            }
            line = strtok_r(NULL, "\r\n", &save);
        }
        free(dup);
    }
    /* opts->content_type 以前设置了却没人读；这里真正发出 Content-Type 头。
     * 调用方自己用 extra_headers 传了 Content-Type 就以它的为准，不重复发。 */
    if (!have_ct && opts->content_type && *opts->content_type) {
        char ctline[256];
        snprintf(ctline, sizeof(ctline), "Content-Type: %s", opts->content_type);
        hdrs = g_curl.slist_append(hdrs, ctline);
    }
    if (hdrs)
        g_curl.easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
    if (method && strcmp(method, "GET") != 0)
        g_curl.easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
    if (body && body_len > 0) {
        g_curl.easy_setopt(h, CURLOPT_POSTFIELDS, body);
        g_curl.easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (long long)body_len);
    } else if (method && strcmp(method, "POST") == 0) {
        g_curl.easy_setopt(h, CURLOPT_POSTFIELDS, "");
        g_curl.easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, 0LL);
    }
    g_curl.easy_setopt(h, CURLOPT_WRITEFUNCTION, (void *)sink_write);
    g_curl.easy_setopt(h, CURLOPT_WRITEDATA, &sink);
    g_curl.easy_setopt(h, CURLOPT_HEADERFUNCTION, (void *)header_write);
    g_curl.easy_setopt(h, CURLOPT_HEADERDATA, &sink);

    rc = g_curl.easy_perform(h);
    if (g_curl.easy_getinfo)
        g_curl.easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    if (resp)
        resp->status = status;
    if (hdrs)
        g_curl.slist_free_all(hdrs);
    g_curl.easy_cleanup(h);

    if (rc != CURLE_OK) {
        if (err)
            snprintf(err, errcap, "curl: %s", g_curl.easy_strerror ? g_curl.easy_strerror(rc) : "error");
        if (resp)
            http_resp_free(resp);
        return -1;
    }
    return 0;
}

int http_get(const char *url, const char *extra_headers, http_resp *resp, char *err, size_t errcap)
{
    http_opts o;
    memset(&o, 0, sizeof(o));
    o.follow = 1;
    o.timeout_sec = 60;
    o.extra_headers = extra_headers;
    return http_request("GET", url, NULL, 0, &o, resp, err, errcap);
}

int http_post_json(const char *url, const char *json, const char *extra_headers,
                   http_resp *resp, char *err, size_t errcap)
{
    http_opts o;
    memset(&o, 0, sizeof(o));
    o.follow = 1;
    o.timeout_sec = 120;
    o.extra_headers = extra_headers;
    o.content_type = "application/json";
    return http_request("POST", url, json, json ? strlen(json) : 0, &o, resp, err, errcap);
}

int http_get_stream(const char *url, const char *extra_headers, http_write_cb cb,
                    void *user, long *status, char *err, size_t errcap)
{
    CURL *h;
    CURLslist *hdrs = NULL;
    CURLcode rc;
    sink_ctx sink;
    long st = 0;

    if (err && errcap)
        err[0] = '\0';
    if (curl_load() != 0) {
        if (err)
            snprintf(err, errcap, "libcurl not available");
        return -1;
    }
    h = g_curl.easy_init();
    if (!h) {
        if (err)
            snprintf(err, errcap, "curl_easy_init failed");
        return -1;
    }
    memset(&sink, 0, sizeof(sink));
    sink.cb = cb;
    sink.user = user;

    g_curl.easy_setopt(h, CURLOPT_URL, url);
    g_curl.easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    g_curl.easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
    g_curl.easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
    g_curl.easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    g_curl.easy_setopt(h, CURLOPT_MAXREDIRS, 5L);
    /* 总超时兜底 10 分钟。原来 TIMEOUT=0（永不超时）只靠 60s 低速保护，
     * 一个慢速响应能永久占住 FUSE 工作线程。 */
    g_curl.easy_setopt(h, CURLOPT_TIMEOUT_MS, 600000L);
    g_curl.easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 20L);
    g_curl.easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
    g_curl.easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 60L);
    if (extra_headers && *extra_headers) {
        char *dup = xstrdup(extra_headers);
        char *save = NULL;
        char *line = strtok_r(dup, "\r\n", &save);
        while (line) {
            str_trim(line);
            if (*line)
                hdrs = g_curl.slist_append(hdrs, line);
            line = strtok_r(NULL, "\r\n", &save);
        }
        free(dup);
        if (hdrs)
            g_curl.easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
    }
    g_curl.easy_setopt(h, CURLOPT_WRITEFUNCTION, (void *)sink_write);
    g_curl.easy_setopt(h, CURLOPT_WRITEDATA, &sink);
    g_curl.easy_setopt(h, CURLOPT_HEADERFUNCTION, (void *)header_write);
    g_curl.easy_setopt(h, CURLOPT_HEADERDATA, &sink);

    rc = g_curl.easy_perform(h);
    if (g_curl.easy_getinfo)
        g_curl.easy_getinfo(h, CURLINFO_RESPONSE_CODE, &st);
    if (hdrs)
        g_curl.slist_free_all(hdrs);
    g_curl.easy_cleanup(h);
    if (status)
        *status = st;
    if (rc != CURLE_OK) {
        if (err)
            snprintf(err, errcap, "curl: %s", g_curl.easy_strerror ? g_curl.easy_strerror(rc) : "error");
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- 流式 PUT
 * 上传对象存储必须用上传回调而不是 POSTFIELDS：
 * CURLOPT_POSTFIELDS 会让 curl 自动加 Content-Type: application/x-www-form-urlencoded，
 * 而 OSS 的预签名（OSS4-HMAC-SHA256）是按无 Content-Type 计算的，多这个头就 403
 * SignatureDoesNotMatch。这里用 CURLOPT_UPLOAD + READFUNCTION，发出的头与 Go 版一致。
 */
typedef struct {
    const char *data;
    size_t len;
    size_t pos;
} upload_ctx;

static size_t upload_read(char *buf, size_t size, size_t nmemb, void *user)
{
    upload_ctx *c = (upload_ctx *)user;
    size_t n = size * nmemb;
    size_t left = c->len - c->pos;

    if (n > left)
        n = left;
    if (n == 0)
        return 0;
    memcpy(buf, c->data + c->pos, n);
    c->pos += n;
    return n;
}

int http_put_stream(const char *url, const char *extra_headers, const char *data, size_t len,
                    http_resp *resp, char *err, size_t errcap)
{
    CURL *h;
    CURLslist *hdrs = NULL;
    CURLcode rc;
    sink_ctx sink;
    upload_ctx up;
    long status = 0;

    if (err && errcap)
        err[0] = '\0';
    if (curl_load() != 0) {
        if (err)
            snprintf(err, errcap, "libcurl not available");
        return -1;
    }
    if (resp) {
        resp->body = NULL;
        resp->len = 0;
        resp->status = 0;
        resp->headers = NULL;
        resp->headers_len = 0;
    }
    h = g_curl.easy_init();
    if (!h) {
        if (err)
            snprintf(err, errcap, "curl_easy_init failed");
        return -1;
    }
    memset(&sink, 0, sizeof(sink));
    sink.resp = resp;
    memset(&up, 0, sizeof(up));
    up.data = data;
    up.len = len;

    g_curl.easy_setopt(h, CURLOPT_URL, url);
    g_curl.easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    g_curl.easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
    g_curl.easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
    g_curl.easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    g_curl.easy_setopt(h, CURLOPT_MAXREDIRS, 3L);
    g_curl.easy_setopt(h, CURLOPT_TIMEOUT, 3600L);
    g_curl.easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 20L);
    g_curl.easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
    g_curl.easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 120L);
    if (extra_headers && *extra_headers) {
        char *dup = xstrdup(extra_headers);
        char *save = NULL;
        char *line = strtok_r(dup, "\r\n", &save);
        while (line) {
            str_trim(line);
            if (*line)
                hdrs = g_curl.slist_append(hdrs, line);
            line = strtok_r(NULL, "\r\n", &save);
        }
        free(dup);
        if (hdrs)
            g_curl.easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
    }
    g_curl.easy_setopt(h, CURLOPT_UPLOAD, 1L);
    g_curl.easy_setopt(h, CURLOPT_READFUNCTION, (void *)upload_read);
    g_curl.easy_setopt(h, CURLOPT_READDATA, &up);
    g_curl.easy_setopt(h, CURLOPT_INFILESIZE_LARGE, (long long)len);
    g_curl.easy_setopt(h, CURLOPT_WRITEFUNCTION, (void *)sink_write);
    g_curl.easy_setopt(h, CURLOPT_WRITEDATA, &sink);
    g_curl.easy_setopt(h, CURLOPT_HEADERFUNCTION, (void *)header_write);
    g_curl.easy_setopt(h, CURLOPT_HEADERDATA, &sink);

    rc = g_curl.easy_perform(h);
    if (g_curl.easy_getinfo)
        g_curl.easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    if (resp)
        resp->status = status;
    if (hdrs)
        g_curl.slist_free_all(hdrs);
    g_curl.easy_cleanup(h);
    if (rc != CURLE_OK) {
        if (err)
            snprintf(err, errcap, "curl: %s",
                     g_curl.easy_strerror ? g_curl.easy_strerror(rc) : "error");
        if (resp)
            http_resp_free(resp);   /* 与 http_request 一致：错误路径不留半截缓冲 */
        return -1;
    }
    return 0;
}
