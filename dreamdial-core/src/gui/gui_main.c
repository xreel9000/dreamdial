/* SPDX-License-Identifier: MPL-2.0 */
/* gui_main.c - dreamdial-gui: DreamDial's app without Python. See gui.h.
 *
 *   dreamdial-gui [--no-window] [--home DIR] [--port N] [--core PROGRAM]
 *
 * Starts the local web server, opens the window (the page in a plain
 * WebKitGTK window, else the legacy window, else the browser) and quits when
 * the window closes, stopping the engine first (it hangs up). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "../net/https.h"
#include "gui.h"
#include "../util/file.h"
#include "../services/feeds.h"
#include "../services/vmu.h"
#include "../modem/ata.h"

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define EXE ".exe"
#else
#define EXE ""
#include <unistd.h>
#endif

#define IDLE_QUIT_MS 20000      /* no window connected for this long -> stop and quit */
#define BYE_MS 5000             /* a page still connected this long after a goodbye: it was a reload */
#define START_GRACE_MS 30000    /* time for a window to start */
#define STOP_WAIT_MS 25000
#define STOP_WAIT_PORTS_MS 75000        /* with port forwarding: a slow router takes its time to remove them */
#define OTHER_WAIT_MS 90000     /* started again while the other one is still closing */
#define OTHER_SILENT_MS 10000

typedef struct {
    gui_paths paths;
    gui_ctl *ctl;
    gui_server *srv;
    char token[33];
    uint16_t port;
    int windows;                /* our own window programs still open */
    uint64_t bye_at;            /* a page said it was closing; 0 = no */
    unsigned window_gen;
    int modern_gen;             /* number of the modern window (exit 3 or 4: fall back) */
    int legacy_gen;             /* number of the Lite window (can't load: the browser) */
    int bundled_gen;            /* number of the bundled browser window (Windows) */
    uint64_t bundled_at;        /* when it started */
    struct {
        unsigned gen;
        plat_thread *t;
        plat_proc *proc;        /* freed once the waiter is joined */
    } waiters[16];              /* joined when their window closes */
    uint64_t last_client_seen;
    int quitting;
    uint64_t quit_deadline;
    plat_lock *lock;            /* one DreamDial per settings folder: two would overwrite each other's */
} app;

static int is_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

/* a + b; -1 (and "") if it doesn't fit, so a cut-off path is never used. */
static int join(char *out, size_t cap, const char *a, const char *b)
{
    int n = snprintf(out, cap, "%s%c%s", a, PLAT_DIRSEP, b);
    if (n < 0 || (size_t)n >= cap) {
        out[0] = 0;
        return -1;
    }
    return 0;
}

/* Copy, -1 if it doesn't fit. */
static int put(char *out, size_t cap, const char *s)
{
    if (strlen(s) >= cap)
        return -1;
    strcpy(out, s);
    return 0;
}

/* Base folder for our files: Linux $XDG_<kind>_HOME or ~/<fallback>; Windows
 * plat_user_dir(), like dreamdial-core's own files. */
static int user_dir(char *out, size_t cap, const char *xdg, const char *fallback, const char *sub)
{
    int n;
#ifdef _WIN32
    char base[GUI_PATH];
    (void)xdg;
    (void)fallback;
    if (plat_user_dir(base, sizeof base) != 0)
        return -1;
    n = snprintf(out, cap, "%s%s%s", base, sub[0] ? "\\" : "", sub);
#else
    const char *base;
    if ((base = getenv(xdg)) && base[0] == '/')
        n = snprintf(out, cap, "%s/dreamdial%s%s", base, sub[0] ? "/" : "", sub);
    else if ((base = getenv("HOME")) && base[0] == '/')
        n = snprintf(out, cap, "%s/%s/dreamdial%s%s", base, fallback, sub[0] ? "/" : "", sub);
    else
        return -1;
#endif
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}

static int find_paths(gui_paths *p, const char *home, const char *core)
{
    char exe[GUI_PATH], web[GUI_PATH], probe[GUI_PATH], native[GUI_PATH];
    memset(p, 0, sizeof *p);
    if (plat_exe_dir(exe, sizeof exe) != 0)
        return -1;
    /* the dreamdial/ folder: given, next to us (packaged), or the source checkout
     * (we are dreamdial-core/build/dreamdial-gui) */
    if (home) {
        if (put(p->here, sizeof p->here, home) != 0)
            return -1;
    } else if (join(web, sizeof web, exe, "web") == 0 && join(probe, sizeof probe, web, "index.html") == 0 &&
               is_file(probe)) {
        if (put(p->here, sizeof p->here, exe) != 0)
            return -1;
    } else {
        char up1[GUI_PATH], up2[GUI_PATH];
        if (join(up1, sizeof up1, exe, "..") != 0 || join(up2, sizeof up2, up1, "..") != 0 ||
            join(p->here, sizeof p->here, up2, "dreamdial") != 0)
            return -1;
    }
    if (core) {
        if (put(p->core, sizeof p->core, core) != 0)
            return -1;
    } else if (join(probe, sizeof probe, exe, "dreamdial-core" EXE) == 0 && plat_have_program(probe)) {
        put(p->core, sizeof p->core, probe);
    }
    if (user_dir(p->config_dir, sizeof p->config_dir, "XDG_CONFIG_HOME", ".config", "") != 0 ||
        user_dir(p->state_dir, sizeof p->state_dir, "XDG_STATE_HOME", ".local/state", "") != 0 ||
        user_dir(p->data_dir, sizeof p->data_dir, "XDG_DATA_HOME", ".local/share", "") != 0 ||
        user_dir(p->vmu_dir, sizeof p->vmu_dir, "XDG_DATA_HOME", ".local/share", "vmu") != 0)
        return -1;
    if (join(p->logs_dir, sizeof p->logs_dir, p->state_dir, "logs") != 0)
        return -1;
    {                                           /* a source checkout: "build it" hints */
        char up[GUI_PATH], src[GUI_PATH];
        if (join(up, sizeof up, p->here, "..") == 0 && join(src, sizeof src, up, "src") == 0 &&
            join(probe, sizeof probe, src, "hw") == 0 && plat_file_mtime(probe) >= 0)
            p->checkout = 1;
    }
    if (join(native, sizeof native, p->here, "native") != 0 ||
#ifdef _WIN32
        join(p->web_app, sizeof p->web_app, exe, "dreamdial-webview.exe") != 0 ||   /* Windows 10/11: WebView2 */
#else
        join(p->web_app, sizeof p->web_app, native, "dreamdial-web") != 0 ||
#endif
        join(p->legacy_app, sizeof p->legacy_app, native, "dreamdial-legacy" EXE) != 0)
        return -1;
    return 0;
}

static void make_token(char out[33])
{
    static const char b64url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    int i;
    for (i = 0; i < 32; i += 4) {           /* 24 random bytes = 32 characters */
        uint32_t r = plat_random32();
        out[i] = b64url[r & 63];
        out[i + 1] = b64url[(r >> 6) & 63];
        out[i + 2] = b64url[(r >> 12) & 63];
        out[i + 3] = b64url[(r >> 18) & 63];
    }
    out[32] = 0;
}

/* index.html with every __TOKEN__ replaced. Without the XP package's emoji
 * font (browser/NotoEmoji.ttf) its @font-face rule is cut out, so the
 * browser never asks for a font that isn't there. */
static char *load_page(const char *here, const char *token, size_t *len)
{
    static const char cut_a[] = "/*EMOJI-FONT*/", cut_b[] = "/*/EMOJI-FONT*/";
    char web[GUI_PATH + 8], path[GUI_PATH + 32], font[GUI_PATH + 32];
    size_t n;
    char *src, *p, *a, *z;
    jbuf b;
    join(web, sizeof web, here, "web");
    join(path, sizeof path, web, "index.html");
    src = file_read(path, 8 << 20, &n);
    if (!src)
        return NULL;
    join(web, sizeof web, here, "browser");
    join(font, sizeof font, web, "NotoEmoji.ttf");
    if (!is_file(font) && (a = strstr(src, cut_a)) != NULL && (z = strstr(a, cut_b)) != NULL)
        memmove(a, z + sizeof cut_b - 1, strlen(z + sizeof cut_b - 1) + 1);
    jb_init(&b);
    for (p = src;;) {
        char *hit = strstr(p, "__TOKEN__");
        if (!hit) {
            jb_puts(&b, p);
            break;
        }
        jb_add(&b, p, (size_t)(hit - p));
        jb_puts(&b, token);
        p = hit + 9;
    }
    free(src);
    if (b.err) {
        jb_free(&b);
        return NULL;
    }
    *len = b.len;
    return b.p;
}

static const char *icon_path(const app *a, char *out, size_t cap)
{
    static const char *const names[] = {"logo.svg", "logo.png"};
    size_t i;
    for (i = 0; i < 2; i++) {
        join(out, cap, a->paths.here, names[i]);
        if (is_file(out))
            return out;
    }
    return NULL;
}

typedef struct {
    plat_proc *proc;
    unsigned gen;
} window_arg;

static void window_waiter(void *arg)
{
    window_arg w = *(window_arg *)arg;
    int code;
    free(arg);
    code = plat_proc_wait(w.proc);      /* freed by on_mail (quitting may still close it) */
    gui_mail_post(MAIL_WINDOW_EXIT, w.gen, code, NULL);
}

/* Start a window program; secrets go through the environment, not the
 * command line (other users can read that in ps). Returns its number, 0 = failed. */
static unsigned launch(app *a, const char *const *argv, const char *const *env)
{
    window_arg *w;
    plat_thread *t;
    plat_proc *p;
    unsigned gen;
    size_t i;
    if (!plat_have_program(argv[0]))
        return 0;
    p = plat_proc_start(argv, env, 0, NULL, 0);
    if (!p)
        return 0;
    w = malloc(sizeof *w);
    if (!w) {
        plat_proc_free(p);
        return 0;
    }
    w->proc = p;
    w->gen = ++a->window_gen;
    gen = w->gen;
    t = plat_thread_start(window_waiter, w);
    if (!t) {
        free(w);
        plat_proc_free(p);      /* it keeps running; we just don't watch it */
        return 0;
    }
    for (i = 0; i < sizeof a->waiters / sizeof a->waiters[0]; i++) {
        if (!a->waiters[i].t) {
            a->waiters[i].gen = gen;
            a->waiters[i].t = t;
            a->waiters[i].proc = p;
            break;
        }
    }
    /* (more than 16 windows at once: the extra thread is never joined and its
     * window not closed when we quit, which is harmless) */
    a->windows++;
    return gen;
}

static void open_browser(app *a)
{
    char url[128];
    snprintf(url, sizeof url, "http://127.0.0.1:%u/?t=%s", (unsigned)a->port, a->token);
    if (plat_open_url(url) != 0)
        printf("Open this in a web browser: %s\n", url);
}

static int open_legacy(app *a)
{
    char port[16], env_tok[64], icon[GUI_PATH];
    const char *argv[6];
    const char *env[2];
    int n = 0;
    snprintf(port, sizeof port, "%u", (unsigned)a->port);
    snprintf(env_tok, sizeof env_tok, "DREAMDIAL_TOKEN=%s", a->token);
    argv[n++] = a->paths.legacy_app;
    argv[n++] = "--port";
    argv[n++] = port;
    if (icon_path(a, icon, sizeof icon)) {
        argv[n++] = "--icon";
        argv[n++] = icon;
    }
    argv[n] = NULL;
    env[0] = env_tok;
    env[1] = NULL;
    a->legacy_gen = (int)launch(a, argv, env);
    return a->legacy_gen ? 0 : -1;
}

#ifdef _WIN32
/* file:/// URL for a Windows path: forward slashes, anything unusual %-encoded */
static int file_url(char *out, size_t cap, const char *path)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    const char *pre = "file:///";
    if (strlen(pre) >= cap)
        return -1;
    strcpy(out, pre);
    n = strlen(pre);
    for (; *path; path++) {
        unsigned char ch = (unsigned char)*path;
        if (n + 4 >= cap)
            return -1;
        if (ch == '\\')
            out[n++] = '/';
        else if (isalnum(ch) || strchr("/:._-~", ch))
            out[n++] = (char)ch;
        else {
            out[n++] = '%';
            out[n++] = hex[ch >> 4];
            out[n++] = hex[ch & 15];
        }
    }
    out[n] = 0;
    return 0;
}

/* Supermium's chrome://flags live in the profile's "Local State" file, not on
 * the command line: turn off its Windows 10-style title bar (drawn on top of
 * XP's own, so the window showed two sets of buttons). Ours alone, so the list
 * is simply replaced. */
static void bundled_browser_flags(const char *prof)
{
    static const char *const FLAGS[] = {"disable-windows-10-custom-titlebar@1", "force-xp-theme@1"};
    char path[GUI_PATH];
    size_t n = 0, i;
    char *text, *out;
    json *st = NULL, *browser, *list;
    FILE *f;
    if (join(path, sizeof path, prof, "Local State") != 0)
        return;
    if ((text = file_read(path, 4 << 20, &n)) != NULL) {
        st = json_parse(text, n, NULL, 0);
        free(text);
    }
    if (!st || st->type != JSON_OBJ) {
        json_free(st);
        if (!(st = json_new(JSON_OBJ)))
            return;
    }
    browser = json_get(st, "browser");
    if (!browser || browser->type != JSON_OBJ) {
        json_set(st, "browser", json_new(JSON_OBJ));
        browser = json_get(st, "browser");
    }
    list = json_new(JSON_ARR);
    for (i = 0; list && i < sizeof FLAGS / sizeof FLAGS[0]; i++)
        json_push(list, json_new_str(FLAGS[i]));
    if (browser && list && json_set(browser, "enabled_labs_experiments", list) == 0 &&
        (out = json_dump(st, 0)) != NULL) {
        if ((f = fopen(path, "wb")) != NULL) {
            fputs(out, f);
            fclose(f);
        }
        free(out);
    }
    json_free(st);
}

/* The bundled browser (tools/xp-browser/make-lite.sh: a trimmed Supermium,
 * Chromium for XP and up) as the modern window, in app mode with its own
 * profile. The token doesn't go on its command line (other users can read
 * that): a start page in our own folder forwards to the real address.
 * 0 = no bundled browser or it didn't start. */
static unsigned open_bundled_browser(app *a)
{
    char bdir[GUI_PATH], chrome[GUI_PATH], prof[GUI_PATH], start[GUI_PATH], url[GUI_PATH * 3], host[GUI_PATH];
    char arg_app[GUI_PATH * 3 + 8], arg_prof[GUI_PATH + 20];
    const char *argv[26];
    FILE *f;
    int n = 0;
    if (join(bdir, sizeof bdir, a->paths.here, "browser") != 0 || join(chrome, sizeof chrome, bdir, "chrome.exe") != 0 ||
        !is_file(chrome))
        return 0;
    if (plat_mkdir(a->paths.state_dir) != 0 || join(prof, sizeof prof, a->paths.state_dir, "window") != 0 ||
        plat_mkdir(prof) != 0 || join(start, sizeof start, prof, "start.html") != 0)
        return 0;
    bundled_browser_flags(prof);
    if (!(f = fopen(start, "wb")))
        return 0;
    fprintf(f, "<!doctype html><html><head><title>DreamDial</title>"
               "<meta http-equiv=\"refresh\" content=\"0;url=http://127.0.0.1:%u/?t=%s\">"
               "<script>location.replace(\"http://127.0.0.1:%u/?t=%s\")</script></head>"
               "<body style=\"background:#ece9e2\"></body></html>",
            (unsigned)a->port, a->token, (unsigned)a->port, a->token);
    if (fclose(f) != 0 || file_url(url, sizeof url, start) != 0)
        return 0;
    snprintf(arg_app, sizeof arg_app, "--app=%s", url);
    snprintf(arg_prof, sizeof arg_prof, "--user-data-dir=%s", prof);
    /* in our own native window (system title bar) when it is there */
    if (join(host, sizeof host, a->paths.here, "dreamdial-window.exe") == 0 && is_file(host))
        argv[n++] = host;
    argv[n++] = chrome;
    argv[n++] = arg_app;
    argv[n++] = arg_prof;
    argv[n++] = "--window-size=1000,700";
    argv[n++] = "--no-first-run";
    argv[n++] = "--no-default-browser-check";
    argv[n++] = "--disable-extensions";
    argv[n++] = "--disable-default-apps";
    argv[n++] = "--disable-sync";
    argv[n++] = "--disable-background-networking";
    argv[n++] = "--disable-component-update";
    argv[n++] = "--disable-breakpad";
    argv[n++] = "--disable-encryption";        /* Supermium's portable options: no DPAPI / machine id */
    argv[n++] = "--disable-machine-id";
    argv[n++] = "--disable-features=Translate,MediaRouter,OptimizationHints,AutofillServerCommunication";
    argv[n] = NULL;
    return launch(a, argv, NULL);
}
#endif

/* The interface the user picked. Modern: the page in a plain window, else the
 * legacy window, else the browser. Legacy: the native C window. */
static void open_frontend(app *a)
{
    const json *s = ctl_settings(a->ctl);
    char env_url[160], env_dir[GUI_PATH + 32], icon[GUI_PATH];
    const char *argv[4];
    const char *env[3];
    unsigned gen;
    int n = 0;
    if (!strcmp(json_get_str(s, "interface", "modern"), "legacy") && open_legacy(a) == 0)
        return;
#ifdef _WIN32
    if ((gen = open_bundled_browser(a)) != 0) {
        a->bundled_gen = (int)gen;
        a->bundled_at = plat_now_ms();
        return;
    }
#endif
    snprintf(env_url, sizeof env_url, "DREAMDIAL_URL=http://127.0.0.1:%u/?t=%s", (unsigned)a->port, a->token);
    argv[n++] = a->paths.web_app;
    if (icon_path(a, icon, sizeof icon)) {
        argv[n++] = "--icon";
        argv[n++] = icon;
    }
    argv[n] = NULL;
    plat_mkdir(a->paths.state_dir);
    snprintf(env_dir, sizeof env_dir, "DREAMDIAL_VIEW_DIR=%s%cwebview", a->paths.state_dir, PLAT_DIRSEP);
    env[0] = env_url;
    env[1] = env_dir;           /* only the Windows window uses it */
    env[2] = NULL;
    if ((gen = launch(a, argv, env)) != 0) {
        a->modern_gen = (int)gen;
        return;
    }
    if (open_legacy(a) == 0)
        return;
    open_browser(a);
}

static void begin_quit(app *a, const char *why)
{
    if (a->quitting)
        return;
    printf("%s\n", why);
    fflush(stdout);
    a->quitting = 1;
    a->quit_deadline = plat_now_ms() + (json_get_bool(ctl_settings(a->ctl), "port_forwarding", 0) ? STOP_WAIT_PORTS_MS : STOP_WAIT_MS);
    if (ctl_running(a->ctl)) {
        printf("Stopping DreamDial...\n");
        fflush(stdout);
        ctl_stop(a->ctl);
    }
}

/* the system couldn't load the program (a library is missing): 127, or Windows' STATUS_DLL_NOT_FOUND */
static int cant_load(int code) { return code == 127 || (unsigned)code == 0xC0000135u; }

static void on_mail(void *ctx, int kind, unsigned gen, int code)
{
    app *a = ctx;
    size_t i;
    if (kind != MAIL_WINDOW_EXIT)
        return;
    for (i = 0; i < sizeof a->waiters / sizeof a->waiters[0]; i++) {
        if (a->waiters[i].t && a->waiters[i].gen == gen) {
            plat_thread_join(a->waiters[i].t);     /* it posted this as its last act */
            plat_proc_free(a->waiters[i].proc);
            a->waiters[i].t = NULL;
            a->waiters[i].proc = NULL;
        }
    }
    if (a->windows > 0)
        a->windows--;
    if ((int)gen == a->legacy_gen && cant_load(code)) {
        a->legacy_gen = 0;
        printf("The Lite app can't start (a library is missing): opening a web browser instead.\n");
        open_browser(a);
        a->last_client_seen = plat_now_ms() + START_GRACE_MS;
        return;
    }
    if ((code == 3 || code == 4 || cant_load(code)) && (int)gen == a->modern_gen) {
        /* the plain window has no WebKitGTK / WebView2 (3), or it wouldn't start (4): open another one */
        a->modern_gen = 0;
        {
            int legacy = open_legacy(a) == 0;
#ifdef _WIN32
            char msg[240];
            snprintf(msg, sizeof msg, "%s, so %s. Everything works the same.",
                     code == 3 ? "DreamDial's own window needs Microsoft WebView2, which isn't on this PC"
                               : "DreamDial's own window didn't start",
                     legacy ? "this is the Lite app" : "it's open in your web browser");
            ctl_log_info(a->ctl, msg);
            if (code == 3)
                ctl_log_info(a->ctl, "-> To get the window: install WebView2 from Microsoft (search for \"WebView2 Runtime\"), "
                                     "then start DreamDial again.");
#endif
            if (!legacy)
                open_browser(a);
        }
        a->last_client_seen = plat_now_ms() + START_GRACE_MS;
        return;
    }
    if ((int)gen == a->bundled_gen && (code == 5 || (code != 0 && plat_now_ms() - a->bundled_at < 30000))) {
        /* the bundled browser failed to start on this PC (5: twice, see win_window.c): the legacy window, else the
         * user's own browser (XP's Internet Explorer can't show our page) */
        int legacy = open_legacy(a) == 0;
        printf("The built-in window didn't start (exit code %d): opening %s instead.\n", code,
               legacy ? "the Lite app" : "a web browser");
        if (legacy)
            ctl_log_info(a->ctl, "The modern window didn't start on this PC, so this is the Lite app.");
        a->bundled_gen = 0;
        if (!legacy)
            open_browser(a);
        a->last_client_seen = plat_now_ms() + START_GRACE_MS;
        return;
    }
    if (a->windows == 0)
        begin_quit(a, "UI window closed.");
}

/* Close the windows we opened (asked to stop: they'd only show a dead page). */
static void close_windows(app *a)
{
    size_t i;
    for (i = 0; i < sizeof a->waiters / sizeof a->waiters[0]; i++)
        if (a->waiters[i].t)
            plat_proc_terminate(a->waiters[i].proc);
}

static void tick(void *ctx)
{
    app *a = ctx;
    uint64_t now = plat_now_ms();
    if (plat_stop_requested())
        begin_quit(a, "Asked to stop.");
    if (a->quitting) {
        if (!ctl_running(a->ctl) || now >= a->quit_deadline) {
            close_windows(a);       /* the engine has hung up: our windows go too */
            gui_server_quit(a->srv);
        }
        return;
    }
    if (gui_server_clients(a->srv)) {
        if (a->last_client_seen < now)
            a->last_client_seen = now;
        if (a->bye_at && now - a->bye_at > BYE_MS)
            a->bye_at = 0;          /* a reload, or another tab is still open */
    } else if (a->windows == 0 && now > a->last_client_seen && now - a->last_client_seen > IDLE_QUIT_MS &&
               (a->bye_at || !ctl_in_call(a->ctl))) {   /* no goodbye: the browser put the tab to sleep; finish the call */
        begin_quit(a, "UI window closed.");     /* a browser tab has no process to watch */
    }
}

/* the page is closing (or reloading: it's back within BYE_MS then) */
static void bye(void *ctx)
{
    app *a = ctx;
    a->bye_at = plat_now_ms();
}

static void relaunch(void *ctx)
{
    app *a = ctx;
    a->last_client_seen = plat_now_ms() + START_GRACE_MS;   /* don't quit while the other window starts */
    open_frontend(a);
}

/* DreamDial was started again (gui.h's show) */
static int show(void *ctx, int window)
{
    app *a = ctx;
    size_t i;
    if (a->quitting)
        return -1;
    if (!window)
        return 0;
    if (a->windows == 0) {
        relaunch(a);                /* only a browser tab, or --no-window */
    } else if (gui_server_clients(a->srv)) {        /* a window that's still starting comes up by itself */
        for (i = 0; i < sizeof a->waiters / sizeof a->waiters[0]; i++)
            if (a->waiters[i].t)
                plat_proc_show(a->waiters[i].proc);
    }
    return 0;
}

#ifdef _WIN32
/* The window that's open already, to the front. We may do that, the one that owns
 * it may not: Windows only lets the program the user just started. */
static BOOL CALLBACK raise_ours(HWND h, LPARAM found)
{
    char title[64], cls[64];
    if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) || !GetWindowTextA(h, title, sizeof title) || strcmp(title, "DreamDial") ||
        !GetClassNameA(h, cls, sizeof cls) || !strcmp(cls, "CabinetWClass") || !strcmp(cls, "ExploreWClass"))
        return TRUE;                /* (a folder named DreamDial has the same title) */
    if (IsIconic(h))
        ShowWindow(h, SW_RESTORE);
    SetForegroundWindow(h);
    *(int *)found = 1;
    return FALSE;
}
#endif

/* Asks the running DreamDial to show its window. 1 = done, 0 = no answer, -1 = it's closing. */
static int ask_other(const char *lock_path, int window)
{
    char url[64], tok[40] = "", *note, *reply = NULL, err[100];
    const char *headers[3];
    unsigned port = 0;
    https_opts o;
    size_t n;
    int st, r = 0;
    json *v;
    if (!(note = file_read(lock_path, 100, &n)))
        return 0;
    if (sscanf(note, "%u %39s", &port, tok) != 2 || !port || port > 65535) {
        free(note);
        return 0;
    }
    free(note);
    snprintf(url, sizeof url, "http://127.0.0.1:%u/api/show", port);
    headers[0] = "X-Token";
    headers[1] = tok;
    headers[2] = NULL;
    memset(&o, 0, sizeof o);
    o.method = "POST";
    o.url = url;
    o.content_type = "application/json";
    o.body = window ? "{}" : "{\"window\":false}";
    o.body_len = strlen(o.body);
    o.headers = headers;
    o.timeout_ms = 3000;
    st = https_fetch(&o, &reply, &n, err, sizeof err);
    if (st == 200 && (v = json_parse(reply, n, NULL, 0)) != NULL) {
        r = json_get_bool(v, "ok", 0) ? 1 : -1;
        json_free(v);
    }
    free(reply);
    return r;
}

/* Take the settings folder. 0 = it's ours (or can't be locked at all: a folder we can't
 * write to; saving says so then), 1 = DreamDial is open already and has been told. */
static int only_one(app *a, int window)
{
    char path[GUI_PATH];
    uint64_t t0 = plat_now_ms(), now;
    int busy, r = 0;
    plat_mkdirs(a->paths.config_dir);
    if (join(path, sizeof path, a->paths.config_dir, "running.lock") != 0)
        return 0;
    for (;;) {
        if ((a->lock = plat_lock_file(path, &busy)) != NULL || !busy)
            return 0;
        r = ask_other(path, window);
        now = plat_now_ms();
        if (r > 0 || plat_stop_requested() || now - t0 > (r < 0 ? OTHER_WAIT_MS : OTHER_SILENT_MS))
            break;
        plat_sleep_ms(300);
    }
    printf("DreamDial is already open.\n");
#ifdef _WIN32
    {
        int found = 0, i;
        for (i = 0; window && r > 0 && !found && i < 10; i++) {
            if (i)
                Sleep(200);
            EnumWindows(raise_ours, (LPARAM)&found);
        }
        if (window && r <= 0)
            MessageBoxA(NULL, "DreamDial is already open, but it doesn't answer.\n"
                        "Close it, or restart the PC, then try again.", "DreamDial", MB_OK | MB_ICONINFORMATION);
    }
#endif
    return 1;
}

/* Can't start. A double-clicked program on Windows has no console: a message box there. */
static void cant_start(int window, const char *fmt, ...)
{
    char msg[2 * GUI_PATH];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    fprintf(stderr, "dreamdial-gui: %s\n", msg);
#ifdef _WIN32
    if (window && !GetConsoleWindow())
        MessageBoxA(NULL, msg, "DreamDial can't start", MB_OK | MB_ICONERROR);
#else
    (void)window;
#endif
}

static void usage(void)
{
    printf("usage: dreamdial-gui [--no-window] [--home DIR] [--port N] [--core PROG]\n"
           "  --no-window  don't open a window (print the address instead)\n"
           "  --home DIR   the dreamdial folder (web/index.html, games.json ...)\n"
           "  --port N     listen on this port of 127.0.0.1 (default: 45656, or any free one)\n"
           "  --core PROG  the engine to run (default: dreamdial-core next to this program; tests)\n");
}

int main(int argc, char **argv)
{
    static app a;
    gui_server_config cfg;
    const char *home = NULL, *core = NULL;
    int no_window = 0, i;
    unsigned port = 0;

#ifdef _WIN32
    {   /* double-clicked: Windows made a console just for us; let it go (from a
         * command prompt the console is shared and our messages stay there) */
        DWORD ids[2];
        if (GetConsoleProcessList(ids, 2) == 1)
            FreeConsole();
    }
#endif
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-window") || !strcmp(argv[i], "--no-browser")) {
            no_window = 1;
        } else if (!strcmp(argv[i], "--home") && i + 1 < argc) {
            home = argv[++i];
        } else if (!strcmp(argv[i], "--core") && i + 1 < argc) {
            core = argv[++i];
        } else if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            port = (unsigned)strtoul(argv[++i], NULL, 10);
            if (port > 65535) {
                usage();
                return 2;
            }
#ifdef _WIN32
        } else if (!strcmp(argv[i], "--allow-firewall") && argc == 2) {
            /* the copy of us with admin rights (plat_firewall_allow): only our own
             * two programs, never a path from the command line */
            char self[GUI_PATH], dir[GUI_PATH], eng[GUI_PATH];
            DWORD n = GetModuleFileNameA(NULL, self, sizeof self);
            if (!n || n >= sizeof self || plat_exe_dir(dir, sizeof dir) != 0 ||
                join(eng, sizeof eng, dir, "dreamdial-core.exe") != 0)
                return 1;
            return plat_firewall_apply(self, eng) == 0 ? 0 : 1;
#endif
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage();
            return 0;
        } else {
            usage();
            return 2;
        }
    }
    if (plat_init() != 0) {
        cant_start(!no_window, "Windows networking didn't start.");
        return 1;
    }
    plat_stop_watch(0);
    if (feeds_init() != 0) {
        fprintf(stderr, "dreamdial-gui: out of memory\n");
        return 1;
    }
    ata_https = feeds_lan_request;
#ifndef _WIN32
    signal(SIGUSR2, SIG_IGN);       /* our windows start this way too: a "show" that comes too early is harmless */
    if (geteuid() == 0)
        printf("Tip: run DreamDial as your normal user; it needs no admin rights.\n");
#endif
    if (find_paths(&a.paths, home, core) != 0) {
#ifdef _WIN32
        cant_start(!no_window, "DreamDial can't run from this folder: its path is too long, or has characters "
                               "this Windows can't use. Move the DreamDial folder to C:\\DreamDial and try again.");
#else
        cant_start(0, "can't find the user folders (HOME)");
#endif
        return 1;
    }
    if (only_one(&a, !no_window))
        return 0;
    make_token(a.token);
    memset(&cfg, 0, sizeof cfg);
    cfg.token = a.token;
    cfg.page = load_page(a.paths.here, a.token, &cfg.page_len);
    if (!cfg.page) {
        cant_start(!no_window, "Can't read %s%cweb%cindex.html. Extract the whole zip first, and keep all its files together.",
                   a.paths.here, PLAT_DIRSEP, PLAT_DIRSEP);
        return 1;
    }
    cfg.relaunch = relaunch;
    cfg.show = show;
    cfg.bye = bye;
    cfg.ctx = &a;
    a.srv = gui_server_new(&cfg, (uint16_t)port, &a.port);
    if (!a.srv) {
        cant_start(!no_window, "Can't open a port on this PC (127.0.0.1).");
        return 1;
    }
    a.ctl = ctl_new(&a.paths, gui_emit, a.srv);
    if (!a.ctl) {
        fprintf(stderr, "dreamdial-gui: out of memory\n");
        return 1;
    }
    gui_server_set_ctl(a.srv, a.ctl);
    if (a.lock) {
        char note[64];
        snprintf(note, sizeof note, "%u %s\n", (unsigned)a.port, a.token);
        plat_lock_note(a.lock, note);
    }
    gui_server_on_mail(a.srv, on_mail, &a);
    {
        vmu_store st;
        vmu_init(&st, a.paths.vmu_dir);
        vmu_name_folders(&st);
    }

    printf("DreamDial UI: http://127.0.0.1:%u/?t=%s\n", (unsigned)a.port, a.token);
    printf("(closing the window stops DreamDial; Ctrl+C here does too)\n");
    fflush(stdout);
    if (!no_window)
        open_frontend(&a);
    a.last_client_seen = plat_now_ms() + START_GRACE_MS;   /* time for the window to start */

    gui_server_run(a.srv, tick, &a);

    ctl_free(a.ctl);
    gui_server_free(a.srv);
    plat_lock_free(a.lock);
    free(cfg.page);
    return 0;
}
