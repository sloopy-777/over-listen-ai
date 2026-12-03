/* Control API: newline-delimited JSON over a UNIX stream socket.
 * Every edit of the node list goes through here; the GUI is just another
 * client. See api.md for the schema. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "node.h"

#define MAX_CLIENTS 32
#define MAX_LINE (4 << 20)
#define MAX_NODES 256

typedef struct client {
    int fd;
    char *buf;
    size_t len, cap;
    int subscribed;
} client;

static int listen_fd = -1;
static client clients[MAX_CLIENTS];
static int poll_slot[MAX_CLIENTS];
static int n_poll_slots;

/* ------------------------------------------------------------------ */
/* serialisation                                                       */
/* ------------------------------------------------------------------ */

static const char *state_name(enum node_state s)
{
    switch (s) {
    case NS_OFF: return "off";
    case NS_PENDING: return "pending";
    case NS_ACTIVE: return "active";
    case NS_INERT: return "inert";
    }
    return "?";
}

static void node_props_json(jbuf *b, const node *n, int with_id)
{
    if (with_id) jb_int(b, "id", n->id);
    jb_str(b, "type", type_name(n->type));
    jb_str(b, "name", n->name);
    jb_str(b, "target", n->target);
    jb_int(b, "z", n->z);
    jb_num(b, "opacity", round(n->opacity * 1000) / 1000);
    jb_bool(b, "enabled", n->enabled);
    if (n->has_x) jb_int(b, "x", n->x); else jb_null(b, "x");
    if (n->has_y) jb_int(b, "y", n->y); else jb_null(b, "y");
    jb_int(b, "w", n->w);
    jb_int(b, "h", n->h);
    if (*n->color || with_id) jb_str(b, "color", n->color);
    if (*n->background || with_id) jb_str(b, "background", n->background);
    if (*n->font || with_id) jb_str(b, "font", n->font);
}

static void node_json(jbuf *b, const node *n)
{
    jb_obj_open(b);
    node_props_json(b, n, 1);
    jb_str(b, "state", state_name(n->state));
    jb_str(b, "reason", n->reason);
    jb_sub_open(b, "source");
    jb_int(b, "w", n->sw);
    jb_int(b, "h", n->sh);
    jb_int(b, "x", n->sx);
    jb_int(b, "y", n->sy);
    jb_bool(b, "ready", n->ready);
    jb_obj_close(b);
    jb_obj_close(b);
}

/* ------------------------------------------------------------------ */
/* property application: validate everything, then commit              */
/* ------------------------------------------------------------------ */

enum { CH_REOPEN = 1, CH_RETUNE = 2, CH_ENABLE = 4, CH_Z = 8, CH_PAINT = 16 };

static const char *runtime_keys[] = { "id", "state", "reason", "source", NULL };

static int is_runtime_key(const char *k)
{
    for (int i = 0; runtime_keys[i]; i++)
        if (!strcmp(k, runtime_keys[i])) return 1;
    return 0;
}

static int want_string(const jval *v, const char *key, char **dst, char *err, size_t el)
{
    if (v->type == J_NULL) { free(*dst); *dst = strdup(""); return 0; }
    if (v->type != J_STR) { snprintf(err, el, "\"%s\" must be a string", key); return -1; }
    free(*dst);
    *dst = strdup(v->str);
    return 0;
}

/* Numbers may arrive as JSON numbers or as numeric strings; the API does
 * the conversion so clients never have to. */
static int want_number(const jval *v, const char *key, double *out, int *is_null, char *err, size_t el)
{
    *is_null = 0;
    if (v->type == J_NULL || (v->type == J_STR && !*v->str)) { *is_null = 1; return 0; }
    if (v->type == J_NUM) { *out = v->num; return 0; }
    if (v->type == J_STR) {
        char *end;
        double d = strtod(v->str, &end);
        while (*end == ' ') end++;
        if (end != v->str && !*end && isfinite(d)) { *out = d; return 0; }
    }
    snprintf(err, el, "\"%s\" must be a number", key);
    return -1;
}

static int want_bool(const jval *v, const char *key, int *out, char *err, size_t el)
{
    if (v->type == J_BOOL || v->type == J_NUM) { *out = v->num != 0; return 0; }
    if (v->type == J_STR) {
        if (!strcmp(v->str, "true") || !strcmp(v->str, "1")) { *out = 1; return 0; }
        if (!strcmp(v->str, "false") || !strcmp(v->str, "0")) { *out = 0; return 0; }
    }
    snprintf(err, el, "\"%s\" must be a boolean", key);
    return -1;
}

static void copy_props(node *dst, const node *src)
{
    *dst = *src;
    dst->name = strdup(src->name);
    dst->target = strdup(src->target);
    dst->color = strdup(src->color);
    dst->background = strdup(src->background);
    dst->font = strdup(src->font);
}

/* Applies props to a scratch copy of n; on success commits into n and
 * returns change flags, on failure leaves n untouched and returns -1. */
static int apply_props(node *n, const jval *props, int allow_runtime_keys, char *err, size_t el)
{
    node t;
    int changes = 0;
    if (!props || props->type != J_OBJ) { snprintf(err, el, "properties must be an object"); return -1; }
    copy_props(&t, n);

    for (const jval *v = props->child; v; v = v->next) {
        const char *k = v->key;
        double d;
        int isnull, bval;
        if (!strcmp(k, "type")) {
            int ty = v->type == J_STR ? parse_type(v->str) : -1;
            if (ty < 0) { snprintf(err, el, "unknown type \"%s\"", v->type == J_STR ? v->str : "?"); goto fail; }
            if ((int)t.type != ty) changes |= CH_REOPEN;
            t.type = (enum node_type)ty;
        } else if (!strcmp(k, "name")) {
            if (want_string(v, k, &t.name, err, el)) goto fail;
        } else if (!strcmp(k, "target") || !strcmp(k, "color") || !strcmp(k, "background") || !strcmp(k, "font")) {
            char **dst = !strcmp(k, "target") ? &t.target : !strcmp(k, "color") ? &t.color
                       : !strcmp(k, "background") ? &t.background : &t.font;
            if (want_string(v, k, dst, err, el)) goto fail;
            if (!strcmp(k, "color") || !strcmp(k, "background")) {
                XRenderColor col;
                if (**dst && parse_color(*dst, &col)) { snprintf(err, el, "\"%s\" must be #rgb, #rrggbb or #rrggbbaa", k); goto fail; }
            }
            changes |= CH_REOPEN;
        } else if (!strcmp(k, "opacity")) {
            if (want_number(v, k, &d, &isnull, err, el)) goto fail;
            if (isnull || d < 0 || d > 1) { snprintf(err, el, "\"opacity\" must be between 0 and 1"); goto fail; }
            t.opacity = d;
            changes |= CH_RETUNE | CH_PAINT;
        } else if (!strcmp(k, "enabled")) {
            if (want_bool(v, k, &bval, err, el)) goto fail;
            if (bval != t.enabled) changes |= CH_ENABLE;
            t.enabled = bval;
        } else if (!strcmp(k, "z")) {
            if (want_number(v, k, &d, &isnull, err, el)) goto fail;
            if (isnull || d != floor(d)) { snprintf(err, el, "\"z\" must be an integer"); goto fail; }
            t.z = (int)d;
            changes |= CH_Z;
        } else if (!strcmp(k, "x") || !strcmp(k, "y")) {
            if (want_number(v, k, &d, &isnull, err, el)) goto fail;
            if (!isnull && (d != floor(d) || fabs(d) > 32767)) { snprintf(err, el, "\"%s\" must be an integer or null", k); goto fail; }
            if (k[0] == 'x') { t.has_x = !isnull; t.x = isnull ? 0 : (int)d; }
            else { t.has_y = !isnull; t.y = isnull ? 0 : (int)d; }
            changes |= CH_PAINT;
        } else if (!strcmp(k, "w") || !strcmp(k, "h")) {
            if (want_number(v, k, &d, &isnull, err, el)) goto fail;
            if (isnull) d = 0;
            if (d != floor(d) || d < 0 || d > 16384) { snprintf(err, el, "\"%s\" must be an integer 0..16384", k); goto fail; }
            if (k[0] == 'w') t.w = (int)d; else t.h = (int)d;
            changes |= CH_PAINT;
            /* these types generate their content at that size */
            if (t.type == NT_PATTERN || t.type == NT_TEXT || t.type == NT_WEB || t.type == NT_VIDEO) changes |= CH_REOPEN;
        } else if (allow_runtime_keys && is_runtime_key(k)) {
            continue;
        } else {
            snprintf(err, el, "unknown property \"%s\"", k);
            goto fail;
        }
    }
    /* commit: keep runtime fields of n, take properties from t */
    node_free_props(n);
    n->type = t.type;
    n->name = t.name; n->target = t.target;
    n->color = t.color; n->background = t.background; n->font = t.font;
    n->z = t.z; n->opacity = t.opacity; n->enabled = t.enabled;
    n->has_x = t.has_x; n->x = t.x; n->has_y = t.has_y; n->y = t.y;
    n->w = t.w; n->h = t.h;
    return changes;
fail:
    node_free_props(&t);
    return -1;
}

/* ------------------------------------------------------------------ */
/* node list operations                                                */
/* ------------------------------------------------------------------ */

static int list_append(comp *c, node *n)
{
    if (c->n_nodes >= MAX_NODES) return -1;
    if (c->n_nodes == c->cap_nodes) {
        int cap = c->cap_nodes ? c->cap_nodes * 2 : 16;
        node **nn = realloc(c->nodes, (size_t)cap * sizeof *nn);
        if (!nn) return -1;
        c->nodes = nn;
        c->cap_nodes = cap;
    }
    c->nodes[c->n_nodes++] = n;
    return 0;
}

/* Place n at stacking index z (0 = bottom), shifting the others. */
static void place_at(comp *c, node *n, int z)
{
    if (z < 0) z = 0;
    nodes_sort(c);
    int k = 0;
    for (int i = 0; i < c->n_nodes; i++) {
        if (c->nodes[i] == n) continue;
        if (k == z) k++;
        c->nodes[i]->z = k++;
    }
    n->z = z > k ? k : z;
    nodes_renumber(c);
}

static void node_destroy(comp *c, node *n)
{
    node_close(c, n);
    for (int i = 0; i < c->n_nodes; i++)
        if (c->nodes[i] == n) {
            memmove(c->nodes + i, c->nodes + i + 1, (size_t)(c->n_nodes - i - 1) * sizeof *c->nodes);
            c->n_nodes--;
            break;
        }
    node_free_props(n);
    free(n);
    nodes_renumber(c);
    comp_changed(c);
}

static void apply_changes(comp *c, node *n, int ch)
{
    if (ch & CH_Z) place_at(c, n, n->z);
    if (ch & (CH_REOPEN | CH_ENABLE)) {
        node_close(c, n);
        node_open(c, n);
        sources_update_watch_all(c);
    } else if ((ch & CH_RETUNE) && n->enabled && source_table[n->type]->retune) {
        source_table[n->type]->retune(c, n);
    }
    comp_changed(c);
}

static void clear_all(comp *c)
{
    while (c->n_nodes) node_destroy(c, c->nodes[c->n_nodes - 1]);
}

/* ------------------------------------------------------------------ */
/* profiles                                                            */
/* ------------------------------------------------------------------ */

static char *read_file(const char *path, char *err, size_t el)
{
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, el, "%s", strerror(errno)); return NULL; }
    size_t cap = 65536, len = 0;
    char *buf = malloc(cap);
    size_t r;
    while (buf && (r = fread(buf + len, 1, cap - len - 1, f)) > 0) {
        len += r;
        if (len + 1 >= cap) {
            if (cap >= MAX_LINE) { free(buf); buf = NULL; snprintf(err, el, "file too large"); break; }
            char *nb = realloc(buf, cap *= 2);
            if (!nb) { free(buf); buf = NULL; break; }
            buf = nb;
        }
    }
    fclose(f);
    if (buf) buf[len] = 0;
    else if (!*err) snprintf(err, el, "out of memory");
    return buf;
}

static int load_profile_value(comp *c, const jval *prof, char *err, size_t el)
{
    const jval *arr = json_get(prof, "nodes");
    if (!prof || prof->type != J_OBJ || !arr || arr->type != J_ARR) {
        snprintf(err, el, "profile must be an object with a \"nodes\" array");
        return -1;
    }
    int count = json_len(arr);
    if (count > MAX_NODES) { snprintf(err, el, "too many nodes"); return -1; }
    node **tmp = calloc((size_t)count + 1, sizeof *tmp);
    int i = 0;
    /* validate every node before touching the live list */
    for (const jval *v = arr->child; v; v = v->next, i++) {
        node *n = node_new(c);
        tmp[i] = n;
        n->z = i;
        char e2[200];
        if (!json_get(v, "type")) { snprintf(err, el, "node %d: missing \"type\"", i); goto fail; }
        if (apply_props(n, v, 1, e2, sizeof e2) < 0) { snprintf(err, el, "node %d: %s", i, e2); goto fail; }
    }
    clear_all(c);
    for (i = 0; i < count; i++) list_append(c, tmp[i]);
    nodes_renumber(c);
    for (i = 0; i < count; i++) node_open(c, tmp[i]);
    sources_update_watch_all(c);
    free(tmp);
    comp_changed(c);
    return 0;
fail:
    for (int k = 0; k < count; k++)
        if (tmp[k]) { node_free_props(tmp[k]); free(tmp[k]); }
    free(tmp);
    return -1;
}

int profile_load(comp *c, const char *path, char *err, size_t el)
{
    char perr[200] = "";
    err[0] = 0;
    char *text = read_file(path, err, el);
    if (!text) return -1;
    jval *v = json_parse(text, perr, sizeof perr);
    free(text);
    if (!v) { snprintf(err, el, "invalid JSON: %s", perr); return -1; }
    int r = load_profile_value(c, v, err, el);
    json_free(v);
    return r;
}

static void profile_json(comp *c, jbuf *b)
{
    jb_obj_open(b);
    jb_int(b, "version", 1);
    jb_arr_open(b, "nodes");
    for (int i = 0; i < c->n_nodes; i++) {
        jb_obj_open(b);
        node_props_json(b, c->nodes[i], 0);
        jb_obj_close(b);
    }
    jb_arr_close(b);
    jb_obj_close(b);
}

int profile_save(comp *c, const char *path, char *err, size_t el)
{
    char tmp[4200];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) { snprintf(err, el, "%s: %s", tmp, strerror(errno)); return -1; }
    /* one node per line keeps profiles diff-friendly */
    fputs("{\"version\":1,\"nodes\":[\n", f);
    for (int i = 0; i < c->n_nodes; i++) {
        jbuf b;
        jb_init(&b);
        jb_obj_open(&b);
        node_props_json(&b, c->nodes[i], 0);
        jb_obj_close(&b);
        fprintf(f, "  %s%s\n", b.p, i + 1 < c->n_nodes ? "," : "");
        jb_free(&b);
    }
    fputs("]}\n", f);
    if (fclose(f)) { snprintf(err, el, "%s: %s", tmp, strerror(errno)); unlink(tmp); return -1; }
    if (rename(tmp, path)) { snprintf(err, el, "%s: %s", path, strerror(errno)); unlink(tmp); return -1; }
    return 0;
}

/* ------------------------------------------------------------------ */
/* request dispatch                                                    */
/* ------------------------------------------------------------------ */

static void send_all(client *cl, const char *p, size_t len)
{
    while (len && cl->fd >= 0) {
        ssize_t w = send(cl->fd, p, len, MSG_NOSIGNAL);
        if (w > 0) { p += w; len -= (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && errno == EAGAIN) {
            struct pollfd pf = { cl->fd, POLLOUT, 0 };
            if (poll(&pf, 1, 1000) > 0) continue;
        }
        /* client gone or not reading: drop it */
        close(cl->fd);
        cl->fd = -1;
    }
}

static void client_drop(client *cl)
{
    if (cl->fd >= 0) close(cl->fd);
    free(cl->buf);
    memset(cl, 0, sizeof *cl);
    cl->fd = -1;
}

static node *want_node(comp *c, const jval *req, char *err, size_t el)
{
    const jval *idv = json_get(req, "id");
    if (!idv || idv->type != J_NUM) { snprintf(err, el, "\"id\" (number) required"); return NULL; }
    node *n = node_find(c, (int)idv->num);
    if (!n) snprintf(err, el, "no node with id %d", (int)idv->num);
    return n;
}

static void op_types(jbuf *b)
{
    jb_arr_open(b, "types");
    for (int t = 0; t < NT_COUNT; t++) {
        const struct source_ops *o = source_table[t];
        jb_obj_open(b);
        jb_str(b, "type", o->name);
        jb_str(b, "hint", o->hint);
        jb_arr_open(b, "props");
        char tmp[256];
        snprintf(tmp, sizeof tmp, "%s", o->props);
        for (char *p = strtok(tmp, ","); p; p = strtok(NULL, ",")) jb_str(b, NULL, p);
        jb_arr_close(b);
        jb_obj_close(b);
    }
    jb_arr_close(b);
}

static int dispatch(comp *c, client *cl, const jval *req, jbuf *b, char *err, size_t el)
{
    const char *op = json_str(req, "op", NULL);
    if (!op) { snprintf(err, el, "\"op\" required"); return -1; }

    if (!strcmp(op, "ping")) {
        jb_str(b, "spec_version", SPEC_VERSION);
        return 0;
    }

    if (!strcmp(op, "list")) {
        jb_arr_open(b, "nodes");
        for (int i = 0; i < c->n_nodes; i++) node_json(b, c->nodes[i]);
        jb_arr_close(b);
        jb_int(b, "serial", (long)c->serial);
        return 0;
    }
    if (!strcmp(op, "get")) {
        node *n = want_node(c, req, err, el);
        if (!n) return -1;
        jb_key(b, "node");
        node_json(b, n);
        return 0;
    }
    if (!strcmp(op, "add")) {
        const jval *props = json_get(req, "node");
        if (!props || props->type != J_OBJ) { snprintf(err, el, "\"node\" (object) required"); return -1; }
        if (!json_get(props, "type")) { snprintf(err, el, "node \"type\" required"); return -1; }
        if (c->n_nodes >= MAX_NODES) { snprintf(err, el, "node limit (%d) reached", MAX_NODES); return -1; }
        node *n = node_new(c);
        n->z = c->n_nodes; /* top unless told otherwise */
        int ch = apply_props(n, props, 0, err, el);
        if (ch < 0) { node_free_props(n); free(n); c->next_id--; return -1; }
        list_append(c, n);
        place_at(c, n, n->z);
        node_open(c, n);
        if (n->type == NT_REGION) sources_update_watch_all(c);
        comp_changed(c);
        jb_int(b, "id", n->id);
        jb_key(b, "node");
        node_json(b, n);
        return 0;
    }
    if (!strcmp(op, "remove")) {
        node *n = want_node(c, req, err, el);
        if (!n) return -1;
        int was_region = n->type == NT_REGION;
        node_destroy(c, n);
        if (was_region) sources_update_watch_all(c);
        return 0;
    }
    if (!strcmp(op, "enable") || !strcmp(op, "disable")) {
        node *n = want_node(c, req, err, el);
        if (!n) return -1;
        int en = op[0] == 'e';
        if (n->enabled != en) {
            n->enabled = en;
            apply_changes(c, n, CH_ENABLE);
        }
        jb_key(b, "node");
        node_json(b, n);
        return 0;
    }
    if (!strcmp(op, "set")) {
        node *n = want_node(c, req, err, el);
        if (!n) return -1;
        int ch = apply_props(n, json_get(req, "props"), 0, err, el);
        if (ch < 0) return -1;
        apply_changes(c, n, ch);
        jb_key(b, "node");
        node_json(b, n);
        return 0;
    }
    if (!strcmp(op, "reorder")) {
        const jval *order = json_get(req, "order");
        if (!order || order->type != J_ARR) { snprintf(err, el, "\"order\" (array of ids, bottom first) required"); return -1; }
        if (json_len(order) != c->n_nodes) { snprintf(err, el, "\"order\" must list all %d node ids", c->n_nodes); return -1; }
        node **seen = calloc((size_t)c->n_nodes + 1, sizeof *seen);
        int k = 0;
        for (const jval *v = order->child; v; v = v->next, k++) {
            node *n = v->type == J_NUM ? node_find(c, (int)v->num) : NULL;
            int dup = 0;
            for (int j = 0; j < k && n; j++) dup |= seen[j] == n;
            if (!n || dup) { free(seen); snprintf(err, el, "\"order\" entry %d is not a distinct node id", k); return -1; }
            seen[k] = n;
        }
        for (k = 0; k < c->n_nodes; k++) seen[k]->z = k;
        free(seen);
        nodes_renumber(c);
        comp_changed(c);
        return 0;
    }
    if (!strcmp(op, "move")) {
        node *n = want_node(c, req, err, el);
        if (!n) return -1;
        double z = json_num(req, "z", NAN);
        if (isnan(z)) { snprintf(err, el, "\"z\" (target index) required"); return -1; }
        place_at(c, n, (int)z);
        comp_changed(c);
        jb_key(b, "node");
        node_json(b, n);
        return 0;
    }
    if (!strcmp(op, "clear")) {
        clear_all(c);
        sources_update_watch_all(c);
        return 0;
    }
    if (!strcmp(op, "save")) {
        const char *path = json_str(req, "path", NULL);
        if (!path) { jb_key(b, "profile"); profile_json(c, b); return 0; }
        return profile_save(c, path, err, el);
    }
    if (!strcmp(op, "load")) {
        const char *path = json_str(req, "path", NULL);
        const jval *inline_prof = json_get(req, "profile");
        if (path) return profile_load(c, path, err, el);
        if (inline_prof) return load_profile_value(c, inline_prof, err, el);
        snprintf(err, el, "\"path\" or \"profile\" required");
        return -1;
    }
    if (!strcmp(op, "windows")) {
        jb_arr_open(b, "windows");
        sources_list_windows(c, b);
        jb_arr_close(b);
        return 0;
    }
    if (!strcmp(op, "types")) {
        op_types(b);
        return 0;
    }
    if (!strcmp(op, "targets")) {
        int t = parse_type(json_str(req, "type", ""));
        if (t < 0) { snprintf(err, el, "\"type\" must be one of the node types"); return -1; }
        jb_str(b, "hint", source_table[t]->hint);
        jb_arr_open(b, "targets");
        if (source_table[t]->targets) source_table[t]->targets(c, b);
        jb_arr_close(b);
        return 0;
    }
    if (!strcmp(op, "status")) {
        int counts[4] = { 0 };
        for (int i = 0; i < c->n_nodes; i++) counts[c->nodes[i]->state]++;
        jb_str(b, "spec_version", SPEC_VERSION);
        jb_str(b, "display", c->display_name);
        jb_int(b, "width", c->rw);
        jb_int(b, "height", c->rh);
        jb_int(b, "depth", c->depth);
        jb_str(b, "audio_sink", c->sink_name);
        jb_int(b, "nodes", c->n_nodes);
        jb_int(b, "active", counts[NS_ACTIVE]);
        jb_int(b, "pending", counts[NS_PENDING]);
        jb_int(b, "inert", counts[NS_INERT]);
        jb_int(b, "frames", (long)c->frames);
        jb_num(b, "last_composite_ms", round(c->last_paint_ms * 1000) / 1000);
        jb_int(b, "serial", (long)c->serial);
        return 0;
    }
    if (!strcmp(op, "subscribe")) {
        cl->subscribed = 1;
        jb_int(b, "serial", (long)c->serial);
        return 0;
    }
    snprintf(err, el, "unknown op \"%s\"", op);
    return -1;
}

static void handle_line(comp *c, client *cl, const char *line)
{
    char err[300] = "";
    jbuf b;
    jb_init(&b);
    jb_obj_open(&b);
    jval *req = json_parse(line, err, sizeof err);
    if (req && req->type != J_OBJ) { snprintf(err, sizeof err, "request must be a JSON object"); json_free(req); req = NULL; }
    if (req) {
        const jval *seq = json_get(req, "seq");
        if (seq) jb_value(&b, "seq", seq);
        jbuf body;
        jb_init(&body);
        body.need_comma = 1; /* body is spliced after "ok" */
        int r = dispatch(c, cl, req, &body, err, sizeof err);
        jb_bool(&b, "ok", r == 0);
        if (r == 0) { if (body.p) jb_raw(&b, body.p); }
        else jb_str(&b, "error", err);
        jb_free(&body);
        json_free(req);
    } else {
        jb_bool(&b, "ok", 0);
        jb_str(&b, "error", *err ? err : "invalid request");
    }
    jb_obj_close(&b);
    jb_raw(&b, "\n");
    send_all(cl, b.p, b.len);
    jb_free(&b);
}

/* ------------------------------------------------------------------ */
/* socket plumbing                                                     */
/* ------------------------------------------------------------------ */

int api_init(comp *c)
{
    struct sockaddr_un sa;
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;
    if (strlen(c->socket_path) >= sizeof sa.sun_path) {
        fprintf(stderr, "backend: socket path too long\n");
        return -1;
    }
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, c->socket_path);

    /* refuse to steal a live socket; remove a stale one */
    int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (probe >= 0 && connect(probe, (struct sockaddr *)&sa, sizeof sa) == 0) {
        fprintf(stderr, "backend: %s is in use by another instance\n", c->socket_path);
        close(probe);
        return -1;
    }
    if (probe >= 0) close(probe);
    unlink(c->socket_path);

    listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listen_fd < 0) { perror("socket"); return -1; }
    mode_t old = umask(077);
    int r = bind(listen_fd, (struct sockaddr *)&sa, sizeof sa);
    umask(old);
    if (r == 0) chmod(c->socket_path, 0600);   /* A1: owner read/write only */
    if (r < 0 || listen(listen_fd, 8) < 0) {
        fprintf(stderr, "backend: %s: %s\n", c->socket_path, strerror(errno));
        return -1;
    }
    return 0;
}

void api_shutdown(comp *c)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0) client_drop(&clients[i]);
    if (listen_fd >= 0) close(listen_fd);
    unlink(c->socket_path);
}

int api_fill_pollfds(comp *c, struct pollfd *fds, int max)
{
    (void)c;
    int n = 0;
    n_poll_slots = 0;
    if (max < 1) return 0;
    fds[n].fd = listen_fd;
    fds[n].events = POLLIN;
    fds[n++].revents = 0;
    for (int i = 0; i < MAX_CLIENTS && n < max; i++) {
        if (clients[i].fd < 0) continue;
        fds[n].fd = clients[i].fd;
        fds[n].events = POLLIN;
        fds[n++].revents = 0;
        poll_slot[n_poll_slots++] = i;
    }
    return n;
}

static void client_read(comp *c, client *cl)
{
    for (;;) {
        if (cl->cap - cl->len < 4096) {
            size_t cap = cl->cap ? cl->cap * 2 : 8192;
            if (cap > MAX_LINE + 8192) { client_drop(cl); return; }
            char *nb = realloc(cl->buf, cap);
            if (!nb) { client_drop(cl); return; }
            cl->buf = nb;
            cl->cap = cap;
        }
        ssize_t r = recv(cl->fd, cl->buf + cl->len, cl->cap - cl->len - 1, 0);
        if (r == 0) { client_drop(cl); return; }
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) break;
            client_drop(cl);
            return;
        }
        cl->len += (size_t)r;
        cl->buf[cl->len] = 0;
        char *start = cl->buf, *nl;
        while (cl->fd >= 0 && (nl = memchr(start, '\n', cl->len - (size_t)(start - cl->buf)))) {
            *nl = 0;
            if (nl > start && nl[-1] == '\r') nl[-1] = 0;
            if (*start) handle_line(c, cl, start);
            start = nl + 1;
        }
        if (cl->fd < 0) { client_drop(cl); return; }
        size_t rest = cl->len - (size_t)(start - cl->buf);
        memmove(cl->buf, start, rest);
        cl->len = rest;
        if (cl->len > MAX_LINE) { client_drop(cl); return; }
    }
}

void api_handle_pollfds(comp *c, struct pollfd *fds, int n)
{
    if (n < 1) return;
    for (int i = 1; i < n && i - 1 < n_poll_slots; i++) {
        client *cl = &clients[poll_slot[i - 1]];
        if (!fds[i].revents || cl->fd != fds[i].fd) continue;
        client_read(c, cl);
    }
    if (fds[0].revents & POLLIN) {
        for (;;) {
            int fd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) break;
            int slot = -1;
            for (int i = 0; i < MAX_CLIENTS; i++)
                if (clients[i].fd < 0) { slot = i; break; }
            if (slot < 0) {
                const char *msg = "{\"ok\":false,\"error\":\"too many clients\"}\n";
                if (send(fd, msg, strlen(msg), MSG_NOSIGNAL) < 0) { /* closing anyway */ }
                close(fd);
                continue;
            }
            memset(&clients[slot], 0, sizeof clients[slot]);
            clients[slot].fd = fd;
        }
    }
}

void api_notify(comp *c)
{
    char msg[96];
    int len = snprintf(msg, sizeof msg, "{\"event\":\"changed\",\"serial\":%lu}\n", c->serial);
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && clients[i].subscribed) {
            send_all(&clients[i], msg, (size_t)len);
            if (clients[i].fd < 0) client_drop(&clients[i]);
        }
    c->notified = c->serial;
}
