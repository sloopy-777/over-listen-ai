/* Node sources. Each one turns its target into a Render Picture that the
 * composite samples (audio nodes have no picture; they feed the sink).
 *
 * Window-backed sources (window, web) read the window's redirected pixmap
 * obtained with XCompositeNameWindowPixmap. Only windows bound to a node are
 * redirected; every other window stays unredirected beneath the overlay,
 * which covers it completely, so it never reaches the framebuffer and the
 * server allocates no off-screen storage for it. The pixmap is re-named after
 * every resize because the server allocates a new one; Damage on the window
 * signals new content. Before a pixmap is used its width, height and depth
 * are checked against the window and its visual must have a Render format;
 * a mismatch makes the node inert instead of feeding a bad frame.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/Xft/Xft.h>
#include <X11/extensions/Xcomposite.h>
#include <linux/videodev2.h>

#ifdef HAVE_PNG
#include <png.h>
#endif

#include "node.h"

#define MAX_DIM 16384

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static const char *type_names[NT_COUNT] = {
    "window", "region", "pattern", "image", "text", "web", "video", "audio"
};

const char *type_name(int t) { return t >= 0 && t < NT_COUNT ? type_names[t] : "?"; }

int parse_type(const char *s)
{
    for (int i = 0; s && i < NT_COUNT; i++)
        if (!strcmp(s, type_names[i])) return i;
    return -1;
}

/* "#rgb", "#rrggbb" or "#rrggbbaa" -> straight (non-premultiplied) color. */
int parse_color(const char *s, XRenderColor *out)
{
    unsigned v[4] = { 0, 0, 0, 255 };
    size_t n;
    if (!s || *s != '#') return -1;
    s++;
    n = strlen(s);
    for (size_t i = 0; i < n; i++)
        if (!isxdigit((unsigned char)s[i])) return -1;
    if (n == 3) {
        for (int i = 0; i < 3; i++) {
            unsigned d;
            sscanf((char[]){ s[i], 0 }, "%x", &d);
            v[i] = d * 17;
        }
    } else if (n == 6 || n == 8) {
        for (size_t i = 0; i < n / 2; i++) sscanf((char[]){ s[2 * i], s[2 * i + 1], 0 }, "%x", &v[i]);
    } else {
        return -1;
    }
    out->red = (unsigned short)(v[0] * 257);
    out->green = (unsigned short)(v[1] * 257);
    out->blue = (unsigned short)(v[2] * 257);
    out->alpha = (unsigned short)(v[3] * 257);
    return 0;
}

/* Render colors in fill requests are premultiplied by alpha. */
static XRenderColor premul(XRenderColor c)
{
    c.red = (unsigned short)((unsigned)c.red * c.alpha / 0xffff);
    c.green = (unsigned short)((unsigned)c.green * c.alpha / 0xffff);
    c.blue = (unsigned short)((unsigned)c.blue * c.alpha / 0xffff);
    return c;
}

static XRenderColor color_or(const char *s, const char *def)
{
    XRenderColor col;
    if (parse_color(s, &col)) parse_color(def, &col);
    return col;
}

/* Run a helper command, capture stdout+stderr. Returns exit status or -1. */
static int run_cmd(char *const argv[], char *out, size_t outlen)
{
    int p[2];
    if (out && outlen) out[0] = 0;
    if (pipe2(p, O_CLOEXEC) < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (pid == 0) {
        dup2(p[1], 1);
        dup2(p[1], 2);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) dup2(devnull, 0);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(p[1]);
    size_t len = 0;
    char tmp[4096];
    ssize_t r;
    while ((r = read(p[0], tmp, sizeof tmp)) > 0 || (r < 0 && errno == EINTR)) {
        if (r <= 0) continue;
        if (out && len + 1 < outlen) {
            size_t k = (size_t)r < outlen - 1 - len ? (size_t)r : outlen - 1 - len;
            memcpy(out + len, tmp, k);
            len += k;
            out[len] = 0;
        }
    }
    close(p[0]);
    int st;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR) return -1;
    if (out) { /* trim trailing newline */
        while (len && (out[len - 1] == '\n' || out[len - 1] == '\r')) out[--len] = 0;
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* An ARGB32 pixmap + picture pair owned by a node. */
typedef struct surface {
    Pixmap pix;
    Picture pict;
    GC gc;
    int w, h;
} surface;

static int surface_make(comp *c, surface *s, int w, int h)
{
    memset(s, 0, sizeof *s);
    if (w <= 0 || h <= 0 || w > MAX_DIM || h > MAX_DIM || !c->argb_fmt) return -1;
    s->pix = XCreatePixmap(c->dpy, c->root, (unsigned)w, (unsigned)h, 32);
    s->pict = XRenderCreatePicture(c->dpy, s->pix, c->argb_fmt, 0, NULL);
    s->gc = XCreateGC(c->dpy, s->pix, 0, NULL);
    s->w = w;
    s->h = h;
    XRenderColor clear = { 0, 0, 0, 0 };
    XRenderFillRectangle(c->dpy, PictOpSrc, s->pict, &clear, 0, 0, (unsigned)w, (unsigned)h);
    return 0;
}

static void surface_free(comp *c, surface *s)
{
    if (s->pict) XRenderFreePicture(c->dpy, s->pict);
    if (s->gc) XFreeGC(c->dpy, s->gc);
    if (s->pix) XFreePixmap(c->dpy, s->pix);
    memset(s, 0, sizeof *s);
}

/* Upload premultiplied ARGB32 (native endian 0xAARRGGBB) pixels. */
static void surface_put(comp *c, surface *s, uint32_t *px, int w, int h)
{
    XImage *img = XCreateImage(c->dpy, c->argb_visual ? c->argb_visual : c->visual, 32, ZPixmap, 0,
                               (char *)px, (unsigned)w, (unsigned)h, 32, w * 4);
    if (!img) return;
    /* px is in client byte order; Xlib swaps if the server differs. */
    img->byte_order = (*(uint16_t *)"\1\0" == 1) ? LSBFirst : MSBFirst;
    XPutImage(c->dpy, s->pix, s->gc, img, 0, 0, 0, 0, (unsigned)w, (unsigned)h);
    img->data = NULL;
    XDestroyImage(img);
}

static void attach_surface(node *n, surface *s, int x, int y)
{
    n->pict = s->pict;
    n->sw = s->w;
    n->sh = s->h;
    n->sx = x;
    n->sy = y;
    n->ready = 1;
}

/* ------------------------------------------------------------------ */
/* window-backed sources                                               */
/* ------------------------------------------------------------------ */

typedef struct winsrc {
    Window want;          /* explicit XID target, 0 = match by class */
    char *klass;          /* WM_CLASS instance or class to match */
    Window win;           /* top-level currently bound */
    Damage damage;
    Pixmap pixmap;
    Picture pict;
    int w, h, bw;         /* last validated geometry (outer size w,h) */
    int redirected;       /* holds a reference in the redirect table */
} winsrc;

/* Per-window redirection, reference counted: several nodes may show the
 * same window, and region nodes may redirect everything meanwhile. */
struct redir { Window win; int refs; struct redir *next; };
static struct redir *redirs;

static int redirect_ref(comp *c, Window w)
{
    for (struct redir *r = redirs; r; r = r->next)
        if (r->win == w) { r->refs++; return 0; }
    trap_errors(c);
    XCompositeRedirectWindow(c->dpy, w, CompositeRedirectManual);
    int err = untrap_errors(c);
    if (err) return -1;   /* BadAccess: another client composites it */
    struct redir *r = calloc(1, sizeof *r);
    r->win = w;
    r->refs = 1;
    r->next = redirs;
    redirs = r;
    return 0;
}

static void redirect_unref(comp *c, Window w, int gone)
{
    for (struct redir **pp = &redirs; *pp; pp = &(*pp)->next) {
        struct redir *r = *pp;
        if (r->win != w) continue;
        if (--r->refs > 0) return;
        *pp = r->next;
        free(r);
        if (!gone) {
            trap_errors(c);
            XCompositeUnredirectWindow(c->dpy, w, CompositeRedirectManual);
            untrap_errors(c);
        }
        return;
    }
}

/* web nodes embed a winsrc as their first member */
typedef struct websrc {
    winsrc ws;
    pid_t pid;
    char klass[96];
} websrc;

static winsrc *ws_of(node *n)
{
    if (!n->priv) return NULL;
    if (n->type == NT_WINDOW || n->type == NT_WEB) return (winsrc *)n->priv;
    return NULL;
}

/* Climb to the child of root that contains w. */
static Window toplevel_of(comp *c, Window w)
{
    for (int guard = 0; guard < 64 && w; guard++) {
        Window root, parent, *kids = NULL;
        unsigned nk;
        if (!XQueryTree(c->dpy, w, &root, &parent, &kids, &nk)) return 0;
        if (kids) XFree(kids);
        if (parent == root || parent == 0) return w;
        w = parent;
    }
    return 0;
}

static int class_matches_one(comp *c, Window w, const char *klass)
{
    XClassHint h = { 0, 0 };
    int m = 0;
    if (XGetClassHint(c->dpy, w, &h)) {
        m = (h.res_name && !strcmp(h.res_name, klass)) || (h.res_class && !strcmp(h.res_class, klass));
        if (h.res_name) XFree(h.res_name);
        if (h.res_class) XFree(h.res_class);
    }
    return m;
}

/* Top-levels can be frames around the client; look one level down too. */
static int class_matches(comp *c, Window w, const char *klass)
{
    if (class_matches_one(c, w, klass)) return 1;
    Window root, parent, *kids = NULL;
    unsigned nk = 0;
    int m = 0;
    if (XQueryTree(c->dpy, w, &root, &parent, &kids, &nk))
        for (unsigned i = 0; i < nk && !m; i++) m = class_matches_one(c, kids[i], klass);
    if (kids) XFree(kids);
    return m;
}

static void ws_release_pixmap(comp *c, node *n, winsrc *ws)
{
    if (ws->pict) XRenderFreePicture(c->dpy, ws->pict);
    if (ws->pixmap) XFreePixmap(c->dpy, ws->pixmap);
    ws->pict = None;
    ws->pixmap = None;
    n->pict = None;
    n->ready = 0;
    n->xf_w = n->xf_h = 0;
}

static void ws_unbind(comp *c, node *n, winsrc *ws, int window_gone)
{
    trap_errors(c);
    ws_release_pixmap(c, n, ws);
    if (ws->damage && !window_gone) XDamageDestroy(c->dpy, ws->damage);
    untrap_errors(c);
    if (ws->redirected) redirect_unref(c, ws->win, window_gone);
    ws->redirected = 0;
    ws->damage = None;
    ws->win = 0;
    comp_damage_node(c, n);
}

/* Validate the window and (re)acquire its pixmap. Returns 0 when active,
 * 1 when the window exists but is not usable yet, -1 when it is invalid. */
static int ws_bind(comp *c, node *n, winsrc *ws, Window win)
{
    XWindowAttributes a;
    trap_errors(c);
    int ok = XGetWindowAttributes(c->dpy, win, &a);
    if (untrap_errors(c) || !ok) {
        node_set_state(c, n, NS_INERT, "window 0x%lx does not exist", win);
        return -1;
    }
    if (a.class == InputOnly) {
        node_set_state(c, n, NS_INERT, "window 0x%lx is input-only", win);
        return -1;
    }
    if (ws->win != win) {
        if (ws->win) ws_unbind(c, n, ws, 0);
        ws->win = win;
    }
    if (a.map_state != IsViewable) {
        ws_release_pixmap(c, n, ws);
        node_set_state(c, n, NS_PENDING, "window 0x%lx not mapped", win);
        return 1;
    }
    XRenderPictFormat *fmt = XRenderFindVisualFormat(c->dpy, a.visual);
    if (!fmt) {
        node_set_state(c, n, NS_INERT, "window 0x%lx: visual 0x%lx has no render format",
                       win, XVisualIDFromVisual(a.visual));
        return -1;
    }
    if (fmt->depth != a.depth) {
        node_set_state(c, n, NS_INERT, "window 0x%lx: depth %d does not match visual format depth %d",
                       win, a.depth, fmt->depth);
        return -1;
    }
    int w = a.width + 2 * a.border_width, h = a.height + 2 * a.border_width;
    if (w <= 0 || h <= 0 || w > 32767 || h > 32767) {
        node_set_state(c, n, NS_INERT, "window 0x%lx: invalid size %dx%d", win, w, h);
        return -1;
    }

    ws_release_pixmap(c, n, ws);
    /* Damage first: whatever the client paints after this point is
     * reported, whatever it painted before is read by the next composite. */
    if (!ws->damage) ws->damage = XDamageCreate(c->dpy, win, XDamageReportNonEmpty);
    if (!ws->redirected) {
        /* Redirecting gives the window its own pixmap; the server then
         * exposes it and the client paints into that pixmap. */
        if (redirect_ref(c, win)) {
            node_set_state(c, n, NS_INERT, "window 0x%lx is redirected by another compositing client", win);
            return -1;
        }
        ws->redirected = 1;
    }
    trap_errors(c);
    Pixmap pm = XCompositeNameWindowPixmap(c->dpy, win);
    Window groot;
    int gx, gy;
    unsigned gw = 0, gh = 0, gb, gd = 0;
    int gok = XGetGeometry(c->dpy, pm, &groot, &gx, &gy, &gw, &gh, &gb, &gd);
    if (untrap_errors(c) || !gok) {
        /* Typically the window was unmapped or resized in between; the
         * next Map/Configure event retries. */
        trap_errors(c);
        XFreePixmap(c->dpy, pm);
        untrap_errors(c);
        node_set_state(c, n, NS_PENDING, "window 0x%lx: pixmap not available", win);
        return 1;
    }
    if ((int)gw != w || (int)gh != h || (int)gd != a.depth) {
        XFreePixmap(c->dpy, pm);
        node_set_state(c, n, NS_INERT, "window 0x%lx: pixmap %ux%u depth %u does not match window %dx%d depth %d",
                       win, gw, gh, gd, w, h, a.depth);
        return -1;
    }
    XRenderPictureAttributes pa = { .subwindow_mode = IncludeInferiors };
    ws->pixmap = pm;
    ws->pict = XRenderCreatePicture(c->dpy, pm, fmt, CPSubwindowMode, &pa);
    ws->w = w;
    ws->h = h;
    ws->bw = a.border_width;

    n->pict = ws->pict;
    n->sw = w;
    n->sh = h;
    n->sx = a.x;
    n->sy = a.y;
    n->ready = 1;
    n->xf_w = n->xf_h = 0;
    node_set_state(c, n, NS_ACTIVE, NULL);
    comp_damage_node(c, n);
    return 0;
}

/* Look for a viewable top-level whose WM_CLASS matches, topmost first. */
static int ws_search(comp *c, node *n, winsrc *ws)
{
    Window root, parent, *kids = NULL;
    unsigned nk = 0;
    Window found = 0;
    trap_errors(c);
    if (XQueryTree(c->dpy, c->root, &root, &parent, &kids, &nk)) {
        for (int i = (int)nk - 1; i >= 0 && !found; i--) {
            XWindowAttributes a;
            if (kids[i] == c->overlay) continue;
            if (!XGetWindowAttributes(c->dpy, kids[i], &a)) continue;
            if (a.map_state != IsViewable || a.class != InputOutput) continue;
            if (class_matches(c, kids[i], ws->klass)) found = kids[i];
        }
    }
    if (kids) XFree(kids);
    untrap_errors(c);
    if (found) return ws_bind(c, n, ws, found);
    node_set_state(c, n, NS_PENDING, "no mapped window with class \"%s\"", ws->klass);
    return 1;
}

static void ws_resolve(comp *c, node *n, winsrc *ws)
{
    if (ws->want) {
        trap_errors(c);
        Window top = toplevel_of(c, ws->want);
        untrap_errors(c);
        if (!top) {
            node_set_state(c, n, NS_INERT, "window 0x%lx does not exist", ws->want);
            return;
        }
        ws_bind(c, n, ws, top);
    } else {
        ws_search(c, n, ws);
    }
}

static int parse_xid(const char *s, Window *out)
{
    char *end;
    if (!s || !*s) return -1;
    unsigned long v = strtoul(s, &end, 0);
    if (*end || v == 0) return -1;
    *out = (Window)v;
    return 0;
}

static void window_open(comp *c, node *n)
{
    winsrc *ws = calloc(1, sizeof *ws);
    n->priv = ws;
    const char *t = n->target;
    if (!strncmp(t, "class:", 6)) {
        ws->klass = strdup(t + 6);
    } else if (!strncmp(t, "xid:", 4)) {
        if (parse_xid(t + 4, &ws->want)) {
            node_set_state(c, n, NS_INERT, "bad window id \"%s\"", t + 4);
            return;
        }
    } else if (parse_xid(t, &ws->want)) {
        ws->klass = strdup(t);
    }
    if (!ws->want && (!ws->klass || !*ws->klass)) {
        node_set_state(c, n, NS_INERT, "empty target");
        return;
    }
    ws_resolve(c, n, ws);
}

static void window_close(comp *c, node *n)
{
    winsrc *ws = ws_of(n);
    if (!ws) return;
    if (ws->win) ws_unbind(c, n, ws, 0);
    free(ws->klass);
    free(ws);
    n->priv = NULL;
}

/* ---- web view: a helper process renders the URL into a window carrying
 * a unique WM_CLASS; the node then composes that window. ---- */

#define MAX_ORPHANS 32
static pid_t orphans[MAX_ORPHANS];

static void web_open(comp *c, node *n)
{
    websrc *wb = calloc(1, sizeof *wb);
    n->priv = wb;
    if (!*n->target) {
        node_set_state(c, n, NS_INERT, "empty URL");
        return;
    }
    snprintf(wb->klass, sizeof wb->klass, "vout-web-%d-%d", (int)getpid(), n->id);
    wb->ws.klass = strdup(wb->klass);
    int w = n->w > 0 ? n->w : 1280, h = n->h > 0 ? n->h : 720;
    char size[32];
    snprintf(size, sizeof size, "%dx%d", w, h);

    pid_t pid = fork();
    if (pid < 0) {
        node_set_state(c, n, NS_INERT, "fork: %s", strerror(errno));
        return;
    }
    if (pid == 0) {
        setenv("DISPLAY", c->display_name, 1);
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) { dup2(devnull, 0); if (c->verbose < 2) dup2(devnull, 1); }
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        signal(SIGPIPE, SIG_DFL);
        execl(c->webview_cmd, c->webview_cmd, "--class", wb->klass, "--size", size, n->target, (char *)NULL);
        execlp(c->webview_cmd, c->webview_cmd, "--class", wb->klass, "--size", size, n->target, (char *)NULL);
        _exit(127);
    }
    wb->pid = pid;
    node_set_state(c, n, NS_PENDING, "starting web view");
    /* The window normally appears later and is bound on MapNotify. */
    ws_search(c, n, &wb->ws);
    if (n->state == NS_PENDING) node_set_state(c, n, NS_PENDING, "starting web view");
}

static void web_close(comp *c, node *n)
{
    websrc *wb = n->priv;
    if (!wb) return;
    if (wb->ws.win) ws_unbind(c, n, &wb->ws, 0);
    if (wb->pid > 0) {
        kill(-wb->pid, SIGTERM);
        kill(wb->pid, SIGTERM);
        if (waitpid(wb->pid, NULL, WNOHANG) == 0) {
            for (int i = 0; i < MAX_ORPHANS; i++)
                if (!orphans[i]) { orphans[i] = wb->pid; break; }
        }
    }
    free(wb->ws.klass);
    free(wb);
    n->priv = NULL;
}

void sources_reap(comp *c)
{
    for (int i = 0; i < MAX_ORPHANS; i++)
        if (orphans[i] && waitpid(orphans[i], NULL, WNOHANG) != 0) orphans[i] = 0;
    for (int i = 0; i < c->n_nodes; i++) {
        node *n = c->nodes[i];
        websrc *wb = n->type == NT_WEB ? n->priv : NULL;
        int st;
        if (!wb || wb->pid <= 0) continue;
        if (waitpid(wb->pid, &st, WNOHANG) == wb->pid) {
            wb->pid = 0;
            if (wb->ws.win) ws_unbind(c, n, &wb->ws, 1);
            if (WIFEXITED(st) && WEXITSTATUS(st) == 127)
                node_set_state(c, n, NS_INERT, "web view helper \"%s\" could not be started", c->webview_cmd);
            else
                node_set_state(c, n, NS_INERT, "web view process exited (status %d)",
                               WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st));
        }
    }
}

/* ------------------------------------------------------------------ */
/* whole-display watch, used by region nodes                           */
/* ------------------------------------------------------------------ */

struct watch {
    Window win;
    Damage damage;
    Picture pict;
    int x, y, w, h;
    int redirected;
    struct watch *next;
};

static struct watch *watch_find(comp *c, Window w)
{
    for (struct watch *it = c->watches; it; it = it->next)
        if (it->win == w) return it;
    return NULL;
}

static void watch_add(comp *c, Window w)
{
    XWindowAttributes a;
    if (w == c->overlay || watch_find(c, w)) return;
    trap_errors(c);
    int ok = XGetWindowAttributes(c->dpy, w, &a);
    XRenderPictFormat *fmt = ok ? XRenderFindVisualFormat(c->dpy, a.visual) : NULL;
    struct watch *wt = NULL;
    if (ok && a.map_state == IsViewable && a.class == InputOutput && fmt) {
        wt = calloc(1, sizeof *wt);
        XRenderPictureAttributes pa = { .subwindow_mode = IncludeInferiors };
        wt->win = w;
        wt->pict = XRenderCreatePicture(c->dpy, w, fmt, CPSubwindowMode, &pa);
        wt->damage = XDamageCreate(c->dpy, w, XDamageReportNonEmpty);
        wt->x = a.x;
        wt->y = a.y;
        wt->w = a.width + 2 * a.border_width;
        wt->h = a.height + 2 * a.border_width;
    }
    if (untrap_errors(c) && wt) {
        free(wt);
        wt = NULL;
    }
    if (wt) {
        /* per-window redirect, shared with nodes: the server allows one
         * Manual redirection per window, so RedirectSubwindows on the root
         * would fail as soon as a node holds one of its children */
        wt->redirected = redirect_ref(c, w) == 0;
        wt->next = c->watches;
        c->watches = wt;
    }
}

static void watch_remove(comp *c, Window w, int gone)
{
    for (struct watch **pp = &c->watches; *pp; pp = &(*pp)->next) {
        struct watch *wt = *pp;
        if (wt->win != w) continue;
        *pp = wt->next;
        trap_errors(c);
        if (!gone) {
            XRenderFreePicture(c->dpy, wt->pict);
            XDamageDestroy(c->dpy, wt->damage);
        }
        untrap_errors(c);
        if (wt->redirected) redirect_unref(c, w, gone);
        free(wt);
        return;
    }
}

void sources_update_watch_all(comp *c)
{
    int want = 0;
    for (int i = 0; i < c->n_nodes; i++)
        if (c->nodes[i]->type == NT_REGION && c->nodes[i]->enabled) want = 1;
    if (want == c->watch_all) return;
    c->watch_all = want;
    /* Region nodes sample what the display would show without the list,
     * so while one is enabled every top-level is redirected. */
    if (want) {
        Window root, parent, *kids = NULL;
        unsigned nk = 0;
        if (XQueryTree(c->dpy, c->root, &root, &parent, &kids, &nk))
            for (unsigned i = 0; i < nk; i++) watch_add(c, kids[i]);
        if (kids) XFree(kids);
    } else {
        while (c->watches) watch_remove(c, c->watches->win, 0);
    }
    comp_mark_dirty(c);
}

/* ---- region: the display as it would look without the list, cropped ---- */

typedef struct regsrc {
    surface s;
    int x, y;
} regsrc;

static int parse_geom(const char *t, int *x, int *y, int *w, int *h)
{
    char tail;
    if (sscanf(t, "%dx%d+%d+%d%c", w, h, x, y, &tail) == 4) return 0;
    if (sscanf(t, "%d,%d,%d,%d%c", x, y, w, h, &tail) == 4) return 0;
    return -1;
}

static void region_open(comp *c, node *n)
{
    regsrc *r = calloc(1, sizeof *r);
    int x, y, w, h;
    n->priv = r;
    if (parse_geom(n->target, &x, &y, &w, &h) || w <= 0 || h <= 0) {
        node_set_state(c, n, NS_INERT, "region must be WxH+X+Y, got \"%s\"", n->target);
        return;
    }
    if (x >= c->rw || y >= c->rh || x + w <= 0 || y + h <= 0) {
        node_set_state(c, n, NS_INERT, "region %dx%d+%d+%d is outside the %dx%d display", w, h, x, y, c->rw, c->rh);
        return;
    }
    if (surface_make(c, &r->s, w, h)) {
        node_set_state(c, n, NS_INERT, "region size %dx%d not supported", w, h);
        return;
    }
    r->x = x;
    r->y = y;
    attach_surface(n, &r->s, x, y);
    sources_update_watch_all(c);
    node_set_state(c, n, NS_ACTIVE, NULL);
}

static void region_prepare(comp *c, node *n)
{
    regsrc *r = n->priv;
    Window root, parent, *kids = NULL;
    unsigned nk = 0;
    XRenderColor black = { 0, 0, 0, 0xffff };
    if (!r || !r->s.pict) return;
    XRenderFillRectangle(c->dpy, PictOpSrc, r->s.pict, &black, 0, 0, (unsigned)r->s.w, (unsigned)r->s.h);
    /* Stacking order comes from the server; geometry from the watch list. */
    if (!XQueryTree(c->dpy, c->root, &root, &parent, &kids, &nk)) return;
    for (unsigned i = 0; i < nk; i++) {
        struct watch *wt = watch_find(c, kids[i]);
        if (!wt) continue;
        if (wt->x >= r->x + r->s.w || wt->y >= r->y + r->s.h ||
            wt->x + wt->w <= r->x || wt->y + wt->h <= r->y) continue;
        XRenderComposite(c->dpy, PictOpOver, wt->pict, None, r->s.pict, 0, 0, 0, 0,
                         wt->x - r->x, wt->y - r->y, (unsigned)wt->w, (unsigned)wt->h);
    }
    if (kids) XFree(kids);
}

static void region_close(comp *c, node *n)
{
    regsrc *r = n->priv;
    if (!r) return;
    surface_free(c, &r->s);
    free(r);
    n->priv = NULL;
    int was = n->enabled;
    n->enabled = 0; /* exclude this node from the recount */
    sources_update_watch_all(c);
    n->enabled = was;
}

/* ------------------------------------------------------------------ */
/* pattern                                                             */
/* ------------------------------------------------------------------ */

static void fill(comp *c, Picture p, const char *hex, int x, int y, int w, int h)
{
    XRenderColor col = premul(color_or(hex, "#000000"));
    XRenderFillRectangle(c->dpy, PictOpSrc, p, &col, x, y, (unsigned)w, (unsigned)h);
}

static void pattern_open(comp *c, node *n)
{
    surface *s = calloc(1, sizeof *s);
    n->priv = s;
    int w = n->w > 0 ? n->w : c->rw, h = n->h > 0 ? n->h : c->rh;
    const char *t = *n->target ? n->target : "bars";
    XRenderColor fg = color_or(n->color, "#ffffff");

    if (surface_make(c, s, w, h)) {
        node_set_state(c, n, NS_INERT, "pattern size %dx%d not supported", w, h);
        return;
    }
    if (t[0] == '#') {
        XRenderColor col;
        if (parse_color(t, &col)) {
            node_set_state(c, n, NS_INERT, "bad color \"%s\"", t);
            return;
        }
        col = premul(col);
        XRenderFillRectangle(c->dpy, PictOpSrc, s->pict, &col, 0, 0, (unsigned)w, (unsigned)h);
    } else if (!strcmp(t, "bars")) {
        static const char *top[7] = { "#bfbfbf", "#bfbf00", "#00bfbf", "#00bf00", "#bf00bf", "#bf0000", "#0000bf" };
        static const char *mid[7] = { "#0000bf", "#131313", "#bf00bf", "#131313", "#00bfbf", "#131313", "#bfbfbf" };
        int h1 = h * 2 / 3, h2 = h / 12;
        for (int i = 0; i < 7; i++) {
            int x0 = w * i / 7, x1 = w * (i + 1) / 7;
            fill(c, s->pict, top[i], x0, 0, x1 - x0, h1);
            fill(c, s->pict, mid[i], x0, h1, x1 - x0, h2);
        }
        /* bottom: luminance ramp */
        XFixed stops[2] = { XDoubleToFixed(0), XDoubleToFixed(1) };
        XRenderColor cols[2] = { { 0, 0, 0, 0xffff }, { 0xffff, 0xffff, 0xffff, 0xffff } };
        XLinearGradient lg = { { 0, 0 }, { XDoubleToFixed(w), 0 } };
        Picture g = XRenderCreateLinearGradient(c->dpy, &lg, stops, cols, 2);
        XRenderComposite(c->dpy, PictOpSrc, g, None, s->pict, 0, 0, 0, 0, 0, h1 + h2,
                         (unsigned)w, (unsigned)(h - h1 - h2));
        XRenderFreePicture(c->dpy, g);
    } else if (!strcmp(t, "checker") || !strcmp(t, "grid")) {
        int cell = 32;
        XRenderColor bg = premul(color_or(n->background, "#000000"));
        XRenderColor f = premul(fg);
        XRenderFillRectangle(c->dpy, PictOpSrc, s->pict, &bg, 0, 0, (unsigned)w, (unsigned)h);
        if (!strcmp(t, "checker")) {
            for (int y = 0; y < h; y += cell)
                for (int x = (y / cell) % 2 ? cell : 0; x < w; x += 2 * cell)
                    XRenderFillRectangle(c->dpy, PictOpSrc, s->pict, &f, x, y, cell, cell);
        } else {
            for (int x = 0; x < w; x += cell) XRenderFillRectangle(c->dpy, PictOpSrc, s->pict, &f, x, 0, 1, (unsigned)h);
            for (int y = 0; y < h; y += cell) XRenderFillRectangle(c->dpy, PictOpSrc, s->pict, &f, 0, y, (unsigned)w, 1);
            XRenderFillRectangle(c->dpy, PictOpSrc, s->pict, &f, w / 2 - 1, 0, 2, (unsigned)h);
            XRenderFillRectangle(c->dpy, PictOpSrc, s->pict, &f, 0, h / 2 - 1, (unsigned)w, 2);
        }
    } else if (!strcmp(t, "gradient")) {
        XFixed stops[2] = { XDoubleToFixed(0), XDoubleToFixed(1) };
        XRenderColor cols[2] = { premul(color_or(n->background, "#000000")), premul(fg) };
        XLinearGradient lg = { { 0, 0 }, { XDoubleToFixed(w), XDoubleToFixed(h) } };
        Picture g = XRenderCreateLinearGradient(c->dpy, &lg, stops, cols, 2);
        XRenderComposite(c->dpy, PictOpSrc, g, None, s->pict, 0, 0, 0, 0, 0, 0, (unsigned)w, (unsigned)h);
        XRenderFreePicture(c->dpy, g);
    } else {
        node_set_state(c, n, NS_INERT, "unknown pattern \"%s\"", t);
        return;
    }
    attach_surface(n, s, 0, 0);
    node_set_state(c, n, NS_ACTIVE, NULL);
}

static void surface_close(comp *c, node *n)
{
    surface *s = n->priv;
    if (!s) return;
    surface_free(c, s);
    free(s);
    n->priv = NULL;
}

/* ------------------------------------------------------------------ */
/* image: PNM/PAM always, PNG when built with libpng                   */
/* ------------------------------------------------------------------ */

static int pnm_token(FILE *f, char *buf, size_t len)
{
    int ch;
    size_t i = 0;
    for (;;) {
        ch = fgetc(f);
        if (ch == '#') { while ((ch = fgetc(f)) != EOF && ch != '\n'); continue; }
        if (ch == EOF) return -1;
        if (!isspace(ch)) break;
    }
    do {
        if (i + 1 < len) buf[i++] = (char)ch;
        ch = fgetc(f);
    } while (ch != EOF && !isspace(ch));
    buf[i] = 0;
    return 0;
}

static uint32_t pack(unsigned r, unsigned g, unsigned b, unsigned a)
{
    r = r * a / 255; g = g * a / 255; b = b * a / 255;
    return (uint32_t)a << 24 | r << 16 | g << 8 | b;
}

static uint32_t *load_pnm(FILE *f, int *w, int *h, char *err, size_t errlen)
{
    char tok[64], magic[3] = { 0 };
    int maxval = 255, depth = 3;
    if (fread(magic, 1, 2, f) != 2 || magic[0] != 'P') { snprintf(err, errlen, "not a PNM/PAM/PNG file"); return NULL; }
    if (magic[1] == '7') {
        *w = *h = 0;
        while (!pnm_token(f, tok, sizeof tok) && strcmp(tok, "ENDHDR")) {
            char val[64];
            if (!strcmp(tok, "TUPLTYPE")) { pnm_token(f, val, sizeof val); continue; }
            if (pnm_token(f, val, sizeof val)) break;
            if (!strcmp(tok, "WIDTH")) *w = atoi(val);
            else if (!strcmp(tok, "HEIGHT")) *h = atoi(val);
            else if (!strcmp(tok, "DEPTH")) depth = atoi(val);
            else if (!strcmp(tok, "MAXVAL")) maxval = atoi(val);
        }
    } else if (magic[1] == '6' || magic[1] == '5') {
        depth = magic[1] == '6' ? 3 : 1;
        if (pnm_token(f, tok, sizeof tok)) goto bad;
        *w = atoi(tok);
        if (pnm_token(f, tok, sizeof tok)) goto bad;
        *h = atoi(tok);
        if (pnm_token(f, tok, sizeof tok)) goto bad;
        maxval = atoi(tok);
    } else {
        snprintf(err, errlen, "unsupported PNM variant P%c (use P5, P6 or P7)", magic[1]);
        return NULL;
    }
    if (*w <= 0 || *h <= 0 || *w > MAX_DIM || *h > MAX_DIM) { snprintf(err, errlen, "invalid size %dx%d", *w, *h); return NULL; }
    if (maxval != 255 || depth < 1 || depth > 4) { snprintf(err, errlen, "only 8-bit samples, depth 1-4"); return NULL; }
    size_t row = (size_t)*w * (size_t)depth;
    uint8_t *line = malloc(row);
    uint32_t *px = malloc((size_t)*w * (size_t)*h * 4);
    if (!line || !px) { free(line); free(px); snprintf(err, errlen, "out of memory"); return NULL; }
    for (int y = 0; y < *h; y++) {
        if (fread(line, 1, row, f) != row) { free(line); free(px); snprintf(err, errlen, "truncated image data"); return NULL; }
        for (int x = 0; x < *w; x++) {
            uint8_t *p = line + (size_t)x * (size_t)depth;
            unsigned r, g, b, a = 255;
            switch (depth) {
            case 1: r = g = b = p[0]; break;
            case 2: r = g = b = p[0]; a = p[1]; break;
            case 3: r = p[0]; g = p[1]; b = p[2]; break;
            default: r = p[0]; g = p[1]; b = p[2]; a = p[3]; break;
            }
            px[(size_t)y * (size_t)*w + (size_t)x] = pack(r, g, b, a);
        }
    }
    free(line);
    return px;
bad:
    snprintf(err, errlen, "bad PNM header");
    return NULL;
}

#ifdef HAVE_PNG
static uint32_t *load_png(FILE *f, int *w, int *h, char *err, size_t errlen)
{
    png_image img;
    memset(&img, 0, sizeof img);
    img.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_stdio(&img, f)) { snprintf(err, errlen, "png: %s", img.message); return NULL; }
    if (img.width == 0 || img.height == 0 || img.width > MAX_DIM || img.height > MAX_DIM) {
        png_image_free(&img);
        snprintf(err, errlen, "invalid size %ux%u", img.width, img.height);
        return NULL;
    }
    img.format = PNG_FORMAT_RGBA;
    uint8_t *buf = malloc(PNG_IMAGE_SIZE(img));
    if (!buf) { png_image_free(&img); snprintf(err, errlen, "out of memory"); return NULL; }
    if (!png_image_finish_read(&img, NULL, buf, 0, NULL)) {
        free(buf);
        snprintf(err, errlen, "png: %s", img.message);
        return NULL;
    }
    *w = (int)img.width;
    *h = (int)img.height;
    uint32_t *px = malloc((size_t)*w * (size_t)*h * 4);
    if (px)
        for (size_t i = 0; i < (size_t)*w * (size_t)*h; i++)
            px[i] = pack(buf[4 * i], buf[4 * i + 1], buf[4 * i + 2], buf[4 * i + 3]);
    free(buf);
    if (!px) snprintf(err, errlen, "out of memory");
    return px;
}
#endif

static void image_open(comp *c, node *n)
{
    surface *s = calloc(1, sizeof *s);
    char err[160] = "";
    int w = 0, h = 0;
    uint32_t *px = NULL;
    n->priv = s;
    FILE *f = fopen(n->target, "rb");
    if (!f) {
        node_set_state(c, n, NS_INERT, "%s: %s", n->target, strerror(errno));
        return;
    }
    unsigned char sig[8] = { 0 };
    size_t got = fread(sig, 1, 8, f);
    rewind(f);
    if (got == 8 && !memcmp(sig, "\x89PNG\r\n\x1a\n", 8)) {
#ifdef HAVE_PNG
        px = load_png(f, &w, &h, err, sizeof err);
#else
        snprintf(err, sizeof err, "PNG support not built in (convert to PAM/PPM)");
#endif
    } else {
        px = load_pnm(f, &w, &h, err, sizeof err);
    }
    fclose(f);
    if (!px) {
        node_set_state(c, n, NS_INERT, "%s: %s", n->target, err);
        return;
    }
    if (surface_make(c, s, w, h)) {
        free(px);
        node_set_state(c, n, NS_INERT, "image size %dx%d not supported", w, h);
        return;
    }
    surface_put(c, s, px, w, h);
    free(px);
    attach_surface(n, s, 0, 0);
    node_set_state(c, n, NS_ACTIVE, NULL);
}

/* ------------------------------------------------------------------ */
/* text notes                                                          */
/* ------------------------------------------------------------------ */

static void text_open(comp *c, node *n)
{
    surface *s = calloc(1, sizeof *s);
    n->priv = s;
    if (!c->argb_visual) {
        node_set_state(c, n, NS_INERT, "display has no 32-bit visual for text");
        return;
    }
    const char *fontname = *n->font ? n->font : "Sans-24";
    XftFont *font = XftFontOpenName(c->dpy, c->screen, fontname);
    if (!font) {
        node_set_state(c, n, NS_INERT, "font \"%s\" not available", fontname);
        return;
    }
    const int pad = font->height / 2;
    const char *text = n->target;
    int lines = 1, maxw = 1;
    for (const char *p = text, *e; ; p = e + 1) {
        e = strchr(p, '\n');
        int len = e ? (int)(e - p) : (int)strlen(p);
        XGlyphInfo gi;
        XftTextExtentsUtf8(c->dpy, font, (const FcChar8 *)p, len, &gi);
        if (gi.xOff > maxw) maxw = gi.xOff;
        if (!e) break;
        lines++;
    }
    int w = n->w > 0 ? n->w : maxw + 2 * pad;
    int h = n->h > 0 ? n->h : lines * font->height + 2 * pad;
    if (surface_make(c, s, w, h)) {
        XftFontClose(c->dpy, font);
        node_set_state(c, n, NS_INERT, "text box %dx%d not supported", w, h);
        return;
    }
    XRenderColor bg = premul(color_or(n->background, "#00000099"));
    XRenderFillRectangle(c->dpy, PictOpSrc, s->pict, &bg, 0, 0, (unsigned)w, (unsigned)h);

    XftDraw *d = XftDrawCreate(c->dpy, s->pix, c->argb_visual, c->argb_cmap);
    XftColor fg;
    XRenderColor fgc = color_or(n->color, "#ffffff");
    XftColorAllocValue(c->dpy, c->argb_visual, c->argb_cmap, &fgc, &fg);
    int y = pad + font->ascent;
    for (const char *p = text, *e; ; p = e + 1) {
        e = strchr(p, '\n');
        int len = e ? (int)(e - p) : (int)strlen(p);
        XftDrawStringUtf8(d, &fg, font, pad, y, (const FcChar8 *)p, len);
        y += font->height;
        if (!e) break;
    }
    XftColorFree(c->dpy, c->argb_visual, c->argb_cmap, &fg);
    XftDrawDestroy(d);
    XftFontClose(c->dpy, font);
    /* Text boxes render at their own size; w/h set the box, not a scale. */
    attach_surface(n, s, 0, 0);
    node_set_state(c, n, NS_ACTIVE, NULL);
}

/* ------------------------------------------------------------------ */
/* video: V4L2 capture with mmap streaming                             */
/* ------------------------------------------------------------------ */

#define VBUFS 4

typedef struct vidsrc {
    int fd;
    void *buf[VBUFS];
    size_t len[VBUFS];
    int nbuf, streaming;
    uint32_t fourcc;
    int w, h, stride;
    uint32_t *px;
    surface s;
} vidsrc;

static int xioctl(int fd, unsigned long req, void *arg)
{
    int r;
    do r = ioctl(fd, req, arg); while (r < 0 && errno == EINTR);
    return r;
}

static void video_close(comp *c, node *n)
{
    vidsrc *v = n->priv;
    if (!v) return;
    if (v->streaming) {
        enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        xioctl(v->fd, VIDIOC_STREAMOFF, &t);
    }
    for (int i = 0; i < v->nbuf; i++)
        if (v->buf[i] && v->buf[i] != MAP_FAILED) munmap(v->buf[i], v->len[i]);
    if (v->fd >= 0) close(v->fd);
    surface_free(c, &v->s);
    free(v->px);
    free(v);
    n->priv = NULL;
}

static void video_fail(comp *c, node *n, const char *what)
{
    node_set_state(c, n, NS_INERT, "%s: %s: %s", n->target, what, strerror(errno));
}

static void video_open(comp *c, node *n)
{
    vidsrc *v = calloc(1, sizeof *v);
    n->priv = v;
    v->fd = open(n->target, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (v->fd < 0) { video_fail(c, n, "open"); return; }

    struct v4l2_capability cap;
    memset(&cap, 0, sizeof cap);
    if (xioctl(v->fd, VIDIOC_QUERYCAP, &cap) < 0) { video_fail(c, n, "not a V4L2 device"); return; }
    uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING)) {
        node_set_state(c, n, NS_INERT, "%s: no streaming video capture", n->target);
        return;
    }

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof fmt);
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = (unsigned)(n->w > 0 ? n->w : 640);
    fmt.fmt.pix.height = (unsigned)(n->h > 0 ? n->h : 480);
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(v->fd, VIDIOC_S_FMT, &fmt) < 0) { video_fail(c, n, "set format"); return; }
    v->fourcc = fmt.fmt.pix.pixelformat;
    v->w = (int)fmt.fmt.pix.width;
    v->h = (int)fmt.fmt.pix.height;
    v->stride = (int)fmt.fmt.pix.bytesperline;
    int bpp;
    switch (v->fourcc) {
    case V4L2_PIX_FMT_YUYV: case V4L2_PIX_FMT_UYVY: bpp = 2; break;
    case V4L2_PIX_FMT_RGB24: case V4L2_PIX_FMT_BGR24: bpp = 3; break;
    case V4L2_PIX_FMT_XBGR32: case V4L2_PIX_FMT_BGR32: case V4L2_PIX_FMT_ABGR32: bpp = 4; break;
    case V4L2_PIX_FMT_GREY: bpp = 1; break;
    default: {
        char fc[5] = { (char)(v->fourcc & 255), (char)(v->fourcc >> 8 & 255),
                       (char)(v->fourcc >> 16 & 255), (char)(v->fourcc >> 24), 0 };
        node_set_state(c, n, NS_INERT, "%s: unsupported pixel format %s", n->target, fc);
        return;
    }
    }
    if (v->stride < v->w * bpp) v->stride = v->w * bpp;
    if (v->w <= 0 || v->h <= 0 || v->w > MAX_DIM || v->h > MAX_DIM) {
        node_set_state(c, n, NS_INERT, "%s: invalid frame size %dx%d", n->target, v->w, v->h);
        return;
    }

    struct v4l2_requestbuffers rb;
    memset(&rb, 0, sizeof rb);
    rb.count = VBUFS;
    rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    rb.memory = V4L2_MEMORY_MMAP;
    if (xioctl(v->fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 1) { video_fail(c, n, "request buffers"); return; }
    v->nbuf = (int)(rb.count > VBUFS ? VBUFS : rb.count);
    for (int i = 0; i < v->nbuf; i++) {
        struct v4l2_buffer b;
        memset(&b, 0, sizeof b);
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = (unsigned)i;
        if (xioctl(v->fd, VIDIOC_QUERYBUF, &b) < 0) { video_fail(c, n, "query buffer"); return; }
        v->len[i] = b.length;
        v->buf[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, v->fd, b.m.offset);
        if (v->buf[i] == MAP_FAILED) { video_fail(c, n, "mmap"); return; }
        if (xioctl(v->fd, VIDIOC_QBUF, &b) < 0) { video_fail(c, n, "queue buffer"); return; }
    }
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(v->fd, VIDIOC_STREAMON, &t) < 0) { video_fail(c, n, "stream on"); return; }
    v->streaming = 1;
    v->px = malloc((size_t)v->w * (size_t)v->h * 4);
    if (!v->px || surface_make(c, &v->s, v->w, v->h)) {
        node_set_state(c, n, NS_INERT, "%s: cannot allocate %dx%d frame", n->target, v->w, v->h);
        return;
    }
    n->pict = v->s.pict;
    n->sw = v->w;
    n->sh = v->h;
    n->sx = n->sy = 0;
    n->ready = 0; /* until the first frame arrives */
    node_set_state(c, n, NS_ACTIVE, NULL);
}

static inline uint8_t clamp8(int x) { return (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x); }

static inline uint32_t yuv(int y, int u, int v)
{
    int c = y - 16, d = u - 128, e = v - 128;
    int r = (298 * c + 409 * e + 128) >> 8;
    int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
    int b = (298 * c + 516 * d + 128) >> 8;
    return 0xff000000u | (uint32_t)clamp8(r) << 16 | (uint32_t)clamp8(g) << 8 | clamp8(b);
}

static void video_convert(vidsrc *v, const uint8_t *src)
{
    for (int y = 0; y < v->h; y++) {
        const uint8_t *s = src + (size_t)y * (size_t)v->stride;
        uint32_t *d = v->px + (size_t)y * (size_t)v->w;
        switch (v->fourcc) {
        case V4L2_PIX_FMT_YUYV:
        case V4L2_PIX_FMT_UYVY: {
            int uy = v->fourcc == V4L2_PIX_FMT_UYVY;
            for (int x = 0; x + 1 < v->w; x += 2, s += 4) {
                int y0 = uy ? s[1] : s[0], u = uy ? s[0] : s[1];
                int y1 = uy ? s[3] : s[2], vv = uy ? s[2] : s[3];
                d[x] = yuv(y0, u, vv);
                d[x + 1] = yuv(y1, u, vv);
            }
            break;
        }
        case V4L2_PIX_FMT_RGB24:
            for (int x = 0; x < v->w; x++, s += 3) d[x] = 0xff000000u | (uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2];
            break;
        case V4L2_PIX_FMT_BGR24:
            for (int x = 0; x < v->w; x++, s += 3) d[x] = 0xff000000u | (uint32_t)s[2] << 16 | (uint32_t)s[1] << 8 | s[0];
            break;
        case V4L2_PIX_FMT_GREY:
            for (int x = 0; x < v->w; x++) d[x] = 0xff000000u | (uint32_t)s[x] * 0x010101u;
            break;
        default: /* 32-bit B,G,R,X in memory */
            for (int x = 0; x < v->w; x++, s += 4) d[x] = 0xff000000u | (uint32_t)s[2] << 16 | (uint32_t)s[1] << 8 | s[0];
            break;
        }
    }
}

static int video_fd(node *n)
{
    vidsrc *v = n->priv;
    return v && v->streaming ? v->fd : -1;
}

static void video_readable(comp *c, node *n)
{
    vidsrc *v = n->priv;
    struct v4l2_buffer b;
    if (!v || !v->streaming) return;
    memset(&b, 0, sizeof b);
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    if (xioctl(v->fd, VIDIOC_DQBUF, &b) < 0) {
        if (errno == EAGAIN) return;
        int e = errno;
        v->streaming = 0;
        n->pict = None;
        errno = e;
        video_fail(c, n, "capture");
        return;
    }
    /* A short or corrupt frame is dropped rather than served. */
    size_t need = (size_t)v->stride * (size_t)(v->h - 1) + (size_t)v->w *
                  (v->fourcc == V4L2_PIX_FMT_GREY ? 1 : v->fourcc == V4L2_PIX_FMT_YUYV || v->fourcc == V4L2_PIX_FMT_UYVY ? 2 :
                   v->fourcc == V4L2_PIX_FMT_RGB24 || v->fourcc == V4L2_PIX_FMT_BGR24 ? 3 : 4);
    if (b.index < (unsigned)v->nbuf && b.bytesused >= need && !(b.flags & V4L2_BUF_FLAG_ERROR)) {
        video_convert(v, v->buf[b.index]);
        surface_put(c, &v->s, v->px, v->w, v->h);
        n->ready = 1;
        comp_damage_node(c, n);
    }
    xioctl(v->fd, VIDIOC_QBUF, &b);
}

static void video_targets(comp *c, jbuf *b)
{
    (void)c;
    glob_t g;
    if (glob("/dev/video*", 0, NULL, &g)) return;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        jb_obj_open(b);
        jb_str(b, "target", g.gl_pathv[i]);
        jb_str(b, "label", g.gl_pathv[i]);
        jb_obj_close(b);
    }
    globfree(&g);
}

/* ------------------------------------------------------------------ */
/* audio: loopback of each enabled source into one null sink; the      */
/* sound server mixes them and the sink monitor carries the result.    */
/* ------------------------------------------------------------------ */

typedef struct audsrc {
    int module;
} audsrc;

static int sink_module = -1;   /* module index of the null sink we loaded */
static int sink_ready;

static int ensure_sink(comp *c, char *err, size_t errlen)
{
    char out[8192];
    if (sink_ready) return 0;
    char *ls[] = { "pactl", "list", "short", "sinks", NULL };
    int st = run_cmd(ls, out, sizeof out);
    if (st != 0) {
        snprintf(err, errlen, "sound server not reachable via pactl: %s", st == 127 ? "pactl not found" : out);
        return -1;
    }
    for (char *line = strtok(out, "\n"); line; line = strtok(NULL, "\n")) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        char *name = tab + 1, *end = strchr(name, '\t');
        if (end) *end = 0;
        if (!strcmp(name, c->sink_name)) { sink_ready = 1; return 0; }
    }
    char a1[160], a2[200];
    snprintf(a1, sizeof a1, "sink_name=%s", c->sink_name);
    snprintf(a2, sizeof a2, "sink_properties=device.description=%s", c->sink_name);
    char *load[] = { "pactl", "load-module", "module-null-sink", a1, a2, NULL };
    if (run_cmd(load, out, sizeof out) != 0) {
        snprintf(err, errlen, "cannot create sink %s: %s", c->sink_name, out);
        return -1;
    }
    sink_module = atoi(out);
    sink_ready = 1;
    logmsg(c, 1, "virtual sink %s created (module %d)", c->sink_name, sink_module);
    return 0;
}

static void audio_retune(comp *c, node *n)
{
    audsrc *a = n->priv;
    char out[65536], vol[32], idx[32];
    if (!a || a->module < 0) return;
    /* Long format: the short one omits the owner module on some servers. */
    char *ls[] = { "pactl", "list", "sink-inputs", NULL };
    /* The loopback's sink input may take a moment to appear. */
    for (int attempt = 0; attempt < 10; attempt++) {
        if (run_cmd(ls, out, sizeof out) != 0) return;
        int cur = -1;
        for (char *line = strtok(out, "\n"); line; line = strtok(NULL, "\n")) {
            int v;
            while (*line == ' ' || *line == '\t') line++;
            if (sscanf(line, "Sink Input #%d", &v) == 1) cur = v;
            else if (cur >= 0 && sscanf(line, "Owner Module: %d", &v) == 1 && v == a->module) {
                snprintf(idx, sizeof idx, "%d", cur);
                snprintf(vol, sizeof vol, "%ld%%", lround(n->opacity * 100));
                char *set[] = { "pactl", "set-sink-input-volume", idx, vol, NULL };
                run_cmd(set, NULL, 0);
                return;
            }
        }
        struct timespec ts = { 0, 30 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    logmsg(c, 1, "node %d: loopback stream not found, gain not applied", n->id);
}

static void audio_open(comp *c, node *n)
{
    audsrc *a = calloc(1, sizeof *a);
    char err[512], out[1024], src[300], sink[200];
    a->module = -1;
    n->priv = a;
    if (ensure_sink(c, err, sizeof err)) {
        node_set_state(c, n, NS_INERT, "%s", err);
        return;
    }
    const char *t = (!*n->target || !strcmp(n->target, "default")) ? "@DEFAULT_SOURCE@" : n->target;
    snprintf(src, sizeof src, "source=%s", t);
    snprintf(sink, sizeof sink, "sink=%s", c->sink_name);
    char *load[] = { "pactl", "load-module", "module-loopback", src, sink, "latency_msec=40",
                     "source_dont_move=true", "sink_dont_move=true", NULL };
    if (run_cmd(load, out, sizeof out) != 0) {
        node_set_state(c, n, NS_INERT, "cannot route %s: %s", t, out);
        return;
    }
    a->module = atoi(out);
    audio_retune(c, n);
    node_set_state(c, n, NS_ACTIVE, NULL);
}

static void audio_close(comp *c, node *n)
{
    (void)c;
    audsrc *a = n->priv;
    if (!a) return;
    if (a->module >= 0) {
        char idx[32];
        snprintf(idx, sizeof idx, "%d", a->module);
        char *un[] = { "pactl", "unload-module", idx, NULL };
        run_cmd(un, NULL, 0);
    }
    free(a);
    n->priv = NULL;
}

static void audio_targets(comp *c, jbuf *b)
{
    (void)c;
    char out[16384];
    char *ls[] = { "pactl", "list", "short", "sources", NULL };
    jb_obj_open(b);
    jb_str(b, "target", "default");
    jb_str(b, "label", "default input");
    jb_obj_close(b);
    if (run_cmd(ls, out, sizeof out) != 0) return;
    for (char *line = strtok(out, "\n"); line; line = strtok(NULL, "\n")) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        char *name = tab + 1, *end = strchr(name, '\t');
        if (end) *end = 0;
        jb_obj_open(b);
        jb_str(b, "target", name);
        jb_str(b, "label", name);
        jb_obj_close(b);
    }
}

/* ------------------------------------------------------------------ */
/* window listing / targets                                            */
/* ------------------------------------------------------------------ */

static void describe_window(comp *c, Window w, char *klass, size_t kl, char *title, size_t tl)
{
    XClassHint h = { 0, 0 };
    klass[0] = title[0] = 0;
    Window probe = w;
    for (int pass = 0; pass < 2 && !klass[0]; pass++) {
        if (XGetClassHint(c->dpy, probe, &h)) {
            snprintf(klass, kl, "%s", h.res_class ? h.res_class : h.res_name ? h.res_name : "");
            if (h.res_name) XFree(h.res_name);
            if (h.res_class) XFree(h.res_class);
            char *name = NULL;
            if (XFetchName(c->dpy, probe, &name) && name) { snprintf(title, tl, "%s", name); XFree(name); }
            break;
        }
        Window root, parent, *kids = NULL;
        unsigned nk = 0;
        if (XQueryTree(c->dpy, w, &root, &parent, &kids, &nk) && nk) probe = kids[0];
        if (kids) XFree(kids);
        if (probe == w) break;
    }
}

void sources_list_windows(comp *c, jbuf *b)
{
    Window root, parent, *kids = NULL;
    unsigned nk = 0;
    trap_errors(c);
    if (XQueryTree(c->dpy, c->root, &root, &parent, &kids, &nk)) {
        for (int i = (int)nk - 1; i >= 0; i--) {
            XWindowAttributes a;
            char klass[128], title[256], xid[32];
            if (kids[i] == c->overlay) continue;
            if (!XGetWindowAttributes(c->dpy, kids[i], &a) || a.class != InputOutput) continue;
            describe_window(c, kids[i], klass, sizeof klass, title, sizeof title);
            snprintf(xid, sizeof xid, "0x%lx", kids[i]);
            jb_obj_open(b);
            jb_str(b, "xid", xid);
            jb_str(b, "class", klass);
            jb_str(b, "title", title);
            jb_bool(b, "mapped", a.map_state == IsViewable);
            jb_int(b, "x", a.x);
            jb_int(b, "y", a.y);
            jb_int(b, "w", a.width + 2 * a.border_width);
            jb_int(b, "h", a.height + 2 * a.border_width);
            jb_int(b, "depth", a.depth);
            jb_obj_close(b);
        }
    }
    if (kids) XFree(kids);
    untrap_errors(c);
}

static void window_targets(comp *c, jbuf *b)
{
    Window root, parent, *kids = NULL;
    unsigned nk = 0;
    trap_errors(c);
    if (XQueryTree(c->dpy, c->root, &root, &parent, &kids, &nk)) {
        for (int i = (int)nk - 1; i >= 0; i--) {
            XWindowAttributes a;
            char klass[128], title[256], t[160], label[420];
            if (kids[i] == c->overlay) continue;
            if (!XGetWindowAttributes(c->dpy, kids[i], &a) || a.class != InputOutput || a.map_state != IsViewable) continue;
            describe_window(c, kids[i], klass, sizeof klass, title, sizeof title);
            if (klass[0]) {
                snprintf(t, sizeof t, "class:%s", klass);
                snprintf(label, sizeof label, "%s (%s)", t, title);
                jb_obj_open(b); jb_str(b, "target", t); jb_str(b, "label", label); jb_obj_close(b);
            }
            snprintf(t, sizeof t, "0x%lx", kids[i]);
            snprintf(label, sizeof label, "%s %s %dx%d+%d+%d", t, title, a.width, a.height, a.x, a.y);
            jb_obj_open(b); jb_str(b, "target", t); jb_str(b, "label", label); jb_obj_close(b);
        }
    }
    if (kids) XFree(kids);
    untrap_errors(c);
}

static void pattern_targets(comp *c, jbuf *b)
{
    (void)c;
    static const char *t[] = { "bars", "checker", "grid", "gradient", "#000000", "#00ff00" };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        jb_obj_open(b); jb_str(b, "target", t[i]); jb_str(b, "label", t[i]); jb_obj_close(b);
    }
}

static void region_targets(comp *c, jbuf *b)
{
    char t[64];
    snprintf(t, sizeof t, "%dx%d+0+0", c->rw / 2, c->rh / 2);
    jb_obj_open(b); jb_str(b, "target", t); jb_str(b, "label", "top-left quarter"); jb_obj_close(b);
    snprintf(t, sizeof t, "%dx%d+0+0", c->rw, c->rh);
    jb_obj_open(b); jb_str(b, "target", t); jb_str(b, "label", "whole display"); jb_obj_close(b);
}

/* ------------------------------------------------------------------ */
/* X event routing                                                     */
/* ------------------------------------------------------------------ */

static int has_unbound_class_nodes(comp *c)
{
    for (int i = 0; i < c->n_nodes; i++) {
        node *n = c->nodes[i];
        winsrc *ws = ws_of(n);
        if (ws && n->enabled && !ws->want && ws->klass && !ws->win && n->state == NS_PENDING) return 1;
    }
    return 0;
}

/* Region nodes reflect every window; any change may show through them. */
static void damage_region_nodes(comp *c)
{
    for (int i = 0; i < c->n_nodes; i++)
        if (c->nodes[i]->type == NT_REGION) comp_damage_node(c, c->nodes[i]);
}

static void on_map(comp *c, Window w)
{
    if (w == c->overlay) return;
    if (c->watch_all) { watch_add(c, w); damage_region_nodes(c); }

    int need_class = has_unbound_class_nodes(c);
    for (int i = 0; i < c->n_nodes; i++) {
        node *n = c->nodes[i];
        winsrc *ws = ws_of(n);
        if (!ws || !n->enabled || n->state == NS_ACTIVE) continue;
        if (ws->win == w || (ws->want && ws->want == w)) {
            ws_bind(c, n, ws, w);
        } else if (ws->want && !ws->win) {
            /* explicit XID that is a descendant of the new top-level */
            trap_errors(c);
            Window top = toplevel_of(c, ws->want);
            untrap_errors(c);
            if (top == w) ws_bind(c, n, ws, w);
        } else if (need_class && !ws->want && !ws->win && ws->klass) {
            trap_errors(c);
            int m = class_matches(c, w, ws->klass);
            untrap_errors(c);
            if (m) ws_bind(c, n, ws, w);
        }
    }
}

static void on_unmap(comp *c, Window w, int destroyed)
{
    if (c->watch_all && watch_find(c, w)) { watch_remove(c, w, destroyed); damage_region_nodes(c); }
    for (int i = 0; i < c->n_nodes; i++) {
        node *n = c->nodes[i];
        winsrc *ws = ws_of(n);
        if (!ws || ws->win != w) continue;
        if (destroyed) {
            ws_unbind(c, n, ws, 1);
            if (ws->want) node_set_state(c, n, NS_INERT, "window 0x%lx was destroyed", w);
            else ws_search(c, n, ws);
        } else if (ws->want) {
            ws_release_pixmap(c, n, ws);
            node_set_state(c, n, NS_PENDING, "window 0x%lx not mapped", w);
        } else {
            /* class match: let another window of that class take over */
            ws_unbind(c, n, ws, 0);
            ws_search(c, n, ws);
        }
    }
}

static void on_configure(comp *c, XConfigureEvent *ce)
{
    struct watch *wt = c->watch_all ? watch_find(c, ce->window) : NULL;
    if (wt) {
        wt->x = ce->x;
        wt->y = ce->y;
        wt->w = ce->width + 2 * ce->border_width;
        wt->h = ce->height + 2 * ce->border_width;
        damage_region_nodes(c);
    }
    for (int i = 0; i < c->n_nodes; i++) {
        node *n = c->nodes[i];
        winsrc *ws = ws_of(n);
        if (!ws || ws->win != ce->window || !n->enabled) continue;
        int w = ce->width + 2 * ce->border_width, h = ce->height + 2 * ce->border_width;
        comp_damage_node(c, n);    /* where it was */
        if (w != ws->w || h != ws->h || !ws->pixmap) {
            /* resize: the server allocated a new backing pixmap */
            ws_bind(c, n, ws, ce->window);
        } else {
            n->sx = ce->x;
            n->sy = ce->y;
        }
        comp_damage_node(c, n);    /* where it is now */
    }
}

/* New content in a bound window: recompose only what changed, mapped
 * from window to output coordinates. A scaled node is redone whole. */
static void on_damage(comp *c, Damage d)
{
    for (int i = 0; i < c->n_nodes; i++) {
        node *n = c->nodes[i];
        winsrc *ws = ws_of(n);
        XRectangle r;
        if (!ws || ws->damage != d) continue;
        if (!node_dest(c, n, &r)) {
            XDamageSubtract(c->dpy, d, None, None);
        } else if (r.width == n->sw && r.height == n->sh) {
            /* damage is relative to the window origin, inside the border */
            XDamageSubtract(c->dpy, d, None, c->scratch);
            comp_damage_region(c, c->scratch, r.x + ws->bw, r.y + ws->bw);
        } else {
            XDamageSubtract(c->dpy, d, None, None);
            comp_damage_node(c, n);
        }
        return;
    }
    for (struct watch *wt = c->watches; wt; wt = wt->next)
        if (wt->damage == d) {
            XDamageSubtract(c->dpy, d, None, None);
            damage_region_nodes(c);
            return;
        }
    /* unknown (stale) damage object: nothing to recompose */
    trap_errors(c);
    XDamageSubtract(c->dpy, d, None, None);
    untrap_errors(c);
}

int sources_handle_event(comp *c, XEvent *ev)
{
    if (ev->type == c->damage_event + XDamageNotify) {
        XDamageNotifyEvent *de = (XDamageNotifyEvent *)ev;
        on_damage(c, de->damage);
        return 1;
    }
    switch (ev->type) {
    case MapNotify:
        if (ev->xmap.event == c->root) on_map(c, ev->xmap.window);
        return ev->xmap.event == c->root;
    case UnmapNotify:
        if (ev->xunmap.event == c->root) on_unmap(c, ev->xunmap.window, 0);
        return ev->xunmap.event == c->root;
    case DestroyNotify:
        if (ev->xdestroywindow.event == c->root) on_unmap(c, ev->xdestroywindow.window, 1);
        return ev->xdestroywindow.event == c->root;
    case ReparentNotify:
        if (ev->xreparent.event != c->root) return 0;
        if (ev->xreparent.parent == c->root) on_map(c, ev->xreparent.window);
        else on_unmap(c, ev->xreparent.window, 0);
        return 1;
    case ConfigureNotify:
        if (ev->xconfigure.window == c->root) return 0;
        if (ev->xconfigure.event == c->root) { on_configure(c, &ev->xconfigure); return 1; }
        return 0;
    case CirculateNotify:
        if (c->watch_all) damage_region_nodes(c);
        return 1;
    default:
        return 0;
    }
}

void sources_init(comp *c) { (void)c; }

void sources_shutdown(comp *c)
{
    while (c->watches) watch_remove(c, c->watches->win, 0);
    while (redirs) { struct redir *r = redirs; redirs = r->next; free(r); }
    if (sink_module >= 0) {
        char idx[32];
        snprintf(idx, sizeof idx, "%d", sink_module);
        char *un[] = { "pactl", "unload-module", idx, NULL };
        run_cmd(un, NULL, 0);
        sink_module = -1;
    }
    for (int i = 0; i < MAX_ORPHANS; i++)
        if (orphans[i]) { kill(orphans[i], SIGKILL); waitpid(orphans[i], NULL, 0); orphans[i] = 0; }
}

/* Display connection lost: release what lives outside the X server
 * (sound server modules, helper processes) without any X request. */
void sources_emergency(comp *c)
{
    for (int i = 0; i < c->n_nodes; i++) {
        node *n = c->nodes[i];
        if (n->type == NT_AUDIO) audio_close(c, n);
        else if (n->type == NT_WEB && n->priv) {
            websrc *wb = n->priv;
            if (wb->pid > 0) { kill(-wb->pid, SIGTERM); kill(wb->pid, SIGTERM); }
        }
    }
    if (sink_module >= 0) {
        char idx[32];
        snprintf(idx, sizeof idx, "%d", sink_module);
        char *un[] = { "pactl", "unload-module", idx, NULL };
        run_cmd(un, NULL, 0);
        sink_module = -1;
    }
}

/* ------------------------------------------------------------------ */
/* type table                                                          */
/* ------------------------------------------------------------------ */

static const struct source_ops ops_window = {
    "window", "name,target,opacity,x,y,w,h",
    "XID (0x...), xid:<id> or class:<WM_CLASS>; a bare word is a WM_CLASS",
    window_open, window_close, NULL, NULL, NULL, NULL, window_targets,
};
static const struct source_ops ops_region = {
    "region", "name,target,opacity,x,y,w,h",
    "WxH+X+Y rectangle of the display, all windows included",
    region_open, region_close, NULL, NULL, NULL, region_prepare, region_targets,
};
static const struct source_ops ops_pattern = {
    "pattern", "name,target,opacity,x,y,w,h,color,background",
    "bars | checker | grid | gradient | #rrggbb[aa]",
    pattern_open, surface_close, NULL, NULL, NULL, NULL, pattern_targets,
};
static const struct source_ops ops_image = {
    "image", "name,target,opacity,x,y,w,h",
    "path to a PNG, PAM (P7) or PPM/PGM (P6/P5) file",
    image_open, surface_close, NULL, NULL, NULL, NULL, NULL,
};
static const struct source_ops ops_text = {
    "text", "name,target,opacity,x,y,w,h,color,background,font",
    "the note text; \\n separates lines",
    text_open, surface_close, NULL, NULL, NULL, NULL, NULL,
};
static const struct source_ops ops_web = {
    "web", "name,target,opacity,x,y,w,h",
    "URL to load in a web view window on the display",
    web_open, web_close, NULL, NULL, NULL, NULL, NULL,
};
static const struct source_ops ops_video = {
    "video", "name,target,opacity,x,y,w,h",
    "V4L2 capture device path, e.g. /dev/video0",
    video_open, video_close, video_fd, video_readable, NULL, NULL, video_targets,
};
static const struct source_ops ops_audio = {
    "audio", "name,target,opacity",
    "sound server source name, or default; opacity is the gain",
    audio_open, audio_close, NULL, NULL, audio_retune, NULL, audio_targets,
};

const struct source_ops *source_table[NT_COUNT] = {
    &ops_window, &ops_region, &ops_pattern, &ops_image, &ops_text, &ops_web, &ops_video, &ops_audio,
};
