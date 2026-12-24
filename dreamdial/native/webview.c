/* SPDX-License-Identifier: MPL-2.0 */
/* dreamdial-web - DreamDial's modern interface in a plain desktop window (GTK 3 + WebKitGTK).
 *
 * No browser is involved: the page from dreamdial-gui's local server is shown with the
 * system's WebKitGTK, so no address bar, profiles, password manager or browser notices
 * can appear. WebKitGTK is loaded at run time (dlopen), so this builds without its headers
 * and DreamDial can fall back to the legacy window when it isn't installed (exit code 3).
 *
 * Started by dreamdial-gui with the page URL in DREAMDIAL_URL (not on the command line,
 * where other users could read the token) and optionally --icon FILE.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <glib-unix.h>
#include <gtk/gtk.h>

/* --- the few WebKitGTK functions we use (types kept opaque) --- */
static GtkWidget *(*wk_view_new)(void);
static void (*wk_load_uri)(void *view, const char *uri);
static void (*wk_reload)(void *view);
static const char *(*wk_get_title)(void *view);
static void *(*wk_get_settings)(void *view);
static void (*wk_set_dev_extras)(void *settings, gboolean on);
static void *(*wk_get_context)(void *view);
static void *(*wk_cookie_manager)(void *context);
static void (*wk_cookie_policy)(void *manager, int policy);
static void *(*wk_nav_decision_action)(void *decision);
static void *(*wk_nav_action_request)(void *action);
static const char *(*wk_request_uri)(void *request);
static void (*wk_decision_ignore)(void *decision);
static void (*wk_decision_download)(void *decision);
static gboolean (*wk_mime_supported)(void *decision);
static void (*wk_download_set_destination)(void *download, const char *uri);
static void (*wk_download_cancel)(void *download);
static gboolean (*wk_hit_editable)(void *hit);
static gboolean (*wk_hit_selection)(void *hit);
static void (*wk_set_zoom)(void *view, double zoom);
static gboolean (*wk_fc_multiple)(void *request);
static void (*wk_fc_select)(void *request, const gchar *const *files);
static void (*wk_fc_cancel)(void *request);

enum { NAVIGATION_ACTION = 0, NEW_WINDOW_ACTION = 1, RESPONSE = 2 };   /* WebKitPolicyDecisionType */
enum { COOKIE_ACCEPT_ALWAYS = 0 };                                     /* WebKitCookieAcceptPolicy */

static GtkWidget *win;

static int load_webkit(void)
{
    static const char *NAMES[] = {"libwebkit2gtk-4.1.so.0", "libwebkit2gtk-4.0.so.37", NULL};
    void *h = NULL;
    int i;
    for (i = 0; NAMES[i] && !h; i++)
        h = dlopen(NAMES[i], RTLD_NOW | RTLD_GLOBAL);
    if (!h)
        return 0;
#define SYM(var, name) if (!(*(void **)&var = dlsym(h, name))) return 0
    SYM(wk_view_new, "webkit_web_view_new");
    SYM(wk_load_uri, "webkit_web_view_load_uri");
    SYM(wk_reload, "webkit_web_view_reload");
    SYM(wk_get_title, "webkit_web_view_get_title");
    SYM(wk_get_settings, "webkit_web_view_get_settings");
    SYM(wk_set_dev_extras, "webkit_settings_set_enable_developer_extras");
    SYM(wk_get_context, "webkit_web_view_get_context");
    SYM(wk_cookie_manager, "webkit_web_context_get_cookie_manager");
    SYM(wk_cookie_policy, "webkit_cookie_manager_set_accept_policy");
    SYM(wk_nav_decision_action, "webkit_navigation_policy_decision_get_navigation_action");
    SYM(wk_nav_action_request, "webkit_navigation_action_get_request");
    SYM(wk_request_uri, "webkit_uri_request_get_uri");
    SYM(wk_decision_ignore, "webkit_policy_decision_ignore");
    SYM(wk_decision_download, "webkit_policy_decision_download");
    SYM(wk_mime_supported, "webkit_response_policy_decision_is_mime_type_supported");
    SYM(wk_download_set_destination, "webkit_download_set_destination");
    SYM(wk_download_cancel, "webkit_download_cancel");
    SYM(wk_hit_editable, "webkit_hit_test_result_context_is_editable");
    SYM(wk_hit_selection, "webkit_hit_test_result_context_is_selection");
    SYM(wk_set_zoom, "webkit_web_view_set_zoom_level");
    SYM(wk_fc_multiple, "webkit_file_chooser_request_get_select_multiple");
    SYM(wk_fc_select, "webkit_file_chooser_request_select_files");
    SYM(wk_fc_cancel, "webkit_file_chooser_request_cancel");
#undef SYM
    return 1;
}

/* The page is laid out for a 1080p screen. On taller screens (1440p, 4K at 100 %
 * desktop scaling) everything is zoomed so the window takes the same share of the
 * screen, drawn at the screen's full resolution. With desktop scaling on (4K at
 * 200 %), GTK already reports 1080 logical pixels and handles it: the zoom stays 1.
 * DREAMDIAL_ZOOM=1.5 (0.5 to 4) overrides it. */
static double ui_zoom(GdkRectangle *area)
{
    GdkDisplay *d = gdk_display_get_default();
    GdkMonitor *m = d ? gdk_display_get_primary_monitor(d) : NULL;
    const char *e = getenv("DREAMDIAL_ZOOM");
    double z = 1.0;
    if (!m && d)
        m = gdk_display_get_monitor(d, 0);
    area->x = area->y = 0;
    area->width = 1920;
    area->height = 1080;
    if (m) {
        GdkRectangle g;
        gdk_monitor_get_geometry(m, &g);
        gdk_monitor_get_workarea(m, area);
        z = g.height / 1080.0;
    }
    if (z < 1.0)
        z = 1.0;
    if (z > 3.0)
        z = 3.0;
    if (e && *e) {
        double o = atof(e);
        if (o >= 0.5 && o <= 4.0)
            z = o;
    }
    return (double)(long)(z * 100 + 0.5) / 100;
}

static void open_outside(const char *uri)
{
    if (uri && (g_str_has_prefix(uri, "http://") || g_str_has_prefix(uri, "https://")))
        gtk_show_uri_on_window(GTK_WINDOW(win), uri, GDK_CURRENT_TIME, NULL);
}

/* Links that ask for a new window/tab (target=_blank, window.open) go to the user's
 * browser. Ordinary navigation is left alone, so the Sylverant pages keep working
 * inside their frame. Files the page can't show (VMU saves) are downloaded. */
static gboolean on_decide_policy(void *view, void *decision, int type, gpointer data)
{
    (void)view;
    (void)data;
    if (type == NEW_WINDOW_ACTION) {
        open_outside(wk_request_uri(wk_nav_action_request(wk_nav_decision_action(decision))));
        wk_decision_ignore(decision);
        return TRUE;
    }
    if (type == RESPONSE && !wk_mime_supported(decision)) {
        wk_decision_download(decision);
        return TRUE;
    }
    return FALSE;
}

/* window.open() without a target also arrives here; never make a second WebKit window. */
static GtkWidget *on_create(void *view, void *action, gpointer data)
{
    (void)view;
    (void)data;
    open_outside(wk_request_uri(wk_nav_action_request(action)));
    return NULL;
}

/* No browser right-click menu (Back, Reload, Inspect...), except to copy/paste text. */
static gboolean on_context_menu(void *view, void *menu, GdkEvent *ev, void *hit, gpointer data)
{
    (void)view;
    (void)menu;
    (void)ev;
    (void)data;
    return !(wk_hit_editable(hit) || wk_hit_selection(hit));
}

static gboolean on_decide_destination(void *download, const char *suggested, gpointer data)
{
    GtkWidget *dlg = gtk_file_chooser_dialog_new("Save file", GTK_WINDOW(win), GTK_FILE_CHOOSER_ACTION_SAVE,
                                                 "_Cancel", GTK_RESPONSE_CANCEL, "_Save", GTK_RESPONSE_ACCEPT, NULL);
    (void)data;
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dlg), TRUE);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), suggested && *suggested ? suggested : "download");
    if (g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD))
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD));
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *uri = gtk_file_chooser_get_uri(GTK_FILE_CHOOSER(dlg));
        wk_download_set_destination(download, uri);
        g_free(uri);
    } else {
        wk_download_cancel(download);
    }
    gtk_widget_destroy(dlg);
    return TRUE;
}

/* "Add saves": our own file picker. WebKit's filters by MIME type, and the system knows no
 * type for .VMS/.VMI files, so it would refuse some of them; and it may ignore "multiple".
 * Match by extension (either case) instead, with "All files" as the other choice. */
static gboolean on_file_chooser(void *view, void *request, gpointer data)
{
    static const char *const EXT[] = {"vms", "vmi", "dci", "bin", "vmu", "dcm"};
    GtkWidget *dlg = gtk_file_chooser_dialog_new("Add saves", GTK_WINDOW(win), GTK_FILE_CHOOSER_ACTION_OPEN,
                                                 "_Cancel", GTK_RESPONSE_CANCEL, "_Open", GTK_RESPONSE_ACCEPT, NULL);
    GtkFileFilter *saves = gtk_file_filter_new(), *all = gtk_file_filter_new();
    size_t i;
    (void)view;
    (void)data;
    gtk_file_filter_set_name(saves, "VMU saves (.VMS, .VMI, .DCI, VMU files)");
    for (i = 0; i < sizeof EXT / sizeof EXT[0]; i++) {
        char lo[8], up[8];
        size_t k;
        for (k = 0; EXT[i][k]; k++) {
            lo[k] = EXT[i][k];
            up[k] = (char)(EXT[i][k] - 'a' + 'A');
        }
        lo[k] = up[k] = 0;
        char pl[12], pu[12];
        snprintf(pl, sizeof pl, "*.%s", lo);
        snprintf(pu, sizeof pu, "*.%s", up);
        gtk_file_filter_add_pattern(saves, pl);
        gtk_file_filter_add_pattern(saves, pu);
    }
    gtk_file_filter_set_name(all, "All files");
    gtk_file_filter_add_pattern(all, "*");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), saves);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), all);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dlg), wk_fc_multiple(request));
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        GSList *list = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(dlg)), *l;
        guint n = g_slist_length(list), j = 0;
        const gchar **files = g_new0(const gchar *, n + 1);
        for (l = list; l; l = l->next)
            files[j++] = l->data;
        wk_fc_select(request, files);
        g_free(files);
        g_slist_free_full(list, g_free);
    } else {
        wk_fc_cancel(request);
    }
    gtk_widget_destroy(dlg);
    return TRUE;
}

static void on_download_started(void *context, void *download, gpointer data)
{
    (void)context;
    (void)data;
    g_signal_connect(download, "decide-destination", G_CALLBACK(on_decide_destination), NULL);
}

static void on_title(GObject *view, GParamSpec *spec, gpointer data)
{
    const char *t = wk_get_title(view);
    (void)spec;
    (void)data;
    gtk_window_set_title(GTK_WINDOW(win), t && *t ? t : "DreamDial");
}

/* DreamDial was started again: this is the window it means */
static gboolean on_show(gpointer data)
{
    (void)data;
    gtk_window_present(GTK_WINDOW(win));
    return G_SOURCE_CONTINUE;
}

static void on_close(void *view, gpointer data)
{
    (void)view;
    (void)data;
    gtk_main_quit();
}

static void on_crashed(void *view, int reason, gpointer data)
{
    (void)reason;
    (void)data;
    wk_reload(view);                 /* WebKit's page process died: bring the page back */
}

int main(int argc, char **argv)
{
    const char *url = getenv("DREAMDIAL_URL"), *icon = NULL;
    GtkWidget *view;
    void *ctx;
    GdkRectangle area;
    double zoom;
    int w, h;
    int i;
    for (i = 1; i < argc; i++)
        if (strcmp(argv[i], "--icon") == 0 && i + 1 < argc)
            icon = argv[++i];
    if (!url || !*url) {
        fprintf(stderr, "dreamdial-web is started by dreamdial-gui (needs DREAMDIAL_URL).\n");
        return 2;
    }
    g_set_prgname("dreamdial");      /* WebKit keeps its page data under ~/.local/share/dreamdial */
    g_set_application_name("DreamDial");
    gtk_init(&argc, &argv);
    if (!load_webkit()) {
        fprintf(stderr, "dreamdial-web: WebKitGTK (libwebkit2gtk-4.1) isn't installed.\n");
        return 3;
    }

    zoom = ui_zoom(&area);
    w = (int)(960 * zoom);
    h = (int)(640 * zoom);
    if (w > area.width * 9 / 10)
        w = area.width * 9 / 10;
    if (h > area.height * 9 / 10)
        h = area.height * 9 / 10;
    win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(win), "DreamDial");
    gtk_window_set_default_size(GTK_WINDOW(win), w, h);
    if (icon)
        gtk_window_set_icon_from_file(GTK_WINDOW(win), icon, NULL);
    g_signal_connect(win, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    g_unix_signal_add(SIGUSR2, on_show, NULL);

    view = wk_view_new();
    wk_set_dev_extras(wk_get_settings(view), FALSE);
    wk_set_zoom(view, zoom);
    ctx = wk_get_context(view);
    /* the Sylverant account page logs in inside a frame: needs its own (third-party) cookies */
    wk_cookie_policy(wk_cookie_manager(ctx), COOKIE_ACCEPT_ALWAYS);
    g_signal_connect(ctx, "download-started", G_CALLBACK(on_download_started), NULL);
    g_signal_connect(view, "decide-policy", G_CALLBACK(on_decide_policy), NULL);
    g_signal_connect(view, "run-file-chooser", G_CALLBACK(on_file_chooser), NULL);
    g_signal_connect(view, "create", G_CALLBACK(on_create), NULL);
    g_signal_connect(view, "context-menu", G_CALLBACK(on_context_menu), NULL);
    g_signal_connect(view, "notify::title", G_CALLBACK(on_title), NULL);
    g_signal_connect(view, "close", G_CALLBACK(on_close), NULL);
    g_signal_connect(view, "web-process-terminated", G_CALLBACK(on_crashed), NULL);

    gtk_container_add(GTK_CONTAINER(win), view);
    wk_load_uri(view, url);
    gtk_widget_show_all(win);
    gtk_main();
    return 0;
}
