/* Minimal JSON parser and writer. Recursive descent, UTF-8 passthrough,
 * \uXXXX escapes decoded to UTF-8 (surrogate pairs included). */
#include "json.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 64

typedef struct {
    const char *s;
    char *err;
    size_t errlen;
    int failed;
} parser;

static void fail(parser *p, const char *msg)
{
    if (!p->failed && p->err)
        snprintf(p->err, p->errlen, "%s", msg);
    p->failed = 1;
}

static void ws(parser *p)
{
    while (*p->s == ' ' || *p->s == '\t' || *p->s == '\n' || *p->s == '\r')
        p->s++;
}

static jval *mk(enum jtype t)
{
    jval *v = calloc(1, sizeof *v);
    if (v)
        v->type = t;
    return v;
}

static void put_utf8(char **o, unsigned cp)
{
    char *d = *o;
    if (cp < 0x80) {
        *d++ = (char)cp;
    } else if (cp < 0x800) {
        *d++ = (char)(0xC0 | (cp >> 6));
        *d++ = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        *d++ = (char)(0xE0 | (cp >> 12));
        *d++ = (char)(0x80 | ((cp >> 6) & 0x3F));
        *d++ = (char)(0x80 | (cp & 0x3F));
    } else {
        *d++ = (char)(0xF0 | (cp >> 18));
        *d++ = (char)(0x80 | ((cp >> 12) & 0x3F));
        *d++ = (char)(0x80 | ((cp >> 6) & 0x3F));
        *d++ = (char)(0x80 | (cp & 0x3F));
    }
    *o = d;
}

static int hex4(const char *s, unsigned *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return -1;
    }
    *out = v;
    return 0;
}

static char *parse_string(parser *p)
{
    /* p->s points at opening quote */
    const char *s = ++p->s;
    size_t n = 0;
    while (s[n] && s[n] != '"') {
        if (s[n] == '\\' && s[n + 1]) n++;
        n++;
    }
    if (!s[n]) { fail(p, "unterminated string"); return NULL; }
    char *out = malloc(n * 2 + 1), *o = out; /* \u escapes never grow beyond 2x */
    if (!out) { fail(p, "out of memory"); return NULL; }
    while (*s != '"') {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20) { free(out); fail(p, "control character in string"); return NULL; }
        if (c != '\\') { *o++ = (char)c; s++; continue; }
        s++;
        switch (*s) {
        case '"': *o++ = '"'; break;
        case '\\': *o++ = '\\'; break;
        case '/': *o++ = '/'; break;
        case 'b': *o++ = '\b'; break;
        case 'f': *o++ = '\f'; break;
        case 'n': *o++ = '\n'; break;
        case 'r': *o++ = '\r'; break;
        case 't': *o++ = '\t'; break;
        case 'u': {
            unsigned cp, lo;
            if (hex4(s + 1, &cp)) { free(out); fail(p, "bad \\u escape"); return NULL; }
            s += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF && s[1] == '\\' && s[2] == 'u' &&
                !hex4(s + 3, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                s += 6;
            }
            if (cp == 0) cp = 0xFFFD; /* never embed NUL */
            put_utf8(&o, cp);
            break;
        }
        default: free(out); fail(p, "bad escape"); return NULL;
        }
        s++;
    }
    *o = 0;
    p->s = s + 1;
    return out;
}

static jval *parse_value(parser *p, int depth);

static jval *parse_container(parser *p, int depth, int is_obj)
{
    jval *v = mk(is_obj ? J_OBJ : J_ARR), **tail;
    if (!v) { fail(p, "out of memory"); return NULL; }
    tail = &v->child;
    p->s++;
    ws(p);
    if (*p->s == (is_obj ? '}' : ']')) { p->s++; return v; }
    for (;;) {
        char *key = NULL;
        ws(p);
        if (is_obj) {
            if (*p->s != '"') { fail(p, "expected key"); break; }
            key = parse_string(p);
            if (!key) break;
            ws(p);
            if (*p->s != ':') { free(key); fail(p, "expected ':'"); break; }
            p->s++;
        }
        jval *c = parse_value(p, depth + 1);
        if (!c) { free(key); break; }
        c->key = key;
        *tail = c;
        tail = &c->next;
        ws(p);
        if (*p->s == ',') { p->s++; continue; }
        if (*p->s == (is_obj ? '}' : ']')) { p->s++; return v; }
        fail(p, is_obj ? "expected ',' or '}'" : "expected ',' or ']'");
        break;
    }
    json_free(v);
    return NULL;
}

static jval *parse_value(parser *p, int depth)
{
    if (depth > MAX_DEPTH) { fail(p, "nesting too deep"); return NULL; }
    ws(p);
    char c = *p->s;
    if (c == '{' || c == '[')
        return parse_container(p, depth, c == '{');
    if (c == '"') {
        char *s = parse_string(p);
        if (!s) return NULL;
        jval *v = mk(J_STR);
        if (!v) { free(s); fail(p, "out of memory"); return NULL; }
        v->str = s;
        return v;
    }
    if (!strncmp(p->s, "true", 4)) { p->s += 4; jval *v = mk(J_BOOL); if (v) v->num = 1; return v; }
    if (!strncmp(p->s, "false", 5)) { p->s += 5; return mk(J_BOOL); }
    if (!strncmp(p->s, "null", 4)) { p->s += 4; return mk(J_NULL); }
    if (c == '-' || isdigit((unsigned char)c)) {
        char *end;
        double d = strtod(p->s, &end);
        if (end == p->s || !isfinite(d)) { fail(p, "bad number"); return NULL; }
        p->s = end;
        jval *v = mk(J_NUM);
        if (v) v->num = d;
        return v;
    }
    fail(p, "unexpected character");
    return NULL;
}

jval *json_parse(const char *text, char *err, size_t errlen)
{
    parser p = { text, err, errlen, 0 };
    if (err && errlen) err[0] = 0;
    jval *v = parse_value(&p, 0);
    if (v) {
        ws(&p);
        if (*p.s) { json_free(v); fail(&p, "trailing characters"); return NULL; }
    }
    return v;
}

void json_free(jval *v)
{
    while (v) {
        jval *n = v->next;
        json_free(v->child);
        free(v->str);
        free(v->key);
        free(v);
        v = n;
    }
}

jval *json_get(const jval *obj, const char *key)
{
    if (!obj || obj->type != J_OBJ) return NULL;
    for (jval *c = obj->child; c; c = c->next)
        if (c->key && !strcmp(c->key, key)) return c;
    return NULL;
}

const char *json_str(const jval *obj, const char *key, const char *def)
{
    jval *v = json_get(obj, key);
    return v && v->type == J_STR ? v->str : def;
}

double json_num(const jval *obj, const char *key, double def)
{
    jval *v = json_get(obj, key);
    if (!v) return def;
    if (v->type == J_NUM || v->type == J_BOOL) return v->num;
    if (v->type == J_STR) {
        char *end;
        double d = strtod(v->str, &end);
        if (end != v->str && !*end && isfinite(d)) return d;
    }
    return def;
}

int json_bool(const jval *obj, const char *key, int def)
{
    jval *v = json_get(obj, key);
    if (!v) return def;
    if (v->type == J_BOOL || v->type == J_NUM) return v->num != 0;
    if (v->type == J_STR) {
        if (!strcmp(v->str, "true") || !strcmp(v->str, "1")) return 1;
        if (!strcmp(v->str, "false") || !strcmp(v->str, "0")) return 0;
    }
    return def;
}

int json_len(const jval *arr)
{
    int n = 0;
    if (arr && (arr->type == J_ARR || arr->type == J_OBJ))
        for (jval *c = arr->child; c; c = c->next) n++;
    return n;
}

/* ---- writer ---- */

void jb_init(jbuf *b) { memset(b, 0, sizeof *b); }
void jb_free(jbuf *b) { free(b->p); memset(b, 0, sizeof *b); }

static void grow(jbuf *b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap) return;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + extra + 1) cap *= 2;
    char *np = realloc(b->p, cap);
    if (!np) abort();
    b->p = np;
    b->cap = cap;
}

static void put(jbuf *b, const char *s, size_t n)
{
    grow(b, n);
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

void jb_raw(jbuf *b, const char *s) { put(b, s, strlen(s)); }

void jb_printf(jbuf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    grow(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->p + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

static void escaped(jbuf *b, const char *s)
{
    put(b, "\"", 1);
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        switch (c) {
        case '"': put(b, "\\\"", 2); break;
        case '\\': put(b, "\\\\", 2); break;
        case '\n': put(b, "\\n", 2); break;
        case '\r': put(b, "\\r", 2); break;
        case '\t': put(b, "\\t", 2); break;
        default:
            if (c < 0x20) jb_printf(b, "\\u%04x", c);
            else put(b, (const char *)&c, 1);
        }
    }
    put(b, "\"", 1);
}

static void sep(jbuf *b, const char *key)
{
    if (b->need_comma) put(b, ",", 1);
    if (key) { escaped(b, key); put(b, ":", 1); }
    b->need_comma = 0;
}

void jb_key(jbuf *b, const char *key) { sep(b, key); }
void jb_obj_open(jbuf *b) { sep(b, NULL); put(b, "{", 1); b->need_comma = 0; }
void jb_sub_open(jbuf *b, const char *key) { sep(b, key); put(b, "{", 1); b->need_comma = 0; }
void jb_obj_close(jbuf *b) { put(b, "}", 1); b->need_comma = 1; }
void jb_arr_open(jbuf *b, const char *key) { sep(b, key); put(b, "[", 1); b->need_comma = 0; }
void jb_arr_close(jbuf *b) { put(b, "]", 1); b->need_comma = 1; }
void jb_str(jbuf *b, const char *key, const char *val) { sep(b, key); escaped(b, val ? val : ""); b->need_comma = 1; }
void jb_int(jbuf *b, const char *key, long val) { sep(b, key); jb_printf(b, "%ld", val); b->need_comma = 1; }
void jb_bool(jbuf *b, const char *key, int val) { sep(b, key); jb_raw(b, val ? "true" : "false"); b->need_comma = 1; }
void jb_null(jbuf *b, const char *key) { sep(b, key); jb_raw(b, "null"); b->need_comma = 1; }

void jb_num(jbuf *b, const char *key, double val)
{
    sep(b, key);
    if (!isfinite(val)) jb_raw(b, "null");
    else if (val == (long)val && fabs(val) < 1e15) jb_printf(b, "%ld", (long)val);
    else jb_printf(b, "%.6g", val);
    b->need_comma = 1;
}

void jb_value(jbuf *b, const char *key, const jval *v)
{
    if (!v) { jb_null(b, key); return; }
    switch (v->type) {
    case J_NULL: jb_null(b, key); break;
    case J_BOOL: jb_bool(b, key, v->num != 0); break;
    case J_NUM: jb_num(b, key, v->num); break;
    case J_STR: jb_str(b, key, v->str); break;
    case J_ARR:
        jb_arr_open(b, key);
        for (jval *c = v->child; c; c = c->next) jb_value(b, NULL, c);
        jb_arr_close(b);
        break;
    case J_OBJ:
        jb_sub_open(b, key);
        for (jval *c = v->child; c; c = c->next) jb_value(b, c->key, c);
        jb_obj_close(b);
        break;
    }
}
