/* Shared model of the compositor: the node list, the output surface and
 * the hooks each source type implements. */
#ifndef NODE_H
#define NODE_H

#include <X11/Xlib.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <poll.h>
#include <sys/types.h>

#include "json.h"

/* Version of SPEC.md this backend implements (reported by ping/status). */
#define SPEC_VERSION "1.0.0"

enum node_type {
    NT_WINDOW,   /* X11 top-level window, by XID or WM_CLASS */
    NT_REGION,   /* rectangle of the display as it would look uncomposited */
    NT_PATTERN,  /* solid color or generated test pattern */
    NT_IMAGE,    /* static image file */
    NT_TEXT,     /* text notes layer */
    NT_WEB,      /* web view of a URL, hosted as a window on the display */
    NT_VIDEO,    /* V4L2 capture device */
    NT_AUDIO,    /* audio source mixed into the virtual sink */
    NT_COUNT
};

enum node_state {
    NS_OFF,      /* disabled: holds no resources */
    NS_PENDING,  /* enabled, target not available yet (e.g. window not mapped) */
    NS_ACTIVE,   /* contributing to the output */
    NS_INERT     /* target invalid: skipped by the composite, see reason */
};

struct comp;

typedef struct node {
    /* persistent properties (saved in profiles) */
    int id;
    enum node_type type;
    char *name;        /* free label */
    char *target;      /* type-specific selector */
    int z;             /* stacking order, ascending = further back */
    double opacity;    /* 0..1; gain for audio nodes */
    int enabled;
    int has_x, has_y;  /* position given explicitly (windows default to their own) */
    int x, y;
    int w, h;          /* output size; 0 = natural size of the source */
    char *color;       /* foreground / fill color "#rrggbb[aa]" */
    char *background;  /* text background "#rrggbb[aa]" */
    char *font;        /* Xft font pattern for text */

    /* runtime */
    enum node_state state;
    char reason[160];
    Picture pict;      /* source picture the composite reads from */
    int sw, sh;        /* source size in pixels */
    int sx, sy;        /* natural position on the output (window position) */
    int ready;         /* source has produced at least one frame */
    int xf_w, xf_h;    /* scale transform currently set on pict (0 = identity) */
    XRectangle drawn;  /* where the last composite put it (width 0 = nowhere) */
    void *priv;        /* type-specific runtime data */
} node;

/* Per-type behaviour. open() acquires the target and sets state; close()
 * releases everything open() acquired and must be safe to call twice. */
struct source_ops {
    const char *name;
    const char *props;   /* comma list of the properties meaningful for the type */
    const char *hint;    /* one line describing the target syntax */
    void (*open)(struct comp *c, node *n);
    void (*close)(struct comp *c, node *n);
    int (*poll_fd)(node *n);                 /* optional: fd to watch, -1 none */
    void (*readable)(struct comp *c, node *n);
    void (*retune)(struct comp *c, node *n); /* optional: apply opacity without reopen */
    void (*prepare)(struct comp *c, node *n); /* optional: refresh pict before a composite */
    void (*targets)(struct comp *c, jbuf *b); /* optional: suggested targets */
};

extern const struct source_ops *source_table[NT_COUNT];

typedef struct comp {
    Display *dpy;
    const char *display_name;
    int screen;
    Window root;
    int rw, rh, depth;
    Visual *visual;
    XRenderPictFormat *root_fmt;
    XRenderPictFormat *argb_fmt;
    Visual *argb_visual;
    Colormap argb_cmap;

    Window overlay;
    Picture out_pict;        /* overlay window: what root captures see */
    Pixmap back;
    Picture back_pict;       /* frame assembled here, then copied out */

    int damage_event, damage_error;
    int xfixes_event, xfixes_error;

    node **nodes;
    int n_nodes, cap_nodes;
    int next_id;

    int dirty;               /* frame must be recomposed */
    int full;                /* ... entirely, otherwise only within dmg */
    XserverRegion dmg;       /* output area to recompose */
    XserverRegion scratch;
    unsigned long serial;    /* bumped on any change visible through the API */
    unsigned long notified;  /* last serial pushed to subscribers */
    double min_frame;        /* seconds between composites (rate cap) */
    double last_paint;
    unsigned long frames;
    double last_paint_ms;

    /* region nodes need damage on every window */
    int watch_all;
    struct watch *watches;

    const char *socket_path;
    const char *sink_name;
    const char *webview_cmd;
    int verbose;
    int trapping, trapped;
    unsigned long trap_serial;   /* first request covered by the trap */
    int quit;
} comp;

/* backend.c: damage accounting, only changed output area is recomposed */
void comp_mark_dirty(comp *c);        /* whole output */
void comp_changed(comp *c);           /* list change: whole output + notify */
void comp_damage_rect(comp *c, int x, int y, int w, int h);
void comp_damage_node(comp *c, node *n);   /* old and new placement of n */
void comp_damage_region(comp *c, XserverRegion r, int dx, int dy); /* r is consumed as scratch */
int node_dest(comp *c, node *n, XRectangle *r);
void node_set_state(comp *c, node *n, enum node_state st, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
void trap_errors(comp *c);
int untrap_errors(comp *c);           /* returns X error code seen, 0 if none */
void logmsg(comp *c, int level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
double now_s(void);

/* node lifecycle (backend.c) */
node *node_new(comp *c);
void node_free_props(node *n);
void node_open(comp *c, node *n);
void node_close(comp *c, node *n);
node *node_find(comp *c, int id);
void nodes_sort(comp *c);
void nodes_renumber(comp *c);

/* sources.c: X event hooks for window-backed sources */
void sources_init(comp *c);
void sources_shutdown(comp *c);
int sources_handle_event(comp *c, XEvent *ev);   /* 1 if consumed */
void sources_reap(comp *c);
void sources_emergency(comp *c);                 /* no X requests */
void sources_update_watch_all(comp *c);           /* region nodes need every window */
void sources_list_windows(comp *c, jbuf *b);
int parse_color(const char *s, XRenderColor *out);
int parse_type(const char *s);
const char *type_name(int t);

/* api.c */
int api_init(comp *c);
void api_shutdown(comp *c);
int api_fill_pollfds(comp *c, struct pollfd *fds, int max);
void api_handle_pollfds(comp *c, struct pollfd *fds, int n);
void api_notify(comp *c);
int profile_load(comp *c, const char *path, char *err, size_t errlen);
int profile_save(comp *c, const char *path, char *err, size_t errlen);

#endif
