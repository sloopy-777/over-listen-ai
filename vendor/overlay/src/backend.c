/* Output compositor.
 *
 * The composite overlay window covers the whole root and sits above every
 * other window, so the framebuffer holds only what this process paints into
 * it: any capture of the root returns exactly that frame. Windows bound to
 * a node are redirected off-screen (CompositeRedirectManual) and read from
 * their pixmaps; all other windows stay unredirected under the overlay,
 * fully covered, and cost the server nothing beyond a plain display.
 * The frame is assembled in a back buffer from the enabled nodes in
 * ascending Z order and copied to the overlay.
 *
 * A frame is recomposed only when something visible changed: Damage,
 * ConfigureNotify, MapNotify or UnmapNotify of a window a node is bound to,
 * a new frame from a capture device, or an edit of the node list.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/shapeconst.h>

#include "node.h"

#define MAX_POLL 160

static comp *g_comp;
static int sig_pipe[2] = { -1, -1 };

double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

void logmsg(comp *c, int level, const char *fmt, ...)
{
    if (level > c->verbose) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "backend: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ---- X error handling: windows can vanish between an event and the next
 * request, so errors are recorded, never fatal. ---- */

static int on_xerror(Display *d, XErrorEvent *e)
{
    comp *c = g_comp;
    if (c && c->trapping && e->serial >= c->trap_serial) {
        if (!c->trapped) c->trapped = e->error_code;
        return 0;
    }
    if (c && c->verbose >= 2) {
        char buf[128];
        XGetErrorText(d, e->error_code, buf, sizeof buf);
        logmsg(c, 2, "X error: %s (request %d.%d, resource 0x%lx)", buf,
               e->request_code, e->minor_code, e->resourceid);
    }
    return 0;
}

static int on_xioerror(Display *d)
{
    (void)d;
    comp *c = g_comp;
    fprintf(stderr, "backend: display connection lost\n");
    if (c) {
        sources_emergency(c);
        api_shutdown(c);
    }
    _exit(1);
}

/* Errors are attributed by request serial, so entering a trap costs no
 * round trip; leaving it needs one only if some request in it is still
 * unanswered (a request with a reply already settles everything before it). */
void trap_errors(comp *c)
{
    c->trap_serial = NextRequest(c->dpy);
    c->trapping = 1;
    c->trapped = 0;
}

int untrap_errors(comp *c)
{
    if (LastKnownRequestProcessed(c->dpy) + 1 < NextRequest(c->dpy))
        XSync(c->dpy, False);
    c->trapping = 0;
    return c->trapped;
}

/* ---- node bookkeeping ---- */

/* ---- damage accounting ----
 * Changes are accumulated as a server-side region in output coordinates;
 * the next composite is clipped to it, so its cost follows the changed
 * area, not the output size. */

void comp_mark_dirty(comp *c)
{
    c->dirty = 1;
    c->full = 1;
}

void comp_changed(comp *c)
{
    comp_mark_dirty(c);
    c->serial++;
}

void comp_damage_rect(comp *c, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    c->dirty = 1;
    if (c->full) return;
    XRectangle r = { (short)x, (short)y, (unsigned short)w, (unsigned short)h };
    XFixesSetRegion(c->dpy, c->scratch, &r, 1);
    XFixesUnionRegion(c->dpy, c->dmg, c->dmg, c->scratch);
}

void comp_damage_region(comp *c, XserverRegion r, int dx, int dy)
{
    c->dirty = 1;
    if (c->full) return;
    if (dx || dy) XFixesTranslateRegion(c->dpy, r, dx, dy);
    XFixesUnionRegion(c->dpy, c->dmg, c->dmg, r);
}

/* Output rectangle a node covers when composed now; 0 if it draws nothing. */
int node_dest(comp *c, node *n, XRectangle *r)
{
    if (!n->enabled || n->state != NS_ACTIVE || !n->pict || !n->ready || n->opacity <= 0.0) return 0;
    if (n->sw <= 0 || n->sh <= 0 || n->sw > 32767 || n->sh > 32767) return 0;
    int dw = n->w > 0 ? n->w : n->sw, dh = n->h > 0 ? n->h : n->sh;
    int dx = n->has_x ? n->x : n->sx, dy = n->has_y ? n->y : n->sy;
    if (dx >= c->rw || dy >= c->rh || dx + dw <= 0 || dy + dh <= 0) return 0;
    r->x = (short)dx;
    r->y = (short)dy;
    r->width = (unsigned short)dw;
    r->height = (unsigned short)dh;
    return 1;
}

void comp_damage_node(comp *c, node *n)
{
    XRectangle r;
    comp_damage_rect(c, n->drawn.x, n->drawn.y, n->drawn.width, n->drawn.height);
    if (node_dest(c, n, &r)) comp_damage_rect(c, r.x, r.y, r.width, r.height);
}

void node_set_state(comp *c, node *n, enum node_state st, const char *fmt, ...)
{
    char buf[sizeof n->reason];
    buf[0] = 0;
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof buf, fmt, ap);
        va_end(ap);
    }
    if (n->state == st && !strcmp(n->reason, buf)) return;
    if (st == NS_INERT)
        logmsg(c, 1, "node %d (%s) inert: %s", n->id, type_name(n->type), buf);
    n->state = st;
    snprintf(n->reason, sizeof n->reason, "%s", buf);
    c->serial++;
    comp_damage_node(c, n);
}

node *node_new(comp *c)
{
    node *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    n->id = c->next_id++;
    n->opacity = 1.0;
    n->enabled = 1;
    n->state = NS_OFF;
    n->name = strdup("");
    n->target = strdup("");
    n->color = strdup("");
    n->background = strdup("");
    n->font = strdup("");
    return n;
}

void node_free_props(node *n)
{
    free(n->name);
    free(n->target);
    free(n->color);
    free(n->background);
    free(n->font);
}

void node_open(comp *c, node *n)
{
    n->ready = 0;
    n->xf_w = n->xf_h = 0;
    if (!n->enabled) {
        node_set_state(c, n, NS_OFF, NULL);
        return;
    }
    node_set_state(c, n, NS_PENDING, "opening");
    source_table[n->type]->open(c, n);
    comp_changed(c);
}

void node_close(comp *c, node *n)
{
    source_table[n->type]->close(c, n);
    n->pict = None;
    n->ready = 0;
    n->sw = n->sh = 0;
    n->xf_w = n->xf_h = 0;
    node_set_state(c, n, NS_OFF, NULL);
    comp_changed(c);
}

node *node_find(comp *c, int id)
{
    for (int i = 0; i < c->n_nodes; i++)
        if (c->nodes[i]->id == id) return c->nodes[i];
    return NULL;
}

static int cmp_z(const void *a, const void *b)
{
    const node *x = *(node *const *)a, *y = *(node *const *)b;
    if (x->z != y->z) return x->z < y->z ? -1 : 1;
    return x->id < y->id ? -1 : x->id > y->id;
}

void nodes_sort(comp *c)
{
    qsort(c->nodes, (size_t)c->n_nodes, sizeof *c->nodes, cmp_z);
}

/* Z values are kept dense (0..n-1) so "order" and "z" always agree. */
void nodes_renumber(comp *c)
{
    nodes_sort(c);
    for (int i = 0; i < c->n_nodes; i++) c->nodes[i]->z = i;
}

/* ---- output surface ---- */

static void free_output(comp *c)
{
    if (c->back_pict) XRenderFreePicture(c->dpy, c->back_pict);
    if (c->back) XFreePixmap(c->dpy, c->back);
    c->back_pict = None;
    c->back = None;
}

static int setup_output(comp *c)
{
    XWindowAttributes ra;
    free_output(c);
    XGetWindowAttributes(c->dpy, c->root, &ra);
    c->rw = ra.width;
    c->rh = ra.height;
    c->depth = ra.depth;
    c->visual = ra.visual;
    c->root_fmt = XRenderFindVisualFormat(c->dpy, c->visual);
    /* The output frame must match the root exactly: anything else would be
     * served with the wrong stride or channel layout. */
    if (!c->root_fmt || c->root_fmt->depth != c->depth || c->rw <= 0 || c->rh <= 0) {
        logmsg(c, 0, "root %dx%d depth %d has no usable render format", c->rw, c->rh, c->depth);
        return -1;
    }
    c->back = XCreatePixmap(c->dpy, c->root, (unsigned)c->rw, (unsigned)c->rh, (unsigned)c->depth);
    c->back_pict = XRenderCreatePicture(c->dpy, c->back, c->root_fmt, 0, NULL);
    comp_mark_dirty(c);
    return 0;
}

static int setup_overlay(comp *c)
{
    XWindowAttributes oa;
    XRenderPictFormat *fmt;
    c->overlay = XCompositeGetOverlayWindow(c->dpy, c->root);
    if (!c->overlay) return -1;
    /* Input passes through the overlay to the windows below it. */
    XserverRegion empty = XFixesCreateRegion(c->dpy, NULL, 0);
    XFixesSetWindowShapeRegion(c->dpy, c->overlay, ShapeInput, 0, 0, empty);
    XFixesDestroyRegion(c->dpy, empty);
    XSelectInput(c->dpy, c->overlay, ExposureMask);
    XGetWindowAttributes(c->dpy, c->overlay, &oa);
    fmt = XRenderFindVisualFormat(c->dpy, oa.visual);
    if (!fmt || oa.depth != c->depth) {
        logmsg(c, 0, "overlay visual does not match the root");
        return -1;
    }
    XRenderPictureAttributes pa = { .subwindow_mode = IncludeInferiors };
    c->out_pict = XRenderCreatePicture(c->dpy, c->overlay, fmt, CPSubwindowMode, &pa);
    return 0;
}

static void setup_argb(comp *c)
{
    XVisualInfo vi;
    c->argb_fmt = XRenderFindStandardFormat(c->dpy, PictStandardARGB32);
    if (XMatchVisualInfo(c->dpy, c->screen, 32, TrueColor, &vi)) {
        XRenderPictFormat *f = XRenderFindVisualFormat(c->dpy, vi.visual);
        if (f && f->type == PictTypeDirect && f->direct.alphaMask) {
            c->argb_visual = vi.visual;
            c->argb_cmap = XCreateColormap(c->dpy, c->root, vi.visual, AllocNone);
        }
    }
}

/* ---- composite ---- */

static void set_scale(comp *c, node *n, int dw, int dh)
{
    if (dw == n->sw && dh == n->sh) {
        if (n->xf_w || n->xf_h) {
            XTransform id = { { { XDoubleToFixed(1), 0, 0 },
                                { 0, XDoubleToFixed(1), 0 },
                                { 0, 0, XDoubleToFixed(1) } } };
            XRenderSetPictureTransform(c->dpy, n->pict, &id);
            XRenderSetPictureFilter(c->dpy, n->pict, FilterNearest, NULL, 0);
            n->xf_w = n->xf_h = 0;
        }
        return;
    }
    if (n->xf_w == dw && n->xf_h == dh) return;
    /* The transform maps destination pixels back to source pixels. */
    XTransform t = { { { XDoubleToFixed((double)n->sw / dw), 0, 0 },
                       { 0, XDoubleToFixed((double)n->sh / dh), 0 },
                       { 0, 0, XDoubleToFixed(1) } } };
    XRenderSetPictureTransform(c->dpy, n->pict, &t);
    XRenderSetPictureFilter(c->dpy, n->pict, FilterBilinear, NULL, 0);
    n->xf_w = dw;
    n->xf_h = dh;
}

static void composite(comp *c)
{
    double t0 = now_s();
    XRenderColor black = { 0, 0, 0, 0xffff };

    for (int i = 0; i < c->n_nodes; i++) {
        node *n = c->nodes[i];
        if (n->enabled && n->state == NS_ACTIVE && source_table[n->type]->prepare)
            source_table[n->type]->prepare(c, n);
    }

    /* Everything below only touches pixels inside the damaged area. */
    if (!c->full) {
        XFixesSetPictureClipRegion(c->dpy, c->back_pict, 0, 0, c->dmg);
        XFixesSetPictureClipRegion(c->dpy, c->out_pict, 0, 0, c->dmg);
    }
    XRenderFillRectangle(c->dpy, PictOpSrc, c->back_pict, &black, 0, 0,
                         (unsigned)c->rw, (unsigned)c->rh);

    for (int i = 0; i < c->n_nodes; i++) {
        node *n = c->nodes[i];
        XRectangle r;
        /* node_dest also rejects sources whose size is out of range */
        if (!node_dest(c, n, &r)) {
            n->drawn.width = n->drawn.height = 0;
            continue;
        }
        n->drawn = r;
        int dx = r.x, dy = r.y, dw = r.width, dh = r.height;

        set_scale(c, n, dw, dh);

        Picture mask = None;
        if (n->opacity < 1.0) {
            XRenderColor a = { 0, 0, 0, (unsigned short)lround(n->opacity * 0xffff) };
            mask = XRenderCreateSolidFill(c->dpy, &a);
        }
        XRenderComposite(c->dpy, PictOpOver, n->pict, mask, c->back_pict,
                         0, 0, 0, 0, dx, dy, (unsigned)dw, (unsigned)dh);
        if (mask) XRenderFreePicture(c->dpy, mask);
    }

    XRenderComposite(c->dpy, PictOpSrc, c->back_pict, None, c->out_pict,
                     0, 0, 0, 0, 0, 0, (unsigned)c->rw, (unsigned)c->rh);
    if (!c->full) {
        XFixesSetPictureClipRegion(c->dpy, c->back_pict, 0, 0, None);
        XFixesSetPictureClipRegion(c->dpy, c->out_pict, 0, 0, None);
    }
    XFixesSetRegion(c->dpy, c->dmg, NULL, 0);
    XFlush(c->dpy);

    c->dirty = 0;
    c->full = 0;
    c->frames++;
    c->last_paint = now_s();
    c->last_paint_ms = (c->last_paint - t0) * 1000.0;
}

static void handle_event(comp *c, XEvent *ev)
{
    if (sources_handle_event(c, ev)) return;
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.window == c->overlay)
            comp_damage_rect(c, ev->xexpose.x, ev->xexpose.y, ev->xexpose.width, ev->xexpose.height);
        break;
    case ConfigureNotify:
        if (ev->xconfigure.window == c->root &&
            (ev->xconfigure.width != c->rw || ev->xconfigure.height != c->rh)) {
            logmsg(c, 1, "root resized to %dx%d", ev->xconfigure.width, ev->xconfigure.height);
            if (setup_output(c)) c->quit = 1;
            comp_changed(c);
        }
        break;
    default:
        break;
    }
}

/* ---- signals ---- */

static void on_signal(int sig)
{
    unsigned char b = (unsigned char)sig;
    int e = errno;
    if (write(sig_pipe[1], &b, 1) < 0) { /* pipe full: a wakeup is already pending */ }
    errno = e;
}

static void setup_signals(void)
{
    struct sigaction sa;
    if (pipe2(sig_pipe, O_CLOEXEC | O_NONBLOCK) < 0) {
        perror("pipe2");
        exit(1);
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGCHLD, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

static void drain_signals(comp *c)
{
    unsigned char b[64];
    ssize_t r;
    while ((r = read(sig_pipe[0], b, sizeof b)) > 0)
        for (ssize_t i = 0; i < r; i++) {
            if (b[i] == SIGCHLD) sources_reap(c);
            else c->quit = 1;
        }
}

/* ---- main ---- */

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-d display] [-s socket] [-p profile] [-r fps] [-a sink] [-w webview] [-v]\n"
            "  -d  X display to composite (default $DISPLAY)\n"
            "  -s  control socket path (default $XDG_RUNTIME_DIR/vout.sock)\n"
            "  -p  profile to load at start\n"
            "  -r  maximum composites per second (default 60)\n"
            "  -a  name of the virtual audio sink (default vout_mix)\n"
            "  -w  web view helper executable (default: webview next to this binary)\n"
            "  -v  more logging (repeat for debug)\n",
            argv0);
}

static char *default_socket(void)
{
    static char buf[512];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && *rt) snprintf(buf, sizeof buf, "%s/vout.sock", rt);
    else snprintf(buf, sizeof buf, "/tmp/vout-%u.sock", (unsigned)getuid());
    return buf;
}

static char *default_webview(void)
{
    static char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 16);
    if (n <= 0) return "webview";
    buf[n] = 0;
    char *slash = strrchr(buf, '/');
    if (!slash) return "webview";
    strcpy(slash + 1, "webview");
    return buf;
}

int main(int argc, char **argv)
{
    static comp C;
    comp *c = &C;
    const char *profile = NULL;
    double fps = 60;
    int opt;

    c->display_name = getenv("DISPLAY");
    c->socket_path = default_socket();
    c->sink_name = "vout_mix";
    c->webview_cmd = default_webview();
    c->next_id = 1;

    while ((opt = getopt(argc, argv, "d:s:p:r:a:w:vh")) != -1) {
        switch (opt) {
        case 'd': c->display_name = optarg; break;
        case 's': c->socket_path = optarg; break;
        case 'p': profile = optarg; break;
        case 'r': fps = atof(optarg); break;
        case 'a': c->sink_name = optarg; break;
        case 'w': c->webview_cmd = optarg; break;
        case 'v': c->verbose++; break;
        default: usage(argv[0]); return opt == 'h' ? 0 : 2;
        }
    }
    if (!c->display_name) {
        fprintf(stderr, "backend: no display given (-d or $DISPLAY)\n");
        return 2;
    }
    if (fps < 1) fps = 1;
    if (fps > 1000) fps = 1000;
    c->min_frame = 1.0 / fps;

    g_comp = c;
    XSetErrorHandler(on_xerror);
    XSetIOErrorHandler(on_xioerror);
    c->dpy = XOpenDisplay(c->display_name);
    if (!c->dpy) {
        fprintf(stderr, "backend: cannot open display %s\n", c->display_name);
        return 1;
    }
    c->screen = DefaultScreen(c->dpy);
    c->root = RootWindow(c->dpy, c->screen);

    int ev, er, major = 0, minor = 0;
    if (!XCompositeQueryExtension(c->dpy, &ev, &er) ||
        !XCompositeQueryVersion(c->dpy, &major, &minor) || (major == 0 && minor < 3)) {
        fprintf(stderr, "backend: Composite >= 0.3 required\n");
        return 1;
    }
    if (!XRenderQueryExtension(c->dpy, &ev, &er)) {
        fprintf(stderr, "backend: Render extension required\n");
        return 1;
    }
    if (!XDamageQueryExtension(c->dpy, &c->damage_event, &c->damage_error)) {
        fprintf(stderr, "backend: Damage extension required\n");
        return 1;
    }
    if (!XFixesQueryExtension(c->dpy, &c->xfixes_event, &c->xfixes_error)) {
        fprintf(stderr, "backend: XFixes extension required\n");
        return 1;
    }

    /* Manual redirection of the root's children fails if another
     * compositing manager owns it; probe once, then release it again:
     * windows are redirected one by one, only when a node binds them. */
    XGrabServer(c->dpy);
    trap_errors(c);
    XCompositeRedirectSubwindows(c->dpy, c->root, CompositeRedirectManual);
    XSelectInput(c->dpy, c->root, SubstructureNotifyMask | StructureNotifyMask);
    int err = untrap_errors(c);
    if (!err) {
        XCompositeUnredirectSubwindows(c->dpy, c->root, CompositeRedirectManual);
        XSync(c->dpy, False);
    }
    XUngrabServer(c->dpy);
    if (err) {
        fprintf(stderr, "backend: cannot redirect windows (another compositor running?)\n");
        return 1;
    }

    if (setup_output(c) || setup_overlay(c)) return 1;
    c->dmg = XFixesCreateRegion(c->dpy, NULL, 0);
    c->scratch = XFixesCreateRegion(c->dpy, NULL, 0);
    setup_argb(c);
    setup_signals();
    sources_init(c);
    if (api_init(c)) return 1;

    if (profile) {
        char e[256];
        if (profile_load(c, profile, e, sizeof e))
            fprintf(stderr, "backend: profile %s: %s\n", profile, e);
    }

    logmsg(c, 0, "compositing %s (%dx%d, depth %d), control socket %s",
           c->display_name, c->rw, c->rh, c->depth, c->socket_path);
    composite(c);

    struct pollfd fds[MAX_POLL];
    node *fd_node[MAX_POLL];
    int xfd = ConnectionNumber(c->dpy);

    while (!c->quit) {
        while (XPending(c->dpy)) {
            XEvent e;
            XNextEvent(c->dpy, &e);
            handle_event(c, &e);
        }

        if (c->dirty) {
            double wait = c->min_frame - (now_s() - c->last_paint);
            if (wait <= 0) composite(c);
        }
        if (c->serial != c->notified) api_notify(c);
        XFlush(c->dpy);

        int nf = 0;
        fds[nf].fd = xfd; fds[nf].events = POLLIN; fd_node[nf++] = NULL;
        fds[nf].fd = sig_pipe[0]; fds[nf].events = POLLIN; fd_node[nf++] = NULL;
        int first_src = nf;
        for (int i = 0; i < c->n_nodes && nf < MAX_POLL - 40; i++) {
            node *n = c->nodes[i];
            const struct source_ops *ops = source_table[n->type];
            int fd = ops->poll_fd && n->enabled ? ops->poll_fd(n) : -1;
            if (fd < 0) continue;
            fds[nf].fd = fd; fds[nf].events = POLLIN; fd_node[nf++] = n;
        }
        int first_api = nf;
        nf += api_fill_pollfds(c, fds + nf, MAX_POLL - nf);

        int timeout = -1;
        if (c->dirty) {
            double wait = c->min_frame - (now_s() - c->last_paint);
            timeout = wait > 0 ? (int)ceil(wait * 1000) : 0;
        }
        int r = poll(fds, (nfds_t)nf, timeout);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (fds[1].revents) drain_signals(c);
        for (int i = first_src; i < first_api; i++) {
            if (!fds[i].revents) continue;
            node *n = fd_node[i];
            /* The node may have been closed by an earlier handler this round. */
            if (node_find(c, n->id) == n && source_table[n->type]->readable)
                source_table[n->type]->readable(c, n);
        }
        api_handle_pollfds(c, fds + first_api, nf - first_api);
        if (fds[0].revents & (POLLERR | POLLHUP)) on_xioerror(c->dpy);
    }

    logmsg(c, 1, "shutting down");
    for (int i = 0; i < c->n_nodes; i++) source_table[c->nodes[i]->type]->close(c, c->nodes[i]);
    sources_shutdown(c);
    api_shutdown(c);
    XCompositeReleaseOverlayWindow(c->dpy, c->root);
    XCloseDisplay(c->dpy);
    return 0;
}
