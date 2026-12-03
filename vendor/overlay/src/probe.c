/* Test probe for the compositor.
 *
 *   probe window [-c class] [-C rrggbb] [-A rrggbb] [-g WxH+X+Y] [-t title]
 *       Map a window, paint it with a solid color on every Expose, print its
 *       XID once it is mapped. SIGUSR1 toggles to the alternate color
 *       (exercises Damage), SIGUSR2 toggles the size between WxH and
 *       (W+100)x(H+100), SIGWINCH toggles the position between X,Y and
 *       X+50,Y+50.
 *   probe start [-c class] [-g WxH+X+Y] [-k ms]
 *       Connect, create, map, draw, wait until the server has processed it
 *       all, keep the window for ms milliseconds, exit.
 *   probe bench [-n count] [-g WxH+X+Y] [-k ms]
 *       Repeat "start" in-process and print per-run latency statistics (us).
 *       The hold time (-k) is not part of the measurement; it gives a
 *       compositor time to bind the window before it goes away.
 *   probe grab [-o file.ppm] [-g WxH+X+Y]
 *       Capture the root window (or a rectangle of it) to a PPM file.
 *   probe pixel X Y
 *       Print the root pixel at X,Y as rrggbb.
 *   probe count rrggbb [-g WxH+X+Y]
 *       Print how many root pixels have exactly that color.
 */
#define _GNU_SOURCE
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>

static volatile sig_atomic_t toggle, resize, move;
static void on_winch(int s) { (void)s; move = 1; }
static void on_usr1(int s) { (void)s; toggle = 1; }
static void on_usr2(int s) { (void)s; resize = 1; }

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static Display *open_dpy(void)
{
    Display *d = XOpenDisplay(NULL);
    if (!d) { fprintf(stderr, "probe: cannot open display\n"); exit(1); }
    return d;
}

static void parse_geom(const char *g, int *x, int *y, unsigned *w, unsigned *h)
{
    int fx, fy;
    unsigned fw, fh;
    int m = XParseGeometry(g, &fx, &fy, &fw, &fh);
    if (m & WidthValue) *w = fw;
    if (m & HeightValue) *h = fh;
    if (m & XValue) *x = fx;
    if (m & YValue) *y = fy;
}

static unsigned long rgb_pixel(Display *d, const char *hex)
{
    unsigned long v = strtoul(hex, NULL, 16);
    XColor c = { 0 };
    c.red = (unsigned short)(((v >> 16) & 255) * 257);
    c.green = (unsigned short)(((v >> 8) & 255) * 257);
    c.blue = (unsigned short)((v & 255) * 257);
    c.flags = DoRed | DoGreen | DoBlue;
    XAllocColor(d, DefaultColormap(d, DefaultScreen(d)), &c);
    return c.pixel;
}

static Window make_window(Display *d, const char *klass, const char *title, int x, int y,
                          unsigned w, unsigned h, unsigned long bg)
{
    int s = DefaultScreen(d);
    XSetWindowAttributes a = { 0 };
    a.background_pixel = bg;
    a.event_mask = ExposureMask | StructureNotifyMask;
    /* override_redirect keeps the requested position even if a window
     * manager runs on the display */
    a.override_redirect = True;
    Window win = XCreateWindow(d, RootWindow(d, s), x, y, w, h, 0, CopyFromParent, InputOutput,
                               CopyFromParent, CWBackPixel | CWEventMask | CWOverrideRedirect, &a);
    XClassHint ch = { (char *)klass, (char *)klass };
    XSetClassHint(d, win, &ch);
    XStoreName(d, win, title ? title : klass);
    return win;
}

/* Wait for MapNotify. Expose is not a usable "started" signal here: a
 * window under the overlay that no node shows is fully covered and gets no
 * Expose until it is composed, exactly as under any opaque window. */
static void wait_mapped(Display *d, Window w)
{
    XEvent e;
    do XNextEvent(d, &e); while (!(e.type == MapNotify && e.xmap.window == w));
}

static void paint(Display *d, Window w, unsigned long px)
{
    XWindowAttributes a;
    GC gc = DefaultGC(d, DefaultScreen(d));
    XGetWindowAttributes(d, w, &a);
    XSetForeground(d, gc, px);
    XFillRectangle(d, w, gc, 0, 0, (unsigned)a.width, (unsigned)a.height);
}

static int cmd_window(int argc, char **argv)
{
    const char *klass = "ventana", *color = "ff0000", *alt = "00ff00", *title = NULL;
    int x = 0, y = 0, opt;
    unsigned w = 200, h = 200;
    while ((opt = getopt(argc, argv, "c:C:A:g:t:")) != -1) {
        switch (opt) {
        case 'c': klass = optarg; break;
        case 'C': color = optarg; break;
        case 'A': alt = optarg; break;
        case 'g': parse_geom(optarg, &x, &y, &w, &h); break;
        case 't': title = optarg; break;
        default: return 2;
        }
    }
    Display *d = open_dpy();
    unsigned long px[2] = { rgb_pixel(d, color), rgb_pixel(d, alt) };
    int cur = 0, big = 0, moved = 0;
    /* black background: the color only appears where the client painted */
    Window win = make_window(d, klass, title, x, y, w, h, BlackPixel(d, DefaultScreen(d)));
    signal(SIGUSR1, on_usr1);
    signal(SIGUSR2, on_usr2);
    signal(SIGWINCH, on_winch);
    XMapWindow(d, win);
    wait_mapped(d, win);
    paint(d, win, px[cur]);
    XSync(d, False);
    printf("0x%lx\n", win);
    fflush(stdout);
    for (;;) {
        while (XPending(d)) {
            XEvent e;
            XNextEvent(d, &e);
            if (e.type == Expose && e.xexpose.count == 0) paint(d, win, px[cur]);
        }
        if (toggle) {
            toggle = 0;
            cur ^= 1;
            paint(d, win, px[cur]);
            XSync(d, False);
        }
        if (move) {
            move = 0;
            moved ^= 1;
            XMoveWindow(d, win, x + (moved ? 50 : 0), y + (moved ? 50 : 0));
            XSync(d, False);
        }
        if (resize) {
            resize = 0;
            big ^= 1;
            XResizeWindow(d, win, w + (big ? 100 : 0), h + (big ? 100 : 0));
            XSync(d, False);
        }
        struct pollfd pf = { ConnectionNumber(d), POLLIN, 0 };
        poll(&pf, 1, 20);
    }
}

static int cmd_start(int argc, char **argv)
{
    const char *klass = "ventana-start";
    int x = 0, y = 0, opt, hold = 0;
    unsigned w = 320, h = 240;
    while ((opt = getopt(argc, argv, "c:g:k:")) != -1) {
        if (opt == 'c') klass = optarg;
        else if (opt == 'g') parse_geom(optarg, &x, &y, &w, &h);
        else if (opt == 'k') hold = atoi(optarg);
        else return 2;
    }
    Display *d = open_dpy();
    Window win = make_window(d, klass, NULL, x, y, w, h, BlackPixel(d, DefaultScreen(d)));
    XMapWindow(d, win);
    wait_mapped(d, win);
    XFillRectangle(d, win, DefaultGC(d, DefaultScreen(d)), 0, 0, w, h);
    XSync(d, False);
    if (hold > 0) usleep((useconds_t)hold * 1000);
    XCloseDisplay(d);
    return 0;
}

static int cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static int cmd_bench(int argc, char **argv)
{
    int n = 100, x = 0, y = 0, opt, hold = 0;
    unsigned w = 640, h = 480;
    while ((opt = getopt(argc, argv, "n:g:k:")) != -1) {
        if (opt == 'n') n = atoi(optarg);
        else if (opt == 'g') parse_geom(optarg, &x, &y, &w, &h);
        else if (opt == 'k') hold = atoi(optarg);
        else return 2;
    }
    if (n < 1) n = 1;
    double *t = calloc((size_t)n, sizeof *t), sum = 0;
    for (int i = 0; i < n; i++) {
        double t0 = now_us();
        Display *d = open_dpy();
        Window win = make_window(d, "ventana-bench", NULL, x, y, w, h, BlackPixel(d, DefaultScreen(d)));
        XMapWindow(d, win);
        wait_mapped(d, win);
        /* first frame drawn and acknowledged by the server */
        XFillRectangle(d, win, DefaultGC(d, DefaultScreen(d)), 0, 0, w, h);
        XSync(d, False);
        t[i] = now_us() - t0;
        if (hold > 0) usleep((useconds_t)hold * 1000);
        XCloseDisplay(d);
        sum += t[i];
    }
    qsort(t, (size_t)n, sizeof *t, cmp_d);
    printf("runs=%d mean_us=%.1f median_us=%.1f p90_us=%.1f min_us=%.1f max_us=%.1f\n",
           n, sum / n, t[n / 2], t[(int)(n * 0.9)], t[0], t[n - 1]);
    free(t);
    return 0;
}

static XImage *grab(Display *d, int x, int y, unsigned *w, unsigned *h)
{
    Window root = DefaultRootWindow(d);
    XWindowAttributes a;
    XGetWindowAttributes(d, root, &a);
    if (!*w) *w = (unsigned)a.width;
    if (!*h) *h = (unsigned)a.height;
    return XGetImage(d, root, x, y, *w, *h, AllPlanes, ZPixmap);
}

static unsigned long rgb_of(XImage *img, int x, int y)
{
    unsigned long p = XGetPixel(img, x, y);
    unsigned long r = (p & img->red_mask) >> __builtin_ctzl(img->red_mask);
    unsigned long g = (p & img->green_mask) >> __builtin_ctzl(img->green_mask);
    unsigned long b = (p & img->blue_mask) >> __builtin_ctzl(img->blue_mask);
    return r << 16 | g << 8 | b;
}

static int cmd_grab(int argc, char **argv)
{
    const char *out = "grab.ppm";
    int x = 0, y = 0, opt;
    unsigned w = 0, h = 0;
    while ((opt = getopt(argc, argv, "o:g:")) != -1) {
        if (opt == 'o') out = optarg;
        else if (opt == 'g') parse_geom(optarg, &x, &y, &w, &h);
        else return 2;
    }
    Display *d = open_dpy();
    XImage *img = grab(d, x, y, &w, &h);
    if (!img) { fprintf(stderr, "probe: XGetImage failed\n"); return 1; }
    FILE *f = fopen(out, "wb");
    if (!f) { perror(out); return 1; }
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (unsigned j = 0; j < h; j++)
        for (unsigned i = 0; i < w; i++) {
            unsigned long c = rgb_of(img, (int)i, (int)j);
            unsigned char px[3] = { (unsigned char)(c >> 16), (unsigned char)(c >> 8), (unsigned char)c };
            fwrite(px, 1, 3, f);
        }
    fclose(f);
    printf("%s %ux%u\n", out, w, h);
    return 0;
}

static int cmd_pixel(int argc, char **argv)
{
    if (argc < 3) return 2;
    Display *d = open_dpy();
    unsigned w = 1, h = 1;
    XImage *img = grab(d, atoi(argv[1]), atoi(argv[2]), &w, &h);
    if (!img) return 1;
    printf("%06lx\n", rgb_of(img, 0, 0));
    return 0;
}

static int cmd_count(int argc, char **argv)
{
    if (argc < 2) return 2;
    unsigned long want = strtoul(argv[1], NULL, 16);
    int x = 0, y = 0, opt;
    unsigned w = 0, h = 0;
    optind = 2;
    while ((opt = getopt(argc, argv, "g:")) != -1)
        if (opt == 'g') parse_geom(optarg, &x, &y, &w, &h);
    Display *d = open_dpy();
    XImage *img = grab(d, x, y, &w, &h);
    if (!img) return 1;
    unsigned long n = 0;
    for (unsigned j = 0; j < h; j++)
        for (unsigned i = 0; i < w; i++) n += rgb_of(img, (int)i, (int)j) == want;
    printf("%lu\n", n);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: probe window|start|bench|grab|pixel|count ...\n");
        return 2;
    }
    const char *cmd = argv[1];
    argc--;
    argv++;
    if (!strcmp(cmd, "window")) return cmd_window(argc, argv);
    if (!strcmp(cmd, "start")) return cmd_start(argc, argv);
    if (!strcmp(cmd, "bench")) return cmd_bench(argc, argv);
    if (!strcmp(cmd, "grab")) return cmd_grab(argc, argv);
    if (!strcmp(cmd, "pixel")) return cmd_pixel(argc, argv);
    if (!strcmp(cmd, "count")) return cmd_count(argc, argv);
    fprintf(stderr, "probe: unknown command %s\n", cmd);
    return 2;
}
