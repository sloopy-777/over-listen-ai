/* Minimal JSON tree + writer shared by the backend and its clients. */
#ifndef JSON_H
#define JSON_H

#include <stddef.h>

enum jtype { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };

typedef struct jval {
    enum jtype type;
    double num;            /* J_NUM, J_BOOL (0/1) */
    char *str;             /* J_STR */
    char *key;             /* member name when inside an object */
    struct jval *child;    /* J_ARR / J_OBJ: first element */
    struct jval *next;     /* next sibling */
} jval;

jval *json_parse(const char *text, char *err, size_t errlen);
void json_free(jval *v);

jval *json_get(const jval *obj, const char *key);
const char *json_str(const jval *obj, const char *key, const char *def);
double json_num(const jval *obj, const char *key, double def);
int json_bool(const jval *obj, const char *key, int def);
int json_len(const jval *arr);

/* Growable output buffer with JSON-aware appenders. */
typedef struct jbuf {
    char *p;
    size_t len, cap;
    int need_comma;
} jbuf;

void jb_init(jbuf *b);
void jb_free(jbuf *b);
void jb_raw(jbuf *b, const char *s);
void jb_printf(jbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void jb_obj_open(jbuf *b);
void jb_obj_close(jbuf *b);
void jb_arr_open(jbuf *b, const char *key);
void jb_arr_close(jbuf *b);
void jb_key(jbuf *b, const char *key);           /* emits "key": (comma handled) */
void jb_str(jbuf *b, const char *key, const char *val);  /* key may be NULL inside arrays */
void jb_num(jbuf *b, const char *key, double val);
void jb_int(jbuf *b, const char *key, long val);
void jb_bool(jbuf *b, const char *key, int val);
void jb_null(jbuf *b, const char *key);
void jb_sub_open(jbuf *b, const char *key);      /* nested object under key (or array element) */
void jb_value(jbuf *b, const char *key, const jval *v); /* copy a parsed value */

#endif
