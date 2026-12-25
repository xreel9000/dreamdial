/* SPDX-License-Identifier: MPL-2.0 */
/* gui.h - dreamdial-gui, the app's backend (it replaced dreamdial_gui.py).
 *
 * It serves DreamDial's page (dreamdial/web/index.html) on 127.0.0.1 behind
 * a secret token, runs dreamdial-core as a child program (reading its
 * "@@key value" status lines), keeps the settings file, and opens the window.
 * One thread runs the event loop (gui_http.c); helper threads (the engine's
 * output, closing windows) only post messages into it, so all state below is
 * touched by that thread alone.
 *
 *   gui_ctl.c   settings, state, the engine, what the page is told
 *   gui_http.c  the local web server, /events, the routes, the event loop
 *   gui_main.c  the program: folders, token, windows, quitting
 */
#ifndef DPC_GUI_H
#define DPC_GUI_H

#include <stddef.h>
#include <stdint.h>

#include "../util/json.h"
#include "../platform/plat.h"
#include "../util/version.h"

#define GUI_PATH 1024
#define GUI_APP_VERSION DREAMDIAL_VERSION
#define GUI_RELEASES_PAGE "https://github.com/xreel9000/dreamdial/releases"    /* where to get a new version */
/* DreamPi our port was last compared with (dreamdial_gui.py DREAMPI_COMPARED) */
#define GUI_DREAMPI_COMPARED "2.1 (2026-08-17 build)"

typedef struct {
    char here[GUI_PATH];        /* the dreamdial/ folder: web/, logo, games.json, dcnat.txt, native/ */
    char core[GUI_PATH];        /* dreamdial-core program ("" = not built) */
    char config_dir[GUI_PATH];  /* settings.json, ... (same files as the old Python app) */
    char state_dir[GUI_PATH];   /* the window's place, logs/ */
    char logs_dir[GUI_PATH];    /* state_dir/logs: a folder per day (its log, recorded calls) */
    char data_dir[GUI_PATH];    /* the engine's downloaded redirect list (dcnat.txt) */
    char vmu_dir[GUI_PATH];
    int checkout;               /* run from a source checkout (src/hw next door) */
    char web_app[GUI_PATH];     /* native/dreamdial-web: the page in a plain window */
    char legacy_app[GUI_PATH];  /* native/dreamdial-legacy */
} gui_paths;

/* ---- messages from helper threads to the event loop ---- */
enum {
    MAIL_ENGINE_LINE = 1,       /* gen, text = one line of the engine's output */
    MAIL_ENGINE_EXIT,           /* gen, code */
    MAIL_WINDOW_EXIT,           /* code = the window program's exit code, gen = its number */
    MAIL_WAKE,                  /* nothing: just run the loop (timers changed) */
    MAIL_JOB_DONE,              /* gen = job number, text = the JSON reply (a slow request finished) */
    MAIL_DCNOW_WATCH,           /* code 0 = asked: text = our users.json entry or "null"; -1 = unreachable */
    MAIL_DCNOW_PUSH             /* code 0 = name saved (text = it), -1 = text = why not */
};
void gui_mail_post(int kind, unsigned gen, int code, const char *text);

/* ---- the controller ---- */
typedef struct gui_ctl gui_ctl;

/* emit: send one event (a JSON object as text) to every open page. */
gui_ctl *ctl_new(const gui_paths *paths, void (*emit)(void *ctx, const char *ev), void *ctx);
void ctl_free(gui_ctl *c);

const gui_paths *ctl_paths(const gui_ctl *c);
const json *ctl_settings(const gui_ctl *c);
/* the saved adapter login's password, "" if it isn't for the adapter at host */
const char *ctl_ata_pass(const gui_ctl *c, const char *host);
json *ctl_public_settings(const gui_ctl *c);       /* caller frees */
json *ctl_snapshot(gui_ctl *c);                     /* the first event of /events; caller frees */
/* Settings the page sent: known keys of the right type only; saved to disk. */
void ctl_update_settings(gui_ctl *c, const json *changes);
const char *ctl_dcnow_id(const gui_ctl *c);
int ctl_own_id(const gui_ctl *c);

int ctl_running(const gui_ctl *c);
int ctl_in_call(const gui_ctl *c);                  /* answering or connected */
int ctl_firewall(const gui_ctl *c);                 /* a PLAT_FW_* */
void ctl_start(gui_ctl *c);
void ctl_stop(gui_ctl *c);
/* After Start: what the phone adapter's settings say ("report"); warns if calls can't come in. */
void ctl_ata_checked(gui_ctl *c, const json *report);
/* From the mailbox. Lines/exits of an older engine run (gen) are ignored. */
void ctl_engine_line(gui_ctl *c, unsigned gen, const char *line);
void ctl_engine_exit(gui_ctl *c, unsigned gen, int code);
/* Once a second: the profile push after connecting; every 30 s the play
 * log and (while connected) asking Dreamcast Now what we're playing. */
void ctl_tick(gui_ctl *c);
void ctl_mail(gui_ctl *c, int kind, int code, const char *text);   /* MAIL_DCNOW_* */
json *ctl_playtime(gui_ctl *c);                     /* GET /api/playtime; caller frees */
const char *ctl_own_dcnow_id(const gui_ctl *c);

void ctl_add_log(gui_ctl *c, const char *line);    /* line ends with \n */
void ctl_log_info(gui_ctl *c, const char *text);        /* a line with the time in front */
void ctl_log_details(gui_ctl *c, const char *text);     /* a "details:" line with the time in front */
/* What a look for a new version found (feeds_api_update; copied). asked = by
 * the user in About; at start only good news is logged. */
void ctl_update_checked(gui_ctl *c, const json *found, int asked);
json *ctl_about(gui_ctl *c);                         /* Settings > About; caller frees */
int ctl_legacy_available(const gui_ctl *c);

/* The command line for dreamdial-core (for tests). NULL-terminated, caller
 * frees with ctl_free_args. */
char **ctl_core_args(gui_ctl *c);
void ctl_free_args(char **args);

/* ---- the web server ---- */
typedef struct gui_server gui_server;
typedef struct {
    gui_ctl *ctl;
    const char *token;          /* 32 characters */
    char *page;                 /* index.html with the token filled in */
    size_t page_len;
    /* asked to switch between the modern and legacy windows */
    void (*relaunch)(void *ctx);
    /* DreamDial was started again: bring our window to the front (unless window = 0:
     * that one didn't want one). 0, or -1 = we're closing */
    int (*show)(void *ctx, int window);
    /* a page is closing or reloading */
    void (*bye)(void *ctx);
    void *ctx;
} gui_server_config;

gui_server *gui_server_new(const gui_server_config *cfg, uint16_t port, uint16_t *bound);
void gui_server_free(gui_server *s);
/* Run the loop until gui_server_quit; tick() once a second (may be NULL). */
void gui_server_run(gui_server *s, void (*tick)(void *ctx), void *ctx);
void gui_server_quit(gui_server *s);
size_t gui_server_clients(const gui_server *s);     /* open /events streams */
/* The event-loop side of the mailbox: handler for messages ctl doesn't take. */
void gui_server_on_mail(gui_server *s, void (*fn)(void *ctx, int kind, unsigned gen, int code), void *ctx);
/* The controller is made after the server (it emits through it). */
void gui_server_set_ctl(gui_server *s, gui_ctl *ctl);
void gui_emit(void *server, const char *ev);        /* the ctl_new emit callback */

/* Is the token right and the request really for this PC (Host header)? */
int gui_authorized(const char *token, const char *got, const char *host);

#endif
