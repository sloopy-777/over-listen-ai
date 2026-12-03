/* Minimal control panel. It holds no model of its own: every view is
 * rebuilt from API replies and every edit is one API request. Values are
 * sent as typed text; the backend validates and converts them.
 *
 * Rows are shown in stacking order, first row = back (z 0). */
#define _GNU_SOURCE
#include <errno.h>
#include <gtk/gtk.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "json.h"

enum { COL_ENABLED, COL_ID, COL_Z, COL_TYPE, COL_LABEL, COL_STATE, N_COLS };

static struct {
    char sock_path[512];
    int fd;
    FILE *in;
    int ev_fd;
    GIOChannel *ev_chan;
    guint ev_watch, refresh_idle, reorder_idle, reconnect_timer;

    jval *types;     /* reply of "types" */
    jval *nodes;     /* reply of "list" */
    int selected_id;
    int populating;

    GtkWidget *win, *view, *status, *type_combo, *target_combo, *props_box, *props_title;
    GtkWidget *node_stack;
    GtkListStore *store;
    GPtrArray *prop_entries; /* GtkEntry*, name in object data "prop" */
} G = { .fd = -1, .ev_fd = -1, .selected_id = -1 };

static void refresh(void);

/* ------------------------------------------------------------------ */
/* API transport                                                       */
/* ------------------------------------------------------------------ */

static int sock_connect(void)
{
    struct sockaddr_un sa;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", G.sock_path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) { close(fd); return -1; }
    return fd;
}

static void set_status(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void set_status(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *s = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    gtk_label_set_text(GTK_LABEL(G.status), s);
    g_free(s);
}

static void disconnect_main(void)
{
    if (G.in) fclose(G.in);
    else if (G.fd >= 0) close(G.fd);
    G.in = NULL;
    G.fd = -1;
}

/* Send one request line, return the parsed reply (caller frees) or NULL. */
static jval *call(const char *req)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (G.fd < 0) {
            G.fd = sock_connect();
            if (G.fd < 0) { set_status("backend no disponible en %s", G.sock_path); return NULL; }
            G.in = fdopen(G.fd, "r");
        }
        size_t len = strlen(req);
        if (send(G.fd, req, len, MSG_NOSIGNAL) != (ssize_t)len || send(G.fd, "\n", 1, MSG_NOSIGNAL) != 1) {
            disconnect_main();
            continue;
        }
        char *line = NULL;
        size_t cap = 0;
        if (getline(&line, &cap, G.in) <= 0) {
            free(line);
            disconnect_main();
            continue;
        }
        char err[128];
        jval *v = json_parse(line, err, sizeof err);
        free(line);
        if (!v) { set_status("respuesta inválida: %s", err); return NULL; }
        if (!json_bool(v, "ok", 0)) {
            set_status("error: %s", json_str(v, "error", "?"));
            json_free(v);
            return NULL;
        }
        return v;
    }
    set_status("conexión con el backend perdida");
    return NULL;
}

/* Build {"op":op, <extra members>} and call it. extra is raw JSON members. */
static jval *callf(const char *op, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static jval *callf(const char *op, const char *fmt, ...)
{
    jbuf b;
    jb_init(&b);
    jb_obj_open(&b);
    jb_str(&b, "op", op);
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        char *extra = g_strdup_vprintf(fmt, ap);
        va_end(ap);
        jb_raw(&b, ",");
        jb_raw(&b, extra);
        g_free(extra);
    }
    jb_obj_close(&b);
    jval *r = call(b.p);
    jb_free(&b);
    return r;
}

static void call_buf(jbuf *b, int quiet_ok)
{
    jval *r = call(b->p);
    if (r) {
        if (!quiet_ok) set_status("ok");
        json_free(r);
    }
}

/* ---- change events: a second connection subscribed to the backend ---- */

static gboolean do_refresh(gpointer data)
{
    (void)data;
    G.refresh_idle = 0;
    refresh();
    return G_SOURCE_REMOVE;
}

static void queue_refresh(void)
{
    if (!G.refresh_idle) G.refresh_idle = g_timeout_add(30, do_refresh, NULL);
}

static gboolean try_subscribe(gpointer data);

static gboolean on_event(GIOChannel *ch, GIOCondition cond, gpointer data)
{
    (void)data;
    gchar *line = NULL;
    gsize len = 0;
    if (cond & (G_IO_HUP | G_IO_ERR)) goto lost;
    for (;;) {
        GIOStatus st = g_io_channel_read_line(ch, &line, &len, NULL, NULL);
        if (st == G_IO_STATUS_NORMAL) {
            if (strstr(line, "\"event\"")) queue_refresh();
            g_free(line);
            continue;
        }
        if (st == G_IO_STATUS_AGAIN) return G_SOURCE_CONTINUE;
        goto lost;
    }
lost:
    g_io_channel_unref(G.ev_chan);
    G.ev_chan = NULL;
    G.ev_watch = 0;
    set_status("backend desconectado, reintentando...");
    if (!G.reconnect_timer) G.reconnect_timer = g_timeout_add_seconds(2, try_subscribe, NULL);
    return G_SOURCE_REMOVE;
}

static gboolean try_subscribe(gpointer data)
{
    (void)data;
    int fd = sock_connect();
    if (fd < 0) return G_SOURCE_CONTINUE;
    const char *req = "{\"op\":\"subscribe\"}\n";
    if (send(fd, req, strlen(req), MSG_NOSIGNAL) < 0) { close(fd); return G_SOURCE_CONTINUE; }
    G.ev_chan = g_io_channel_unix_new(fd);
    g_io_channel_set_close_on_unref(G.ev_chan, TRUE);
    g_io_channel_set_flags(G.ev_chan, G_IO_FLAG_NONBLOCK, NULL);
    G.ev_watch = g_io_add_watch(G.ev_chan, G_IO_IN | G_IO_HUP | G_IO_ERR, on_event, NULL);
    G.reconnect_timer = 0;
    disconnect_main();
    queue_refresh();
    return G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------ */
/* views                                                               */
/* ------------------------------------------------------------------ */

static const jval *find_node(int id)
{
    const jval *arr = json_get(G.nodes, "nodes");
    for (const jval *n = arr ? arr->child : NULL; n; n = n->next)
        if ((int)json_num(n, "id", -1) == id) return n;
    return NULL;
}

static const jval *find_type(const char *type)
{
    const jval *arr = json_get(G.types, "types");
    for (const jval *t = arr ? arr->child : NULL; t; t = t->next)
        if (!g_strcmp0(json_str(t, "type", ""), type)) return t;
    return NULL;
}

static char *value_text(const jval *v)
{
    if (!v || v->type == J_NULL) return g_strdup("");
    if (v->type == J_STR) return g_strdup(v->str);
    if (v->type == J_BOOL) return g_strdup(v->num ? "true" : "false");
    if (v->type == J_NUM) return g_strdup_printf("%g", v->num);
    return g_strdup("");
}

static void on_apply(GtkButton *b, gpointer data);

static void build_props(void)
{
    GList *kids = gtk_container_get_children(GTK_CONTAINER(G.props_box));
    for (GList *l = kids; l; l = l->next) gtk_widget_destroy(l->data);
    g_list_free(kids);
    g_ptr_array_set_size(G.prop_entries, 0);

    const jval *n = find_node(G.selected_id);
    if (!n) {
        gtk_label_set_text(GTK_LABEL(G.props_title), "Ningún nodo seleccionado");
        return;
    }
    char *title = g_strdup_printf("Nodo %d · %s · %s", G.selected_id, json_str(n, "type", ""),
                                  json_str(n, "state", ""));
    gtk_label_set_text(GTK_LABEL(G.props_title), title);
    g_free(title);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
    int row = 0;
    const jval *t = find_type(json_str(n, "type", ""));
    const jval *props = json_get(t, "props");
    for (const jval *p = props ? props->child : NULL; p; p = p->next, row++) {
        GtkWidget *lab = gtk_label_new(p->str);
        gtk_widget_set_halign(lab, GTK_ALIGN_END);
        GtkWidget *e = gtk_entry_new();
        char *txt = value_text(json_get(n, p->str));
        gtk_entry_set_text(GTK_ENTRY(e), txt);
        g_free(txt);
        gtk_widget_set_hexpand(e, TRUE);
        g_object_set_data_full(G_OBJECT(e), "prop", g_strdup(p->str), g_free);
        g_signal_connect(e, "activate", G_CALLBACK(on_apply), NULL);
        gtk_grid_attach(GTK_GRID(grid), lab, 0, row, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), e, 1, row, 1, 1);
        g_ptr_array_add(G.prop_entries, e);
    }
    gtk_box_pack_start(GTK_BOX(G.props_box), grid, FALSE, FALSE, 0);

    if (t) {
        GtkWidget *hint = gtk_label_new(json_str(t, "hint", ""));
        gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
        gtk_label_set_xalign(GTK_LABEL(hint), 0);
        gtk_widget_set_sensitive(hint, FALSE);
        gtk_box_pack_start(GTK_BOX(G.props_box), hint, FALSE, FALSE, 0);
    }
    const char *reason = json_str(n, "reason", "");
    if (*reason) {
        GtkWidget *r = gtk_label_new(reason);
        gtk_label_set_line_wrap(GTK_LABEL(r), TRUE);
        gtk_label_set_xalign(GTK_LABEL(r), 0);
        gtk_label_set_selectable(GTK_LABEL(r), TRUE);
        gtk_box_pack_start(GTK_BOX(G.props_box), r, FALSE, FALSE, 0);
    }
    GtkWidget *apply = gtk_button_new_with_label("Aplicar");
    g_signal_connect(apply, "clicked", G_CALLBACK(on_apply), NULL);
    gtk_widget_set_halign(apply, GTK_ALIGN_END);
    gtk_box_pack_start(GTK_BOX(G.props_box), apply, FALSE, FALSE, 0);
    gtk_widget_show_all(G.props_box);
}

static void load_types(void);

static void refresh(void)
{
    if (!G.types) load_types();
    jval *r = callf("list", NULL);
    if (!r) return;
    json_free(G.nodes);
    G.nodes = r;

    G.populating = 1;
    gtk_list_store_clear(G.store);
    GtkTreeIter sel_it;
    int have_sel = 0;
    const jval *arr = json_get(G.nodes, "nodes");
    if (arr && arr->type == J_ARR)
        gtk_stack_set_visible_child_name(GTK_STACK(G.node_stack), arr->child ? "nodes" : "empty");
    for (const jval *n = arr ? arr->child : NULL; n; n = n->next) {
        GtkTreeIter it;
        const char *name = json_str(n, "name", "");
        char *label = g_strdup(*name ? name : json_str(n, "target", ""));
        gtk_list_store_append(G.store, &it);
        gtk_list_store_set(G.store, &it,
                           COL_ENABLED, json_bool(n, "enabled", 0),
                           COL_ID, (int)json_num(n, "id", 0),
                           COL_Z, (int)json_num(n, "z", 0),
                           COL_TYPE, json_str(n, "type", ""),
                           COL_LABEL, label,
                           COL_STATE, json_str(n, "state", ""),
                           -1);
        g_free(label);
        if ((int)json_num(n, "id", -1) == G.selected_id) { sel_it = it; have_sel = 1; }
    }
    if (have_sel)
        gtk_tree_selection_select_iter(gtk_tree_view_get_selection(GTK_TREE_VIEW(G.view)), &sel_it);
    else
        G.selected_id = -1;
    G.populating = 0;
    build_props();
}

static void refresh_targets(void)
{
    char *type = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(G.type_combo));
    if (!type) return;
    jbuf b;
    jb_init(&b);
    jb_obj_open(&b);
    jb_str(&b, "op", "targets");
    jb_str(&b, "type", type);
    jb_obj_close(&b);
    jval *r = call(b.p);
    jb_free(&b);
    g_free(type);
    GtkComboBoxText *cb = GTK_COMBO_BOX_TEXT(G.target_combo);
    gtk_combo_box_text_remove_all(cb);
    if (!r) return;
    const jval *arr = json_get(r, "targets");
    for (const jval *t = arr ? arr->child : NULL; t; t = t->next)
        gtk_combo_box_text_append(cb, json_str(t, "target", ""), json_str(t, "label", ""));
    GtkWidget *entry = gtk_bin_get_child(GTK_BIN(G.target_combo));
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), json_str(r, "hint", ""));
    json_free(r);
}

/* ------------------------------------------------------------------ */
/* actions                                                             */
/* ------------------------------------------------------------------ */

static void on_selection(GtkTreeSelection *sel, gpointer data)
{
    (void)data;
    GtkTreeModel *m;
    GtkTreeIter it;
    if (G.populating) return;
    if (gtk_tree_selection_get_selected(sel, &m, &it)) gtk_tree_model_get(m, &it, COL_ID, &G.selected_id, -1);
    else G.selected_id = -1;
    build_props();
}

static void on_toggled(GtkCellRendererToggle *cell, gchar *path, gpointer data)
{
    (void)data;
    GtkTreeIter it;
    int id, en;
    if (!gtk_tree_model_get_iter_from_string(GTK_TREE_MODEL(G.store), &it, path)) return;
    gtk_tree_model_get(GTK_TREE_MODEL(G.store), &it, COL_ID, &id, COL_ENABLED, &en, -1);
    jval *r = callf(en ? "disable" : "enable", "\"id\":%d", id);
    json_free(r);
    refresh();
}

static gboolean send_reorder(gpointer data)
{
    (void)data;
    GtkTreeIter it;
    jbuf b;
    G.reorder_idle = 0;
    jb_init(&b);
    jb_obj_open(&b);
    jb_str(&b, "op", "reorder");
    jb_arr_open(&b, "order");
    gboolean ok = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(G.store), &it);
    while (ok) {
        int id;
        gtk_tree_model_get(GTK_TREE_MODEL(G.store), &it, COL_ID, &id, -1);
        jb_int(&b, NULL, id);
        ok = gtk_tree_model_iter_next(GTK_TREE_MODEL(G.store), &it);
    }
    jb_arr_close(&b);
    jb_obj_close(&b);
    call_buf(&b, 0);
    jb_free(&b);
    refresh();
    return G_SOURCE_REMOVE;
}

/* A drag-and-drop move ends with the source row being deleted. */
static void on_row_deleted(GtkTreeModel *m, GtkTreePath *p, gpointer data)
{
    (void)m; (void)p; (void)data;
    if (!G.populating && !G.reorder_idle) G.reorder_idle = g_idle_add(send_reorder, NULL);
}

static void on_apply(GtkButton *btn, gpointer data)
{
    (void)btn; (void)data;
    if (G.selected_id < 0) return;
    jbuf b;
    jb_init(&b);
    jb_obj_open(&b);
    jb_str(&b, "op", "set");
    jb_int(&b, "id", G.selected_id);
    jb_sub_open(&b, "props");
    for (guint i = 0; i < G.prop_entries->len; i++) {
        GtkEntry *e = g_ptr_array_index(G.prop_entries, i);
        jb_str(&b, g_object_get_data(G_OBJECT(e), "prop"), gtk_entry_get_text(e));
    }
    jb_obj_close(&b);
    jb_obj_close(&b);
    call_buf(&b, 0);
    jb_free(&b);
    refresh();
}

static void on_add(GtkButton *btn, gpointer data)
{
    (void)btn; (void)data;
    char *type = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(G.type_combo));
    const char *id = gtk_combo_box_get_active_id(GTK_COMBO_BOX(G.target_combo));
    const char *text = gtk_entry_get_text(GTK_ENTRY(gtk_bin_get_child(GTK_BIN(G.target_combo))));
    /* a picked suggestion carries its target in the id; typed text is sent as is */
    const char *target = id ? id : text;
    if (!type) return;
    jbuf b;
    jb_init(&b);
    jb_obj_open(&b);
    jb_str(&b, "op", "add");
    jb_sub_open(&b, "node");
    jb_str(&b, "type", type);
    jb_str(&b, "target", target);
    jb_obj_close(&b);
    jb_obj_close(&b);
    jval *r = call(b.p);
    jb_free(&b);
    g_free(type);
    if (r) {
        G.selected_id = (int)json_num(r, "id", -1);
        set_status("nodo %d añadido", G.selected_id);
        json_free(r);
    }
    refresh();
}

static void on_remove(GtkButton *btn, gpointer data)
{
    (void)btn; (void)data;
    if (G.selected_id < 0) return;
    jval *r = callf("remove", "\"id\":%d", G.selected_id);
    if (r) set_status("nodo %d eliminado", G.selected_id);
    json_free(r);
    G.selected_id = -1;
    refresh();
}

static void transfer_profile(const char *path, gboolean save)
{
    jbuf b;
    jb_init(&b);
    jb_obj_open(&b);
    jb_str(&b, "op", save ? "save" : "load");
    jb_str(&b, "path", path);
    jb_obj_close(&b);
    jval *r = call(b.p);
    if (r) set_status("%s %s", save ? "guardado" : "cargado", path);
    json_free(r);
    jb_free(&b);
    refresh();
}

static void on_example(GtkButton *btn, gpointer data)
{
    (void)btn;
    transfer_profile(data, FALSE);
}

static void on_file(GtkButton *btn, gpointer data)
{
    (void)btn;
    int save = GPOINTER_TO_INT(data);
    GtkWidget *dlg = gtk_file_chooser_dialog_new(save ? "Guardar perfil" : "Cargar perfil", GTK_WINDOW(G.win),
                                                 save ? GTK_FILE_CHOOSER_ACTION_SAVE : GTK_FILE_CHOOSER_ACTION_OPEN,
                                                 "_Cancelar", GTK_RESPONSE_CANCEL,
                                                 save ? "_Guardar" : "_Abrir", GTK_RESPONSE_ACCEPT, NULL);
    if (save) gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dlg), TRUE);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        if (path) transfer_profile(path, save);
        g_free(path);
    }
    gtk_widget_destroy(dlg);
}

static void on_refresh_targets(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    refresh_targets();
}

static void on_type_changed(GtkComboBox *cb, gpointer data)
{
    (void)cb; (void)data;
    gtk_entry_set_text(GTK_ENTRY(gtk_bin_get_child(GTK_BIN(G.target_combo))), "");
    refresh_targets();
}

/* ------------------------------------------------------------------ */

static GtkWidget *button(const char *label, GCallback cb, gpointer data)
{
    GtkWidget *b = gtk_button_new_with_label(label);
    g_signal_connect(b, "clicked", cb, data);
    return b;
}

static void build_ui(void)
{
    G.win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(G.win), "Nodos de salida");
    gtk_window_set_default_size(GTK_WINDOW(G.win), 860, 520);
    g_signal_connect(G.win, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(outer), 8);
    gtk_container_add(GTK_CONTAINER(G.win), outer);

    GtkWidget *paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_box_pack_start(GTK_BOX(outer), paned, TRUE, TRUE, 0);

    /* left: node list */
    GtkWidget *left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    G.store = gtk_list_store_new(N_COLS, G_TYPE_BOOLEAN, G_TYPE_INT, G_TYPE_INT, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    G.view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(G.store));
    gtk_tree_view_set_reorderable(GTK_TREE_VIEW(G.view), TRUE);
    GtkCellRenderer *tog = gtk_cell_renderer_toggle_new();
    g_signal_connect(tog, "toggled", G_CALLBACK(on_toggled), NULL);
    gtk_tree_view_append_column(GTK_TREE_VIEW(G.view), gtk_tree_view_column_new_with_attributes("On", tog, "active", COL_ENABLED, NULL));
    const char *heads[] = { NULL, "Id", "Z", "Tipo", "Target / nombre", "Estado" };
    for (int col = COL_ID; col < N_COLS; col++) {
        GtkTreeViewColumn *c = gtk_tree_view_column_new_with_attributes(heads[col], gtk_cell_renderer_text_new(), "text", col, NULL);
        gtk_tree_view_column_set_resizable(c, TRUE);
        if (col == COL_LABEL) gtk_tree_view_column_set_expand(c, TRUE);
        gtk_tree_view_append_column(GTK_TREE_VIEW(G.view), c);
    }
    g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(G.view)), "changed", G_CALLBACK(on_selection), NULL);
    g_signal_connect(G.store, "row-deleted", G_CALLBACK(on_row_deleted), NULL);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(scroll), G.view);
    GtkWidget *hint = gtk_label_new("La primera fila queda al fondo. Arrastra filas para reordenar.");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_widget_set_sensitive(hint, FALSE);
    gtk_box_pack_start(GTK_BOX(list), hint, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(list), scroll, TRUE, TRUE, 0);

    GtkWidget *empty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_valign(empty, GTK_ALIGN_CENTER);
    gtk_container_set_border_width(GTK_CONTAINER(empty), 12);
    GtkWidget *guide = gtk_label_new(
        "«virtual output» muestra la composición y queda negra mientras no tenga fuentes.\n\n"
        "Para probar una fuente, elige «pattern», escribe «bars» y pulsa «Añadir». "
        "Usa «Cargar perfil…» para abrir un perfil guardado.");
    gtk_label_set_xalign(GTK_LABEL(guide), 0);
    gtk_label_set_line_wrap(GTK_LABEL(guide), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(guide), 52);
    gtk_box_pack_start(GTK_BOX(empty), guide, FALSE, FALSE, 0);
    const char *example = g_getenv("VOUT_EXAMPLE_PROFILE");
    if (example && g_file_test(example, G_FILE_TEST_IS_REGULAR)) {
        GtkWidget *example_button = button("Cargar ejemplo", G_CALLBACK(on_example), (gpointer)example);
        gtk_widget_set_halign(example_button, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(empty), example_button, FALSE, FALSE, 0);
    }

    G.node_stack = gtk_stack_new();
    gtk_stack_add_named(GTK_STACK(G.node_stack), list, "nodes");
    gtk_stack_add_named(GTK_STACK(G.node_stack), empty, "empty");
    gtk_box_pack_start(GTK_BOX(left), G.node_stack, TRUE, TRUE, 0);

    GtkWidget *addrow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    G.type_combo = gtk_combo_box_text_new();
    g_signal_connect(G.type_combo, "changed", G_CALLBACK(on_type_changed), NULL);
    G.target_combo = gtk_combo_box_text_new_with_entry();
    gtk_widget_set_hexpand(G.target_combo, TRUE);
    gtk_box_pack_start(GTK_BOX(addrow), G.type_combo, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(addrow), G.target_combo, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(addrow), button("↻", G_CALLBACK(on_refresh_targets), NULL), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(addrow), button("Añadir", G_CALLBACK(on_add), NULL), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(left), addrow, FALSE, FALSE, 0);

    GtkWidget *btnrow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_box_pack_start(GTK_BOX(btnrow), button("Quitar", G_CALLBACK(on_remove), NULL), FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(btnrow), button("Guardar perfil…", G_CALLBACK(on_file), GINT_TO_POINTER(1)), FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(btnrow), button("Cargar perfil…", G_CALLBACK(on_file), GINT_TO_POINTER(0)), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(left), btnrow, FALSE, FALSE, 0);
    gtk_paned_pack1(GTK_PANED(paned), left, TRUE, FALSE);

    /* right: properties */
    GtkWidget *right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_size_request(right, 300, -1);
    G.props_title = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(G.props_title), 0);
    G.props_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_box_pack_start(GTK_BOX(right), G.props_title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(right), G.props_box, FALSE, FALSE, 0);
    gtk_paned_pack2(GTK_PANED(paned), right, FALSE, FALSE);

    G.status = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(G.status), 0);
    gtk_label_set_ellipsize(GTK_LABEL(G.status), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(outer), G.status, FALSE, FALSE, 0);
    G.prop_entries = g_ptr_array_new();
}

static void load_types(void)
{
    jval *r = callf("types", NULL);
    if (!r) return;
    json_free(G.types);
    G.types = r;
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(G.type_combo));
    const jval *arr = json_get(G.types, "types");
    for (const jval *t = arr ? arr->child : NULL; t; t = t->next)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(G.type_combo), json_str(t, "type", ""));
    gtk_combo_box_set_active(GTK_COMBO_BOX(G.type_combo), 0);
}

int main(int argc, char **argv)
{
    const char *path = getenv("VOUT_SOCKET");
    gtk_init(&argc, &argv);
    /* GTK adopts the desktop locale. JSON and editable properties use a decimal point. */
    setlocale(LC_NUMERIC, "C");
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-s") && i + 1 < argc) path = argv[++i];
    if (path) snprintf(G.sock_path, sizeof G.sock_path, "%s", path);
    else {
        const char *rt = g_get_user_runtime_dir();
        snprintf(G.sock_path, sizeof G.sock_path, "%s/vout.sock", rt);
    }
    build_ui();
    gtk_widget_show_all(G.win);
    load_types();
    if (try_subscribe(NULL) == G_SOURCE_CONTINUE) {
        set_status("esperando al backend en %s", G.sock_path);
        G.reconnect_timer = g_timeout_add_seconds(2, try_subscribe, NULL);
    }
    gtk_main();
    return 0;
}
