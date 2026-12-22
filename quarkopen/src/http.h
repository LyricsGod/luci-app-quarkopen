/* http.h - 基于 dlopen(libcurl) 的 HTTP 客户端，OpenWrt 无需 libcurl-dev */
#ifndef QM_HTTP_H
#define QM_HTTP_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    char *body;
    size_t len;
    long status;
    char *headers;   /* 原始响应头（未解析），可能为 NULL */
    size_t headers_len;
} http_resp;

typedef struct {
    int follow;
    int timeout_sec;
    int no_body;
    /* 非空时 http_request() 会真正发出 "Content-Type: <值>" 请求头
     * （extra_headers 里已经带 Content-Type 时以 extra_headers 为准，不重复发）。 */
    const char *content_type;
    /* 额外请求头，形如 "A: b\r\nC: d" */
    const char *extra_headers;
} http_opts;

void http_global_init(void);
void http_global_cleanup(void);

/* 返回 0 成功；resp 需 http_resp_free() */
int http_get(const char *url, const char *extra_headers, http_resp *resp, char *err, size_t errcap);
int http_post_json(const char *url, const char *json, const char *extra_headers,
                   http_resp *resp, char *err, size_t errcap);
int http_request(const char *method, const char *url, const char *body, size_t body_len,
                 const http_opts *opts, http_resp *resp, char *err, size_t errcap);

void http_resp_free(http_resp *r);

/* 流式 GET：回调返回非 0 表示中止 */
typedef size_t (*http_write_cb)(char *data, size_t size, size_t nmemb, void *user);
/* 流式 PUT（不带 Content-Type，适合对象存储预签名 URL） */
int http_put_stream(const char *url, const char *extra_headers, const char *data, size_t len,
                    http_resp *resp, char *err, size_t errcap);

int http_get_stream(const char *url, const char *extra_headers, http_write_cb cb,
                    void *user, long *status, char *err, size_t errcap);

#endif
