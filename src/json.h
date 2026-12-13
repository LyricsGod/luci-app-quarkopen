/* json.h - 精简 JSON DOM + 字符串构造器（OpenWrt 上不引入 jansson/cjson） */
#ifndef QM_JSON_H
#define QM_JSON_H

#include <stddef.h>

typedef enum { JNULL = 0, JBOOL, JNUM, JSTR, JARR, JOBJ } jtype;

typedef struct jval jval;
struct jval {
    jtype t;
    union {
        int b;
        double n;
        char *s;
        struct { jval **item; int n; } arr;
        struct { char **key; jval **val; int n; } obj;
    } u;
};

/* 解析失败返回 NULL 并写 err */
jval *json_parse(const char *s, size_t len, char *err, size_t errcap);
void json_free(jval *v);

const jval *json_get(const jval *o, const char *key);
const jval *json_at(const jval *a, int idx);
int json_len(const jval *v);
const char *json_str(const jval *v);          /* 非字符串返回 "" */
double json_num(const jval *v, double dflt);
int json_bool(const jval *v, int dflt);
long long json_int(const jval *v, long long dflt);

/* ------------------------------------------------------------- 构造器 */
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int first[32];
    int depth;
} jsb;

void jsb_init(jsb *b);
void jsb_free(jsb *b);
void jsb_obj_open(jsb *b);
void jsb_obj_close(jsb *b);
void jsb_arr_open(jsb *b);
void jsb_arr_close(jsb *b);
void jsb_key(jsb *b, const char *k);
void jsb_str(jsb *b, const char *v);
void jsb_int(jsb *b, long long v);
void jsb_bool(jsb *b, int v);
void jsb_raw(jsb *b, const char *raw);
const char *jsb_cstr(jsb *b);

/* 便捷：拼一个 {"k":"v"} 之类的短体 */
char *json_escape_dup(const char *s);

#endif
