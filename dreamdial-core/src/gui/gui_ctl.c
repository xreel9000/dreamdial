/* SPDX-License-Identifier: MPL-2.0 */
/* gui_ctl.c - the GUI backend's controller: settings, starting and stopping the
 * engine, its state, and what the page is told. It also feeds the play log,
 * Dreamcast Now and the handshake speaker. See gui.h.
 *
 * The Discord settings are kept, but nothing reads them yet (hidden for the beta). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
#endif

#include "gui.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../modem/ata.h"
#include "../services/dcnow.h"
#include "../services/dcnow_site.h"
#include "../services/feeds.h"
#include "../services/playlog.h"
#include "../util/file.h"
#include "../util/logs.h"
#include "speaker.h"

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif

#ifndef GUI_BUILD_INFO
#define GUI_BUILD_INFO ""
#endif

#define LOG_KEEP 1000
#define LOG_SNAPSHOT 400

/* ------------------------------------------------------------------ */
/* settings: same keys, types and defaults as dreamdial_gui.py DEFAULTS */
/* ------------------------------------------------------------------ */

typedef enum { S_BOOL, S_STR, S_INT, S_LIST, S_INT_OR_NULL } stype;
typedef struct {
    const char *key;
    stype type;
    const char *s;      /* S_STR default */
    int i;              /* S_BOOL / S_INT default */
} sdef;

static const sdef DEFAULTS[] = {
    {"dcnow", S_BOOL, NULL, 1}, {"fixes", S_BOOL, NULL, 1}, {"download_shaper", S_BOOL, NULL, 0},
    {"dcnet", S_BOOL, NULL, 0},              /* calls go to DCNet (net/dcnet.h) */
    {"port_forwarding", S_BOOL, NULL, 0}, {"pap", S_BOOL, NULL, 0}, {"verbose", S_BOOL, NULL, 0},
    {"theme", S_STR, "console", 0},
    {"accent", S_STR, "", 0},                /* orange, blue (PAL Dreamcasts); "" = the page picks at the first start */
    {"discord", S_BOOL, NULL, 0}, {"discord_app_id", S_STR, "", 0},
    {"device", S_STR, "", 0}, {"username", S_STR, "", 0}, {"email", S_STR, "", 0},
    {"modem", S_STR, "auto", 0}, {"handshake_sound", S_BOOL, NULL, 1},
    {"listen_always", S_BOOL, NULL, 0}, {"record_calls", S_BOOL, NULL, 0}, {"data_only", S_BOOL, NULL, 0},
    {"dial_tone", S_STR, "north-america", 0},
    {"hw_modem_sound", S_BOOL, NULL, 0},     /* hear a hardware modem too (experimental: poor sound) */
    {"modem_volume", S_STR, "medium", 0},    /* a hardware modem's speaker: low, medium, high */
    {"friends", S_LIST, NULL, 0},
    {"dcnow_id", S_STR, "", 0},
    {"interface", S_STR, "modern", 0},
    {"ata_host", S_STR, "", 0}, {"ata_model", S_STR, "", 0}, {"ata_profile", S_STR, "", 0},
    {"ata_user", S_STR, "admin", 0}, {"ata_pass", S_STR, "", 0},
    {"ata_pass_for", S_STR, "", 0},      /* the adapter the login is for (login_for) */
    {"ata_port", S_INT, NULL, 1},
    {"ata_ports", S_INT_OR_NULL, NULL, 0},
    {"ata_gain", S_INT, NULL, -6},
    {"ata_impedance", S_STR, "600", 0},
    {"ata_down_max", S_INT, NULL, 33600},    /* V.34: steadier than V.90 through an adapter; 0 = no cap */
    {"ata_up_max", S_INT, NULL, 26400},      /* 28,800 renegotiates and drops more through an adapter */
    {"ata_level", S_INT, NULL, ATA_LEVEL_DEFAULT},   /* loudest V.90 download signal, dBm0 (ata_levels) */
    {"ata_step_retrain", S_BOOL, NULL, 0},   /* speed step-down -> full retrain (test; off: 14 s gaps, no gain) */
    {"hear_retrains", S_BOOL, NULL, 0},      /* the speaker plays a retrain's training, like an old modem */
    {"log_layout", S_STR, "list", 0},        /* list, under (tech lines under their event), grouped (per call) */
    {"update_check", S_BOOL, NULL, 1},     /* look for a new version once at start */
    {"setup_done", S_BOOL, NULL, 0},       /* the first-time setup was finished or skipped (load_settings) */
    {"vmu_dead_sites", S_BOOL, NULL, 0},   /* one call: in-game browser links (web pages) open VMU Cloud */
    {"vmu_style", S_STR, "flat", 0},       /* VMU Cloud's pictures: "flat" (2D drawings) or "real" (photos) */
};
#define NDEFAULTS (sizeof DEFAULTS / sizeof DEFAULTS[0])

static const char *const SECRET_SETTINGS[] = {"ata_pass", "ata_pass_for"};
static const char *const DIAL_TONE_REGIONS[] = {"north-america", "uk", "europe", "france", "japan"};

static const sdef *find_def(const char *key)
{
    size_t i;
    for (i = 0; i < NDEFAULTS; i++)
        if (!strcmp(DEFAULTS[i].key, key))
            return &DEFAULTS[i];
    return NULL;
}

static json *default_value(const sdef *d)
{
    switch (d->type) {
    case S_BOOL: return json_new_bool(d->i);
    case S_STR: return json_new_str(d->s);
    case S_INT: return json_new_int(d->i);
    case S_LIST: return json_new(JSON_ARR);
    default: return json_new(JSON_NULL);
    }
}

static int type_ok(const sdef *d, const json *v)
{
    switch (d->type) {
    case S_BOOL: return v->type == JSON_BOOL;
    case S_STR: return v->type == JSON_STR;
    case S_INT: return v->type == JSON_NUM && v->is_int && v->i >= -1000000000 && v->i <= 1000000000;
    case S_LIST: return v->type == JSON_ARR;
    case S_INT_OR_NULL:
        return v->type == JSON_NULL || (v->type == JSON_NUM && v->is_int && v->i >= 0 && v->i <= 1000);
    }
    return 0;
}

/* Python's str.strip(): ASCII whitespace at both ends (enough for our fields). */
static json *stripped(const char *s, size_t n, size_t max_chars)
{
    size_t a = 0, b = n, i, chars = 0;
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' || s[a] == '\r' || s[a] == '\f' || s[a] == '\v'))
        a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\n' || s[b - 1] == '\r' ||
                     s[b - 1] == '\f' || s[b - 1] == '\v'))
        b--;
    if (max_chars) {            /* cut at max_chars characters (UTF-8 aware) */
        for (i = a; i < b; i++) {
            if (((unsigned char)s[i] & 0xC0) != 0x80) {
                if (chars == max_chars) {
                    b = i;
                    break;
                }
                chars++;
            }
        }
    }
    return json_new_strn(s + a, b - a);
}

/* A value the page sent, cleaned like update_settings does, or NULL. */
static json *clean_value(const sdef *d, const json *v)
{
    size_t i;
    if (!type_ok(d, v))
        return NULL;
    if (d->type == S_STR)
        return stripped(v->str, v->len, 0);
    if (d->type == S_LIST) {
        json *out = json_new(JSON_ARR);
        for (i = 0; out && i < v->len && out->len < 500; i++) {
            const json *x = &v->items[i];
            json *s;
            if (x->type != JSON_STR)
                continue;
            s = stripped(x->str, x->len, 64);
            if (s && s->len)
                json_push(out, s);
            else
                json_free(s);
        }
        return out;
    }
    return json_copy(v);
}

/* dir + name; -1 (and "") if it doesn't fit, so a cut-off path is never used. */
static int join_path(char *out, size_t cap, const char *dir, const char *name)
{
    int n = snprintf(out, cap, "%s%c%s", dir, PLAT_DIRSEP, name);
    if (n < 0 || (size_t)n >= cap) {
        out[0] = 0;
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* the controller                                                      */
/* ------------------------------------------------------------------ */

struct gui_ctl {
    gui_paths paths;
    void (*emit)(void *ctx, const char *ev);
    void *emit_ctx;

    json *settings;
    char own_id[DCNOW_ID_LEN + 1];
    char id[DCNOW_ID_LEN + 1];

    plat_proc *proc;
    plat_thread *reader;
    unsigned gen;               /* engine run number: messages of older runs are dropped */
    char state[24];
    char *detail;
    char *last_drop;
    char ata_warn[200];         /* on the LCD while waiting: the adapter won't call this PC */
    char last_error[300];       /* the engine's last ERROR line this run ("" = none) */
    char session_log[GUI_PATH]; /* this session's log file ("" = none yet) */
    int stop_asked;
    json *info;
    time_t connected_since;     /* 0 = not connected */

    char *log[LOG_KEEP];
    size_t log_start, log_count;

    json *learned;              /* learned_games.json: host suffix -> game */
    char last_game_host[256];

    /* the Dreamcast Now watch + play log (every WATCH_EVERY s), the profile push */
    playlog *play;
    int64_t next_watch;
    plat_thread *watching;      /* a watch thread is out (joined when its mail comes) */
    time_t push_at;             /* send the profile then (0 = not this call) */
    plat_thread *pushing;

    speaker *spk;               /* the handshake speaker (NULL = nothing to play with) */
    json *update;               /* the last look for a new version, NULL = none yet */
    char update_told[32];       /* the version the log already mentioned */
    int spk_data;               /* this call reached data mode (told the speaker) */

    char modem_cache_port[GUI_PATH];
    char modem_cache_chip[256];
    int modem_cached;
    int settings_locked;        /* settings.json is damaged and still there: never write over it */
    int unsaved;                /* the settings didn't reach the disk (said once) */
    int play_unsaved;           /* the same for the play history */
};

static void ctl_logf(gui_ctl *c, const char *level, const char *fmt, ...);

static void set_str(char **dst, const char *s)
{
    char *n = malloc(strlen(s) + 1);
    if (!n)
        return;
    strcpy(n, s);
    free(*dst);
    *dst = n;
}

static void emit_json(gui_ctl *c, json *ev)
{
    char *text;
    if (!ev)
        return;
    text = json_dump(ev, 0);
    json_free(ev);
    if (text && c->emit)
        c->emit(c->emit_ctx, text);
    free(text);
}

static json *event(const char *type)
{
    json *ev = json_new(JSON_OBJ);
    json_set_str(ev, "type", type);
    return ev;
}

static void save_settings(gui_ctl *c)
{
    char path[GUI_PATH];
    char *text;
    int failed;
    plat_mkdirs(c->paths.config_dir);
    text = json_dump(c->settings, 2);
    failed = !text || c->settings_locked || join_path(path, sizeof path, c->paths.config_dir, "settings.json") != 0 ||
             file_write(path, text, strlen(text), 1) != 0;
    free(text);
    if (failed && !c->unsaved)
        ctl_logf(c, "WARNING", "Your settings aren't being saved: DreamDial can't write to %s", c->paths.config_dir);
    c->unsaved = failed;
}

/* the adapter a login belongs to: another one at the same address is another adapter */
static void login_for(const json *set, char *out, size_t cap)
{
    const char *host = json_get_str(set, "ata_host", "");
    snprintf(out, cap, "%s%s%s", host, host[0] ? " " : "", host[0] ? json_get_str(set, "ata_model", "") : "");
}

static int has_login(const gui_ctl *c)
{
    char now[256];
    login_for(c->settings, now, sizeof now);
    return json_get_str(c->settings, "ata_pass", "")[0] && !strcmp(now, json_get_str(c->settings, "ata_pass_for", ""));
}

const char *ctl_ata_pass(const gui_ctl *c, const char *host)
{
    if (!host[0] || strcmp(host, json_get_str(c->settings, "ata_host", "")) || !has_login(c))
        return "";
    return json_get_str(c->settings, "ata_pass", "");
}

/* After a change: a new password is for the adapter that's picked now; picking
 * another adapter forgets the old one's. */
static void bind_login(gui_ctl *c, const json *changes)
{
    char now[256];
    const char *bound = json_get_str(c->settings, "ata_pass_for", "");
    const json *pass = json_get(changes, "ata_pass"), *user = json_get(changes, "ata_user");
    login_for(c->settings, now, sizeof now);
    if (pass && pass->type == JSON_STR) {
        json_set_str(c->settings, "ata_pass_for", pass->len ? now : "");
    } else if (now[0] && !bound[0] && json_get_str(c->settings, "ata_pass", "")[0]) {
        json_set_str(c->settings, "ata_pass_for", now);     /* typed before any adapter was picked */
    } else if (now[0] && strcmp(now, bound) && json_get_str(c->settings, "ata_pass", "")[0]) {
        json_set_str(c->settings, "ata_pass", "");
        json_set_str(c->settings, "ata_pass_for", "");
        if (!user)
            json_set_str(c->settings, "ata_user", "admin");
    }
}

/* DreamDial has run here before: it left something in the settings folder */
static int used_before(const gui_ctl *c)
{
    static const char *const FILES[] = {"settings.json", "playtime.json", "learned_games.json"};
    char path[GUI_PATH];
    size_t i, n;
    for (i = 0; i < sizeof FILES / sizeof FILES[0]; i++) {
        char *text;
        if (join_path(path, sizeof path, c->paths.config_dir, FILES[i]) == 0 && (text = file_read(path, 1 << 20, &n)) != NULL) {
            free(text);
            return 1;
        }
    }
    return 0;
}

static void load_settings(gui_ctl *c)
{
    char path[GUI_PATH];
    size_t i, n;
    char *text;
    json *file = NULL;
    int damaged = 0;
    c->settings = json_new(JSON_OBJ);
    if (join_path(path, sizeof path, c->paths.config_dir, "settings.json") == 0 && plat_file_mtime(path) >= 0) {
        if ((text = file_read(path, 1 << 20, &n)) != NULL) {
            file = json_parse(text, n, NULL, 0);
            free(text);
        }
        if (!file || file->type != JSON_OBJ) {
            char kept[GUI_PATH + 16];
            json_free(file);
            file = NULL;
            damaged = 1;
            if (file_set_aside(path, kept, sizeof kept) == 0) {
                ctl_logf(c, "WARNING", "Your settings file was damaged, so DreamDial starts with the default settings.");
                ctl_logf(c, "INFO", "-> The damaged file is kept as %s", kept);
            } else {
                c->settings_locked = 1;
                ctl_logf(c, "WARNING", "DreamDial can't read your settings, so it uses the defaults and won't save changes.");
                ctl_logf(c, "INFO", "-> Check %s, then start DreamDial again.", path);
            }
        }
    }
    for (i = 0; i < NDEFAULTS; i++) {
        const json *v = json_get(file, DEFAULTS[i].key);
        json *val = v ? clean_value(&DEFAULTS[i], v) : NULL;
        json_set(c->settings, DEFAULTS[i].key, val ? val : default_value(&DEFAULTS[i]));
    }
    /* files from before the setup existed lack the key: an update never shows it */
    if (!json_get(file, "setup_done") && (damaged || used_before(c)))
        json_set_bool(c->settings, "setup_done", 1);
    /* a login from before it was tied to an adapter: the one that's set up */
    if (file && !json_get(file, "ata_pass_for") && json_get_str(c->settings, "ata_pass", "")[0]) {
        char now[256];
        login_for(c->settings, now, sizeof now);
        json_set_str(c->settings, "ata_pass_for", now);
    }
    json_free(file);
    /* one call only: never carried over from an app that closed in the middle of a call */
    json_set_bool(c->settings, "vmu_dead_sites", 0);
#ifndef __linux__
    /* settings brought over from Linux: the Apple softmodem isn't offered here */
    if (!strcmp(json_get_str(c->settings, "modem", ""), "softv90"))
        json_set_str(c->settings, "modem", "auto");
#endif
}

static const char *S(const gui_ctl *c, const char *key)
{
    return json_get_str(c->settings, key, "");
}

static int B(const gui_ctl *c, const char *key)
{
    return json_get_bool(c->settings, key, 0);
}

static int modem_volume(const gui_ctl *c)
{
    const char *v = S(c, "modem_volume");
    return !strcmp(v, "low") ? 1 : !strcmp(v, "high") ? 3 : 2;
}

static void update_id(gui_ctl *c)
{
    const char *v = S(c, "dcnow_id");
    size_t i;
    if (strlen(v) == DCNOW_ID_LEN && dcnow_valid_id(v)) {
        for (i = 0; i <= DCNOW_ID_LEN; i++)
            c->id[i] = (char)((v[i] >= 'A' && v[i] <= 'F') ? v[i] - 'A' + 'a' : v[i]);
    } else {
        memcpy(c->id, c->own_id, sizeof c->id);
    }
}

static void load_learned(gui_ctl *c)
{
    char path[GUI_PATH];
    size_t n;
    char *text;
    text = join_path(path, sizeof path, c->paths.config_dir, "learned_games.json") == 0
               ? file_read(path, 1 << 20, &n) : NULL;
    c->learned = text ? json_parse(text, n, NULL, 0) : NULL;
    free(text);
    if (!c->learned || c->learned->type != JSON_OBJ) {
        json_free(c->learned);
        c->learned = json_new(JSON_OBJ);
    }
}

/* Dreamcast Now: how often we ask what you're playing, and how long after
 * connecting we send your name. DREAMDIAL_TEST_FEEDS (tests) makes both 1 s. */
#define WATCH_EVERY 30
#define PUSH_AFTER 45
static int test_timing(void)
{
    const char *t = getenv("DREAMDIAL_TEST_FEEDS");
    return t && t[0];
}


/* A new log for this session: logs/<today>/session-HH-MM-SS.log ("" if it can't
 * be made). The engine gets this path, so a session that runs past midnight stays
 * in the day it started. */
static void new_session_log(gui_ctl *c)
{
    if (logs_session_path(c->paths.logs_dir, time(NULL), c->session_log, sizeof c->session_log) != 0)
        c->session_log[0] = 0;
}

/* old days and recordings out (logs.h); said in the app's log if anything went */
static void prune_logs(gui_ctl *c)
{
    logs_pruned p = logs_prune(c->paths.logs_dir, time(NULL));
    if (p.days || p.recordings)
        ctl_logf(c, "INFO", "Cleaned up old logs: %u day%s, %u recording%s (%.0f MB)", p.days, p.days == 1 ? "" : "s",
                 p.recordings, p.recordings == 1 ? "" : "s", (double)p.bytes / (1024.0 * 1024.0));
}

gui_ctl *ctl_new(const gui_paths *paths, void (*emit)(void *ctx, const char *ev), void *ctx)
{
    gui_ctl *c = calloc(1, sizeof *c);
    char lf[GUI_PATH];
    if (!c)
        return NULL;
    c->paths = *paths;
    c->emit = emit;
    c->emit_ctx = ctx;
    load_settings(c);
    if (dcnow_default_id(c->own_id) != 0)
        memset(c->own_id, '0', DCNOW_ID_LEN);       /* no network adapter at all */
    c->own_id[DCNOW_ID_LEN] = 0;
    update_id(c);
    strcpy(c->state, "stopped");
    set_str(&c->detail, "");
    set_str(&c->last_drop, "");
    c->info = json_new(JSON_OBJ);
    json_set_str(c->info, "logfile", c->paths.logs_dir);      /* till a session has its own */
    load_learned(c);
    prune_logs(c);
    if (join_path(lf, sizeof lf, c->paths.config_dir, "playtime.json") == 0)
        c->play = playlog_open(lf);
    if (c->play && playlog_kept(c->play)) {
        ctl_logf(c, "WARNING", "Your play history was damaged, so My play starts empty.");
        ctl_logf(c, "INFO", "-> The damaged file is kept as %s", playlog_kept(c->play));
    }
    if (plat_data_skipped()) {
        ctl_logf(c, "WARNING", "DreamDial can't write to the data folder next to it.");
        ctl_logf(c, "INFO", "-> Your settings and saves are in %s instead.", c->paths.config_dir);
    }
    c->next_watch = (int64_t)time(NULL) + (test_timing() ? 1 : WATCH_EVERY);
    c->spk = speaker_start();
    speaker_set(c->spk, B(c, "handshake_sound"), B(c, "listen_always"));
    if (!c->settings || !c->info || !c->detail || !c->last_drop || !c->learned || !c->play) {
        ctl_free(c);
        return NULL;
    }
    return c;
}

void ctl_free(gui_ctl *c)
{
    size_t i;
    if (!c)
        return;
    if (c->reader) {
        if (c->proc)
            plat_proc_kill(c->proc);    /* it had its time to stop: the reader waits for its end */
        plat_thread_join(c->reader);
    }
    plat_proc_free(c->proc);
    speaker_stop(c->spk);
    for (i = 0; i < c->log_count; i++)
        free(c->log[(c->log_start + i) % LOG_KEEP]);
    json_free(c->settings);
    json_free(c->update);
    json_free(c->info);
    json_free(c->learned);
    playlog_free(c->play);      /* a watch/push thread still out owns only its own copy: left to end */
    free(c->detail);
    free(c->last_drop);
    free(c);
}

const gui_paths *ctl_paths(const gui_ctl *c) { return &c->paths; }
const json *ctl_settings(const gui_ctl *c) { return c->settings; }
const char *ctl_dcnow_id(const gui_ctl *c) { return c->id; }
int ctl_own_id(const gui_ctl *c) { return strcmp(c->id, c->own_id) == 0; }
int ctl_running(const gui_ctl *c) { return c->proc != NULL; }

int ctl_in_call(const gui_ctl *c)
{
    return c->proc && (!strcmp(c->state, "answering") || !strcmp(c->state, "connected"));
}

json *ctl_public_settings(const gui_ctl *c)
{
    json *out = json_copy(c->settings);
    size_t i;
    for (i = 0; i < sizeof SECRET_SETTINGS / sizeof SECRET_SETTINGS[0]; i++)
        json_remove(out, SECRET_SETTINGS[i]);
    json_set_bool(out, "ata_has_pass", has_login(c));
    if (c->unsaved)
        json_set_bool(out, "unsaved", 1);       /* the windows say so */
    return out;
}

/* the running engine follows the "in-game browser redirect" switch live */
static void tell_dead_sites(gui_ctl *c)
{
    if (c->proc) {
        const char *line = B(c, "vmu_dead_sites") ? "dead-sites 1\n" : "dead-sites 0\n";
        plat_proc_write(c->proc, line, strlen(line));
    }
}

/* and the VMU style: the Dreamcast's VMU page shows the same pictures as the app */
static int vmu_photos(const gui_ctl *c)
{
    return !strcmp(S(c, "vmu_style"), "real");
}

static int accent_blue(const gui_ctl *c)
{
    return !strcmp(S(c, "accent"), "blue");
}

void ctl_update_settings(gui_ctl *c, const json *changes)
{
    size_t i;
    int was_blue = accent_blue(c);
    int was_dead = B(c, "vmu_dead_sites"), was_photos = vmu_photos(c);
    if (!changes || changes->type != JSON_OBJ)
        return;
    for (i = 0; i < changes->len; i++) {
        const sdef *d = find_def(changes->keys[i]);
        json *v = d && strcmp(d->key, "ata_pass_for") ? clean_value(d, &changes->items[i]) : NULL;
        if (v)
            json_set(c->settings, d->key, v);
    }
    bind_login(c, changes);
    save_settings(c);
    update_id(c);
    speaker_set(c->spk, B(c, "handshake_sound"), B(c, "listen_always"));   /* live, mid-call too */
    if (vmu_photos(c) != was_photos && c->proc) {
        const char *line = was_photos ? "vmu-2d 1\n" : "vmu-2d 0\n";
        plat_proc_write(c->proc, line, strlen(line));
    }
    if (accent_blue(c) != was_blue && c->proc) {
        const char *line = was_blue ? "vmu-blue 0\n" : "vmu-blue 1\n";
        plat_proc_write(c->proc, line, strlen(line));
    }
    if (B(c, "vmu_dead_sites") != was_dead) {
        tell_dead_sites(c);
        ctl_add_log(c, B(c, "vmu_dead_sites") ? "$ in-game browser redirect on (until hang-up)\n"
                                              : "$ in-game browser redirect off\n");
    }
}

static json *int_or_null(time_t since)
{
    return since ? json_new_int((int64_t)(time(NULL) - since)) : json_new(JSON_NULL);
}

int ctl_legacy_available(const gui_ctl *c)
{
    return c->paths.legacy_app[0] && plat_have_program(c->paths.legacy_app);
}

json *ctl_snapshot(gui_ctl *c)
{
    json *ev = event("snapshot"), *log = json_new(JSON_ARR);
    size_t i, from = c->log_count > LOG_SNAPSHOT ? c->log_count - LOG_SNAPSHOT : 0;
    json_set_str(ev, "state", c->state);
    json_set_str(ev, "detail", c->detail);
    json_set(ev, "info", json_copy(c->info));
    json_set(ev, "settings", ctl_public_settings(c));
    json_set_str(ev, "id", c->id);
    json_set_bool(ev, "own_id", ctl_own_id(c));
    json_set(ev, "connected_for", int_or_null(c->connected_since));
    for (i = from; i < c->log_count; i++)
        json_push(log, json_new_str(c->log[(c->log_start + i) % LOG_KEEP]));
    json_set(ev, "log", log);
    json_set_bool(ev, "running", ctl_running(c));
    json_set_bool(ev, "legacy_available", ctl_legacy_available(c));
#ifdef __linux__
    json_set_bool(ev, "apple_softmodem", 1);        /* SoftV90 on the Apple USB Modem */
#else
    json_set_bool(ev, "apple_softmodem", 0);
#endif
    return ev;
}

/* "12:00:09 INFO    Modem reports: X (x5)" after "12:00:07 INFO    Modem reports: X" (or "(x4)") */
static int counts_up(const char *old, const char *line)
{
    const char *a, *b, *end;
    size_t n;
    if (strlen(old) < 9 || strlen(line) < 9 || line[2] != ':' || old[2] != ':' ||
        !strstr(line, " Modem reports: ") || (end = strstr(line, " (x")) == NULL)
        return 0;
    a = old + 9;
    b = line + 9;
    n = (size_t)(end - b);
    return !strncmp(a, b, n) && (!strncmp(a + n, " (x", 3) || a[n] == '\n' || a[n] == '\r' || !a[n]);
}

void ctl_add_log(gui_ctl *c, const char *line)
{
    char *copy = malloc(strlen(line) + 1);
    json *ev;
    int again = 0;
    if (!copy)
        return;
    strcpy(copy, line);
    if (c->log_count > 0) {
        size_t last = (size_t)(c->log_start + c->log_count - 1) % LOG_KEEP;
        again = counts_up(c->log[last], line);
        if (again) {
            free(c->log[last]);
            c->log[last] = copy;
        }
    }
    if (again) {
        /* took the place of the line before */
    } else if (c->log_count == LOG_KEEP) {
        free(c->log[c->log_start]);
        c->log[c->log_start] = copy;
        c->log_start = (c->log_start + 1) % LOG_KEEP;
    } else {
        c->log[(c->log_start + c->log_count++) % LOG_KEEP] = copy;
    }
    ev = event("log");
    json_set_str(ev, "line", line);
    if (again)
        json_set_bool(ev, "again", 1);
    emit_json(c, ev);
}

static void set_info(gui_ctl *c, const char *key, const char *value)
{
    json *ev;
    json_set_str(c->info, key, value);
    ev = event("info");
    json_set_str(ev, "key", key);
    json_set_str(ev, "value", value);
    emit_json(c, ev);
}

static int is_one_of(const char *s, const char *const *list, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (!strcmp(s, list[i]))
            return 1;
    return 0;
}

static void emit_state(gui_ctl *c, int running)
{
    json *ev = event("state");
    json_set_str(ev, "state", c->state);
    json_set_str(ev, "detail", c->detail);
    json_set(ev, "connected_for", int_or_null(c->connected_since));
    json_set_bool(ev, "running", running);
    emit_json(c, ev);
}

/* a log line in the engine's format ("12:00:00 ERROR   ..."), for the app's own errors */
#if defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
static void ctl_logf(gui_ctl *c, const char *level, const char *fmt, ...)
{
    char msg[900], line[1000], hms[16];
    time_t now = time(NULL);
    struct tm tmv;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
#ifdef _WIN32
    localtime_s(&tmv, &now);
#else
    localtime_r(&now, &tmv);
#endif
    strftime(hms, sizeof hms, "%H:%M:%S", &tmv);
    snprintf(line, sizeof line, "%s %-7s %s\n", hms, level, msg);
    ctl_add_log(c, line);
}

void ctl_log_info(gui_ctl *c, const char *text)
{
    ctl_logf(c, "INFO", "%s", text);
}

void ctl_log_details(gui_ctl *c, const char *text)
{
    ctl_logf(c, "INFO", "details: %s", text);
}

static void set_state(gui_ctl *c, const char *state, const char *detail)
{
    static const char *const CLEARS_DROP[] = {"answering", "connected", "stopped"};
    static const char *const OFFLINE[] = {"listening", "stopped", "ended", "dropped", "error"};
    char det[1200];
    snprintf(det, sizeof det, "%s", detail ? detail : "");
    if (!strcmp(state, "stopped") && !strcmp(c->state, "error") && !c->stop_asked) {
        /* The engine cleans up and reports "stopped" right after an error; keep
         * the error on the LCD so it doesn't vanish in a fraction of a second. */
        state = "error";
        snprintf(det, sizeof det, "%s", c->detail);
    }
    /* No copy of the display text in the log: whoever reports an error logs it
     * with its fix and details (the engine's advice.c, or ctl_logf here). */
    if (!strcmp(state, "dropped"))
        set_str(&c->last_drop, det);
    else if (is_one_of(state, CLEARS_DROP, 3))
        set_str(&c->last_drop, "");
    if (!strcmp(state, "answering")) {
        if (json_get_str(c->info, "speed", "")[0])
            set_info(c, "speed", "");   /* a new call: don't show the last call's speed */
        speaker_new_call(c->spk);
        c->spk_data = 0;
    }
    else if (!strcmp(state, "listening") && !det[0] && c->last_drop[0])
        snprintf(det, sizeof det, "%s Connect again from the Dreamcast.", c->last_drop);
    else if (!strcmp(state, "listening") && !det[0])
        snprintf(det, sizeof det, "%s", c->ata_warn);
    if (!strcmp(state, "answering"))
        c->ata_warn[0] = 0;         /* a call came in: it does work */
    if (strcmp(state, "connected") && json_get_str(c->info, "line", "")[0])
        set_info(c, "line", "");    /* a retrain ends with the call */
    snprintf(c->state, sizeof c->state, "%s", state);
    set_str(&c->detail, det);
    if (!strcmp(state, "connected")) {
        if (!c->spk_data) {         /* no speed line came first: data mode by now anyway */
            speaker_data_mode(c->spk);
            c->spk_data = 1;
        }
        c->connected_since = time(NULL);
        playlog_start(c->play, json_get_str(c->info, "speed", ""), (int64_t)c->connected_since);
        c->push_at = c->connected_since + (test_timing() ? 1 : PUSH_AFTER);
    } else if (is_one_of(state, OFFLINE, 5)) {
        if (c->connected_since && B(c, "vmu_dead_sites")) {   /* one call only: off at hang-up */
            json_set_bool(c->settings, "vmu_dead_sites", 0);
            save_settings(c);
            tell_dead_sites(c);
            set_info(c, "dead_sites", "off");
            ctl_add_log(c, "$ in-game browser redirect off (the call ended)\n");
        }
        c->connected_since = 0;
        c->push_at = 0;
        playlog_stop(c->play, !strcmp(state, "dropped") || !strcmp(state, "error") ? "dropped" : "ended",
                     (int64_t)time(NULL));
        if (json_get_str(c->info, "game", "")[0]) {
            json *ev = event("info");
            json_remove(c->info, "game");
            json_set_str(ev, "key", "game");
            json_set_str(ev, "value", "");
            emit_json(c, ev);
        }
        c->last_game_host[0] = 0;
    }
    emit_state(c, ctl_running(c));
}

/* ---- which game: from the Dreamcast's DNS lookups ---- */


static const char *const KNOWN_GAME_HOSTS[][2] = {
    {"sylverant.net", "Phantasy Star Online (Sylverant)"},
    {"schtserv.com", "Phantasy Star Online (Schthack)"},
};
/* lookups that say nothing about which game is running */
static const char *const GENERIC_HOSTS[] = {"appspot.com", "gamespy.com", "dreamcast.online",
                                            "dreamcastlive.net", "google", "gstatic", "msftncsi", "ntp."};

static void lower(char *s)
{
    for (; *s; s++)
        if (*s >= 'A' && *s <= 'Z')
            *s = (char)(*s - 'A' + 'a');
}

static int host_matches(const char *host, const char *suffix)
{
    size_t h = strlen(host), s = strlen(suffix);
    if (!strcmp(host, suffix))
        return 1;
    return h > s && host[h - s - 1] == '.' && !strcmp(host + h - s, suffix);
}

static const char *game_for_host(const gui_ctl *c, const char *name)
{
    char host[256];
    size_t i, n;
    snprintf(host, sizeof host, "%s", name);
    lower(host);
    n = strlen(host);
    if (n && host[n - 1] == '.')
        host[n - 1] = 0;
    for (i = 0; i < sizeof KNOWN_GAME_HOSTS / sizeof KNOWN_GAME_HOSTS[0]; i++)
        if (host_matches(host, KNOWN_GAME_HOSTS[i][0]))
            return KNOWN_GAME_HOSTS[i][1];
    for (i = 0; i < c->learned->len; i++)
        if (c->learned->items[i].type == JSON_STR && host_matches(host, c->learned->keys[i]))
            return c->learned->items[i].str;
    return NULL;
}

static void saw_lookup(gui_ctl *c, const char *host)
{
    char low[256];
    const char *game;
    size_t i;
    set_info(c, "lookup", host);
    snprintf(low, sizeof low, "%s", host);
    lower(low);
    for (i = 0; i < sizeof GENERIC_HOSTS / sizeof GENERIC_HOSTS[0]; i++)
        if (strstr(low, GENERIC_HOSTS[i]))
            return;
    snprintf(c->last_game_host, sizeof c->last_game_host, "%s", host);
    if ((game = game_for_host(c, host)) != NULL) {
        int pso = strstr(game, "Phantasy Star Online") != NULL;
        char name[256];
        snprintf(name, sizeof name, "%s", game);     /* set_info may not keep game's memory alive */
        set_info(c, "game", name);
        playlog_game(c->play, name, pso ? "PSO" : "", (int64_t)time(NULL));
    }
}

static void on_status(gui_ctl *c, const char *text)
{
    char key[32];
    const char *sp = strchr(text, ' ');
    const char *value = sp ? sp + 1 : "";
    size_t kl = sp ? (size_t)(sp - text) : strlen(text);
    if (kl >= sizeof key)
        return;
    memcpy(key, text, kl);
    key[kl] = 0;
    if (!strcmp(key, "state"))
        set_state(c, value, "");
    else if (!strcmp(key, "error"))
        set_state(c, "error", value);
    else if (!strcmp(key, "dropped"))
        set_state(c, "dropped", value);
    else if (!strcmp(key, "retrain")) {
        /* ~15 s without a connection: the display says so until the next speed */
        if (!strcmp(c->state, "connected")) {
            set_info(c, "line", "retraining");
            if (B(c, "hear_retrains")) {
                speaker_retrain(c->spk);
                c->spk_data = 0;            /* the next speed mutes it again */
            }
        }
    }
    else if (!strcmp(key, "modem") || !strcmp(key, "speed") || !strcmp(key, "dcnow")) {
        if (!strcmp(key, "speed") && json_get_str(c->info, "line", "")[0])
            set_info(c, "line", "");
        if (!strcmp(key, "speed") && !c->spk_data && strcmp(c->state, "listening")) {
            speaker_data_mode(c->spk);   /* the engine's CONNECT: the speaker stops 0.5 s later */
            c->spk_data = 1;
        }
        set_info(c, key, value);
    }
    else if (!strcmp(key, "dns"))
        saw_lookup(c, value);
    else if (!strcmp(key, "fixes"))
        set_info(c, "fixes", !strcmp(value, "on") ? "Active" : "Unavailable on this kernel");
    else if (!strcmp(key, "vmu_url"))
        set_info(c, "vmu", value);
    else if (!strcmp(key, "vmu")) {
        json *ev = event("vmu");
        json_set_str(ev, "what", value);
        emit_json(c, ev);
    }
}

void ctl_engine_line(gui_ctl *c, unsigned gen, const char *line)
{
    if (gen != c->gen || !c->proc)
        return;
    if (line[0] == '@' && line[1] == '@') {
        char t[2048];
        size_t n;
        snprintf(t, sizeof t, "%s", line + 2);
        n = strlen(t);
        while (n && (t[n - 1] == '\n' || t[n - 1] == '\r' || t[n - 1] == ' ' || t[n - 1] == '\t'))
            t[--n] = 0;
        on_status(c, t[0] == ' ' ? t + 1 : t);
        return;
    }
    if (strlen(line) > 17 && !strncmp(line + 8, " ERROR   ", 9)) {     /* "12:00:00 ERROR   ..." */
        size_t n;
        snprintf(c->last_error, sizeof c->last_error, "%s", line + 17);
        n = strlen(c->last_error);
        while (n && (c->last_error[n - 1] == '\n' || c->last_error[n - 1] == '\r'))
            c->last_error[--n] = 0;
    }
    ctl_add_log(c, line);
}

void ctl_engine_exit(gui_ctl *c, unsigned gen, int code)
{
    if (gen != c->gen || !c->proc)
        return;
    if (c->reader) {
        plat_thread_join(c->reader);        /* it posted this as its last act */
        c->reader = NULL;
    }
    plat_proc_free(c->proc);
    c->proc = NULL;
    if (B(c, "vmu_dead_sites")) {           /* one call only: the engine is gone, so is the call */
        json_set_bool(c->settings, "vmu_dead_sites", 0);
        save_settings(c);
        set_info(c, "dead_sites", "off");
        ctl_add_log(c, "$ in-game browser redirect off (DreamDial stopped)\n");
    }
    if (code != 0 && strcmp(c->state, "stopped") && strcmp(c->state, "error")) {
        /* It stopped without telling the display why. Only a crash is surely our bug;
         * anything else we don't know, and we say so instead of guessing a fix. */
        char also[GUI_PATH + 80];
#ifdef _WIN32
        int crashed = code < 0;              /* 0xC0000005 and friends */
#else
        int crashed = code > 128 && code < 160;   /* 128 + signal */
#endif
        snprintf(also, sizeof also, "If it happens again, please send us the log file%s%s.", c->session_log[0] ? ": " : "",
                 c->session_log);
        if (crashed) {
            ctl_logf(c, "ERROR", "DreamDial's engine crashed. This is a bug in DreamDial.");
            ctl_logf(c, "INFO", "-> Press Start to go on. %s", also);
#ifdef _WIN32
            ctl_logf(c, "INFO", "details: dreamdial-core exit code 0x%08X", (unsigned)code);
#else
            ctl_logf(c, "INFO", "details: dreamdial-core ended by signal %d", code - 128);
#endif
            set_state(c, "error", "Engine crashed: This is a bug in DreamDial. Press Start to go on.");
        } else {
            ctl_logf(c, "ERROR", "DreamDial stopped because of an unknown problem.");
            ctl_logf(c, "INFO", "-> Press Start to try again. %s", also);
            ctl_logf(c, "INFO", "details: dreamdial-core exit code %d%s%s", code,
                     c->last_error[0] ? "; its last error: " : "", c->last_error);
            if (c->last_error[0]) {
                char det[400];
                snprintf(det, sizeof det, "Error: %s Press Start to try again.", c->last_error);
                set_state(c, "error", det);
            } else {
                set_state(c, "error", "Error: Something went wrong. Press Start to try again.");
            }
        }
    }
    else if (strcmp(c->state, "error") || c->stop_asked)
        set_state(c, "stopped", "");    /* Disconnect pressed after an error: it's done, say Offline */
    else
        emit_state(c, 0);
}

/* ---- the engine ---- */

typedef struct {
    plat_proc *proc;
    unsigned gen;
} reader_arg;

/* Helper thread: the engine's output, line by line, into the event loop. */
static void reader_main(void *a)
{
    reader_arg ra = *(reader_arg *)a;
    char buf[4096], line[4096];
    size_t ll = 0;
    long n;
    free(a);
    while ((n = plat_proc_read(ra.proc, buf, sizeof buf)) > 0) {
        long i;
        for (i = 0; i < n; i++) {
            line[ll++] = buf[i];
            if (buf[i] == '\n' || ll == sizeof line - 1) {
                if (ll >= 2 && line[ll - 2] == '\r' && line[ll - 1] == '\n')
                    line[--ll - 1] = '\n';     /* Windows programs end lines with \r\n */
                line[ll] = 0;
                gui_mail_post(MAIL_ENGINE_LINE, ra.gen, 0, line);
                ll = 0;
            }
        }
    }
    if (ll) {
        line[ll++] = '\n';
        line[ll] = 0;
        gui_mail_post(MAIL_ENGINE_LINE, ra.gen, 0, line);
    }
    gui_mail_post(MAIL_ENGINE_EXIT, ra.gen, plat_proc_wait(ra.proc), NULL);
}

/* dreamdial_engine.py's --modem auto: the Apple USB Modem (softmodem) when it is
 * plugged in and no voice modem port was picked by hand. */
static int apple_modem_present(void)
{
#ifdef __linux__
    DIR *d = opendir("/sys/bus/usb/devices");
    struct dirent *e;
    int found = 0;
    if (!d)
        return 0;
    while (!found && (e = readdir(d)) != NULL) {
        char p[512], *v, *pr;
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/idVendor", e->d_name);
        v = file_read(p, 64, NULL);
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/idProduct", e->d_name);
        pr = file_read(p, 64, NULL);
        found = v && pr && !strncmp(v, "05ac", 4) && !strncmp(pr, "1401", 4);
        free(v);
        free(pr);
    }
    closedir(d);
    return found;
#else
    return 0;
#endif
}

static int uses_apple_softmodem(const gui_ctl *c)
{
    const char *m = S(c, "modem");
    return !strcmp(m, "softv90") || (!strcmp(m, "auto") && !S(c, "device")[0] && apple_modem_present());
}

typedef struct {
    char **v;
    size_t n, cap;
} argv_t;

static void arg(argv_t *a, const char *s)
{
    char *copy;
    if (a->n + 2 > a->cap) {
        size_t nc = a->cap ? a->cap * 2 : 32;
        char **nv = realloc(a->v, nc * sizeof *nv);
        if (!nv)
            return;
        a->v = nv;
        a->cap = nc;
    }
    copy = malloc(strlen(s) + 1);
    if (!copy)
        return;
    strcpy(copy, s);
    a->v[a->n++] = copy;
    a->v[a->n] = NULL;
}

/* Split like shlex.split for simple cases: spaces, '...' and "..." quotes. */
static void split_extra(argv_t *a, const char *s)
{
    char word[1024];
    size_t w = 0;
    int have = 0;
    char q = 0;
    for (;; s++) {
        char ch = *s;
        if (!ch || (!q && (ch == ' ' || ch == '\t' || ch == '\n'))) {
            if (have) {
                word[w] = 0;
                arg(a, word);
            }
            w = 0;
            have = 0;
            if (!ch)
                break;
            continue;
        }
        if (q) {
            if (ch == q) {
                q = 0;
                continue;
            }
            if (q == '"' && ch == '\\' && (s[1] == '"' || s[1] == '\\'))
                ch = *++s;
        } else if (ch == '\'' || ch == '"') {
            q = ch;
            have = 1;
            continue;
        } else if (ch == '\\' && s[1]) {
            ch = *++s;
        }
        if (w < sizeof word - 1)
            word[w++] = ch;
        have = 1;
    }
}

/* Our dial tone's region, when it's one the engine knows. */
static void dial_tone_arg(gui_ctl *c, argv_t *a)
{
    if (is_one_of(S(c, "dial_tone"), DIAL_TONE_REGIONS, sizeof DIAL_TONE_REGIONS / sizeof DIAL_TONE_REGIONS[0])) {
        arg(a, "--dial-tone");
        arg(a, S(c, "dial_tone"));
    }
}

/* The softmodem's speaker, recordings and test switch (phone adapter and Apple). */
static void softmodem_args(gui_ctl *c, argv_t *a)
{
    const char *extra;
    /* the whole call, always: the speaker decides live what is heard */
    if (c->spk) {
        arg(a, "--listen");
        arg(a, speaker_where(c->spk));
        arg(a, "--listen-always");
    }
    if (B(c, "record_calls"))
        arg(a, "--record-calls");
    arg(a, "--captures-dir");
    arg(a, c->paths.logs_dir);
    /* test switch: extra engine options, e.g. DREAMDIAL_CORE_EXTRA="--retrain-at 600" */
    if ((extra = getenv("DREAMDIAL_CORE_EXTRA")) != NULL)
        split_extra(a, extra);
}

char **ctl_core_args(gui_ctl *c)
{
    argv_t a = {NULL, 0, 0};
    char num[32];
    long long up, down;
    arg(&a, c->paths.core);
    arg(&a, "--gui");
    if (c->session_log[0]) {
        arg(&a, "--log-file");
        arg(&a, c->session_log);
    }
    if (!B(c, "dcnow")) {
        arg(&a, "--no-dcnow");
    } else if (!ctl_own_id(c)) {
        arg(&a, "--dcnow-id");
        arg(&a, c->id);
    }
    if (!B(c, "fixes")) {
        arg(&a, "--no-fixes");
        arg(&a, "--no-redirects");
    } else {
        char list[GUI_PATH];
        if (join_path(list, sizeof list, c->paths.here, "dcnat.txt") == 0 && plat_file_mtime(list) >= 0) {
            arg(&a, "--redirects-fallback");
            arg(&a, list);
        }
    }
    /* download shaper (experimental, off by default): downloads at 0.85 x the line speed */
    arg(&a, "--shape");
    arg(&a, B(c, "download_shaper") ? "0.85" : "0");
    if (B(c, "port_forwarding"))
        arg(&a, "--port-forwarding");
    if (B(c, "dcnet"))
        arg(&a, "--dcnet");
    if (B(c, "pap"))
        arg(&a, "--pap");
    if (B(c, "verbose"))
        arg(&a, "-v");
    if (!strcmp(S(c, "modem"), "ata")) {        /* the adapter plays the dial tone and hears the number */
        arg(&a, "--modem");
        arg(&a, "ata");
        arg(&a, "--ata-host");
        arg(&a, S(c, "ata_host"));
        up = (long long)json_get_int(c->settings, "ata_up_max", 0);
        if (up >= 4800 && up <= 33600 && up % 2400 == 0) {      /* 0 = no cap */
            snprintf(num, sizeof num, "%lld", up);
            arg(&a, "--up-max");
            arg(&a, num);
        }
        down = (long long)json_get_int(c->settings, "ata_down_max", 0);
        if (down) {
            snprintf(num, sizeof num, "%lld", down);
            arg(&a, "--down-max");
            arg(&a, num);
        }
        if (!down || down > 33600) {            /* V.90 only */
            long long level = (long long)json_get_int(c->settings, "ata_level", ATA_LEVEL_DEFAULT);
            size_t k = 0;
            while (k < ATA_NUM_LEVELS && ata_levels[k] != level)
                k++;
            if (k == ATA_NUM_LEVELS)            /* a settings file changed by hand */
                level = ATA_LEVEL_DEFAULT;
            snprintf(num, sizeof num, "%lld", level);
            arg(&a, "--max-pwr");
            arg(&a, level ? num : "-4.5");
        }
        if (B(c, "ata_step_retrain"))
            arg(&a, "--step-down-retrain");
        softmodem_args(c, &a);
    } else if (uses_apple_softmodem(c)) {       /* SoftV90 on the Apple USB Modem: our dial tone */
        arg(&a, "--modem");
        arg(&a, "apple");
        dial_tone_arg(c, &a);
        softmodem_args(c, &a);
    } else {
        int sound = B(c, "hw_modem_sound");
        if (B(c, "data_only"))
            arg(&a, "--data-only");
        arg(&a, "--modem-speaker");
        arg(&a, !sound || !B(c, "handshake_sound") ? "off" : B(c, "listen_always") ? "always" : "connect");
        arg(&a, "--modem-volume");
        arg(&a, modem_volume(c) == 1 ? "1" : modem_volume(c) == 3 ? "3" : "2");
#ifndef _WIN32
        if (sound && c->spk) {      /* Windows: the modem's own driver plays it */
            arg(&a, "--listen");
            arg(&a, speaker_where(c->spk));
        }
        if (sound && B(c, "record_calls"))
            arg(&a, "--record-calls");
        arg(&a, "--captures-dir");
        arg(&a, c->paths.logs_dir);
#endif
        dial_tone_arg(c, &a);
        if (S(c, "device")[0]) {
            arg(&a, "--device");
            arg(&a, S(c, "device"));
        }
    }
    if (B(c, "vmu_dead_sites"))
        arg(&a, "--dead-sites-to-vmu");
    if (vmu_photos(c))
        arg(&a, "--vmu-photos");
    if (accent_blue(c))
        arg(&a, "--vmu-blue");
    plat_mkdirs(c->paths.vmu_dir);
    arg(&a, "--vmu-dir");
    arg(&a, c->paths.vmu_dir);
    return a.v;
}

void ctl_free_args(char **args)
{
    size_t i;
    if (!args)
        return;
    for (i = 0; args[i]; i++)
        free(args[i]);
    free(args);
}

static void reset_for_start(gui_ctl *c)
{
    json_free(c->info);
    c->info = json_new(JSON_OBJ);
    c->stop_asked = 0;
    c->last_error[0] = 0;
    emit_json(c, event("info_reset"));
    new_session_log(c);
    set_info(c, "logfile", c->session_log);
}

int ctl_firewall(const gui_ctl *c)
{
#ifdef _WIN32
    char self[GUI_PATH];
    DWORD n = GetModuleFileNameA(NULL, self, sizeof self);
    if (n && n < sizeof self && c->paths.core[0])
        return plat_firewall_state(self, c->paths.core);
#else
    (void)c;
#endif
    return PLAT_FW_FINE;
}

void ctl_ata_checked(gui_ctl *c, const json *report)
{
    const json *bad = json_get(report, "bad"), *fresh = json_get(report, "fresh");
    const char *err = json_get_str(report, "error", "");
    int away = fresh && fresh->type == JSON_BOOL && fresh->b;
    size_t k;
    if (!ctl_running(c) || strcmp(S(c, "modem"), "ata") ||
        (strcmp(c->state, "starting") && strcmp(c->state, "listening")))
        return;                             /* stopped meanwhile, or a call is here already */
    if (err[0]) {                           /* the calls may still work: only in the log */
        ctl_logf(c, "WARNING", "Couldn't check the phone adapter (ATA) settings.");
        ctl_logf(c, "INFO", "-> If the Dreamcast can't connect, look in Settings \xE2\x80\xBA Phone adapter (ATA).");
        ctl_logf(c, "INFO", "details: %s", err);
        return;
    }
    for (k = 0; bad && bad->type == JSON_ARR && k < bad->len; k++)
        away |= bad->items[k].str && (!strncmp(bad->items[k].str, "Proxy_", 6) ||
                                      !strncmp(bad->items[k].str, "Line_Enable_", 12));
    if (!away)
        return;
    ctl_logf(c, "WARNING", "The phone adapter (ATA) isn't set up to call this PC, so the Dreamcast can't connect.");
    ctl_logf(c, "INFO", "-> Press Disconnect, then Set it up in Settings \xE2\x80\xBA Phone adapter (ATA).");
    snprintf(c->ata_warn, sizeof c->ata_warn, "Adapter not set up: Press Disconnect, then see "
                                              "Settings \xE2\x80\xBA Phone adapter (ATA).");
    if (!strcmp(c->state, "listening"))
        set_state(c, "listening", "");
}

void ctl_start(gui_ctl *c)
{
    char **args, err[300];
    reader_arg *ra;
    if (ctl_running(c))
        return;
    c->ata_warn[0] = 0;
    if (!strcmp(S(c, "modem"), "ata") && !S(c, "ata_host")[0]) {
        ctl_logf(c, "ERROR", "The modem is set to a phone adapter (ATA), but no adapter is set up yet.");
        ctl_logf(c, "INFO", "-> Set it up in Settings \xE2\x80\xBA Phone adapter (ATA), then press Start.");
        set_state(c, "error", "Not set up: Set up the phone adapter (ATA) in Settings first.");
        return;
    }
    reset_for_start(c);
    if (!c->paths.core[0]) {
        ctl_logf(c, "ERROR", "DreamDial's engine (dreamdial-core) is missing.");
        if (c->paths.checkout) {            /* a source checkout: it isn't built yet */
            ctl_logf(c, "INFO", "-> Build it: make -C dreamdial-core (in the DreamDial folder), then press Start.");
            set_state(c, "error", "Engine missing: Build it (make -C dreamdial-core), then press Start.");
        } else {
            ctl_logf(c, "INFO", "-> Reinstall DreamDial, then press Start.");
            set_state(c, "error", "Engine missing: Part of DreamDial is missing. Reinstall it.");
        }
        return;
    }
    if (!strcmp(S(c, "modem"), "ata")) {
        int fw = ctl_firewall(c);
        if (fw == PLAT_FW_ASK || fw == PLAT_FW_BLOCKED) {
            ctl_logf(c, "WARNING", fw == PLAT_FW_BLOCKED ? "Windows Firewall is blocking DreamDial, so calls from the phone "
                                                           "adapter can't come in."
                                                         : "Windows Firewall may block calls from the phone adapter (ATA).");
            ctl_logf(c, "INFO", "-> Allow DreamDial in Settings \xE2\x80\xBA Phone adapter (ATA).");
        }
    }
    ctl_add_log(c, "$ starting the engine (dreamdial-core)\n");
    args = ctl_core_args(c);
    if (!args) {
        ctl_logf(c, "ERROR", "Can't start DreamDial's engine: this PC is out of memory.");
        ctl_logf(c, "INFO", "-> Close some programs, then press Start.");
        set_state(c, "error", "Can't start: Out of memory. Close some programs, then press Start.");
        return;
    }
    /* own session: a signal to the GUI's process group must not cut the engine off
     * mid-call. It stops by itself when we go away (its stdin closes), hanging up first. */
    c->proc = plat_proc_start((const char *const *)args, NULL, 1, err, sizeof err);
    ctl_free_args(args);
    if (!c->proc) {
        ctl_logf(c, "ERROR", "Can't start DreamDial's engine.");
        ctl_logf(c, "INFO", "-> Press Start to try again. If it keeps happening, reinstall DreamDial.");
        ctl_logf(c, "INFO", "details: %s: %s", c->paths.core, err);
        set_state(c, "error", "Can't start: The engine wouldn't start. Press Start to try again.");
        return;
    }
    c->gen++;
    ra = malloc(sizeof *ra);
    if (ra) {
        ra->proc = c->proc;
        ra->gen = c->gen;
        c->reader = plat_thread_start(reader_main, ra);
    }
    if (!c->reader) {
        free(ra);
        plat_proc_close_stdin(c->proc);      /* it stops; nobody reads it, so wait here */
        plat_proc_wait(c->proc);
        plat_proc_free(c->proc);
        c->proc = NULL;
        ctl_logf(c, "ERROR", "Can't start DreamDial's engine.");
        ctl_logf(c, "INFO", "-> Press Start to try again. If it keeps happening, restart the PC.");
        ctl_logf(c, "INFO", "details: no thread for the engine's output");
        set_state(c, "error", "Can't start: The engine wouldn't start. Press Start to try again.");
        return;
    }
    set_state(c, "starting", "");
}

void ctl_stop(gui_ctl *c)
{
    static const char stop_line[] = "stop\n";
    if (!ctl_running(c))
        return;
    c->stop_asked = 1;
    set_str(&c->detail, "Stopping and cleaning up\xE2\x80\xA6");
    emit_state(c, 1);
    plat_proc_write(c->proc, stop_line, sizeof stop_line - 1);
    plat_proc_close_stdin(c->proc);
}

/* ---- Dreamcast Now: what you're playing, your name ---- */

typedef struct {
    char names[2][300];         /* your name and "unnamed_<id start>", lowercased */
} watch_job;

static void ascii_lower(char *s)
{
    for (; *s; s++)
        if (*s >= 'A' && *s <= 'Z')
            *s = (char)(*s - 'A' + 'a');
}

/* helper thread: find us among dreamcast.online's users (now, not cached) */
static void watch_main(void *arg)
{
    watch_job *j = arg;
    char err[200], low[300];
    json *users = feeds_users_fresh(err, sizeof err), *me = NULL;
    char *t = NULL;
    size_t i;
    for (i = 0; users && i < users->len && !me; i++) {
        const json *u = &users->items[i];
        const json *n = u->type == JSON_OBJ ? json_get(u, "username") : NULL;
        if (u->type != JSON_OBJ || (n && n->type != JSON_STR))
            continue;
        snprintf(low, sizeof low, "%s", n ? n->str : "");
        ascii_lower(low);
        if ((j->names[0][0] && !strcmp(low, j->names[0])) || !strcmp(low, j->names[1]))
            me = json_copy(u);
    }
    if (me)
        t = json_dump(me, 0);
    gui_mail_post(MAIL_DCNOW_WATCH, 0, users ? 0 : -1, t ? t : "null");
    free(t);
    json_free(me);
    json_free(users);
    free(j);
}

static void save_learned(gui_ctl *c)
{
    char path[GUI_PATH], *t;
    if (join_path(path, sizeof path, c->paths.config_dir, "learned_games.json") != 0)
        return;
    plat_mkdirs(c->paths.config_dir);
    t = json_dump(c->learned, 2);
    if (t)
        file_write(path, t, strlen(t), 0);
    free(t);
}

static void watch_result(gui_ctl *c, const char *text)
{
    json *me = json_parse(text, strlen(text), NULL, 0);
    const json *g = me && me->type == JSON_OBJ ? json_get(me, "current_game_display") : NULL;
    const char *gid = json_get_str(me, "current_game", "");
    char game[256], host[256];
    if (strcmp(c->state, "connected") || !B(c, "dcnow") || !g || g->type != JSON_STR || !g->str[0]) {
        json_free(me);
        return;
    }
    snprintf(game, sizeof game, "%s", g->str);
    if (!json_get_str(c->info, "game", "")[0])
        set_info(c, "game", game);
    /* Dreamcast Now's name wins for the log: it comes with the game's ID */
    {
        char shown[256];
        snprintf(shown, sizeof shown, "%s", json_get_str(c->info, "game", "")[0] ? json_get_str(c->info, "game", "") : game);
        playlog_game(c->play, shown, gid, (int64_t)time(NULL));
    }
    /* remember which server address that game used, so next time it's recognised at once */
    snprintf(host, sizeof host, "%s", c->last_game_host);
    if (host[0] && !game_for_host(c, host)) {
        size_t n;
        char line[600];
        ascii_lower(host);
        n = strlen(host);
        while (n && host[n - 1] == '.')
            host[--n] = 0;
        json_set_str(c->learned, host, game);
        save_learned(c);
        snprintf(line, sizeof line, "(learned: %s = %s)\n", host, game);
        ctl_add_log(c, line);
    }
    json_free(me);
}

typedef struct {
    char id[DCNOW_ID_LEN + 1];
    char name[300], email[300];
} push_job;

static void push_main(void *arg)
{
    push_job *j = arg;
    char err[600] = "";
    int r = site_save_profile(j->id, j->name, j->email, 1, err, sizeof err);
    gui_mail_post(MAIL_DCNOW_PUSH, 0, r, r == 0 ? j->name : err);
    free(j);
}

/* Dreamcast Now seems to keep a name only while that DreamPi is online, so send
 * the saved name/avatar again once the connection has been reported. */
static void start_push(gui_ctl *c)
{
    push_job *j;
    char name[300];
    plat_thread *t;
    snprintf(name, sizeof name, "%s", S(c, "username"));
    {
        char *p = name, *e;
        while (*p == ' ' || (*p >= '\t' && *p <= '\r'))
            p++;
        e = p + strlen(p);
        while (e > p && (e[-1] == ' ' || (e[-1] >= '\t' && e[-1] <= '\r')))
            *--e = 0;
        memmove(name, p, strlen(p) + 1);
    }
    if (!name[0] || !B(c, "dcnow") || c->pushing || !(j = calloc(1, sizeof *j)))
        return;
    memcpy(j->id, c->id, sizeof j->id);
    snprintf(j->name, sizeof j->name, "%s", name);
    snprintf(j->email, sizeof j->email, "%s", S(c, "email"));
    if ((t = plat_thread_start(push_main, j)) != NULL)
        c->pushing = t;
    else
        free(j);
}

static void start_watch(gui_ctl *c)
{
    watch_job *j = calloc(1, sizeof *j);
    plat_thread *t;
    if (!j)
        return;
    snprintf(j->names[0], sizeof j->names[0], "%s", S(c, "username"));
    snprintf(j->names[1], sizeof j->names[1], "unnamed_%.6s", c->id);
    ascii_lower(j->names[0]);
    ascii_lower(j->names[1]);
    if ((t = plat_thread_start(watch_main, j)) != NULL)
        c->watching = t;
    else
        free(j);
}

void ctl_mail(gui_ctl *c, int kind, int code, const char *text)
{
    char line[900];
    if (kind == MAIL_DCNOW_WATCH) {
        plat_thread_join(c->watching);      /* it has posted: it's ending */
        c->watching = NULL;
        if (code == 0)
            watch_result(c, text ? text : "null");
    } else if (kind == MAIL_DCNOW_PUSH) {
        plat_thread_join(c->pushing);
        c->pushing = NULL;
        if (code == 0)
            snprintf(line, sizeof line, "Dreamcast Now: your name '%s' is saved.\n", text ? text : "");
        else
            snprintf(line, sizeof line, "WARNING Dreamcast Now didn't take your name: %s\n", text ? text : "");
        ctl_add_log(c, line);
    }
}

void ctl_tick(gui_ctl *c)
{
    int64_t now = (int64_t)time(NULL);
    if (c->push_at && now >= (int64_t)c->push_at) {
        c->push_at = 0;
        if (!strcmp(c->state, "connected"))
            start_push(c);
    }
    if (now < c->next_watch)
        return;
    c->next_watch = now + (test_timing() ? 1 : WATCH_EVERY);
    playlog_tick(c->play, json_get_str(c->info, "speed", ""), now);
    if (playlog_failed(c->play) && !c->play_unsaved)
        ctl_logf(c, "WARNING", "Your play history isn't being saved: DreamDial can't write to %s", c->paths.config_dir);
    c->play_unsaved = playlog_failed(c->play);
    if (!strcmp(c->state, "connected") && B(c, "dcnow") && !c->watching)
        start_watch(c);
}

json *ctl_playtime(gui_ctl *c)
{
    return playlog_summary(c->play, (int64_t)time(NULL));
}

const char *ctl_own_dcnow_id(const gui_ctl *c)
{
    return c->own_id;
}

/* ------------------------------------------------------------------ */
/* Settings > About                                                    */
/* ------------------------------------------------------------------ */

#ifndef _WIN32
/* The port dreamdial-core's auto-detection picks: first ttyACM*, then ttyUSB*. */
static int first_modem_port(char *out, size_t cap)
{
    static const char *const kinds[] = {"ttyACM", "ttyUSB"};
    size_t k;
    for (k = 0; k < 2; k++) {
        DIR *d = opendir("/sys/class/tty");
        struct dirent *e;
        long best = -1;
        if (!d)
            return -1;
        while ((e = readdir(d)) != NULL) {
            size_t kl = strlen(kinds[k]);
            char *end;
            long n;
            if (strncmp(e->d_name, kinds[k], kl) || !e->d_name[kl])
                continue;
            n = strtol(e->d_name + kl, &end, 10);
            if (*end || n < 0)
                continue;
            if (best < 0 || n < best)
                best = n;
        }
        closedir(d);
        if (best >= 0) {
            snprintf(out, cap, "/dev/%s%ld", kinds[k], best);
            return 0;
        }
    }
    return -1;
}

static void sysfs_line(const char *path, char *out, size_t cap)
{
    char *t = file_read(path, 512, NULL);
    size_t n;
    out[0] = 0;
    if (!t)
        return;
    snprintf(out, cap, "%s", t);
    free(t);
    n = strlen(out);
    while (n && (out[n - 1] == '\n' || out[n - 1] == ' ' || out[n - 1] == '\r'))
        out[--n] = 0;
}

/* "Manufacturer Product" of the USB device above a tty, or "". */
static void usb_name(const char *port, char *out, size_t cap)
{
    char p[GUI_PATH], real[PATH_MAX];
    const char *base = strrchr(port, '/');
    out[0] = 0;
    if (snprintf(p, sizeof p, "/sys/class/tty/%s/device", base ? base + 1 : port) >= (int)sizeof p ||
        !realpath(p, real))
        return;
    while (strcmp(real, "/") && strcmp(real, "/sys")) {
        char probe[PATH_MAX + 16], man[128], prod[128];
        char *slash;
        snprintf(probe, sizeof probe, "%s/idVendor", real);
        if (access(probe, F_OK) == 0) {
            snprintf(probe, sizeof probe, "%s/manufacturer", real);
            sysfs_line(probe, man, sizeof man);
            snprintf(probe, sizeof probe, "%s/product", real);
            sysfs_line(probe, prod, sizeof prod);
            snprintf(out, cap, "%s%s%s", man, man[0] && prod[0] ? " " : "", prod);
            return;
        }
        slash = strrchr(real, '/');
        if (!slash)
            return;
        *slash = 0;
        if (!real[0])
            return;
    }
}
#endif

/* Send one AT command, collect the reply. 0 = the reply ends with an OK line;
 * its other lines (not the echo) joined with " | " go to out. */
static int at_cmd(plat_serial *s, const char *cmd, char *out, size_t cap, unsigned wait_ms)
{
    char buf[1024], tx[64];
    size_t n = 0, ol = 0;
    uint64_t end = plat_now_ms() + wait_ms;
    char *line, *last = NULL;
    snprintf(tx, sizeof tx, "%s\r", cmd);
    if (plat_serial_write(s, tx, strlen(tx)) < 0)
        return -1;
    out[0] = 0;
    while (plat_now_ms() < end && n < sizeof buf - 1) {
        int got = 0;
        long r;
        plat_poll_serial(NULL, 0, s, PLAT_READ, &got, 30);
        r = plat_serial_read(s, buf + n, sizeof buf - 1 - n);
        if (r > 0) {
            n += (size_t)r;
            buf[n] = 0;
            if ((n >= 6 && !strcmp(buf + n - 6, "\r\nOK\r\n")) || (n >= 9 && !strcmp(buf + n - 9, "\r\nERROR\r\n")))
                break;
        }
    }
    buf[n] = 0;
    for (line = strtok(buf, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        size_t tl;
        while (*line == ' ' || *line == '\t')
            line++;
        tl = strlen(line);
        while (tl && (line[tl - 1] == ' ' || line[tl - 1] == '\t'))
            line[--tl] = 0;
        if (!tl)
            continue;
        last = line;
        if (!strcmp(line, "OK") || !strcmp(line, cmd) || ol + tl + 4 >= cap)
            continue;
        if (ol) {
            memcpy(out + ol, " | ", 3);
            ol += 3;
        }
        memcpy(out + ol, line, tl);
        ol += tl;
        out[ol] = 0;
    }
    return last && !strcmp(last, "OK") ? 0 : -1;
}

/* Ask a modem who it is (ATI3, then AT+GMM), only while DreamDial isn't using it. */
static void at_identify(const char *port, char *chip, size_t cap)
{
    char err[200], reply[256];
    plat_serial *s = plat_serial_open(port, 115200, err, sizeof err);
    uint64_t end = plat_now_ms() + 3000;
    static const char *const cmds[] = {"ATI3", "AT+GMM"};
    size_t i;
    chip[0] = 0;
    if (!s)
        return;
    plat_serial_flush_input(s);
    if (at_cmd(s, "ATE0", reply, sizeof reply, 1000) == 0) {
        for (i = 0; i < 2 && plat_now_ms() < end && !chip[0]; i++)
            if (at_cmd(s, cmds[i], reply, sizeof reply, 1000) == 0 && reply[0])
                snprintf(chip, cap, "%s", reply);
    }
    plat_serial_close(s);
}

/* "+GMM: CX93001-EIS_V0.2002-V92" -> "CX93001" (like dreamdial_gui.py). */
static void clean_chip(char *chip)
{
    char *p = chip, *dash;
    size_t i = 0;
    if (*p == '+') {
        char *colon = p + 1;
        while ((*colon >= 'A' && *colon <= 'Z') || (*colon >= 'a' && *colon <= 'z') ||
               (*colon >= '0' && *colon <= '9') || *colon == '_')
            colon++;
        if (*colon == ':' && colon > p + 1) {
            p = colon + 1;
            while (*p == ' ')
                p++;
        }
    }
    memmove(chip, p, strlen(p) + 1);
    while (chip[i] >= 'A' && chip[i] <= 'Z' && i < 4)
        i++;
    if (i >= 1 && chip[i] >= '0' && chip[i] <= '9' && (dash = strchr(chip, '-')) != NULL)
        *dash = 0;
}

static int contains_nocase(const char *hay, const char *needle)
{
    size_t n = strlen(needle), i, j;
    for (i = 0; hay[i]; i++) {
        for (j = 0; j < n && hay[i + j]; j++) {
            char a = hay[i + j], b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b)
                break;
        }
        if (j == n)
            return 1;
    }
    return n == 0;
}

/* The modem in plain words, with its chip when it told us (asked once, only while stopped). */
static void modem_model(gui_ctl *c, char *out, size_t cap)
{
    char port[GUI_PATH], name[300] = "", text[600];
    int guessed;
    if (!strcmp(S(c, "modem"), "ata")) {
        snprintf(out, cap, "%s phone adapter (ATA, softmodem)", S(c, "ata_model")[0] ? S(c, "ata_model") : "SIP");
        return;
    }
    if (uses_apple_softmodem(c)) {
        snprintf(out, cap, "Apple USB Modem (softmodem)");
        return;
    }
    snprintf(port, sizeof port, "%s", S(c, "device"));
    guessed = !port[0];
    {   /* the modems the system sees: the port (when not set) and the name */
        plat_usb_modem um[16];
        int nu = plat_usb_modems(um, 16), i;
        for (i = 0; !port[0] && i < nu; i++)
            if (um[i].port[0])
                snprintf(port, sizeof port, "%s", um[i].port);
        for (i = 0; i < nu; i++)
            if (um[i].port[0] && plat_same_port(port, um[i].port)) {
                if (um[i].vid)
                    snprintf(name, sizeof name, "%s (%s ID %04X:%04X)", um[i].name, um[i].bus, um[i].vid, um[i].pid);
                else
                    snprintf(name, sizeof name, "%s", um[i].name);
                break;
            }
    }
#ifndef _WIN32
    if (!port[0] && first_modem_port(port, sizeof port) != 0) {
        snprintf(out, cap, "No modem found");
        return;
    }
    if (!name[0])
        usb_name(port, name, sizeof name);
#else
    if (!port[0]) {
        snprintf(out, cap, "No modem found (a modem on a COM port is found when you press Start)");
        return;
    }
#endif
    /* only a port the user set gets AT commands here: a guessed one may be a
     * USB-serial adapter (an Arduino resets when its port opens) */
    if (!guessed && (!c->modem_cached || strcmp(c->modem_cache_port, port)) && !ctl_running(c)) {
        at_identify(port, c->modem_cache_chip, sizeof c->modem_cache_chip);
        clean_chip(c->modem_cache_chip);
        snprintf(c->modem_cache_port, sizeof c->modem_cache_port, "%s", port);
        c->modem_cached = 1;
    }
    snprintf(text, sizeof text, "%s", name[0] ? name : "Modem");
    if (c->modem_cached && !strcmp(c->modem_cache_port, port) && c->modem_cache_chip[0] &&
        !contains_nocase(text, c->modem_cache_chip)) {
        size_t l = strlen(text);
        snprintf(text + l, sizeof text - l, " (%s)", c->modem_cache_chip);
    }
    snprintf(out, cap, "%s on %s", text, port);
}

static void os_name(char *out, size_t cap)
{
#ifdef _WIN32
    typedef LONG(WINAPI * rtl_ver_fn)(OSVERSIONINFOW *);
    OSVERSIONINFOW v;
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    rtl_ver_fn fn = nt ? (rtl_ver_fn)(void (*)(void))GetProcAddress(nt, "RtlGetVersion") : NULL;
    memset(&v, 0, sizeof v);
    v.dwOSVersionInfoSize = sizeof v;
    if (fn && fn(&v) == 0) {
        const char *name = "Windows";
        if (v.dwMajorVersion == 10 && v.dwBuildNumber >= 22000)
            name = "Windows 11";
        else if (v.dwMajorVersion == 10)
            name = "Windows 10";
        else if (v.dwMajorVersion == 6 && v.dwMinorVersion == 1)
            name = "Windows 7";
        else if (v.dwMajorVersion == 5)
            name = "Windows XP";
        snprintf(out, cap, "%s (Windows %lu.%lu build %lu)", name, (unsigned long)v.dwMajorVersion,
                 (unsigned long)v.dwMinorVersion, (unsigned long)v.dwBuildNumber);
    } else {
        snprintf(out, cap, "Windows");
    }
#else
    char *rel = file_read("/etc/os-release", 1 << 16, NULL);
    char pretty[200] = "";
    struct utsname u;
    if (rel) {
        char *p = strstr(rel, "PRETTY_NAME=");
        if (p && (p == rel || p[-1] == '\n')) {
            size_t n;
            p += 12;
            if (*p == '"')
                p++;
            n = strcspn(p, "\"\n");
            snprintf(pretty, sizeof pretty, "%.*s", (int)n, p);
        }
        free(rel);
    }
    if (uname(&u) == 0)
        snprintf(out, cap, "%s (%s %s)", pretty[0] ? pretty : u.sysname, u.sysname, u.release);
    else
        snprintf(out, cap, "%s", pretty[0] ? pretty : "Unknown");
#endif
}

static void date_of(int64_t t, char *out, size_t cap)
{
    time_t tt = (time_t)t;
    struct tm tmv;
    if (t < 0) {
        snprintf(out, cap, "?");
        return;
    }
#ifdef _WIN32
    localtime_s(&tmv, &tt);
#else
    localtime_r(&tt, &tmv);
#endif
    strftime(out, cap, "%Y-%m-%d", &tmv);
}

void ctl_update_checked(gui_ctl *c, const json *found, int asked)
{
    const char *latest = json_get_str(found, "latest", ""), *note = json_get_str(found, "note", "");
    const json *newer = json_get(found, "newer");
    if (json_get(found, "error") && !asked)
        return;                             /* offline at start, or GitHub down: not worth a line */
    json_free(c->update);
    c->update = json_copy(found);
    {
        json *ev = event("update");
        json_set(ev, "found", json_copy(found));
        emit_json(c, ev);
    }
    if (!newer || newer->type != JSON_BOOL || !newer->b || !strcmp(latest, c->update_told))
        return;
    snprintf(c->update_told, sizeof c->update_told, "%s", latest);
    ctl_logf(c, "INFO", "Update available: DreamDial %s (you have %s)", latest, GUI_APP_VERSION);
    if (note[0])
        ctl_logf(c, "INFO", "-> %s", note);
    ctl_logf(c, "INFO", "-> Get it in Settings \xE2\x80\xBA About.");
}

json *ctl_about(gui_ctl *c)
{
    json *a = json_new(JSON_OBJ);
    char text[2400], path[GUI_PATH], date[32];
    size_t i, n, lines = 0;
    char *t;
    json *games = NULL;

    json_set_str(a, "version", GUI_APP_VERSION);
    json_set_str(a, "build", GUI_BUILD_INFO);
    json_set_str(a, "dreampi", GUI_DREAMPI_COMPARED);
    modem_model(c, text, sizeof text);
    json_set_str(a, "modem", text);
    if (c->paths.core[0])
        snprintf(text, sizeof text, "C engine (dreamdial-core %s)", GUI_APP_VERSION);
    else
        snprintf(text, sizeof text, "C engine: not built yet");
    json_set_str(a, "engine", text);
    os_name(text, sizeof text);
    json_set_str(a, "os", text);

    /* the user's games.json first, then the shipped one */
    for (i = 0; i < 2 && !games; i++) {
        if (join_path(path, sizeof path, i ? c->paths.here : c->paths.config_dir, "games.json") != 0)
            continue;
        if ((t = file_read(path, 8 << 20, &n)) != NULL) {
            games = json_parse(t, n, NULL, 0);
            free(t);
            if (games && !(json_get(games, "games") && json_get(games, "games")->type == JSON_ARR)) {
                json_free(games);
                games = NULL;
            }
        }
    }
    if (games) {
        snprintf(text, sizeof text, "%lu games, updated %s", (unsigned long)json_get(games, "games")->len,
                 json_get_str(games, "updated", "?"));
        json_free(games);
    } else {
        snprintf(text, sizeof text, "?");
    }
    json_set_str(a, "games", text);

    /* the engine's last download, else the list shipped with the app */
    if (join_path(path, sizeof path, c->paths.data_dir, "dcnat.txt") != 0 || plat_file_mtime(path) < 0)
        join_path(path, sizeof path, c->paths.here, "dcnat.txt");
    if ((t = file_read(path, 4 << 20, &n)) != NULL) {
        char *line = t;
        while (line && *line) {
            char *nl = strchr(line, '\n');
            char *p = line;
            int blank = 1;
            for (; p < (nl ? nl : line + strlen(line)); p++)
                if (*p != ' ' && *p != '\t' && *p != '\r')
                    blank = 0;
            if (!blank && line[0] != '#')
                lines++;
            line = nl ? nl + 1 : NULL;
        }
        free(t);
    }
    date_of(plat_file_mtime(path), date, sizeof date);
    snprintf(text, sizeof text, "%lu server addresses, updated %s", (unsigned long)lines, date);
    json_set_str(a, "servers", text);
    json_set_str(a, "logs", c->paths.logs_dir);
    json_set_str(a, "config", c->paths.config_dir);
    json_set_str(a, "vmu", c->paths.vmu_dir);
    json_set(a, "update", c->update ? json_copy(c->update) : json_new(JSON_NULL));
    return a;
}
