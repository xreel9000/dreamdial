/* SPDX-License-Identifier: MPL-2.0 */
/* dreamdial-legacy - the legacy (native) DreamDial window, written in C with IUP.
 *
 * It doesn't run calls itself: dreamdial-gui starts it with the port of its local
 * API (--port N) and the secret token (DREAMDIAL_TOKEN environment variable), and this
 * window drives that API like the modern (browser) interface does. IUP uses the
 * system's own controls, so the same code looks native on Linux (GTK) and Windows.
 * This file: start, status and log, Dreamcast Now, and what the tabs share (legacy.h).
 */
#ifndef _WIN32
#  define _POSIX_C_SOURCE 200809L      /* setenv */
#endif
#include <ctype.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef _WIN32
#  include <gtk/gtk.h>          /* window class + icon; IUP itself sits on GTK here */
#endif
#include "legacy.h"

#ifdef _WIN32
#  include "../../dreamdial-core/src/gui/win_icon.h"
#  define LOG_FONT "Lucida Console, 9"      /* on every Windows; Courier New is thin */
#else
#  define LOG_FONT "Monospace, 9"
#endif

#define LOG_KEEP 2000       /* lines kept in the log box */

/* ------------------------------------------------------------------ data */

static const char *STATES[][3] = {
    {"stopped", "Offline", "Press Start, then connect from the Dreamcast."},
    {"starting", "Initializing", "Getting the modem ready..."},
    {"listening", "Ready", "Waiting for call."},
    {"answering", "Connecting", "The Dreamcast is calling. Answering..."},
    {"connected", "Connected", "Have fun!"},
    {"ended", "Disconnected", "Resetting the modem..."},
    {"dropped", "Call dropped", "The connection was lost."},
    {"hangup_wait", "Line in use", "The Dreamcast is still on the last call. Cancel or hang up on the Dreamcast, then connect again."},
    {"error", "Error", "Check the log."},
};

static const char *INFO_KEYS[6][2] = {
    {"modem", "Modem:"}, {"speed", "Speed:"}, {"game", "Playing:"},
    {"lookup", "Last lookup:"}, {"dcnow", "Dreamcast Now:"}, {"fixes", "Game fixes:"},
};

enum { G_FRIENDS, G_ONLINE, G_OFFLINE, NGROUPS };
typedef struct { char name[64], cc[3], line2[160], pic[48]; int online, group; } Player;

/* ------------------------------------------------------------------ state */

Ihandle *dlg;
cJSON *g_settings, *g_info;
int g_running, g_dark, g_syncing, g_own_id = 1;
char g_id[96];
int g_line = 14;
static int g_dpi = 96;

static Ihandle *cv_state, *btn_go, *tg_snd, *txt_log, *lbl_val[6], *g_tabs;
static Ihandle *sb_main, *sb_speed, *sb_dcnow;
static Ihandle *cv_bud, *lbl_you, *lbl_player, *btn_friend;

static char g_state[32] = "stopped";
static char g_st_label[64] = "Offline", g_st_detail[600] = "Press Start, then connect from the Dreamcast.", g_st_color[32];
static int g_have_since;
static time_t g_since;
static int g_retry;                     /* seconds until the players are asked for again */
static cJSON *g_players;              /* the last /api/players */

static int g_log_end;
static char *g_logring[LOG_KEEP];
static int g_logring_n, g_logring_head, g_logring_lines, g_in_trace;

static Player *g_pl;
enum { TAB_STATUS, TAB_PLAYERS, TAB_GAMES, TAB_EVENTS, TAB_PLAY, TAB_VMU, TAB_SYLVERANT, TAB_SETTINGS };

static int g_npl, g_collapsed[NGROUPS], g_sel = -1;

/* ------------------------------------------------------------------ colours */

/* Follow the system theme: text boxes use its colours, and the status colours get
 * lighter shades when the theme is dark. */
static void theme_init(void)
{
    const char *bg = IupGetGlobal("TXTBGCOLOR");
    int r, g, b;
    if (bg && sscanf(bg, "%d %d %d", &r, &g, &b) == 3)
        g_dark = (r * 299 + g * 587 + b * 114) / 1000 < 128;
}

const char *col(int c)
{
    static const char *LIGHT[] = {"0 128 0", "192 0 0", "138 106 0", "0 0 128", "0 0 128", "138 106 0", "119 119 119"};
    static const char *DARK[] = {"110 210 110", "255 110 110", "235 190 80", "130 170 255", "130 170 255", "225 190 90", "150 150 150"};
    return (g_dark ? DARK : LIGHT)[c];
}

const char *txt_bg(void) { const char *c = IupGetGlobal("TXTBGCOLOR"); return c ? c : "255 255 255"; }
/* the chosen row's colour; some GTK themes answer with one that can't be seen */
const char *sel_bg(void)
{
    const char *h = IupGetGlobal("TXTHLCOLOR");
    int r, g, b, R, G, B;
    if (h && sscanf(h, "%d %d %d", &r, &g, &b) == 3 && sscanf(txt_bg(), "%d %d %d", &R, &G, &B) == 3 &&
        abs(r - R) + abs(g - G) + abs(b - B) > 120)
        return h;
    return "49 106 197";
}

const char *txt_fg(void) { const char *c = IupGetGlobal("TXTFGCOLOR"); return c ? c : "0 0 0"; }

/* ------------------------------------------------------------------ helpers */

const char *jstr(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

int jbool(const cJSON *o, const char *k)
{
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, k));
}

double jnum(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(v) ? v->valuedouble : 0;
}

void copystr(char *dst, size_t n, const char *src)
{
    size_t len = src ? strlen(src) : 0;
    if (len >= n)
        len = n - 1;
    if (len)
        memmove(dst, src, len);         /* both may be the same buffer */
    dst[len] = 0;
}

cJSON *api(const char *method, const char *path, cJSON *body)
{
    char *b = body ? cJSON_PrintUnformatted(body) : NULL;
    char *r = http_request(method, path, b);
    cJSON *out = r ? cJSON_Parse(r) : NULL;
    free(b);
    free(r);
    return out;
}

typedef struct { char method[8], path[96], tag[24]; char *body; } Job;

static void job_run(void *p)
{
    Job *j = p;
    char *r = http_request(j->method, j->path, j->body);
    cJSON *o = cJSON_CreateObject(), *d = r ? cJSON_Parse(r) : NULL;
    char *msg;
    cJSON_AddStringToObject(o, "type", j->tag);
    if (d)
        cJSON_AddItemToObject(o, "data", d);
    else
        cJSON_AddStringToObject(o, "error", r ? "unexpected reply" : "DreamDial didn't answer");
    msg = cJSON_PrintUnformatted(o);
    queue_push(msg);
    cJSON_Delete(o);
    free(r);
    free(j->body);
    free(j);
}

/* Request on a worker thread; the reply comes back through the queue as {"type":tag,"data":...}. */
void fetch(const char *method, const char *path, const char *tag, cJSON *body)
{
    Job *j = calloc(1, sizeof *j);
    if (!j)
        return;
    copystr(j->method, sizeof j->method, method);
    copystr(j->path, sizeof j->path, path);
    copystr(j->tag, sizeof j->tag, tag);
    j->body = body ? cJSON_PrintUnformatted(body) : NULL;
    run_thread(job_run, j);
}

void take_settings(cJSON *reply)
{
    if (cJSON_IsObject(cJSON_GetObjectItem(reply, "settings"))) {
        cJSON_Delete(g_settings);
        g_settings = cJSON_DetachItemFromObject(reply, "settings");
    }
}

void save_setting(const char *key, cJSON *value)
{
    cJSON *b = cJSON_CreateObject(), *r;
    cJSON_AddItemToObject(b, key, value);
    r = api("POST", "/api/settings", b);
    cJSON_Delete(b);
    if (r)
        take_settings(r);
    cJSON_Delete(r);
}

int has_nocase(const char *text, const char *part)
{
    size_t n = strlen(part), i;
    for (; *text; text++) {
        for (i = 0; i < n && tolower((unsigned char)text[i]) == tolower((unsigned char)part[i]); i++)
            ;
        if (i == n)
            return 1;
    }
    return !n;
}

/* ------------------------------------------------------------------ log colouring */

/* Same rules as the modern interface: red for errors, tracebacks and anything that says it
 * failed (but not counters like "lost 0"), yellow for warnings, green for good news. */
static const char *ERR_WORDS[] = {
    "error", "errors", "failed", "failure", "fail", "could not", "couldn't", "couldnt", "cannot",
    "can't", "can not", "unable", "not found", "no modem", "denied", "refused", "timeout",
    "timed out", "time out", "dropped", "lost", "exited", "exception", "abort", "aborted",
    "no carrier", "sorry, try again", "wrong password", NULL
};

static int is_word(int c) { return isalnum(c) || c == '_'; }

static int has_err_word(const char *line)
{
    char low[2048];
    size_t n = strlen(line), i;
    int k;
    if (n >= sizeof low)
        n = sizeof low - 1;
    for (i = 0; i < n; i++)
        low[i] = (char)tolower((unsigned char)line[i]);
    low[n] = 0;
    for (k = 0; ERR_WORDS[k]; k++) {
        size_t wl = strlen(ERR_WORDS[k]);
        const char *p = low;
        while ((p = strstr(p, ERR_WORDS[k])) != NULL) {
            const char *e = p + wl, *q = e;
            int ok = (p == low || (!is_word((unsigned char)p[-1]) && p[-1] != '-')) && !is_word((unsigned char)*e);
            while (ok && (*q == ' ' || *q == '=' || *q == ':' || *q == '\t'))
                q++;
            if (ok && isdigit((unsigned char)*q))
                ok = 0;                                  /* "shell errors 0" is a counter */
            if (ok && (strncmp(e, " control", 8) == 0 || strncmp(e, " ok", 3) == 0))
                ok = 0;
            if (ok)
                return 1;
            p = e;
        }
    }
    return 0;
}

static int has_timestamp(const char *l)
{
    return strlen(l) > 9 && l[2] == ':' && l[5] == ':' && l[8] == ' ';
}

enum { LC_NORMAL, LC_ERR, LC_WARN, LC_CMD, LC_GOOD, LC_DIM, LC_FIX };

static int classify(const char *line)
{
    if (strncmp(line, "Traceback", 9) == 0) {
        g_in_trace = 1;
        return LC_ERR;
    }
    if (g_in_trace) {
        const char *p = line;
        if (*line == ' ' || *line == '\t')
            return LC_ERR;
        g_in_trace = 0;
        while (is_word((unsigned char)*p) || *p == '.')
            p++;
        if (p > line && (*p == ':' || *p == 0) &&
            (strstr(line, "Error") || strstr(line, "Exception") || strstr(line, "Exit")) &&
            (size_t)(p - line) >= 4)
            return LC_ERR;
    }
    if (has_timestamp(line)) {
        if (strncmp(line + 9, "ERROR", 5) == 0 || strncmp(line + 9, "CRITICAL", 8) == 0)
            return LC_ERR;
        if (strncmp(line + 9, "DEBUG", 5) == 0)
            return LC_NORMAL;
    }
    if (!strstr(line, "RETRAIN") && !strstr(line, "renegotiation #") && has_err_word(line))
        return LC_ERR;
    if (strstr(line, "WARNING"))
        return LC_WARN;
    if (line[0] == '$')
        return LC_CMD;
    {
        char low[512];
        size_t i, n = strlen(line);
        if (n >= sizeof low)
            n = sizeof low - 1;
        for (i = 0; i < n; i++)
            low[i] = (char)tolower((unsigned char)line[i]);
        low[n] = 0;
        if (strstr(low, "connected") || strstr(low, "hearing digits") || strstr(low, "dialled"))
            return LC_GOOD;
    }
    return LC_NORMAL;
}

static int utf8_len(const char *s)
{
    int n = 0;
    for (; *s; s++)
        if (((unsigned char)*s & 0xC0) != 0x80)
            n++;
    return n;
}

/* one line in the box, in its colour */
static int g_log_last;      /* where the newest line starts */

static void log_put(const char *line, int cls)
{
    int start = IupGetInt(txt_log, "COUNT");
    const char *c = cls == LC_ERR ? col(C_ERR) : cls == LC_WARN ? col(C_WARN) : cls == LC_GOOD ? col(C_OK) :
                    cls == LC_CMD || cls == LC_FIX ? col(C_CMD) : cls == LC_DIM ? col(C_GREY) : NULL;
    if (start > 0)
        start++;                                         /* APPEND adds a newline first */
    g_log_last = start;
    IupSetStrAttribute(txt_log, "APPEND", line);
    if (c) {
        Ihandle *tag = IupUser();
        IupSetStrAttribute(tag, "FGCOLOR", c);
        if (cls == LC_ERR)
            IupSetAttribute(tag, "WEIGHT", "BOLD");
        IupSetStrf(tag, "SELECTIONPOS", "%d:%d", start, start + utf8_len(line));
        IupSetAttribute(txt_log, "ADDFORMATTAG_HANDLE", (char *)tag);
    }
    g_logring_lines++;
}

/* The engine's lines are "12:00:00 LEVEL   message", laid out like the modern window's
 * (Settings > Advanced > Log layout): the level becomes a mark, "-> " lines (what to try)
 * and technical ones go under the line they belong to, and "grouped" gives each call its
 * own section with a summary. */
#ifdef _WIN32
#  define MARK_ERR "\xc3\x97 "          /* XP's fonts have no heavier cross or warning sign */
#  define MARK_WARN "! "
#else
#  define MARK_ERR "\xe2\x9c\x96 "
#  define MARK_WARN "\xe2\x9a\xa0 "
#endif
#define NO_TIME "         "

static struct {
    int section, calls, open;           /* section: 0 none, 1 start-up, 2 a call */
    int reneg, retrain;
    char first[16], down[16], up[16], std[16], len[16], bad[40];
} g_lay;

static void log_header(const char *title, const char *t)
{
    char s[200];
    int n = 44 - (int)strlen(title);
    snprintf(s, sizeof s, NO_TIME "-- %s %.*s %s", title, n < 4 ? 4 : n,
             "--------------------------------------------", t);
    log_put(s, LC_CMD);
}

static void call_note(const char *m)    /* what the summary needs, from the lines themselves */
{
    char a[16] = "", b[16] = "", c[16] = "";
    if (!g_lay.open)
        return;
    if (sscanf(m, "CONNECT %15[0-9,] / %15[0-9,] bit/s (%15[^,)]", a, b, c) == 3) {
        if (!*g_lay.first)
            copystr(g_lay.first, sizeof g_lay.first, a);
        copystr(g_lay.down, sizeof g_lay.down, a);
        copystr(g_lay.up, sizeof g_lay.up, b);
        copystr(g_lay.std, sizeof g_lay.std, c);
    } else if (sscanf(m, "Renegotiation: still %15[0-9,]", a) == 1 ||
               sscanf(m, "Renegotiation: %*[0-9,] -> %15[0-9,]", a) == 1) {
        g_lay.reneg++;
        copystr(g_lay.down, sizeof g_lay.down, a);
    } else if (!strncmp(m, "Retrain: ", 9)) {
        g_lay.retrain++;
    } else if (sscanf(m, "Disconnected after %15[0-9:]", a) == 1) {
        copystr(g_lay.len, sizeof g_lay.len, a);
    } else if (!strncmp(m, "Call dropped", 12) || !strncmp(m, "Couldn't connect", 16)) {
        snprintf(g_lay.bad, sizeof g_lay.bad, "%.*s", (int)strcspn(m, ":"), m);
    }
}

static void call_end(const char *t)
{
    char s[300], h[40];
    size_t o;
    if (!g_lay.open)
        return;
    g_lay.open = 0;
    snprintf(h, sizeof h, "Call %d summary", g_lay.calls);
    log_header(h, t);
    o = (size_t)snprintf(s, sizeof s, NO_TIME "  %s%s", g_lay.len, *g_lay.len ? " - " : "");
    if (*g_lay.down)
        o += (size_t)snprintf(s + o, sizeof s - o, "%s%s%s down - %s up (%s)",
                              strcmp(g_lay.first, g_lay.down) ? g_lay.first : "",
                              strcmp(g_lay.first, g_lay.down) ? " -> " : "", g_lay.down, g_lay.up, g_lay.std);
    else
        o += (size_t)snprintf(s + o, sizeof s - o, "no connection");
    if (g_lay.reneg)
        o += (size_t)snprintf(s + o, sizeof s - o, " - %d renegotiation%s", g_lay.reneg, g_lay.reneg == 1 ? "" : "s");
    if (g_lay.retrain)
        o += (size_t)snprintf(s + o, sizeof s - o, " - %d retrain%s", g_lay.retrain, g_lay.retrain == 1 ? "" : "s");
    if (*g_lay.bad)
        snprintf(s + o, sizeof s - o, " - %s", g_lay.bad);
    log_put(s, *g_lay.bad ? LC_WARN : LC_GOOD);
}

static int starts(const char *s, const char *with) { return !strncmp(s, with, strlen(with)); }

static void log_show(const char *line)
{
    char t[10] = "", lv[12] = "", out[2100];
    const char *m = NULL, *lay = jstr(g_settings, "log_layout");
    int cls, pos = 0;
    if (has_timestamp(line) && sscanf(line + 9, "%11[A-Z]%n", lv, &pos) == 1 && line[9 + pos] == ' ' &&
        (!strcmp(lv, "DEBUG") || !strcmp(lv, "TECH") || !strcmp(lv, "INFO") || !strcmp(lv, "WARNING") ||
         !strcmp(lv, "ERROR") || !strcmp(lv, "CRITICAL"))) {
        snprintf(t, sizeof t, "%.8s", line);
        for (m = line + 9 + pos; *m == ' '; m++)
            ;
    }
    if (!strcmp(lay, "grouped")) {
        const char *x = m ? m : line;
        if (line[0] == '$' || starts(x, "Ready.") || starts(x, "Apple modem off-hook") || starts(x, "Stopping") ||
            starts(x, "Dreamcast still off-hook"))
            call_end(t);
        if (m && !g_lay.open && (starts(m, "Dreamcast off-hook") || starts(m, "Dreamcast dialled"))) {
            char h[24];
            int calls = g_lay.calls + 1;
            memset(&g_lay, 0, sizeof g_lay);
            g_lay.calls = calls;
            g_lay.open = 1;
            g_lay.section = 2;
            snprintf(h, sizeof h, "Call %d", calls);
            log_header(h, t);
        } else if (m && !g_lay.section) {
            g_lay.section = 1;
            log_header("Start-up", t);
        }
        if (line[0] == '$')
            g_lay.section = 0;
        if (m)
            call_note(m);
    }
    if (!m) {
        log_put(line, classify(line));
        return;
    }
    cls = classify(line);
    if (starts(m, "-> ")) {
        snprintf(out, sizeof out, NO_TIME "\xe2\x86\x92 %s", m + 3);
        cls = LC_FIX;
    } else if (starts(m, "details: ") || (!strcmp(lv, "TECH") && !strcmp(lay, "under"))) {
        snprintf(out, sizeof out, NO_TIME "  %s", m);
        cls = LC_DIM;
    } else if (!strcmp(lv, "TECH") || !strcmp(lv, "DEBUG")) {
        snprintf(out, sizeof out, "%s %s", t, m);
        cls = LC_DIM;
    } else if (!strcmp(lv, "ERROR") || !strcmp(lv, "CRITICAL")) {
        snprintf(out, sizeof out, "%s " MARK_ERR "%s", t, m);
        cls = LC_ERR;
    } else if (!strcmp(lv, "WARNING")) {
        snprintf(out, sizeof out, "%s " MARK_WARN "%s", t, m);
        cls = LC_WARN;
    } else {
        snprintf(out, sizeof out, "%s %s", t, m);
        if (starts(m, "Update available: "))
            cls = LC_CMD;
        else if (cls != LC_ERR)         /* "Disconnected" isn't good news */
            cls = starts(m, "CONNECT ") || starts(m, "Ready.") || strstr(m, "connected - have fun") ||
                  has_nocase(m, "hearing digits") || strstr(m, "dialled") ? LC_GOOD : LC_NORMAL;
    }
    log_put(out, cls);
}

/* The welcome at the top of the log, like the modern window's: version, name, and what's going
 * on today. What didn't load is left out. */
static struct { char text[500]; int key, len, colour; } g_wel[8];
static int g_nwel, g_wel_got;           /* got: 1 about, 2 players, 4 events, 8 play */
static char g_wel_at[10], g_wel_version[40], g_wel_update[40];

void welcome_line(const char *a, const char *key, int colour, const char *b)
{
    if (g_nwel >= (int)(sizeof g_wel / sizeof g_wel[0]))
        return;
    snprintf(g_wel[g_nwel].text, sizeof g_wel[0].text, "%s %s%s%s", g_wel_at, a, key, b);
    g_wel[g_nwel].key = utf8_len(g_wel_at) + 1 + utf8_len(a);
    g_wel[g_nwel].len = utf8_len(key);
    g_wel[g_nwel++].colour = colour;
}

static void welcome_make(void)
{
    const char *name = jstr(g_settings, "username");
    char t[80];
    if (!*g_wel_at) {
        time_t now = time(NULL);
        strftime(g_wel_at, sizeof g_wel_at, "%H:%M:%S", localtime(&now));
    }
    g_nwel = 0;
    snprintf(t, sizeof t, "DreamDial%s%s", *g_wel_version ? " version " : "", g_wel_version);
    if (*g_wel_update) {
        char up[80];
        snprintf(up, sizeof up, "(Update available %.*s)", (int)strcspn(g_wel_update, "-"), g_wel_update);
        copystr(t + strlen(t), sizeof t - strlen(t), " ");
        welcome_line(t, up, C_WARN, "");
    } else {
        welcome_line(t, "", C_CMD, "");
    }
    welcome_line(*name ? "Welcome, " : "Welcome", name, C_CMD, "!");
    if (g_players) {
        time_t now = time(NULL);
        struct tm *v = localtime(&now);
        int on = cJSON_GetArraySize(cJSON_GetObjectItem(g_players, "online")), today = on;
        int midnight = v ? v->tm_hour * 60 + v->tm_min : 0;
        const cJSON *p;
        cJSON_ArrayForEach(p, cJSON_GetObjectItem(g_players, "offline"))
            if (cJSON_IsNumber(cJSON_GetObjectItem(p, "seen_min")) && jnum(p, "seen_min") <= midnight)
                today++;
        snprintf(t, sizeof t, "%d player%s online now", on, on == 1 ? "" : "s");
        {
            char seen[40];
            snprintf(seen, sizeof seen, ", %d seen today.", today);
            welcome_line("", t, C_OK, seen);
        }
    }
    welcome_games();
}

static void welcome_show(void)          /* the box is empty */
{
    int i;
    for (i = 0; i < g_nwel; i++) {
        int start = IupGetInt(txt_log, "COUNT");
        log_put(g_wel[i].text, LC_NORMAL);
        if (g_wel[i].len) {
            Ihandle *tag = IupUser();
            start += (start > 0) + g_wel[i].key;
            IupSetStrAttribute(tag, "FGCOLOR", col(g_wel[i].colour));
            IupSetStrf(tag, "SELECTIONPOS", "%d:%d", start, start + g_wel[i].len);
            IupSetAttribute(txt_log, "ADDFORMATTAG_HANDLE", (char *)tag);
        }
    }
    g_logring_lines = 0;                /* not the log's own */
}

/* the newest n lines again */
static void log_refill(int n)
{
    int i;
    IupSetAttribute(txt_log, "VALUE", "");
    g_logring_lines = g_in_trace = 0;
    memset(&g_lay, 0, sizeof g_lay);
    welcome_show();
    for (i = n < g_logring_n ? g_logring_n - n : 0; i < g_logring_n; i++)
        log_show(g_logring[(g_logring_head + i) % LOG_KEEP]);
    g_log_end = 2;
}

void refill_log(void) { log_refill(LOG_KEEP); }

/* a newer version is out ("" = no): said next to ours */
void welcome_update(const char *version)
{
    if (!strcmp(version, g_wel_update))
        return;
    copystr(g_wel_update, sizeof g_wel_update, version);
    welcome_make();
    refill_log();
}

static void welcome_got(int what, int ok)       /* only the first time: the numbers don't change while you read */
{
    if (!ok || (g_wel_got & what))
        return;
    g_wel_got |= what;
    welcome_make();
    refill_log();
}

static void log_add(const char *raw, int again)
{
    char line[2048], *keep;
    size_t n;
    if (again && g_logring_n > 0 && g_logring_lines > 0) {
        /* the same modem message with a higher "(x5)": take the line before away */
        g_logring_n--;
        free(g_logring[(g_logring_head + g_logring_n) % LOG_KEEP]);
        IupSetStrf(txt_log, "SELECTIONPOS", "%d:%d", g_log_last > 0 ? g_log_last - 1 : 0, IupGetInt(txt_log, "COUNT"));
        IupSetAttribute(txt_log, "SELECTEDTEXT", "");
        g_logring_lines--;
    }
    copystr(line, sizeof line, raw);
    n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
        line[--n] = 0;
    /* keep a ring of recent lines so the box can be refilled when it gets long */
    if ((keep = malloc(n + 1)) == NULL) {
        /* out of memory: the line still goes in the box, just not in the ring */
    } else if (g_logring_n == LOG_KEEP) {
        free(g_logring[g_logring_head]);
        g_logring[g_logring_head] = strcpy(keep, line);
        g_logring_head = (g_logring_head + 1) % LOG_KEEP;
    } else {
        g_logring[(g_logring_head + g_logring_n) % LOG_KEEP] = strcpy(keep, line);
        g_logring_n++;
    }
    if (g_logring_lines >= LOG_KEEP * 2) {                   /* trim: refill with the newest half */
        log_refill(LOG_KEEP / 2);
    } else {
        log_show(line);
    }
    g_log_end = 2;
}

static void log_clear(void)
{
    int i;
    for (i = 0; i < g_logring_n; i++)
        free(g_logring[(g_logring_head + i) % LOG_KEEP]);
    g_logring_n = g_logring_head = g_logring_lines = g_in_trace = 0;
    memset(&g_lay, 0, sizeof g_lay);
    IupSetAttribute(txt_log, "VALUE", "");
    welcome_make();
    welcome_show();
}

/* ------------------------------------------------------------------ status display */

static void update_statusbar(void)
{
    char buf[128];
    const char *speed = jstr(g_info, "speed"), *dc = jstr(g_info, "dcnow");
    if (strcmp(g_state, "connected") == 0 && g_have_since) {
        long s = (long)(time(NULL) - g_since);
        snprintf(buf, sizeof buf, "Connected %ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    } else {
        const char *label = g_state;
        size_t i;
        for (i = 0; i < sizeof STATES / sizeof STATES[0]; i++)
            if (strcmp(STATES[i][0], g_state) == 0)
                label = STATES[i][1];
        copystr(buf, sizeof buf, label);
    }
    IupSetStrAttribute(sb_main, "TITLE", buf);
    IupSetStrAttribute(sb_speed, "TITLE", *speed ? speed : "-");
    snprintf(buf, sizeof buf, "DC Now: %s", *dc ? dc : (jbool(g_settings, "dcnow") ? "on" : "off"));
    IupSetStrAttribute(sb_dcnow, "TITLE", buf);
}

static void show_state(const char *st, const char *detail, const cJSON *cf, int running)
{
    const char *label = st, *hint = "", *color = txt_fg();
    char det[600], title[32];
    int retrain = 0, warn;
    size_t i;
    for (i = 0; i < sizeof STATES / sizeof STATES[0]; i++)
        if (strcmp(STATES[i][0], st) == 0) {
            label = STATES[i][1];
            hint = STATES[i][2];
        }
    if (!strcmp(st, "error"))
        hint = "Press Start to try again.";
    copystr(g_state, sizeof g_state, st);
    g_running = running;
    copystr(det, sizeof det, detail && *detail ? detail : hint);
    warn = !strcmp(st, "listening") && !strncmp(det, "Adapter not set up:", 19);
    if (!strcmp(st, "error") || !strcmp(st, "dropped") || warn) {   /* "Title: what to do" */
        const char *c = strstr(det, ": ");
        if (c && c - det >= 2 && c - det <= 24) {
            snprintf(title, sizeof title, "%.*s", (int)(c - det), det);
            memmove(det, c + 2, strlen(c + 2) + 1);
            label = title;
        }
    }
    if (!strcmp(st, "connected") && !strcmp(jstr(g_info, "line"), "retraining")) {
        label = "Retraining";
        copystr(det, sizeof det, "The line is retraining. This takes about 15 seconds.");
        retrain = 1;
    } else if (strcmp(st, "connected") == 0 && *jstr(g_info, "game"))
        snprintf(det, sizeof det, "Playing %s", jstr(g_info, "game"));

    if (!strcmp(st, "connected"))
        color = col(retrain ? C_BUSY : C_OK);
    else if (!strcmp(st, "error") || !strcmp(st, "dropped") || warn ||
             (!strcmp(st, "listening") && (!strncmp(det, "Call dropped", 12) || !strncmp(det, "Couldn't", 8))))
        color = col(C_ERR);
    else if (!strcmp(st, "starting") || !strcmp(st, "answering") || !strcmp(st, "hangup_wait"))
        color = col(C_BUSY);
    else if (!strcmp(st, "listening"))
        color = col(C_READY);

    copystr(g_st_label, sizeof g_st_label, label);
    copystr(g_st_detail, sizeof g_st_detail, det);
    copystr(g_st_color, sizeof g_st_color, color);
    IupSetStrAttribute(cv_state, "TIP", det);
    IupUpdate(cv_state);
    IupSetAttribute(btn_go, "TITLE", running ? "Disconnect" : "Start");
    g_have_since = cJSON_IsNumber(cf);
    if (g_have_since)
        g_since = time(NULL) - (time_t)cf->valuedouble;
    update_statusbar();
    vmu_tidy();
}

static void show_info(const char *key, const char *value)
{
    int i;
    char val[512], k[64];
    /* copy first: callers may pass strings owned by g_info, which is replaced below */
    copystr(val, sizeof val, value);
    copystr(k, sizeof k, key);
    key = k;
    if (!g_info)
        g_info = cJSON_CreateObject();
    cJSON_DeleteItemFromObjectCaseSensitive(g_info, key);
    cJSON_AddStringToObject(g_info, key, val);
    for (i = 0; i < 6; i++)
        if (strcmp(INFO_KEYS[i][0], key) == 0) {
            IupSetStrAttribute(lbl_val[i], "TITLE", *val ? val : "-");
            IupSetStrAttribute(lbl_val[i], "TIP", *val ? val : NULL);
        }
    if (!strcmp(key, "vmu"))
        vmu_tidy();
    if (!strcmp(key, "dead_sites") && g_settings) {     /* the engine turned it off at hang-up */
        cJSON_ReplaceItemInObjectCaseSensitive(g_settings, "vmu_dead_sites", cJSON_CreateBool(0));
        vmu_tidy();
    }
    if ((!strcmp(key, "game") || !strcmp(key, "line")) && strcmp(g_state, "connected") == 0)
    {
        int had = g_have_since;           /* refresh "Playing ..." without losing the call timer */
        time_t since = g_since;
        show_state(g_state, "", NULL, g_running);
        g_have_since = had;
        g_since = since;
    }
    update_statusbar();
}

/* ------------------------------------------------------------------ settings changed */

void sync_settings(void)
{
    char you[160];
    int was = g_syncing;
    static int told;
    if (!g_settings)
        return;
    if (!jbool(g_settings, "unsaved")) {
        told = 0;
    } else if (!told) {
        told = 1;
        IupMessage("DreamDial", "Your settings aren't being saved: DreamDial can't write to its settings folder.\n"
                   "The log on the Status tab says which one.");
    }
    g_syncing = 1;
    IupSetAttribute(tg_snd, "VALUE", jbool(g_settings, "handshake_sound") ? "ON" : "OFF");
    IupSetAttribute(tg_snd, "TIP", jbool(g_settings, "handshake_sound")
                    ? "Modem sounds on, click to mute"
                    : "Modem sounds off, click to hear");
    settings_sync();
    vmu_sync();
    if (*jstr(g_settings, "username"))
        snprintf(you, sizeof you, "You: %s", jstr(g_settings, "username"));
    else
        snprintf(you, sizeof you, "You: unnamed (set a name in Settings > Online profile)");
    IupSetStrAttribute(lbl_you, "TITLE", you);
    g_syncing = was;
    update_statusbar();
}

int dp(int n) { return (n * g_dpi + 48) / 96; }

/* ------------------------------------------------------------------ buddy list */

#define HDR_H (g_line + dp(8))
#define ROW_H (2 * g_line + dp(12))
#define AV dp(30)

static int group_shown(int g)           /* Friends only when there are some */
{
    int i;
    for (i = 0; g == G_FRIENDS && i < g_npl; i++)
        if (g_pl[i].group == g)
            return 1;
    return g != G_FRIENDS;
}

static int bud_content_h(void)
{
    int g, h = 0, i;
    for (g = 0; g < NGROUPS; g++) {
        h += group_shown(g) ? HDR_H : 0;
        if (!g_collapsed[g])
            for (i = 0; i < g_npl; i++)
                if (g_pl[i].group == g)
                    h += ROW_H;
    }
    return h + 4;
}

static void bud_scroll_update(void)
{
    int w = 0, h = 0, total = bud_content_h(), pos;
    IupGetIntInt(cv_bud, "DRAWSIZE", &w, &h);
    IupSetInt(cv_bud, "YMAX", total > 1 ? total : 1);
    IupSetInt(cv_bud, "DY", h > 1 ? h : 1);
    pos = IupGetInt(cv_bud, "POSY");
    if (pos > total - h)
        IupSetInt(cv_bud, "POSY", total - h > 0 ? total - h : 0);
    IupUpdate(cv_bud);
}

void bold_font(char *out, size_t n)
{
    /* "Face, Size" or "Face Size" -> "Face, Bold Size" */
    const char *f = IupGetGlobal("DEFAULTFONT"), *size = f ? strrchr(f, ' ') : NULL, *end = f ? strchr(f, ',') : NULL;
    if (size && !end)
        end = size;
    if (size)
        snprintf(out, n, "%.*s, Bold%s", (int)(end - f), f, size);
    else
        copystr(out, n, f ? f : "");
}

static void name_color(const char *name, int *r, int *g, int *b)
{
    static const int PAL[6][3] = {{59, 111, 209}, {192, 88, 43}, {46, 139, 87}, {123, 75, 179}, {196, 150, 28}, {40, 140, 160}};
    unsigned h = 5381;
    for (; *name; name++)
        h = h * 33 + (unsigned char)tolower((unsigned char)*name);
    *r = PAL[h % 6][0];
    *g = PAL[h % 6][1];
    *b = PAL[h % 6][2];
}

/* XP-era framed user picture: white mat, grey edge, glossy colour, person silhouette. */
static void draw_avatar(Ihandle *ih, int x, int y, const char *name, int online)
{
    int r, g, b, cx = x + AV / 2;
    name_color(name, &r, &g, &b);
    if (!online)
        r = g = b = 150;
    IupSetAttribute(ih, "DRAWSTYLE", "FILL");
    IupSetAttribute(ih, "DRAWCOLOR", "138 138 138");
    IupDrawRectangle(ih, x - 3, y - 3, x + AV + 2, y + AV + 2);
    IupSetAttribute(ih, "DRAWCOLOR", "255 255 255");
    IupDrawRectangle(ih, x - 2, y - 2, x + AV + 1, y + AV + 1);
    IupSetStrf(ih, "DRAWCOLOR", "%d %d %d", r, g, b);
    IupDrawRectangle(ih, x, y, x + AV - 1, y + AV - 1);
    IupSetStrf(ih, "DRAWCOLOR", "%d %d %d", r + (255 - r) * 2 / 5, g + (255 - g) * 2 / 5, b + (255 - b) * 2 / 5);
    IupDrawRectangle(ih, x, y, x + AV - 1, y + AV / 2 - 1);
    IupDrawSetClipRect(ih, x, y, x + AV - 1, y + AV - 1);
    IupSetAttribute(ih, "DRAWCOLOR", "246 246 246");
    IupDrawArc(ih, cx - dp(5), y + dp(6), cx + dp(5), y + dp(16), 0, 360);             /* head */
    IupDrawArc(ih, cx - dp(10), y + dp(19), cx + dp(10), y + AV + dp(14), 0, 360);     /* shoulders */
    IupDrawResetClip(ih);
}

static int bud_action(Ihandle *ih, float posx, float posy)
{
    int w, h, gi, i, y, idx = 0;
    char bold[128];
    const char *font = IupGetGlobal("DEFAULTFONT");
    (void)posx;
    bold_font(bold, sizeof bold);
    IupDrawBegin(ih);
    IupDrawGetSize(ih, &w, &h);
    IupSetAttribute(ih, "DRAWSTYLE", "FILL");
    IupSetAttribute(ih, "DRAWCOLOR", txt_bg());
    IupDrawRectangle(ih, 0, 0, w - 1, h - 1);
    y = 2 - (int)posy;
    if (g_npl == 0) {
        IupSetAttribute(ih, "DRAWFONT", font);
        IupSetAttribute(ih, "DRAWCOLOR", col(C_GREY));
        IupDrawText(ih, "Loading the player list...", 26, dp(12), dp(12), -1, -1);
    }
    for (gi = 0; gi < NGROUPS && g_npl; gi++) {
        static const char *TITLES[] = {"Friends", "Online", "Offline"};
        int count = 0, tx = dp(8), ty = y + HDR_H / 2;
        char hdr[64];
        for (i = 0; i < g_npl; i++)
            count += g_pl[i].group == gi;
        if (!group_shown(gi))
            continue;
        if (y + HDR_H > 0 && y < h) {
            int tri[6];
            IupSetAttribute(ih, "DRAWCOLOR", txt_fg());
            IupSetAttribute(ih, "DRAWSTYLE", "FILL");
            if (g_collapsed[gi]) {
                tri[0] = tx; tri[1] = ty - dp(4); tri[2] = tx + dp(5); tri[3] = ty; tri[4] = tx; tri[5] = ty + dp(4);
            } else {
                tri[0] = tx - 1; tri[1] = ty - dp(2); tri[2] = tx + dp(7); tri[3] = ty - dp(2); tri[4] = tx + dp(3); tri[5] = ty + dp(3);
            }
            IupDrawPolygon(ih, tri, 3);
            snprintf(hdr, sizeof hdr, "%s (%d)", TITLES[gi], count);
            IupSetAttribute(ih, "DRAWFONT", bold);
            IupDrawText(ih, hdr, (int)strlen(hdr), tx + dp(12), y + dp(3), -1, -1);
        }
        y += HDR_H;
        if (g_collapsed[gi])
            continue;
        for (i = 0; i < g_npl; i++) {
            Player *p = &g_pl[i];
            int sel = (i == g_sel), tw = 0, th = 0, rx = dp(16), nx = rx + AV + dp(14), ny = y + dp(4);
            if (p->group != gi)
                continue;
            idx++;
            if (y + ROW_H > 0 && y < h) {
                const char *ink = sel ? "255 255 255" : (p->online ? txt_fg() : col(C_GREY));
                const char *grey = sel ? "225 232 255" : col(C_GREY);
                if (sel) {
                    IupSetAttribute(ih, "DRAWCOLOR", sel_bg());
                    IupSetAttribute(ih, "DRAWSTYLE", "FILL");
                    IupDrawRectangle(ih, 1, y, w - 2, y + ROW_H - 1);
                }
                draw_avatar(ih, rx + 3, y + (ROW_H - AV) / 2, p->name, p->online);
                if (*p->pic)            /* their own picture, once it's here */
                    pic_draw(ih, p->pic, rx + 3, y + (ROW_H - AV) / 2, AV, AV);
                IupSetAttribute(ih, "DRAWFONT", p->online ? bold : font);
                IupSetAttribute(ih, "DRAWCOLOR", ink);
                IupDrawText(ih, p->name, (int)strlen(p->name), nx, ny, -1, -1);
                IupDrawGetTextSize(ih, p->name, (int)strlen(p->name), &tw, &th);
                IupSetAttribute(ih, "DRAWFONT", font);
                IupSetAttribute(ih, "DRAWCOLOR", grey);
                if (p->cc[0])
                    IupDrawText(ih, p->cc, (int)strlen(p->cc), nx + tw + dp(6), ny, -1, -1);
                IupDrawText(ih, p->line2, (int)strlen(p->line2), nx, ny + th, -1, -1);
                IupSetAttribute(ih, "DRAWSTYLE", "FILL");
                IupSetAttribute(ih, "DRAWCOLOR", p->online ? "46 160 67" : "187 187 187");
                IupDrawArc(ih, w - dp(18), y + ROW_H / 2 - dp(4), w - dp(10), y + ROW_H / 2 + dp(4), 0, 360);
            }
            y += ROW_H;
        }
    }
    (void)idx;
    IupDrawEnd(ih);
    return IUP_DEFAULT;
}

static int bud_hit(int ycontent, int *is_header)
{
    int gi, i, y = 2;
    for (gi = 0; gi < NGROUPS; gi++) {
        if (!group_shown(gi))
            continue;
        if (ycontent >= y && ycontent < y + HDR_H) {
            *is_header = 1;
            return gi;
        }
        y += HDR_H;
        if (g_collapsed[gi])
            continue;
        for (i = 0; i < g_npl; i++) {
            if (g_pl[i].group != gi)
                continue;
            if (ycontent >= y && ycontent < y + ROW_H) {
                *is_header = 0;
                return i;
            }
            y += ROW_H;
        }
    }
    return -1;
}

static int is_friend(const char *name)
{
    const cJSON *f;
    cJSON_ArrayForEach(f, cJSON_GetObjectItem(g_settings, "friends"))
        if (cJSON_IsString(f) && strlen(f->valuestring) == strlen(name) && has_nocase(f->valuestring, name))
            return 1;
    return 0;
}

cJSON *player_named(const char *name)
{
    int g;
    cJSON *p;
    for (g = 0; g < 2; g++)
        cJSON_ArrayForEach(p, cJSON_GetObjectItem(g_players, g ? "offline" : "online"))
            if (!strcmp(jstr(p, "name"), name))
                return p;
    return NULL;
}

/* the chosen player's level and recent games, under the list */
static void show_player(void)
{
    const cJSON *p = g_sel >= 0 && g_sel < g_npl ? player_named(g_pl[g_sel].name) : NULL, *r;
    char t[600];
    size_t o;
    int n = 0;
    IupSetAttribute(btn_friend, "ACTIVE", p ? "YES" : "NO");
    IupSetAttribute(btn_friend, "TITLE", p && is_friend(jstr(p, "name")) ? "Remove from friends" : "Add to friends");
    if (!p) {
        IupSetAttribute(lbl_player, "TITLE", "Pick a player to see their level and recent games.");
        return;
    }
    o = (size_t)snprintf(t, sizeof t, "%s", jstr(p, "name"));
    if (*jstr(p, "level"))
        o += (size_t)snprintf(t + o, sizeof t - o, "  -  %s (%d of 7)", jstr(p, "level"), (int)jnum(p, "rank"));
    cJSON_ArrayForEach(r, cJSON_GetObjectItem(p, "recent"))
        if (o < sizeof t && *jstr(r, "name"))
            o += (size_t)snprintf(t + o, sizeof t - o, "%s%s", n++ ? ", " : "\nRecent games: ", jstr(r, "name"));
    IupSetStrAttribute(lbl_player, "TITLE", t);
}

static void group_players(void);

static int do_friend(Ihandle *ih)
{
    cJSON *list, *f;
    char name[64];
    int was;
    (void)ih;
    if (g_sel < 0 || g_sel >= g_npl)
        return IUP_DEFAULT;
    copystr(name, sizeof name, g_pl[g_sel].name);
    was = is_friend(name);
    list = cJSON_CreateArray();
    cJSON_ArrayForEach(f, cJSON_GetObjectItem(g_settings, "friends"))
        if (cJSON_IsString(f) && !(strlen(f->valuestring) == strlen(name) && has_nocase(f->valuestring, name)))
            cJSON_AddItemToArray(list, cJSON_CreateString(f->valuestring));
    if (!was)
        cJSON_AddItemToArray(list, cJSON_CreateString(name));
    save_setting("friends", list);
    group_players();
    show_player();
    bud_scroll_update();
    return IUP_DEFAULT;
}

static int bud_button(Ihandle *ih, int but, int pressed, int x, int y, char *status)
{
    int hdr = 0, hit;
    (void)x;
    (void)status;
    if (but != IUP_BUTTON1 || !pressed)
        return IUP_DEFAULT;
    hit = bud_hit(y + IupGetInt(ih, "POSY"), &hdr);
    if (hit < 0)
        return IUP_DEFAULT;
    if (hdr)
        g_collapsed[hit] = !g_collapsed[hit];
    else
        g_sel = hit;
    show_player();
    bud_scroll_update();
    return IUP_DEFAULT;
}

static int bud_resize(Ihandle *ih, int w, int h)
{
    (void)ih;
    (void)w;
    (void)h;
    bud_scroll_update();
    return IUP_DEFAULT;
}

static int bud_scroll(Ihandle *ih, int op, float px, float py)
{
    (void)op;
    (void)px;
    (void)py;
    IupUpdate(ih);
    return IUP_DEFAULT;
}

static int bud_wheel(Ihandle *ih, float delta, int x, int y, char *status)
{
    int w = 0, h = 0, total = bud_content_h(), pos = IupGetInt(ih, "POSY") - (int)(delta * ROW_H);
    (void)x;
    (void)y;
    (void)status;
    IupGetIntInt(ih, "DRAWSIZE", &w, &h);
    if (pos > total - h)
        pos = total - h;
    if (pos < 0)
        pos = 0;
    IupSetInt(ih, "POSY", pos);
    IupUpdate(ih);
    return IUP_DEFAULT;
}

static void flag_to_cc(const char *flag, char cc[3])
{
    /* the server sends flag emoji (two regional indicators, F0 9F 87 A6..BF each) */
    const unsigned char *f = (const unsigned char *)flag;
    cc[0] = 0;
    if (strlen(flag) >= 8 && f[0] == 0xF0 && f[1] == 0x9F && f[2] == 0x87 && f[4] == 0xF0 && f[6] == 0x87) {
        cc[0] = (char)('A' + f[3] - 0xA6);
        cc[1] = (char)('A' + f[7] - 0xA6);
        cc[2] = 0;
    }
}

static void group_players(void)
{
    int i;
    for (i = 0; i < g_npl; i++)
        g_pl[i].group = is_friend(g_pl[i].name) ? G_FRIENDS : g_pl[i].online ? G_ONLINE : G_OFFLINE;
}

static void load_players(const cJSON *data)
{
    const cJSON *p;
    int n = cJSON_GetArraySize(cJSON_GetObjectItem(data, "online")) +
            cJSON_GetArraySize(cJSON_GetObjectItem(data, "offline")), g;
    char selname[64] = "";
    if (g_sel >= 0 && g_sel < g_npl)
        copystr(selname, sizeof selname, g_pl[g_sel].name);
    cJSON_Delete(g_players);
    g_players = cJSON_Duplicate(data, 1);
    free(g_pl);
    g_npl = 0;
    g_pl = calloc((size_t)(n ? n : 1), sizeof *g_pl);
    g_sel = -1;
    if (!g_pl)
        return;
    for (g = 0; g < 2; g++)
        cJSON_ArrayForEach(p, cJSON_GetObjectItem(data, g == 0 ? "online" : "offline")) {
            Player *q = &g_pl[g_npl];
            const char *act = jstr(p, "activity");
            copystr(q->name, sizeof q->name, jstr(p, "name"));
            if (!q->name[0])
                continue;
            flag_to_cc(jstr(p, "flag"), q->cc);
            copystr(q->line2, sizeof q->line2, *act ? act : (g == 0 ? "Online" : ""));
            q->online = (g == 0);
            if ((act = strstr(jstr(p, "avatar"), "/avatar/")) != NULL && strspn(act + 8, "0123456789abcdef") == 32)
                snprintf(q->pic, sizeof q->pic, "/avatar/%.32s", act + 8);
            if (selname[0] && strcmp(selname, q->name) == 0)
                g_sel = g_npl;
            g_npl++;
        }
    group_players();
    show_player();
    bud_scroll_update();
}

static int refresh_players(Ihandle *ih)
{
    (void)ih;
    fetch("GET", "/api/players", "_players", NULL);
    return IUP_DEFAULT;
}

static int refresh_all(Ihandle *ih)
{
    games_refresh();
    fetch("GET", "/api/vmu", "_vmu", NULL);
    fetch("GET", "/api/about", "_about", NULL);
    return refresh_players(ih);
}

/* ------------------------------------------------------------------ actions */

static void ask_password(const char *reason)
{
    Ihandle *txt = IupText(NULL), *d;
    IupSetAttribute(txt, "PASSWORD", "YES");
    IupSetAttribute(txt, "VISIBLECOLUMNS", "24");
    d = modal("DreamDial needs your password",
              IupVbox(IupLabel(reason && *reason ? reason : "Enter your password to start DreamDial."), txt, NULL),
              "OK", "Cancel", NULL);
    if (modal_run(d) == 1) {
        cJSON *b = cJSON_CreateObject();
        cJSON_AddStringToObject(b, "password", IupGetAttribute(txt, "VALUE"));
        cJSON_Delete(api("POST", "/api/start", b));
        cJSON_Delete(b);
    }
    IupDestroy(d);
}

static int go_action(Ihandle *ih)
{
    cJSON *r;
    (void)ih;
    if (g_running) {
        r = api("POST", "/api/stop", NULL);
        cJSON_Delete(r);
        return IUP_DEFAULT;
    }
    r = api("POST", "/api/start", NULL);
    if (r && jbool(r, "need_password"))
        ask_password("Enter your password to start DreamDial.");
    cJSON_Delete(r);
    return IUP_DEFAULT;
}

static int sound_toggle(Ihandle *ih, int on)
{
    (void)ih;
    if (!g_syncing) {
        save_setting("handshake_sound", cJSON_CreateBool(on));
        sync_settings();
    }
    return IUP_DEFAULT;
}

int switch_modern(Ihandle *ih)
{
    cJSON *b, *r;
    (void)ih;
    if (IupAlarm("Modern interface",
                 "Switch to the modern interface? This window closes and the full app opens. "
                 "A call in progress keeps going.", "Switch", "Cancel", NULL) != 1)
        return IUP_DEFAULT;
    b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "interface", "modern");
    r = api("POST", "/api/relaunch", b);
    cJSON_Delete(b);
    if (r && jbool(r, "ok")) {
        cJSON_Delete(r);
        return IUP_CLOSE;
    }
    IupMessage("Modern interface", r && *jstr(r, "error") ? jstr(r, "error") : "DreamDial couldn't switch.");
    cJSON_Delete(r);
    return IUP_DEFAULT;
}

static int menu_modern(Ihandle *ih)
{
    if (switch_modern(ih) == IUP_CLOSE)
        IupExitLoop();
    return IUP_DEFAULT;
}

static int edit_profile(Ihandle *ih)
{
    (void)ih;
    show_tab(TAB_SETTINGS);
    IupSetAttribute(IupGetHandle("settings_tabs"), "VALUEPOS", "1");
    return IUP_DEFAULT;
}

static int open_dcnow(Ihandle *ih)
{
    (void)ih;
    IupHelp("https://dreamcast.online/now/");
    return IUP_DEFAULT;
}

static int about(Ihandle *ih)
{
    (void)ih;
    show_tab(TAB_SETTINGS);
    IupSetAttribute(IupGetHandle("settings_tabs"), "VALUEPOS", "4");
    return IUP_DEFAULT;
}

static int quit_cb(Ihandle *ih) { (void)ih; return IUP_CLOSE; }

/* ------------------------------------------------------------------ event pump */

static void handle(const char *msg)
{
    cJSON *m = cJSON_Parse(msg), *v;
    const char *type;
    if (!m)
        return;
    type = jstr(m, "type");
    if (!strcmp(type, "snapshot")) {
        take_settings(m);
        cJSON_Delete(g_info);
        g_info = cJSON_DetachItemFromObject(m, "info");
        if (!cJSON_IsObject(g_info)) {
            cJSON_Delete(g_info);
            g_info = cJSON_CreateObject();
        }
        copystr(g_id, sizeof g_id, jstr(m, "id"));
        g_own_id = !cJSON_IsFalse(cJSON_GetObjectItem(m, "own_id"));
        {
            int i;
            for (i = 0; i < 6; i++) {
                const char *val = jstr(g_info, INFO_KEYS[i][0]);
                IupSetStrAttribute(lbl_val[i], "TITLE", *val ? val : "-");
            }
        }
        show_state(jstr(m, "state"), jstr(m, "detail"), cJSON_GetObjectItem(m, "connected_for"), jbool(m, "running"));
        log_clear();
        cJSON_ArrayForEach(v, cJSON_GetObjectItem(m, "log")) if (cJSON_IsString(v)) log_add(v->valuestring, 0);
        sync_settings();
    } else if (!strcmp(type, "state")) {
        show_state(jstr(m, "state"), jstr(m, "detail"), cJSON_GetObjectItem(m, "connected_for"), jbool(m, "running"));
        if (!strcmp(g_state, "connected"))
            fetch("GET", "/api/players", "_players", NULL);
        else if (!strcmp(g_state, "ended") || !strcmp(g_state, "stopped"))
            fetch("GET", "/api/playtime", "_play", NULL);
    } else if (!strcmp(type, "log")) {
        log_add(jstr(m, "line"), cJSON_IsTrue(cJSON_GetObjectItem(m, "again")));
    } else if (!strcmp(type, "info")) {
        show_info(jstr(m, "key"), jstr(m, "value"));
    } else if (!strcmp(type, "info_reset")) {
        int i;
        for (i = 0; i < 6; i++)
            show_info(INFO_KEYS[i][0], "");
    } else if (!strcmp(type, "need_password")) {
        ask_password(jstr(m, "reason"));
    } else if (!strcmp(type, "_players")) {
        v = cJSON_GetObjectItem(m, "data");
        if (v && !*jstr(v, "error"))
            load_players(v);
        else
            g_retry = 15;
        welcome_got(2, v && cJSON_GetObjectItem(v, "online") != NULL);
    } else if (!strcmp(type, "_gone")) {
        IupMessage("DreamDial", "Lost the connection to DreamDial's engine, so this window will close.");
        IupExitLoop();
    } else if (!vmu_message(type, m) && !games_message(type, m)) {
        settings_message(type, m);
    }
    v = cJSON_GetObjectItem(m, "data");
    if (!strcmp(type, "_about") && *jstr(v, "version")) {
        copystr(g_wel_version, sizeof g_wel_version, jstr(v, "version"));
        welcome_got(1, 1);
    } else if (!strcmp(type, "_events")) {
        welcome_got(4, cJSON_GetArraySize(cJSON_GetObjectItem(v, "events")) > 0);
    } else if (!strcmp(type, "_play")) {
        welcome_got(8, cJSON_GetArraySize(cJSON_GetObjectItem(v, "recent")) > 0);
    }
    cJSON_Delete(m);
}

#ifndef _WIN32
static volatile sig_atomic_t g_show;        /* DreamDial was started again: come to the front */
static void on_show(int sig) { (void)sig; g_show = 1; }
#endif

static int pump(Ihandle *ih)
{
    char *msg;
    int n = 0;
    (void)ih;
#ifndef _WIN32
    if (g_show) {
        g_show = 0;
        gtk_window_present(GTK_WINDOW(IupGetAttribute(dlg, "WID")));
    }
#endif
    while (n++ < 200 && (msg = queue_pop()) != NULL) {
        handle(msg);
        free(msg);
    }
    pics_pump();
    if (g_log_end) {                    /* to the newest line; again once the box has laid it out */
        g_log_end--;
        IupSetInt(txt_log, "SCROLLTOPOS", IupGetInt(txt_log, "COUNT"));
    }
    return IUP_DEFAULT;
}

static int tick(Ihandle *ih)
{
    static int secs;
    (void)ih;
    update_statusbar();
    ata_tick();
    if (g_retry && !--g_retry)
        refresh_players(NULL);
    if (++secs % 60 == 0) {
        fetch("GET", "/api/players", "_players", NULL);
        fetch("GET", "/api/sylverant", "_syl", NULL);
    }
    if (secs % 15 == 0)
        games_tick();
    if (secs % 600 == 0)
        games_refresh();
    return IUP_DEFAULT;
}

/* ------------------------------------------------------------------ layout */

Ihandle *frame(const char *title, Ihandle *child)
{
    Ihandle *f = IupFrame(child);
    IupSetAttribute(child, "EXPAND", "HORIZONTAL");   /* a container only grows if its contents may */
    IupSetAttribute(f, "EXPAND", "HORIZONTAL");
    if (title)
        IupSetStrAttribute(f, "TITLE", title);
    return f;
}

Ihandle *button(const char *title, Icallback cb)
{
    Ihandle *b = IupButton(title, NULL);
    IupSetAttribute(b, "PADDING", "8x2");
    IupSetCallback(b, "ACTION", cb);
    return b;
}

Ihandle *droplist(const char *const *names, int n, Icallback cb)
{
    Ihandle *l = IupList(NULL);
    int i;
    IupSetAttribute(l, "DROPDOWN", "YES");
    for (i = 0; i < n; i++)
        IupSetStrAttributeId(l, "", i + 1, names[i]);
    IupSetAttribute(l, "EXPAND", "HORIZONTAL");
    IupSetAttribute(l, "VISIBLECOLUMNS", "8");          /* don't let the longest name set the width */
    if (cb)
        IupSetCallback(l, "ACTION", cb);
    return l;
}

Ihandle *grid2(Ihandle *g)
{
    IupSetAttribute(g, "NUMDIV", "2");
    IupSetAttribute(g, "SIZECOL", "-1");
    IupSetAttribute(g, "SIZELIN", "-1");
    IupSetAttribute(g, "GAPLIN", "4");
    IupSetAttribute(g, "GAPCOL", "8");
    IupSetAttribute(g, "NMARGIN", "6x3");
    IupSetAttribute(g, "ALIGNMENTLIN", "ACENTER");
    IupSetAttribute(g, "EXPANDCHILDREN", "HORIZONTAL");
    return g;
}

Ihandle *note(const char *text, int lines)
{
    Ihandle *l = IupLabel(text);
    IupSetAttribute(l, "WORDWRAP", "YES");
    IupSetAttribute(l, "ALIGNMENT", "ALEFT:ATOP");
    IupSetAttribute(l, "EXPAND", "HORIZONTAL");
    IupSetStrf(l, "RASTERSIZE", "%dx%d", dp(100), lines * g_line + 4);
    return l;
}

Ihandle *textbox(int lines)
{
    Ihandle *t = IupText(NULL);
    IupSetAttribute(t, "MULTILINE", "YES");
    IupSetAttribute(t, "READONLY", "YES");
    IupSetAttribute(t, "WORDWRAP", "YES");
    IupSetAttribute(t, "SCROLLBAR", "VERTICAL");
    IupSetAttribute(t, "EXPAND", "YES");
    IupSetInt(t, "VISIBLELINES", lines);
    return t;
}

Ihandle *page(Ihandle *v)
{
    IupSetAttribute(v, "NMARGIN", "8x6");
    IupSetAttribute(v, "NGAP", "6");
    return v;
}

void set_shown(Ihandle *ih, int on)
{
    IupSetAttribute(ih, "FLOATING", on ? "NO" : "IGNORE");
    IupSetAttribute(ih, "VISIBLE", on ? "YES" : "NO");
    if (dlg)
        IupRefresh(ih);
}

static int modal_press(Ihandle *ih)
{
    IupSetStrAttribute(IupGetDialog(ih), "PRESSED", IupGetAttribute(ih, "NUMBER"));
    return IUP_CLOSE;
}

/* the boxes' gaps and the buttons' padding are in pixels: bigger on a high-dpi screen */
static void scale_gaps(Ihandle *ih)
{
    static const char *const ATTRS[] = {"NMARGIN", "NGAP", "GAPLIN", "GAPCOL", "PADDING"};
    const char *cls = IupGetClassName(ih);
    int grid = !strcmp(cls, "gridbox"), box = !strcmp(cls, "vbox") || !strcmp(cls, "hbox"), but = !strcmp(cls, "button");
    int i, a, b, n;
    Ihandle *c;
    if (g_dpi == 96)
        return;
    for (i = 0; i < 5; i++) {
        if (!(i == 0 ? box || grid : i == 1 ? box : i < 4 ? grid : but))
            continue;
        a = b = 0;
        n = IupGetIntInt(ih, ATTRS[i], &a, &b);
        if (n == 2)
            IupSetStrf(ih, ATTRS[i], "%dx%d", dp(a), dp(b));
        else if (n == 1)
            IupSetInt(ih, ATTRS[i], dp(a));
    }
    for (c = IupGetChild(ih, 0); c; c = IupGetBrother(c))
        scale_gaps(c);
}

Ihandle *modal(const char *title, Ihandle *content, const char *b1, const char *b2, const char *b3)
{
    const char *names[3];
    Ihandle *row = IupHbox(IupFill(), NULL), *d, *b, *last = NULL;
    int i;
    names[0] = b1;
    names[1] = b2;
    names[2] = b3;
    d = IupDialog(IupVbox(content, row, NULL));
    for (i = 0; i < 3 && names[i]; i++) {
        b = last = button(names[i], (Icallback)modal_press);
        IupSetAttribute(b, "PADDING", "12x2");
        IupSetInt(b, "NUMBER", i + 1);
        IupAppend(row, b);
        if (!i)
            IupSetAttributeHandle(d, "DEFAULTENTER", b);
    }
    IupSetAttributeHandle(d, "DEFAULTESC", last);
    IupSetAttribute(row, "NGAP", "6");
    IupSetAttribute(row, "NMARGIN", "0x0");
    if (!IupGetAttribute(content, "NGAP"))
        IupSetAttribute(content, "NGAP", "8");
    IupSetAttribute(IupGetChild(d, 0), "NMARGIN", "10x10");
    IupSetAttribute(IupGetChild(d, 0), "NGAP", "10");
    IupSetAttribute(content, "NMARGIN", "0x0");
    IupSetStrAttribute(d, "TITLE", title);
    IupSetAttribute(d, "DIALOGFRAME", "YES");
    IupSetAttributeHandle(d, "PARENTDIALOG", dlg);
    IupSetStrf(d, "MINSIZE", "%dx%d", dp(400), dp(100));
    scale_gaps(d);
    return d;
}

int modal_run(Ihandle *d)
{
    IupSetAttribute(d, "PRESSED", "0");
    IupPopup(d, IUP_CENTERPARENT, IUP_CENTERPARENT);
    return IupGetInt(d, "PRESSED");
}

void show_text(const char *title, const char *text)
{
    Ihandle *t = textbox(20), *d;
    IupSetAttribute(t, "VISIBLECOLUMNS", "64");
    IupSetStrAttribute(t, "VALUE", text);
    d = modal(title, IupVbox(t, NULL), "Close", NULL, NULL);
    modal_run(d);
    IupDestroy(d);
}

void show_tab(int n) { IupSetInt(g_tabs, "VALUEPOS", n); }

static Ihandle *build_status_tab(void)
{
    Ihandle *grid = IupGridBox(NULL);
    int i;
    for (i = 0; i < 6; i++) {
        Ihandle *k = IupLabel(INFO_KEYS[i][1]);
        lbl_val[i] = IupLabel("-");
        IupSetAttribute(lbl_val[i], "FONTSTYLE", "Bold");
        IupSetAttribute(lbl_val[i], "EXPAND", "HORIZONTAL");
        IupSetStrf(lbl_val[i], "RASTERSIZE", "%dx", dp(150));
        IupSetAttribute(lbl_val[i], "ELLIPSIS", "YES");
        IupAppend(grid, k);
        IupAppend(grid, lbl_val[i]);
    }
    IupSetAttribute(grid, "NUMDIV", "4");
    IupSetAttribute(grid, "SIZELIN", "-1");   /* column widths from every row, not just the first */
    IupSetAttribute(grid, "SIZECOL", "-1");
    IupSetAttribute(grid, "GAPLIN", "3");
    IupSetAttribute(grid, "GAPCOL", "10");
    IupSetAttribute(grid, "NMARGIN", "6x4");
    IupSetAttribute(grid, "EXPANDCHILDREN", "HORIZONTAL");

    txt_log = IupText(NULL);
    IupSetAttribute(txt_log, "MULTILINE", "YES");
    IupSetAttribute(txt_log, "READONLY", "YES");
    IupSetAttribute(txt_log, "FORMATTING", "YES");
    IupSetAttribute(txt_log, "WORDWRAP", "YES");
    IupSetAttribute(txt_log, "EXPAND", "YES");
    IupSetAttribute(txt_log, "FONT", LOG_FONT);
    IupSetAttribute(txt_log, "VISIBLELINES", "6");
    IupSetAttribute(txt_log, "VISIBLECOLUMNS", "60");
    return page(IupVbox(frame("Connection", grid), IupLabel("Log:"), txt_log, NULL));
}

static Ihandle *build_dcnow_tab(void)
{
    Ihandle *you, *foot;
    lbl_you = IupLabel("You: ...");
    IupSetAttribute(lbl_you, "EXPAND", "HORIZONTAL");
    you = IupHbox(lbl_you, button("Edit profile", (Icallback)edit_profile),
                  button("Open website", (Icallback)open_dcnow), button("Refresh", (Icallback)refresh_players), NULL);
    IupSetAttribute(you, "ALIGNMENT", "ACENTER");
    IupSetAttribute(you, "NGAP", "4");

    cv_bud = IupCanvas(NULL);
    IupSetAttribute(cv_bud, "EXPAND", "YES");
    IupSetAttribute(cv_bud, "SCROLLBAR", "VERTICAL");
    IupSetAttribute(cv_bud, "BORDER", "YES");
    IupSetAttribute(cv_bud, "YMIN", "0");
    IupSetStrf(cv_bud, "RASTERSIZE", "%dx%d", dp(300), dp(120));
    IupSetCallback(cv_bud, "ACTION", (Icallback)bud_action);
    pics_canvas(cv_bud);
    IupSetCallback(cv_bud, "BUTTON_CB", (Icallback)bud_button);
    IupSetCallback(cv_bud, "RESIZE_CB", (Icallback)bud_resize);
    IupSetCallback(cv_bud, "SCROLL_CB", (Icallback)bud_scroll);
    IupSetCallback(cv_bud, "WHEEL_CB", (Icallback)bud_wheel);

    lbl_player = note("Pick a player to see their level and recent games.", 2);
    btn_friend = button("Add to friends", (Icallback)do_friend);
    IupSetStrf(btn_friend, "RASTERSIZE", "%dx", dp(140));
    IupSetAttribute(btn_friend, "ACTIVE", "NO");
    foot = IupHbox(lbl_player, btn_friend, NULL);
    IupSetAttribute(foot, "ALIGNMENT", "ACENTER");
    IupSetAttribute(foot, "NGAP", "8");
    return page(IupVbox(you, cv_bud, foot, NULL));
}

static Ihandle *build_menu(void)
{
    Ihandle *start = IupItem("&Start / Stop", NULL), *quit = IupItem("E&xit", NULL),
            *modern = IupItem("&Modern interface", NULL), *refresh = IupItem("&Refresh lists", NULL),
            *ab = IupItem("&About DreamDial", NULL);
    IupSetCallback(start, "ACTION", (Icallback)go_action);
    IupSetCallback(quit, "ACTION", (Icallback)quit_cb);
    IupSetCallback(modern, "ACTION", (Icallback)menu_modern);
    IupSetCallback(refresh, "ACTION", (Icallback)refresh_all);
    IupSetCallback(ab, "ACTION", (Icallback)about);
    return IupMenu(IupSubmenu("&File", IupMenu(start, IupSeparator(), quit, NULL)),
                   IupSubmenu("&View", IupMenu(modern, refresh, NULL)),
                   IupSubmenu("&Help", IupMenu(ab, NULL)), NULL);
}

/* the status box's first line */
static void big_font(char *out, size_t n)
{
    const char *f = IupGetGlobal("DEFAULTFONT"), *comma = f ? strchr(f, ',') : NULL;
    if (comma)
        snprintf(out, n, "%.*s, Bold 15", (int)(comma - f), f);
    else
        copystr(out, n, "Sans, Bold 15");
}

/* The status box: drawn by hand so it uses the theme's text-box colours exactly
 * (IUP's background box mixes shades on some dark themes). */
static int state_action(Ihandle *ih, float px, float py)
{
    int w, h, tw = 0, th = 0, dw = 0, dh = 0;
    char big[128], detail[600];
    const char *f = IupGetGlobal("DEFAULTFONT");
    (void)px;
    (void)py;
    big_font(big, sizeof big);
    IupDrawBegin(ih);
    IupDrawGetSize(ih, &w, &h);
    IupSetAttribute(ih, "DRAWSTYLE", "FILL");
    IupSetAttribute(ih, "DRAWCOLOR", txt_bg());
    IupDrawRectangle(ih, 0, 0, w - 1, h - 1);
    IupSetAttribute(ih, "DRAWSTYLE", "STROKE");
    IupSetAttribute(ih, "DRAWCOLOR", g_dark ? "80 80 80" : "160 160 160");
    IupDrawRectangle(ih, 0, 0, w - 1, h - 1);
    IupSetAttribute(ih, "DRAWFONT", big);
    IupSetAttribute(ih, "DRAWCOLOR", g_st_color[0] ? g_st_color : txt_fg());
    IupDrawGetTextSize(ih, g_st_label, (int)strlen(g_st_label), &tw, &th);
    IupDrawText(ih, g_st_label, (int)strlen(g_st_label), dp(10), dp(5), -1, -1);
    IupSetAttribute(ih, "DRAWFONT", f);
    IupSetAttribute(ih, "DRAWCOLOR", txt_fg());
    copystr(detail, sizeof detail, g_st_detail);
    IupDrawGetTextSize(ih, detail, (int)strlen(detail), &dw, &dh);
    if (dw > w - dp(20)) {                       /* shorten with "..." at a character boundary */
        size_t n = strlen(detail);
        while (n > 0 && dw > w - dp(20)) {
            do
                n--;
            while (n > 0 && ((unsigned char)detail[n] & 0xC0) == 0x80);
            strcpy(detail + n, "...");
            IupDrawGetTextSize(ih, detail, (int)strlen(detail), &dw, &dh);
        }
    }
    IupDrawText(ih, detail, (int)strlen(detail), dp(10), dp(5) + th + 1, -1, -1);
    IupDrawEnd(ih);
    return IUP_DEFAULT;
}

static Ihandle *build_dialog(void)
{
    static const char *NAMES[] = {"Status", "Dreamcast Now", "Games", "Events", "My play", "VMU Cloud", "Sylverant",
                                  "Settings"};
    Ihandle *buttons, *top, *sbar, *main_v, *d;
    int i, big_h = 0;
    char big[128];

    {                                   /* the lists' rows and the status box follow the font */
        Ihandle *l = IupLabel("x");
        IupGetIntInt(l, "CHARSIZE", &i, &g_line);
        big_font(big, sizeof big);
        IupSetStrAttribute(l, "FONT", big);
        IupGetIntInt(l, "CHARSIZE", &i, &big_h);
        IupDestroy(l);
        g_dpi = IupGetInt(NULL, "SCREENDPI");
        if (g_dpi < 96 || g_dpi > 480)
            g_dpi = 96;
        if (g_line < 10 || g_line > 120)
            g_line = dp(14);
        if (big_h < g_line)
            big_h = 2 * g_line;
    }
    cv_state = IupCanvas(NULL);
    IupSetAttribute(cv_state, "BORDER", "NO");     /* GTK's border adds an inset; state_action draws one */
    IupSetStrf(cv_state, "RASTERSIZE", "%dx%d", dp(200), dp(5) + big_h + 1 + g_line + dp(3));    /* as state_action draws */
    IupSetAttribute(cv_state, "EXPAND", "HORIZONTAL");
    IupSetCallback(cv_state, "ACTION", (Icallback)state_action);

    btn_go = IupButton("Start", NULL);
    IupSetStrf(btn_go, "RASTERSIZE", "%dx", dp(110));
    IupSetAttribute(btn_go, "PADDING", "8x4");
    IupSetCallback(btn_go, "ACTION", (Icallback)go_action);
    tg_snd = IupToggle("Hear modem sounds", NULL);
    IupSetAttribute(tg_snd, "TIP", "Modem sounds on, click to mute");
    IupSetCallback(tg_snd, "ACTION", (Icallback)sound_toggle);
    buttons = IupVbox(btn_go, tg_snd, NULL);
    IupSetAttribute(buttons, "NGAP", "5");
    top = IupHbox(cv_state, buttons, NULL);
    IupSetAttribute(top, "NGAP", "10");
    IupSetAttribute(top, "ALIGNMENT", "ACENTER");

    g_tabs = IupTabs(build_status_tab(), build_dcnow_tab(), build_games_tab(), build_events_tab(), build_play_tab(),
                     build_vmu_tab(), build_sylverant_tab(), build_settings_tab(), NULL);
    for (i = 0; i < 8; i++)
        IupSetAttributeId(g_tabs, "TABTITLE", i, NAMES[i]);

    sb_main = IupLabel("Offline");
    IupSetAttribute(sb_main, "EXPAND", "HORIZONTAL");
    sb_speed = IupLabel("-");
    IupSetStrf(sb_speed, "RASTERSIZE", "%dx", dp(140));
    sb_dcnow = IupLabel("DC Now: -");
    IupSetStrf(sb_dcnow, "RASTERSIZE", "%dx", dp(100));
    {
        Ihandle *s1 = IupLabel(NULL), *s2 = IupLabel(NULL);
        IupSetAttribute(s1, "SEPARATOR", "VERTICAL");
        IupSetAttribute(s2, "SEPARATOR", "VERTICAL");
        sbar = IupHbox(sb_main, s1, sb_speed, s2, sb_dcnow, NULL);
    }
    IupSetAttribute(sbar, "NGAP", "6");
    IupSetAttribute(sbar, "NMARGIN", "2x0");
    IupSetAttribute(sbar, "ALIGNMENT", "ACENTER");

    main_v = IupVbox(top, g_tabs, sbar, NULL);
#ifndef _WIN32
    IupInsert(main_v, NULL, IupSetAttributes(IupLabel(NULL), "RASTERSIZE=1x10"));   /* GTK's menu is taller than IUP thinks */
#endif
    IupSetAttribute(main_v, "NMARGIN", "8x6");
    IupSetAttribute(main_v, "NGAP", "6");
    scale_gaps(main_v);
    d = IupDialog(main_v);
    IupSetAttribute(d, "TITLE", "DreamDial");
    IupSetAttributeHandle(d, "MENU", build_menu());
    IupSetCallback(d, "CLOSE_CB", (Icallback)quit_cb);
    return d;
}

/* It opens as small as the tabs allow (this depends on the system's font), and never bigger
 * than the screen without its taskbar. */
static void fit_dialog(void)
{
    int sw = 0, sh = 0, w = 0, h = 0;
    char size[32];
    IupMap(dlg);
    IupGetIntInt(dlg, "RASTERSIZE", &w, &h);
    if (IupGetGlobal("SCREENSIZE"))
        sscanf(IupGetGlobal("SCREENSIZE"), "%dx%d", &sw, &sh);
    if (sw > 0 && w > sw)
        w = sw;
    if (sh > 0 && h > sh)
        h = sh;
    snprintf(size, sizeof size, "%dx%d", w, h);
    IupSetAttribute(dlg, "SHRINK", "YES");
    IupSetStrAttribute(dlg, "RASTERSIZE", size);
    IupRefresh(dlg);
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    int i, port = 0;
    const char *token = getenv("DREAMDIAL_TOKEN"), *icon = NULL;
    Ihandle *t_pump, *t_tick;
    for (i = 1; i < argc; i++)
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            port = atoi(argv[++i]);
        else if (strcmp(argv[i], "--icon") == 0 && i + 1 < argc)
            icon = argv[++i];
    if (!port || !token || !*token) {
        fprintf(stderr, "dreamdial-legacy is started by dreamdial-gui (needs --port and DREAMDIAL_TOKEN).\n");
        return 2;
    }
    net_init(port, token);
#ifndef _WIN32
    signal(SIGUSR2, on_show);
    setenv("GDK_BACKEND", "x11", 0);   /* IUP's GTK code is X11-only; XWayland covers Wayland desktops */
    g_set_prgname("dreamdial");         /* window class = dreamdial, matching dreamdial.desktop */
#endif

    if (IupOpen(&argc, &argv) == IUP_ERROR)
        return 1;
    IupSetGlobal("UTF8MODE", "YES");
    theme_init();
    dlg = build_dialog();
    fit_dialog();
    {
        int x = IUP_CENTER, y = IUP_CENTER;
        if (getenv("DREAMDIAL_LEGACY_POS"))      /* for testing: several side by side */
            sscanf(getenv("DREAMDIAL_LEGACY_POS"), "%d,%d", &x, &y);
        IupShowXY(dlg, x, y);
        IupSetAttribute(dlg, "USERSIZE", NULL);         /* free to be resized; RASTERSIZE would undo fit_dialog */
    }
#ifndef _WIN32
    if (icon)
        gtk_window_set_icon_from_file(GTK_WINDOW(IupGetAttribute(dlg, "WID")), icon, NULL);
#else
    (void)icon;
    {
        HWND w = (HWND)IupGetAttribute(dlg, "WID");
        HINSTANCE inst = GetModuleHandleA(NULL);
        SendMessageA(w, WM_SETICON, ICON_BIG, (LPARAM)win_icon(inst, GetSystemMetrics(SM_CXICON)));
        SendMessageA(w, WM_SETICON, ICON_SMALL, (LPARAM)win_icon(inst, GetSystemMetrics(SM_CXSMICON)));
    }
#endif
    if (getenv("DREAMDIAL_LEGACY_TAB"))          /* for testing: open on tab N, and settings page N */
        show_tab(atoi(getenv("DREAMDIAL_LEGACY_TAB")));
    if (getenv("DREAMDIAL_LEGACY_SUB"))
        IupSetStrAttribute(IupGetHandle("settings_tabs"), "VALUEPOS", getenv("DREAMDIAL_LEGACY_SUB"));

    t_pump = IupTimer();
    IupSetAttribute(t_pump, "TIME", "50");
    IupSetCallback(t_pump, "ACTION_CB", (Icallback)pump);
    IupSetAttribute(t_pump, "RUN", "YES");
    t_tick = IupTimer();
    IupSetAttribute(t_tick, "TIME", "1000");
    IupSetCallback(t_tick, "ACTION_CB", (Icallback)tick);
    IupSetAttribute(t_tick, "RUN", "YES");

    events_start();
    refresh_all(NULL);

    IupMainLoop();
    IupSetAttribute(t_pump, "RUN", "NO");
    IupSetAttribute(t_tick, "RUN", "NO");
    IupClose();
    return 0;
}
