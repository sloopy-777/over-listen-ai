/* Web view helper for "web" nodes.
 *
 *   webview --class CLASS [--size WxH] URL
 *
 * Opens one undecorated window of the given size showing URL, with
 * WM_CLASS set to CLASS so the backend can bind the node to it. Any program
 * that honours the same arguments can replace it (backend -w). */
#include <gtk/gtk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <webkit2/webkit2.h>

int main(int argc, char **argv)
{
    const char *klass = "webview", *url = NULL;
    int w = 1280, h = 720;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--class") && i + 1 < argc) klass = argv[++i];
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &w, &h);
        else url = argv[i];
    }
    if (!url) {
        fprintf(stderr, "usage: %s --class CLASS [--size WxH] URL\n", argv[0]);
        return 2;
    }
    /* WM_CLASS = (prgname, program class) */
    g_set_prgname(klass);
    gdk_set_program_class(klass);
    gtk_init(&argc, &argv);

    GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(win), url);
    gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(win), w, h);
    gtk_window_move(GTK_WINDOW(win), 0, 0);
    g_signal_connect(win, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    GtkWidget *view = webkit_web_view_new();
    gtk_container_add(GTK_CONTAINER(win), view);
    webkit_web_view_load_uri(WEBKIT_WEB_VIEW(view), url);
    gtk_widget_show_all(win);
    gtk_main();
    return 0;
}
