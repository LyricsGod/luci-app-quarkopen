/* json.c - 精简 JSON 解析器与字符串构造器 */
#include "json.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *p;
    const char *end;
    char *err;
    size_t errcap;
    int failed;
} jparser;

static void jerr(jparser *ps, const char *msg)
{
    if (!ps->failed && ps->err && ps->errcap)
        snprintf(ps->err, ps->errcap, "%s", msg);
    ps->failed = 1;
}

static void skip_ws(jparser *ps)
{
    while (ps->p < ps->end) {
        char c = *ps->p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            ps->p++;
        else
            break;
    }
}

static jval *jnew(jtype t)
{
    jval *v = (jval *)calloc(1, sizeof(jval));
    if (v)
        v->t = t;
    return v;
}

void json_free(jval *v)
{
    int i;
    if (!v)
        return;
    switch (v->t) {
    case JSTR:
        free(v->u.s);
        break;
    case JARR:
        for (i = 0; i < v->u.arr.n; i++)
            json_free(v->u.arr.item[i]);
        free(v->u.arr.item);
        break;
    case JOBJ:
        for (i = 0; i < v->u.obj.n; i++) {
            free(v->u.obj.key[i]);
            json_free(v->u.obj.val[i]);
        }
        free(v->u.obj.key);
        free(v->u.obj.val);
        break;
    default:
        break;
    }
    free(v);
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void utf8_put(char **o, unsigned cp)
{
    if (cp == 0)
        cp = 0xFFFD;   /* \u0000 会写出内嵌 NUL，把 C 字符串截断；换成 U+FFFD */
    if (cp < 0x80) {
        *(*o)++ = (char)cp;
    } else if (cp < 0x800) {
        *(*o)++ = (char)(0xC0 | (cp >> 6));
        *(*o)++ = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        *(*o)++ = (char)(0xE0 | (cp >> 12));
        *(*o)++ = (char)(0x80 | ((cp >> 6) & 0x3F));
        *(*o)++ = (char)(0x80 | (cp & 0x3F));
    } else {
        *(*o)++ = (char)(0xF0 | (cp >> 18));
        *(*o)++ = (char)(0x80 | ((cp >> 12) & 0x3F));
        *(*o)++ = (char)(0x80 | ((cp >> 6) & 0x3F));
        *(*o)++ = (char)(0x80 | (cp & 0x3F));
    }
}

static char *parse_string_raw(jparser *ps)
{
    const char *start;
    char *out, *o;
    size_t cap;

    if (ps->p >= ps->end || *ps->p != '"') {
        jerr(ps, "expect string");
        return NULL;
    }
    ps->p++;
    start = ps->p;
    /* 最坏情况不会超过原始长度 */
    while (ps->p < ps->end && *ps->p != '"') {
        if (*ps->p == '\\' && ps->p + 1 < ps->end)
            ps->p++;
        ps->p++;
    }
    if (ps->p >= ps->end) {
        jerr(ps, "unterminated string");
        return NULL;
    }
    cap = (size_t)(ps->p - start) + 1;
    out = (char *)malloc(cap);
    if (!out) {
        jerr(ps, "oom");
        return NULL;
    }
    o = out;
    ps->p = start;
    while (ps->p < ps->end && *ps->p != '"') {
        if (*ps->p == '\\') {
            ps->p++;
            if (ps->p >= ps->end)
                break;
            switch (*ps->p) {
            case '"': *o++ = '"'; ps->p++; break;
            case '\\': *o++ = '\\'; ps->p++; break;
            case '/': *o++ = '/'; ps->p++; break;
            case 'b': *o++ = '\b'; ps->p++; break;
            case 'f': *o++ = '\f'; ps->p++; break;
            case 'n': *o++ = '\n'; ps->p++; break;
            case 'r': *o++ = '\r'; ps->p++; break;
            case 't': *o++ = '\t'; ps->p++; break;
            case 'u': {
                unsigned cp = 0;
                int i;
                ps->p++;
                for (i = 0; i < 4 && ps->p < ps->end; i++, ps->p++) {
                    int h = hexval(*ps->p);
                    if (h < 0) {
                        jerr(ps, "bad \\u");
                        free(out);
                        return NULL;
                    }
                    cp = cp * 16 + (unsigned)h;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF && ps->p + 6 <= ps->end &&
                    ps->p[0] == '\\' && ps->p[1] == 'u') {
                    unsigned lo = 0;
                    int ok = 1;
                    for (i = 0; i < 4; i++) {
                        int h = hexval(ps->p[2 + i]);
                        if (h < 0) { ok = 0; break; }
                        lo = lo * 16 + (unsigned)h;
                    }
                    if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        ps->p += 6;
                    }
                }
                utf8_put(&o, cp);
                break;
            }
            default:
                *o++ = *ps->p++;
                break;
            }
        } else {
            *o++ = *ps->p++;
        }
    }
    *o = '\0';
    if (ps->p < ps->end && *ps->p == '"')
        ps->p++;
    return out;
}

static jval *parse_value(jparser *ps, int depth);

static jval *parse_object(jparser *ps, int depth)
{
    jval *v = jnew(JOBJ);
    int cap = 0;

    if (!v) { jerr(ps, "oom"); return NULL; }
    ps->p++; /* { */
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == '}') { ps->p++; return v; }
    for (;;) {
        char *key;
        jval *val;

        skip_ws(ps);
        key = parse_string_raw(ps);
        if (!key) { json_free(v); return NULL; }
        skip_ws(ps);
        if (ps->p >= ps->end || *ps->p != ':') {
            jerr(ps, "expect ':'");
            free(key);
            json_free(v);
            return NULL;
        }
        ps->p++;
        val = parse_value(ps, depth + 1);
        if (!val) { free(key); json_free(v); return NULL; }

        if (v->u.obj.n == cap) {
            int ncap = cap ? cap * 2 : 8;
            char **nk = (char **)realloc(v->u.obj.key, sizeof(char *) * (size_t)ncap);
            jval **nv;
            if (!nk) { jerr(ps, "oom"); free(key); json_free(val); json_free(v); return NULL; }
            v->u.obj.key = nk;
            nv = (jval **)realloc(v->u.obj.val, sizeof(jval *) * (size_t)ncap);
            if (!nv) { jerr(ps, "oom"); free(key); json_free(val); json_free(v); return NULL; }
            v->u.obj.val = nv;
            cap = ncap;
        }
        v->u.obj.key[v->u.obj.n] = key;
        v->u.obj.val[v->u.obj.n] = val;
        v->u.obj.n++;

        skip_ws(ps);
        if (ps->p < ps->end && *ps->p == ',') { ps->p++; continue; }
        if (ps->p < ps->end && *ps->p == '}') { ps->p++; break; }
        jerr(ps, "expect ',' or '}'");
        json_free(v);
        return NULL;
    }
    return v;
}

static jval *parse_array(jparser *ps, int depth)
{
    jval *v = jnew(JARR);
    int cap = 0;

    if (!v) { jerr(ps, "oom"); return NULL; }
    ps->p++; /* [ */
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == ']') { ps->p++; return v; }
    for (;;) {
        jval *item = parse_value(ps, depth + 1);
        if (!item) { json_free(v); return NULL; }
        if (v->u.arr.n == cap) {
            int ncap = cap ? cap * 2 : 8;
            jval **ni = (jval **)realloc(v->u.arr.item, sizeof(jval *) * (size_t)ncap);
            if (!ni) { jerr(ps, "oom"); json_free(item); json_free(v); return NULL; }
            v->u.arr.item = ni;
            cap = ncap;
        }
        v->u.arr.item[v->u.arr.n++] = item;
        skip_ws(ps);
        if (ps->p < ps->end && *ps->p == ',') { ps->p++; continue; }
        if (ps->p < ps->end && *ps->p == ']') { ps->p++; break; }
        jerr(ps, "expect ',' or ']'");
        json_free(v);
        return NULL;
    }
    return v;
}

static jval *parse_value(jparser *ps, int depth)
{
    if (depth > 64) { jerr(ps, "too deep"); return NULL; }
    skip_ws(ps);
    if (ps->p >= ps->end) { jerr(ps, "unexpected end"); return NULL; }

    switch (*ps->p) {
    case '{':
        return parse_object(ps, depth);
    case '[':
        return parse_array(ps, depth);
    case '"': {
        char *s = parse_string_raw(ps);
        jval *v;
        if (!s) return NULL;
        v = jnew(JSTR);
        if (!v) { free(s); jerr(ps, "oom"); return NULL; }
        v->u.s = s;
        return v;
    }
    case 't':
        if ((size_t)(ps->end - ps->p) >= 4 && memcmp(ps->p, "true", 4) == 0) {
            jval *v = jnew(JBOOL);
            ps->p += 4;
            if (v) v->u.b = 1;
            return v;
        }
        break;
    case 'f':
        if ((size_t)(ps->end - ps->p) >= 5 && memcmp(ps->p, "false", 5) == 0) {
            jval *v = jnew(JBOOL);
            ps->p += 5;
            if (v) v->u.b = 0;
            return v;
        }
        break;
    case 'n':
        if ((size_t)(ps->end - ps->p) >= 4 && memcmp(ps->p, "null", 4) == 0) {
            ps->p += 4;
            return jnew(JNULL);
        }
        break;
    default:
        break;
    }
    if (*ps->p == '-' || (*ps->p >= '0' && *ps->p <= '9')) {
        char tmp[64];
        size_t n = 0;
        jval *v;
        while (ps->p < ps->end && n + 1 < sizeof(tmp) &&
               (strchr("+-0123456789.eE", *ps->p) != NULL)) {
            tmp[n++] = *ps->p++;
        }
        tmp[n] = '\0';
        v = jnew(JNUM);
        if (!v) { jerr(ps, "oom"); return NULL; }
        v->u.n = strtod(tmp, NULL);
        return v;
    }
    jerr(ps, "unexpected char");
    return NULL;
}

jval *json_parse(const char *s, size_t len, char *err, size_t errcap)
{
    jparser ps;
    jval *v;

    ps.p = s;
    ps.end = s + len;
    ps.err = err;
    ps.errcap = errcap;
    ps.failed = 0;
    if (err && errcap)
        err[0] = '\0';
    v = parse_value(&ps, 0);
    if (!v)
        return NULL;
    return v;
}

const jval *json_get(const jval *o, const char *key)
{
    int i;
    if (!o || o->t != JOBJ || !key)
        return NULL;
    for (i = 0; i < o->u.obj.n; i++)
        if (strcmp(o->u.obj.key[i], key) == 0)
            return o->u.obj.val[i];
    return NULL;
}

const jval *json_at(const jval *a, int idx)
{
    if (!a || a->t != JARR || idx < 0 || idx >= a->u.arr.n)
        return NULL;
    return a->u.arr.item[idx];
}

int json_len(const jval *v)
{
    if (!v) return 0;
    if (v->t == JARR) return v->u.arr.n;
    if (v->t == JOBJ) return v->u.obj.n;
    return 0;
}

const char *json_str(const jval *v)
{
    return (v && v->t == JSTR) ? v->u.s : "";
}

double json_num(const jval *v, double dflt)
{
    return (v && v->t == JNUM) ? v->u.n : dflt;
}

int json_bool(const jval *v, int dflt)
{
    if (!v) return dflt;
    if (v->t == JBOOL) return v->u.b;
    if (v->t == JNUM) return v->u.n != 0;
    return dflt;
}

long long json_int(const jval *v, long long dflt)
{
    return (v && v->t == JNUM) ? (long long)v->u.n : dflt;
}

/* ------------------------------------------------------------- 构造器 */
/* jsb.first[] 只有 32 个槽：depth 达到这个上界后不再读写 first[]，避免越界写。
 * depth 本身仍然照常增减——否则 open/close 的配对会错位，close 会多减一层。 */
#define JSB_DEPTH_MAX 31

void jsb_init(jsb *b)
{
    b->cap = 512;
    b->buf = (char *)malloc(b->cap);
    b->len = 0;
    b->depth = 0;
    b->first[0] = 1;
    if (b->buf)
        b->buf[0] = '\0';
}

void jsb_free(jsb *b)
{
    free(b->buf);
    b->buf = NULL;
    b->len = b->cap = 0;
}

static void jsb_need(jsb *b, size_t extra)
{
    if (!b->buf)
        return;
    if (b->len + extra + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap : 256;
        char *nb;
        while (b->len + extra + 1 > ncap)
            ncap *= 2;
        nb = (char *)realloc(b->buf, ncap);
        if (!nb) {
            /* realloc 失败时旧缓冲仍然有效：直接释放并置空，
             * 让下面 jsb_putc/jsb_puts 的 if (!b->buf) return 真正生效。
             * 以前是 return，调用方继续往旧缓冲里写 → 堆溢出。 */
            free(b->buf);
            b->buf = NULL;
            b->cap = 0;
            b->len = 0;
            return;
        }
        b->buf = nb;
        b->cap = ncap;
    }
}

static void jsb_putc(jsb *b, char c)
{
    jsb_need(b, 1);
    if (!b->buf) return;
    b->buf[b->len++] = c;
    b->buf[b->len] = '\0';
}

static void jsb_puts(jsb *b, const char *s)
{
    size_t n = strlen(s);
    jsb_need(b, n);
    if (!b->buf) return;
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}

static void jsb_sep(jsb *b)
{
    if (b->depth < JSB_DEPTH_MAX) {
        if (!b->first[b->depth]) {
            jsb_putc(b, ',');
        }
        b->first[b->depth] = 0;
    }
}

void jsb_obj_open(jsb *b)
{
    jsb_sep(b);
    jsb_putc(b, '{');
    b->depth++;
    if (b->depth < JSB_DEPTH_MAX)
        b->first[b->depth] = 1;
}

void jsb_obj_close(jsb *b)
{
    jsb_putc(b, '}');
    if (b->depth > 0)
        b->depth--;
}

void jsb_arr_open(jsb *b)
{
    jsb_sep(b);
    jsb_putc(b, '[');
    b->depth++;
    if (b->depth < JSB_DEPTH_MAX)
        b->first[b->depth] = 1;
}

void jsb_arr_close(jsb *b)
{
    jsb_putc(b, ']');
    if (b->depth > 0)
        b->depth--;
}

char *json_escape_dup(const char *s)
{
    size_t need = 0, o = 0;
    const unsigned char *p = (const unsigned char *)s;
    char *out;

    if (!s)
        return strdup("");
    for (; *p; p++) {
        switch (*p) {
        case '"': case '\\': case '\n': case '\r': case '\t':
            need += 2; break;
        default:
            need += (*p < 0x20) ? 6 : 1;
        }
    }
    out = (char *)malloc(need + 1);
    if (!out)
        return NULL;
    p = (const unsigned char *)s;
    for (; *p; p++) {
        switch (*p) {
        case '"': out[o++] = '\\'; out[o++] = '"'; break;
        case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
        case '\n': out[o++] = '\\'; out[o++] = 'n'; break;
        case '\r': out[o++] = '\\'; out[o++] = 'r'; break;
        case '\t': out[o++] = '\\'; out[o++] = 't'; break;
        default:
            if (*p < 0x20)
                o += (size_t)sprintf(out + o, "\\u%04x", *p);
            else
                out[o++] = (char)*p;
        }
    }
    out[o] = '\0';
    return out;
}

void jsb_key(jsb *b, const char *k)
{
    char *esc = json_escape_dup(k);
    jsb_sep(b);
    jsb_putc(b, '"');
    if (esc) {
        jsb_puts(b, esc);
        free(esc);
    }
    jsb_puts(b, "\":");
    if (b->depth < JSB_DEPTH_MAX)
        b->first[b->depth] = 1;
}

void jsb_str(jsb *b, const char *v)
{
    char *esc = json_escape_dup(v ? v : "");
    jsb_sep(b);
    jsb_putc(b, '"');
    if (esc) {
        jsb_puts(b, esc);
        free(esc);
    }
    jsb_putc(b, '"');
}

void jsb_int(jsb *b, long long v)
{
    char tmp[32];
    jsb_sep(b);
    snprintf(tmp, sizeof(tmp), "%lld", v);
    jsb_puts(b, tmp);
}

void jsb_bool(jsb *b, int v)
{
    jsb_sep(b);
    jsb_puts(b, v ? "true" : "false");
}

void jsb_raw(jsb *b, const char *raw)
{
    jsb_sep(b);
    jsb_puts(b, raw ? raw : "null");
}

const char *jsb_cstr(jsb *b)
{
    return b->buf ? b->buf : "";   /* OOM 后 buf 为 NULL，返回空串而不是野指针 */
}
