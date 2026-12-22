/* SPDX-License-Identifier: MPL-2.0 */
/* dreamdial-legacy - the legacy (native) DreamDial window, written in C with IUP.
 *
 * It doesn't run calls itself: dreamdial_gui.py starts it with the port of its local
 * API (--port N) and the secret token (DREAMDIAL_TOKEN environment variable), and this
 * window drives that API like the modern (browser) interface does. IUP uses the
 * system's own controls, so the same code looks native on Linux (GTK) and Windows.
 */
#ifndef _WIN32
#  define _POSIX_C_SOURCE 200809L      /* setenv */
#endif
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef _WIN32
#  include <gtk/gtk.h>          /* window class + icon; IUP itself sits on GTK here */
#endif
#include "iup.h"
#include "iupdraw.h"
#include "cJSON.h"
#include "net.h"

#ifdef _WIN32
#  define LOG_FONT "Courier New, 9"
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

typedef struct { const char *key, *label, *tip; } Toggle;
typedef struct { const char *title; Toggle items[5]; } ToggleGroup;

static const ToggleGroup GROUPS[] = {
    {"Sound", {
        {"handshake_sound", "Hear the handshake (softmodem only)",
         "Play the dial tone and modem handshake through your PC speakers, like an old modem."},
        {"listen_always", "Keep listening during the call",
         "Leave the modem sound on for the whole call, so you hear retrains and renegotiations."}}},
    {"Online", {
        {"dcnow", "Report to Dreamcast Now", "Show up on dreamcast.online/now while you play."},
        {"discord", "Show on Discord", "Your game as your Discord status."}}},
    {"Connection", {
        {"fixes", "DreamPi game fixes",
         "DreamPi's patches: packet fixes for GameSpy games, NBA 2K2 and Planet Ring, and redirects from dead game servers."},
        {"low_lag", "Low lag for games",
         "Keeps downloads just under the line speed, so game packets never wait behind a web page or a download. Turn off for the fastest browsing and downloads."},
        {"port_forwarding", "Port forwarding (UPnP)", "For peer-to-peer games. Uses UPnP on your router if available."},
        {"pap", "Ask for a login (PAP)", "Try this if a game fails while logging in."},
        {"data_only", "Data-only answer (blind dial)",
         "No dial tone, the modem just answers. Set the Dreamcast to blind dial."}}},
    {"Diagnostics", {
        {"record_calls", "Record calls (softmodem only)",
         "Save every call's line audio (last 30 min) and logs in the captures folder."},
        {"verbose", "Verbose log", "Show every modem command and pppd's debug output in the log."}}},
};
#define NGROUPS ((int)(sizeof GROUPS / sizeof GROUPS[0]))

#define NMODEMS 4
static const char *MODEMS[NMODEMS][2] = {
    {"auto", "Auto-detect"},
    {"ata", "Phone adapter (softmodem)"},
    {"softv90", "Apple USB Modem (softmodem)"},
    {"at", "Hardware modem (like DreamPi)"},
};

/* phone adapter (ATA): same choices as the modern page */
#define NGAINS 5
static const int GAINS[NGAINS] = {0, -3, -6, -9, -12};
static const char *GAIN_NAMES[NGAINS] = {"0 dB", "-3 dB", "-6 dB (recommended)", "-9 dB", "-12 dB"};
#define NIMPS 8
static const char *IMPS[NIMPS][2] = {
    {"600", "600 \xce\xa9 (N. America)"},
    {"900", "900 \xce\xa9"},
    {"600+2.16uF", "600 \xce\xa9 + 2.16 \xc2\xb5" "F"},
    {"900+2.16uF", "900 \xce\xa9 + 2.16 \xc2\xb5" "F"},
    {"270+750||150nF", "270+750\xe2\x80\x96" "150n (Europe)"},
    {"220+820||120nF", "220+820\xe2\x80\x96" "120n"},
    {"220+820||115nF", "220+820\xe2\x80\x96" "115n"},
    {"370+620||310nF", "370+620\xe2\x80\x96" "310n"},
};
#define NSPEEDS 7
static const int SPEEDS[NSPEEDS] = {0, 52000, 48000, 44000, 42667, 40000, 33600};
static const char *SPEED_NAMES[NSPEEDS] = {"Highest (default)", "52k (V.90)", "48k (V.90)",
                                           "44k (V.90)", "42.7k (V.90)", "40k (V.90)", "33.6k (V.34)"};

#define NTONES 5
static const char *TONES[NTONES][2] = {
    {"north-america", "North America"},
    {"uk", "United Kingdom"},
    {"europe", "Europe"},
    {"france", "France"},
    {"japan", "Japan"},
};

typedef struct { char name[64], cc[3], line2[160]; int online; } Player;

/* ------------------------------------------------------------------ state */

static Ihandle *dlg, *cv_state, *btn_go, *tg_snd, *txt_log, *lbl_val[6];
static Ihandle *sb_main, *sb_speed, *sb_dcnow;
static Ihandle *cv_bud, *lbl_you, *lst_games, *lbl_game, *lst_vmu, *lbl_vmu, *lbl_vmuurl;
static Ihandle *lst_modem, *lst_tone, *txt_device, *lst_iface;
static Ihandle *txt_ata_host, *lst_ata_found, *lbl_ata_model, *txt_ata_user, *txt_ata_pass, *lst_ata_port,
               *lbl_ata_state, *btn_ata_setup, *btn_ata_undo, *btn_ata_check, *btn_ata_steps,
               *lst_ata_gain, *lst_ata_imp, *btn_ata_sound, *lst_ata_speed, *btn_ata_find, *btn_ata_look;
static cJSON *g_ata_found;
static int g_ata_busy;
static void sync_settings(void);
static void ata_sync(void);
static void ata_busy(int on, const char *text);

static char g_state[32] = "stopped";
static char g_st_label[64] = "Offline", g_st_detail[600] = "Press Start, then connect from the Dreamcast.", g_st_color[32];
static int g_running, g_have_since, g_syncing;
static time_t g_since;
static cJSON *g_settings, *g_info, *g_games, *g_vmu;
static char g_id[96];

static char *g_logring[LOG_KEEP];
static int g_logring_n, g_logring_head, g_logring_lines, g_in_trace;

static Player *g_pl;
static int g_npl, g_collapsed[2], g_sel = -1;

/* ------------------------------------------------------------------ colours */

/* Follow the system theme: text boxes use its colours, and the status colours get
 * lighter shades when the theme is dark. */
enum { C_OK, C_ERR, C_BUSY, C_READY, C_CMD, C_WARN, C_GREY };
static int g_dark;

static void theme_init(void)
{
    const char *bg = IupGetGlobal("TXTBGCOLOR");
    int r, g, b;
    if (bg && sscanf(bg, "%d %d %d", &r, &g, &b) == 3)
        g_dark = (r * 299 + g * 587 + b * 114) / 1000 < 128;
}

static const char *col(int c)
{
    static const char *LIGHT[] = {"0 128 0", "192 0 0", "138 106 0", "0 0 128", "0 0 128", "138 106 0", "119 119 119"};
    static const char *DARK[] = {"110 210 110", "255 110 110", "235 190 80", "130 170 255", "130 170 255", "225 190 90", "150 150 150"};
    return (g_dark ? DARK : LIGHT)[c];
}

static const char *txt_bg(void) { const char *c = IupGetGlobal("TXTBGCOLOR"); return c ? c : "255 255 255"; }
static const char *txt_fg(void) { const char *c = IupGetGlobal("TXTFGCOLOR"); return c ? c : "0 0 0"; }

/* ------------------------------------------------------------------ helpers */

static const char *jstr(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

static int jbool(const cJSON *o, const char *k)
{
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, k));
}

static double jnum(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(v) ? v->valuedouble : 0;
}

static void copystr(char *dst, size_t n, const char *src)
{
    snprintf(dst, n, "%s", src ? src : "");
}

static cJSON *api(const char *method, const char *path, cJSON *body)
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
static void fetch(const char *method, const char *path, const char *tag, cJSON *body)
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

static void save_setting_bool(const char *key, int on)
{
    cJSON *b = cJSON_CreateObject(), *r;
    cJSON_AddBoolToObject(b, key, on);
    r = api("POST", "/api/settings", b);
    cJSON_Delete(b);
    if (r && cJSON_IsObject(cJSON_GetObjectItem(r, "settings"))) {
        cJSON_Delete(g_settings);
        g_settings = cJSON_DetachItemFromObject(r, "settings");
    }
    cJSON_Delete(r);
}

static void save_setting_str(const char *key, const char *val)
{
    cJSON *b = cJSON_CreateObject(), *r;
    cJSON_AddStringToObject(b, key, val);
    r = api("POST", "/api/settings", b);
    cJSON_Delete(b);
    if (r && cJSON_IsObject(cJSON_GetObjectItem(r, "settings"))) {
        cJSON_Delete(g_settings);
        g_settings = cJSON_DetachItemFromObject(r, "settings");
    }
    cJSON_Delete(r);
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

enum { LC_NORMAL, LC_ERR, LC_WARN, LC_CMD, LC_GOOD };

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

static void log_show(const char *line)
{
    const char *COL[5];
    int cls = classify(line);
    COL[0] = NULL;
    COL[1] = col(C_ERR);
    COL[2] = col(C_WARN);
    COL[3] = col(C_CMD);
    COL[4] = col(C_OK);
    int start = IupGetInt(txt_log, "COUNT");
    if (start > 0)
        start++;                                         /* APPEND adds a newline first */
    IupSetAttribute(txt_log, "APPEND", line);
    if (COL[cls]) {
        Ihandle *tag = IupUser();
        IupSetAttribute(tag, "FGCOLOR", COL[cls]);
        if (cls == LC_ERR)
            IupSetAttribute(tag, "WEIGHT", "BOLD");
        IupSetStrf(tag, "SELECTIONPOS", "%d:%d", start, start + utf8_len(line));
        IupSetAttribute(txt_log, "ADDFORMATTAG_HANDLE", (char *)tag);
    }
    g_logring_lines++;
}

static void log_add(const char *raw)
{
    char line[2048], *keep;
    size_t n;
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
        int i;
        IupSetAttribute(txt_log, "VALUE", "");
        g_logring_lines = 0;
        g_in_trace = 0;
        for (i = g_logring_n / 2; i < g_logring_n; i++)
            log_show(g_logring[(g_logring_head + i) % LOG_KEEP]);
    } else {
        log_show(line);
    }
    IupSetInt(txt_log, "SCROLLTOPOS", IupGetInt(txt_log, "COUNT"));
}

static void log_clear(void)
{
    int i;
    for (i = 0; i < g_logring_n; i++)
        free(g_logring[(g_logring_head + i) % LOG_KEEP]);
    g_logring_n = g_logring_head = g_logring_lines = g_in_trace = 0;
    IupSetAttribute(txt_log, "VALUE", "");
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
    IupSetAttribute(sb_main, "TITLE", buf);
    IupSetAttribute(sb_speed, "TITLE", *speed ? speed : "-");
    snprintf(buf, sizeof buf, "DC Now: %s", *dc ? dc : (jbool(g_settings, "dcnow") ? "on" : "off"));
    IupSetAttribute(sb_dcnow, "TITLE", buf);
}

static void show_state(const char *st, const char *detail, const cJSON *cf, int running)
{
    const char *label = st, *hint = "", *color = txt_fg();
    char det[600];
    size_t i;
    for (i = 0; i < sizeof STATES / sizeof STATES[0]; i++)
        if (strcmp(STATES[i][0], st) == 0) {
            label = STATES[i][1];
            hint = STATES[i][2];
        }
    copystr(g_state, sizeof g_state, st);
    g_running = running;
    copystr(det, sizeof det, detail && *detail ? detail : hint);
    if (strcmp(st, "connected") == 0 && *jstr(g_info, "game"))
        snprintf(det, sizeof det, "Playing %s", jstr(g_info, "game"));

    if (!strcmp(st, "connected"))
        color = col(C_OK);
    else if (!strcmp(st, "error") || !strcmp(st, "dropped") ||
             (!strcmp(st, "listening") && (!strncmp(det, "Call dropped", 12) || !strncmp(det, "Couldn't", 8))))
        color = col(C_ERR);
    else if (!strcmp(st, "starting") || !strcmp(st, "answering") || !strcmp(st, "hangup_wait"))
        color = col(C_BUSY);
    else if (!strcmp(st, "listening"))
        color = col(C_READY);

    copystr(g_st_label, sizeof g_st_label, label);
    copystr(g_st_detail, sizeof g_st_detail, det);
    copystr(g_st_color, sizeof g_st_color, color);
    IupSetAttribute(cv_state, "TIP", det);
    IupUpdate(cv_state);
    IupSetAttribute(btn_go, "TITLE", running ? "Stop" : "Start");
    g_have_since = cJSON_IsNumber(cf);
    if (g_have_since)
        g_since = time(NULL) - (time_t)cf->valuedouble;
    update_statusbar();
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
            IupSetAttribute(lbl_val[i], "TITLE", *val ? val : "-");
            IupSetAttribute(lbl_val[i], "TIP", *val ? val : NULL);
        }
    if (strcmp(key, "vmu") == 0) {
        char buf[700];
        snprintf(buf, sizeof buf, "On the Dreamcast, open %s in the web browser to load and save these.",
                 *val ? val : "http://vmu/");
        IupSetAttribute(lbl_vmuurl, "TITLE", buf);
    }
    if (strcmp(key, "game") == 0 && strcmp(g_state, "connected") == 0)
    {
        int had = g_have_since;           /* refresh "Playing ..." without losing the call timer */
        time_t since = g_since;
        show_state(g_state, "", NULL, g_running);
        g_have_since = had;
        g_since = since;
    }
    update_statusbar();
}

/* ------------------------------------------------------------------ settings tab sync */

/* ------------------------------------------------------------------ phone adapter */

static void ata_set_state(const char *text)
{
    IupSetStrAttribute(lbl_ata_state, "TITLE", text);
}

static void ata_buttons(void)
{
    const char *host = jstr(g_settings, "ata_host");
    int spa = !strcmp(jstr(g_settings, "ata_profile"), "spa"), have = *host != 0, idle = !g_ata_busy;
    IupSetAttribute(btn_ata_setup, "ACTIVE", have && spa && idle ? "YES" : "NO");
    IupSetAttribute(btn_ata_undo, "ACTIVE", have && spa && idle ? "YES" : "NO");
    IupSetAttribute(btn_ata_sound, "ACTIVE", have && spa && idle ? "YES" : "NO");
    IupSetAttribute(btn_ata_check, "ACTIVE", have && idle ? "YES" : "NO");
    IupSetAttribute(btn_ata_steps, "ACTIVE", have && !spa ? "YES" : "NO");
    IupSetAttribute(btn_ata_find, "ACTIVE", idle ? "YES" : "NO");
    IupSetAttribute(btn_ata_look, "ACTIVE", idle ? "YES" : "NO");
}

static void ata_sync(void)
{
    int i, ports = (int)jnum(g_settings, "ata_ports"), port = (int)jnum(g_settings, "ata_port");
    const char *model = jstr(g_settings, "ata_model"), *imp = jstr(g_settings, "ata_impedance");
    char buf[200];
    if (!txt_ata_host)
        return;
    if (IupGetFocus() != txt_ata_host)
        IupSetStrAttribute(txt_ata_host, "VALUE", jstr(g_settings, "ata_host"));
    if (!*jstr(g_settings, "ata_host"))
        copystr(buf, sizeof buf, "No adapter picked yet: press Find, or type its address and press Use.");
    else if (!strcmp(jstr(g_settings, "ata_profile"), "spa"))
        snprintf(buf, sizeof buf, "%s - DreamDial can set it up", *model ? model : "Phone adapter");
    else
        snprintf(buf, sizeof buf, "%s - set it up by hand (Show steps)", *model ? model : "SIP device");
    IupSetStrAttribute(lbl_ata_model, "TITLE", buf);
    if (IupGetFocus() != txt_ata_user)
        IupSetStrAttribute(txt_ata_user, "VALUE", *jstr(g_settings, "ata_user") ? jstr(g_settings, "ata_user") : "admin");
    IupSetAttribute(txt_ata_pass, "CUEBANNER", jbool(g_settings, "ata_has_pass") ? "(saved)" : "Often on a sticker underneath");
    if (ports < 1)
        ports = 1;
    IupSetAttribute(lst_ata_port, "REMOVEITEM", "ALL");
    for (i = 1; i <= ports; i++) {
        snprintf(buf, sizeof buf, "Phone %d", i);
        IupSetStrAttributeId(lst_ata_port, "", i, buf);
    }
    IupSetInt(lst_ata_port, "VALUE", port >= 1 && port <= ports ? port : 1);
    IupSetAttribute(lst_ata_port, "ACTIVE", ports > 1 ? "YES" : "NO");
    IupSetInt(lst_ata_gain, "VALUE", 3);
    for (i = 0; i < NGAINS; i++)
        if ((int)jnum(g_settings, "ata_gain") == GAINS[i])
            IupSetInt(lst_ata_gain, "VALUE", i + 1);
    IupSetInt(lst_ata_imp, "VALUE", 1);
    for (i = 0; i < NIMPS; i++)
        if (!strcmp(imp, IMPS[i][0]))
            IupSetInt(lst_ata_imp, "VALUE", i + 1);
    IupSetInt(lst_ata_speed, "VALUE", 1);
    for (i = 0; i < NSPEEDS; i++)
        if ((int)jnum(g_settings, "ata_down_max") == SPEEDS[i])
            IupSetInt(lst_ata_speed, "VALUE", i + 1);
    ata_buttons();
    {
        static int checked;
        if (!checked && *jstr(g_settings, "ata_host") && !strcmp(jstr(g_settings, "modem"), "ata")) {
            checked = 1;
            ata_busy(1, "Checking...");
            fetch("POST", "/api/ata/report", "_ata_report", NULL);
        }
    }
}

/* POST /api/ata/<cmd> with body; the settings in the reply replace ours */
static cJSON *ata_save(cJSON *body)
{
    cJSON *r = api("POST", "/api/ata/save", body);
    cJSON_Delete(body);
    if (r && cJSON_IsObject(cJSON_GetObjectItem(r, "settings"))) {
        cJSON_Delete(g_settings);
        g_settings = cJSON_DetachItemFromObject(r, "settings");
    } else if (r && *jstr(r, "error")) {
        IupMessage("Phone adapter", jstr(r, "error"));
    }
    cJSON_Delete(r);
    return NULL;
}

static void fmt_uptime(double secs, char *out, size_t n)
{
    long m = (long)(secs / 60);
    if (m < 60)
        snprintf(out, n, "%ld min", m);
    else if (m < 48 * 60)
        snprintf(out, n, "%ld h %ld min", m / 60, m % 60);
    else
        snprintf(out, n, "%ld days", m / 1440);
}

static void ata_show_report(const cJSON *r)
{
    char buf[600], up[40] = "";
    int nbad, fresh = 0, port = (int)jnum(g_settings, "ata_port");
    const cJSON *bad, *b, *upv;
    char want[32];
    if (!r) {
        ata_set_state("DreamDial didn't answer.");
        return;
    }
    if (*jstr(r, "error")) {
        ata_set_state(jstr(r, "error"));
        return;
    }
    if (jbool(r, "manual")) {
        ata_set_state(jbool(r, "reachable") ? "Answers on the network. Set up by hand (DreamDial can't check its settings)."
                                            : "Not answering on the network.");
        return;
    }
    if (*jstr(r, "provider")) {
        snprintf(buf, sizeof buf, "In use by a phone company: DreamDial won't change it. %s "
                 "Use an adapter of your own for the Dreamcast.", jstr(r, "provider"));
        ata_set_state(buf);
        return;
    }
    if (jnum(r, "ports") >= 1 && (int)jnum(r, "ports") != (int)jnum(g_settings, "ata_ports")) {
        cJSON *bd = cJSON_CreateObject();
        cJSON_AddNumberToObject(bd, "ata_ports", jnum(r, "ports"));
        ata_save(bd);
        ata_sync();
    }
    bad = cJSON_GetObjectItem(r, "bad");
    nbad = cJSON_GetArraySize(bad);
    snprintf(want, sizeof want, "Proxy_%d_", port >= 1 ? port : 1);
    cJSON_ArrayForEach(b, bad) if (cJSON_IsString(b) && !strcmp(b->valuestring, want)) fresh = 1;
    upv = cJSON_GetObjectItem(r, "uptime");
    if (cJSON_IsNumber(upv))
        fmt_uptime(upv->valuedouble, up, sizeof up);
    if (!nbad)
        snprintf(buf, sizeof buf, "Ready: settings match.");
    else if (fresh)
        snprintf(buf, sizeof buf, "Not set up for the Dreamcast yet: press Set it up.");
    else
        snprintf(buf, sizeof buf, "%d of %d settings were changed since it was set up: press Set it up to put them back.",
                 nbad, (int)jnum(r, "total"));
    if (*up)
        snprintf(buf + strlen(buf), sizeof buf - strlen(buf), " On for %s.", up);
    if (*jstr(r, "firmware"))
        snprintf(buf + strlen(buf), sizeof buf - strlen(buf), " Firmware %s.", jstr(r, "firmware"));
    if (jbool(r, "factory_password"))
        snprintf(buf + strlen(buf), sizeof buf - strlen(buf),
                 " Still the factory password: fine on a home network you trust.");
    ata_set_state(buf);
}

static void ata_busy(int on, const char *text)
{
    g_ata_busy = on;
    if (text)
        ata_set_state(text);
    ata_buttons();
}

static int ata_check(Ihandle *ih)
{
    (void)ih;
    if (!*jstr(g_settings, "ata_host"))
        return IUP_DEFAULT;
    ata_busy(1, "Checking...");
    fetch("POST", "/api/ata/report", "_ata_report", NULL);
    return IUP_DEFAULT;
}

static void ata_find_at(const char *host)
{
    cJSON *b = NULL;
    if (host && *host) {
        b = cJSON_CreateObject();
        cJSON_AddStringToObject(b, "host", host);
    }
    ata_busy(1, host && *host ? "Looking at that address..." : "Looking for adapters on your network (a few seconds)...");
    fetch("POST", "/api/ata/find", "_ata_find", b);
    cJSON_Delete(b);
}

static int ata_find(Ihandle *ih) { (void)ih; ata_find_at(NULL); return IUP_DEFAULT; }

static int ata_look(Ihandle *ih)
{
    (void)ih;
    if (*IupGetAttribute(txt_ata_host, "VALUE"))
        ata_find_at(IupGetAttribute(txt_ata_host, "VALUE"));
    return IUP_DEFAULT;
}

/* pick adapter number i (0-based) from the last Find */
static void ata_pick(int i)
{
    const cJSON *f = cJSON_GetArrayItem(g_ata_found, i);
    cJSON *b;
    if (!f)
        return;
    b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "ata_host", jstr(f, "host"));
    cJSON_AddStringToObject(b, "ata_model", jstr(f, "model"));
    cJSON_AddStringToObject(b, "ata_profile", jstr(f, "profile"));
    if (cJSON_IsNumber(cJSON_GetObjectItem(f, "ports")))
        cJSON_AddNumberToObject(b, "ata_ports", jnum(f, "ports"));
    cJSON_AddStringToObject(b, "modem", "ata");
    ata_save(b);
    sync_settings();
    ata_check(NULL);
}

static int ata_found_pick(Ihandle *ih, char *text, int item, int state)
{
    (void)ih;
    (void)text;
    if (!g_syncing && state && item >= 1)
        ata_pick(item - 1);
    return IUP_DEFAULT;
}

static void ata_show_found(const cJSON *d)
{
    const cJSON *f;
    int n = 0;
    char buf[200];
    cJSON_Delete(g_ata_found);
    g_ata_found = d ? cJSON_Duplicate(cJSON_GetObjectItem(d, "found"), 1) : NULL;
    g_syncing = 1;
    IupSetAttribute(lst_ata_found, "REMOVEITEM", "ALL");
    cJSON_ArrayForEach(f, g_ata_found) {
        snprintf(buf, sizeof buf, "%s - %s%s", jstr(f, "host"), jstr(f, "model"),
                 *jstr(f, "profile") ? "" : " (set up by hand)");
        IupSetStrAttributeId(lst_ata_found, "", ++n, buf);
    }
    g_syncing = 0;
    IupSetAttribute(lst_ata_found, "FLOATING", n > 1 ? "NO" : "IGNORE");
    IupSetAttribute(lst_ata_found, "VISIBLE", n > 1 ? "YES" : "NO");
    IupRefresh(lst_ata_found);
    if (!d || *jstr(d, "error")) {
        ata_busy(0, d ? jstr(d, "error") : "DreamDial didn't answer.");
    } else if (!n) {
        ata_busy(0, "No phone adapter answered. Check that it's plugged into your router, or type its address.");
    } else {
        int i, best = 0;
        for (i = 0; i < n; i++)                 /* like the modern page: one DreamDial can set up first */
            if (*jstr(cJSON_GetArrayItem(g_ata_found, i), "profile")) {
                best = i;
                break;
            }
        g_syncing = 1;
        IupSetInt(lst_ata_found, "VALUE", best + 1);
        g_syncing = 0;
        ata_busy(0, n > 1 ? "Found more than one: pick yours in the list." : NULL);
        ata_pick(best);
    }
}

static int ata_save_login(Ihandle *ih)
{
    cJSON *b = cJSON_CreateObject();
    const char *u = IupGetAttribute(txt_ata_user, "VALUE"), *pw = IupGetAttribute(txt_ata_pass, "VALUE");
    (void)ih;
    cJSON_AddStringToObject(b, "ata_user", u && *u ? u : "admin");
    if (pw && *pw)
        cJSON_AddStringToObject(b, "ata_pass", pw);
    ata_save(b);
    IupSetAttribute(txt_ata_pass, "VALUE", "");
    sync_settings();
    return ata_check(NULL);
}

static int ata_port_pick(Ihandle *ih, char *text, int item, int state)
{
    cJSON *b;
    (void)ih;
    (void)text;
    if (g_syncing || !state || item < 1)
        return IUP_DEFAULT;
    b = cJSON_CreateObject();
    cJSON_AddNumberToObject(b, "ata_port", item);
    ata_save(b);
    sync_settings();
    return IUP_DEFAULT;
}

static void ata_apply(const char *cmd, const char *question)
{
    char path[48];
    if (g_running) {
        IupMessage("Phone adapter", "Press Stop first: changing the adapter would cut a call.");
        return;
    }
    if (IupAlarm("Phone adapter", question, "Continue", "Cancel", NULL) != 1)
        return;
    snprintf(path, sizeof path, "/api/ata/%s", cmd);
    ata_busy(1, "Changing the adapter's settings; it restarts, which takes about a minute...");
    fetch("POST", path, "_ata_apply", NULL);
}

static int ata_setup(Ihandle *ih)
{
    char q[400];
    (void)ih;
    snprintf(q, sizeof q, "DreamDial saves a copy of the adapter's settings, then sets Phone %d up to send its "
             "calls to this PC (Undo puts the copy back). The adapter restarts.\n\nSet it up now?",
             (int)jnum(g_settings, "ata_port") >= 1 ? (int)jnum(g_settings, "ata_port") : 1);
    ata_apply("setup", q);
    return IUP_DEFAULT;
}

static int ata_undo(Ihandle *ih)
{
    (void)ih;
    ata_apply("undo", "Put the adapter back the way it was before DreamDial set it up? It restarts.");
    return IUP_DEFAULT;
}

static int ata_sound(Ihandle *ih)
{
    cJSON *b = cJSON_CreateObject();
    int g = IupGetInt(lst_ata_gain, "VALUE"), i = IupGetInt(lst_ata_imp, "VALUE");
    (void)ih;
    cJSON_AddNumberToObject(b, "ata_gain", GAINS[g >= 1 && g <= NGAINS ? g - 1 : 2]);
    cJSON_AddStringToObject(b, "ata_impedance", IMPS[i >= 1 && i <= NIMPS ? i - 1 : 0][0]);
    ata_save(b);
    sync_settings();
    ata_apply("setup", "Send the new volume and line type to the adapter? It restarts.");
    return IUP_DEFAULT;
}

static int ata_speed_pick(Ihandle *ih, char *text, int item, int state)
{
    cJSON *b;
    (void)ih;
    (void)text;
    if (g_syncing || !state || item < 1 || item > NSPEEDS)
        return IUP_DEFAULT;
    b = cJSON_CreateObject();
    cJSON_AddNumberToObject(b, "ata_down_max", SPEEDS[item - 1]);
    ata_save(b);
    sync_settings();
    return IUP_DEFAULT;
}

static int ata_steps(Ihandle *ih)
{
    cJSON *r = api("POST", "/api/ata/steps", NULL), *x;
    char *text = NULL;
    size_t len = 0;
    int n = 0;
    (void)ih;
    if (!r || *jstr(r, "error")) {
        IupMessage("Set it up by hand", r ? jstr(r, "error") : "DreamDial didn't answer.");
        cJSON_Delete(r);
        return IUP_DEFAULT;
    }
    cJSON_ArrayForEach(x, cJSON_GetObjectItem(r, "steps")) {
        if (!cJSON_IsString(x))
            continue;
        text = realloc(text, len + strlen(x->valuestring) + 16);
        len += (size_t)sprintf(text + len, "%d. %s\n\n", ++n, x->valuestring);
    }
    IupMessage("Set it up by hand", text ? text : "No steps.");
    free(text);
    cJSON_Delete(r);
    return IUP_DEFAULT;
}

static int ata_web(Ihandle *ih)
{
    char url[160];
    (void)ih;
    if (!*jstr(g_settings, "ata_host"))
        return IUP_DEFAULT;
    snprintf(url, sizeof url, "http://%s/", jstr(g_settings, "ata_host"));
    IupHelp(url);
    return IUP_DEFAULT;
}

static void sync_settings(void)
{
    Ihandle *t;
    int i;
    const char *modem = jstr(g_settings, "modem");
    char you[160];
    if (!g_settings)
        return;
    g_syncing = 1;
    {
        int g, k;
        for (g = 0; g < NGROUPS; g++)
            for (k = 0; k < 5 && GROUPS[g].items[k].key; k++) {
                char hname[64];
                snprintf(hname, sizeof hname, "tg_%s", GROUPS[g].items[k].key);
                t = IupGetHandle(hname);
                if (t)
                    IupSetAttribute(t, "VALUE", jbool(g_settings, GROUPS[g].items[k].key) ? "ON" : "OFF");
            }
    }
    IupSetAttribute(tg_snd, "VALUE", jbool(g_settings, "handshake_sound") ? "ON" : "OFF");
    t = IupGetHandle("tg_listen_always");
    if (t)
        IupSetAttribute(t, "ACTIVE", jbool(g_settings, "handshake_sound") ? "YES" : "NO");
    for (i = 0; i < NMODEMS; i++)
        if (strcmp(MODEMS[i][0], *modem ? modem : "auto") == 0)
            IupSetInt(lst_modem, "VALUE", i + 1);
    {
        const char *tone = jstr(g_settings, "dial_tone");
        IupSetInt(lst_tone, "VALUE", 1);
        for (i = 0; i < NTONES; i++)
            if (strcmp(TONES[i][0], tone) == 0)
                IupSetInt(lst_tone, "VALUE", i + 1);
    }
    if (IupGetFocus() != txt_device)
        IupSetAttribute(txt_device, "VALUE", jstr(g_settings, "device"));
    /* the softmodem has no serial port; the phone adapter plays its own dial tone */
    IupSetAttribute(txt_device, "ACTIVE", strcmp(modem, "softv90") && strcmp(modem, "ata") ? "YES" : "NO");
    IupSetAttribute(lst_tone, "ACTIVE", strcmp(modem, "ata") ? "YES" : "NO");
    ata_sync();
    IupSetInt(lst_iface, "VALUE", 1);
    if (*jstr(g_settings, "username"))
        snprintf(you, sizeof you, "You: %s on Dreamcast Now", jstr(g_settings, "username"));
    else
        snprintf(you, sizeof you, "You: unnamed_%.6s on Dreamcast Now (set a name with Edit profile)", g_id);
    IupSetAttribute(lbl_you, "TITLE", you);
    g_syncing = 0;
    update_statusbar();
}

/* ------------------------------------------------------------------ buddy list */

#define HDR_H 22
#define ROW_H 40
#define AV 30

static int bud_content_h(void)
{
    int g, h = 0, i;
    for (g = 0; g < 2; g++) {
        h += HDR_H;
        if (!g_collapsed[g])
            for (i = 0; i < g_npl; i++)
                if (g_pl[i].online == (g == 0))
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

static void bold_font(char *out, size_t n)
{
    /* "Face, Size" -> "Face, Bold Size" */
    const char *f = IupGetGlobal("DEFAULTFONT");
    const char *comma = f ? strchr(f, ',') : NULL;
    const char *size = f ? strrchr(f, ' ') : NULL;
    if (comma && size && size > comma)
        snprintf(out, n, "%.*s, Bold%s", (int)(comma - f), f, size);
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
    IupDrawArc(ih, cx - 5, y + 6, cx + 5, y + 16, 0, 360);            /* head */
    IupDrawArc(ih, cx - 10, y + 19, cx + 10, y + AV + 14, 0, 360);     /* shoulders */
    IupDrawResetClip(ih);
}

static int bud_action(Ihandle *ih, float posx, float posy)
{
    int w, h, gi, i, y, idx = 0;
    char bold[128];
    const char *hl = IupGetGlobal("TXTHLCOLOR");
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
        IupDrawText(ih, "Loading the player list...", 26, 12, 12, -1, -1);
    }
    for (gi = 0; gi < 2 && g_npl; gi++) {
        int count = 0, tx = 8, ty = y + HDR_H / 2;
        char hdr[64];
        for (i = 0; i < g_npl; i++)
            count += g_pl[i].online == (gi == 0);
        if (y + HDR_H > 0 && y < h) {
            int tri[6];
            IupSetAttribute(ih, "DRAWCOLOR", txt_fg());
            IupSetAttribute(ih, "DRAWSTYLE", "FILL");
            if (g_collapsed[gi]) {
                tri[0] = tx; tri[1] = ty - 4; tri[2] = tx + 5; tri[3] = ty; tri[4] = tx; tri[5] = ty + 4;
            } else {
                tri[0] = tx - 1; tri[1] = ty - 2; tri[2] = tx + 7; tri[3] = ty - 2; tri[4] = tx + 3; tri[5] = ty + 3;
            }
            IupDrawPolygon(ih, tri, 3);
            snprintf(hdr, sizeof hdr, "%s (%d)", gi == 0 ? "Online" : "Offline", count);
            IupSetAttribute(ih, "DRAWFONT", bold);
            IupDrawText(ih, hdr, (int)strlen(hdr), tx + 12, y + 3, -1, -1);
        }
        y += HDR_H;
        if (g_collapsed[gi])
            continue;
        for (i = 0; i < g_npl; i++) {
            Player *p = &g_pl[i];
            int sel = (i == g_sel), tw = 0, th = 0, rx = 16;
            if (p->online != (gi == 0))
                continue;
            idx++;
            if (y + ROW_H > 0 && y < h) {
                const char *ink = sel ? "255 255 255" : (p->online ? txt_fg() : col(C_GREY));
                const char *grey = sel ? "225 232 255" : col(C_GREY);
                if (sel) {
                    IupSetAttribute(ih, "DRAWCOLOR", hl ? hl : "49 106 197");
                    IupSetAttribute(ih, "DRAWSTYLE", "FILL");
                    IupDrawRectangle(ih, 1, y, w - 2, y + ROW_H - 1);
                }
                draw_avatar(ih, rx + 3, y + 5, p->name, p->online);
                IupSetAttribute(ih, "DRAWFONT", p->online ? bold : font);
                IupSetAttribute(ih, "DRAWCOLOR", ink);
                IupDrawText(ih, p->name, (int)strlen(p->name), rx + AV + 14, y + 4, -1, -1);
                IupDrawGetTextSize(ih, p->name, (int)strlen(p->name), &tw, &th);
                IupSetAttribute(ih, "DRAWFONT", font);
                IupSetAttribute(ih, "DRAWCOLOR", grey);
                if (p->cc[0])
                    IupDrawText(ih, p->cc, (int)strlen(p->cc), rx + AV + 14 + tw + 6, y + 4, -1, -1);
                IupDrawText(ih, p->line2, (int)strlen(p->line2), rx + AV + 14, y + 4 + th, -1, -1);
                IupSetAttribute(ih, "DRAWSTYLE", "FILL");
                IupSetAttribute(ih, "DRAWCOLOR", p->online ? "46 160 67" : "187 187 187");
                IupDrawArc(ih, w - 18, y + ROW_H / 2 - 4, w - 10, y + ROW_H / 2 + 4, 0, 360);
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
    for (gi = 0; gi < 2; gi++) {
        if (ycontent >= y && ycontent < y + HDR_H) {
            *is_header = 1;
            return gi;
        }
        y += HDR_H;
        if (g_collapsed[gi])
            continue;
        for (i = 0; i < g_npl; i++) {
            if (g_pl[i].online != (gi == 0))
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

static void load_players(const cJSON *data)
{
    const cJSON *p;
    int n = cJSON_GetArraySize(cJSON_GetObjectItem(data, "online")) +
            cJSON_GetArraySize(cJSON_GetObjectItem(data, "offline")), g;
    char selname[64] = "";
    if (g_sel >= 0 && g_sel < g_npl)
        copystr(selname, sizeof selname, g_pl[g_sel].name);
    free(g_pl);
    g_pl = calloc((size_t)(n ? n : 1), sizeof *g_pl);
    g_npl = 0;
    g_sel = -1;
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
            if (selname[0] && strcmp(selname, q->name) == 0)
                g_sel = g_npl;
            g_npl++;
        }
    bud_scroll_update();
}

/* ------------------------------------------------------------------ games + VMU tabs */

static int game_cmp(const void *a, const void *b)
{
    const cJSON *x = *(const cJSON *const *)a, *y = *(const cJSON *const *)b;
    double d = (jnum(y, "now") - jnum(x, "now")) * 1000 + (jnum(y, "week") - jnum(x, "week"));
    if (d != 0)
        return d > 0 ? 1 : -1;
    return strcmp(jstr(x, "name"), jstr(y, "name"));
}

static cJSON **g_game_rows;
static int g_ngames;

static void load_games(cJSON *data)
{
    cJSON *rows = cJSON_GetObjectItem(data, "games"), *r;
    int i = 0;
    cJSON_Delete(g_games);
    g_games = data;
    free(g_game_rows);
    g_ngames = cJSON_GetArraySize(rows);
    g_game_rows = calloc((size_t)(g_ngames ? g_ngames : 1), sizeof *g_game_rows);
    if (!g_game_rows)
        g_ngames = 0;
    else
        cJSON_ArrayForEach(r, rows) if (i < g_ngames) g_game_rows[i++] = r;
    if (g_ngames)
        qsort(g_game_rows, (size_t)g_ngames, sizeof *g_game_rows, game_cmp);
    IupSetAttribute(lst_games, "REMOVEITEM", "ALL");
    for (i = 0; i < g_ngames; i++) {
        char item[200];
        const cJSON *g = g_game_rows[i];
        if (jnum(g, "now") > 0)
            snprintf(item, sizeof item, "%s   -  %d playing now", jstr(g, "name"), (int)jnum(g, "now"));
        else if (jnum(g, "week") > 0)
            snprintf(item, sizeof item, "%s   -  %d this week", jstr(g, "name"), (int)jnum(g, "week"));
        else
            copystr(item, sizeof item, jstr(g, "name"));
        IupSetAttribute(lst_games, "APPENDITEM", item);
    }
    IupSetAttribute(lbl_game, "VALUE", g_ngames ? "Pick a game to see its details." : "No games list.");
}

static int games_pick(Ihandle *ih, char *text, int item, int state)
{
    char buf[1500];
    const cJSON *g;
    (void)ih;
    (void)text;
    if (!state || item < 1 || item > g_ngames)
        return IUP_DEFAULT;
    g = g_game_rows[item - 1];
    snprintf(buf, sizeof buf, "%s\n%s\nOnline: %s     Network: %s     Players: %d\nServer: %s\nFeatures: %s%s%s",
             jstr(g, "name"), jstr(g, "genre"),
             *jstr(g, "status") ? jstr(g, "status") : "-", *jstr(g, "net") ? jstr(g, "net") : "-",
             (int)jnum(g, "players"), *jstr(g, "host") ? jstr(g, "host") : "-",
             *jstr(g, "features") ? jstr(g, "features") : "-",
             *jstr(g, "note") ? "\n" : "", jstr(g, "note"));
    IupSetAttribute(lbl_game, "VALUE", buf);
    return IUP_DEFAULT;
}

static void load_vmu(cJSON *data)
{
    cJSON *s;
    int n = 0;
    char buf[300];
    cJSON_Delete(g_vmu);
    g_vmu = data;
    IupSetAttribute(lst_vmu, "REMOVEITEM", "ALL");
    cJSON_ArrayForEach(s, cJSON_GetObjectItem(data, "saves")) {
        char item[300];
        const char *nm = *jstr(s, "long") ? jstr(s, "long") : jstr(s, "short");
        snprintf(item, sizeof item, "%s  (%s, %d blocks, %s)", *nm ? nm : jstr(s, "vmu_name"),
                 jstr(s, "vmu_name"), (int)jnum(s, "blocks"), jstr(s, "date"));
        IupSetAttribute(lst_vmu, "APPENDITEM", item);
        n++;
    }
    snprintf(buf, sizeof buf, "%d saves, %d blocks. Folder: %s", n, (int)jnum(data, "blocks"), jstr(data, "dir"));
    IupSetAttribute(lbl_vmu, "TITLE", buf);
}

static int vmu_delete(Ihandle *ih)
{
    int item = IupGetInt(lst_vmu, "VALUE");
    cJSON *s = cJSON_GetArrayItem(cJSON_GetObjectItem(g_vmu, "saves"), item - 1), *b, *r;
    (void)ih;
    if (!s)
        return IUP_DEFAULT;
    if (IupAlarm("Delete save", "Delete this save from the PC? This can't be undone.", "Delete", "Cancel", NULL) != 1)
        return IUP_DEFAULT;
    b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "id", jstr(s, "id"));
    r = api("POST", "/api/vmu/delete", b);
    cJSON_Delete(b);
    cJSON_Delete(r);
    fetch("GET", "/api/vmu", "_vmu", NULL);
    return IUP_DEFAULT;
}

static int vmu_folder(Ihandle *ih)
{
    cJSON *r = api("POST", "/api/vmu/folder", NULL);
    (void)ih;
    if (r && !jbool(r, "ok"))
        IupMessage("VMU saves folder", jstr(r, "dir"));
    cJSON_Delete(r);
    return IUP_DEFAULT;
}

static int refresh_games(Ihandle *ih) { (void)ih; fetch("GET", "/api/games", "_games", NULL); return IUP_DEFAULT; }
static int refresh_vmu(Ihandle *ih) { (void)ih; fetch("GET", "/api/vmu", "_vmu", NULL); return IUP_DEFAULT; }
static int refresh_players(Ihandle *ih) { (void)ih; fetch("GET", "/api/players", "_players", NULL); return IUP_DEFAULT; }

/* ------------------------------------------------------------------ actions */

static int ask_password(const char *reason)
{
    Ihandle *txt = IupText(NULL), *ok = IupButton("OK", NULL), *cancel = IupButton("Cancel", NULL), *d;
    int result;
    IupSetAttribute(txt, "PASSWORD", "YES");
    IupSetAttribute(txt, "VISIBLECOLUMNS", "24");
    IupSetAttribute(ok, "PADDING", "12x2");
    IupSetAttribute(cancel, "PADDING", "8x2");
    d = IupDialog(IupVbox(IupLabel(reason && *reason ? reason : "Enter your password to start DreamDial."),
                          txt, IupHbox(IupFill(), ok, cancel, NULL), NULL));
    IupSetAttribute(d, "TITLE", "DreamDial needs your password");
    IupSetAttribute(d, "MARGIN", "10x10");
    IupSetAttribute(d, "GAP", "8");
    IupSetAttribute(d, "DIALOGFRAME", "YES");
    IupSetAttributeHandle(d, "DEFAULTENTER", ok);
    IupSetAttributeHandle(d, "DEFAULTESC", cancel);
    IupSetAttributeHandle(d, "PARENTDIALOG", dlg);
    /* both buttons close the dialog; close_ok/close_cancel record which one it was */
    IupSetCallback(ok, "ACTION", (Icallback)IupGetFunction("close_ok"));
    IupSetCallback(cancel, "ACTION", (Icallback)IupGetFunction("close_cancel"));
    IupSetGlobal("DREAMDIAL_PW_OK", "0");
    IupPopup(d, IUP_CENTERPARENT, IUP_CENTERPARENT);
    result = strcmp(IupGetGlobal("DREAMDIAL_PW_OK") ? IupGetGlobal("DREAMDIAL_PW_OK") : "0", "1") == 0;
    if (result) {
        cJSON *b = cJSON_CreateObject(), *r;
        cJSON_AddStringToObject(b, "password", IupGetAttribute(txt, "VALUE"));
        r = api("POST", "/api/start", b);
        cJSON_Delete(b);
        cJSON_Delete(r);
    }
    IupDestroy(d);
    return IUP_DEFAULT;
}

static int close_ok(Ihandle *ih) { (void)ih; IupSetGlobal("DREAMDIAL_PW_OK", "1"); return IUP_CLOSE; }
static int close_cancel(Ihandle *ih) { (void)ih; IupSetGlobal("DREAMDIAL_PW_OK", "0"); return IUP_CLOSE; }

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

static int toggle_action(Ihandle *ih, int state)
{
    const char *key = IupGetAttribute(ih, "SKEY");
    if (g_syncing || !key)
        return IUP_DEFAULT;
    save_setting_bool(key, state);
    sync_settings();
    return IUP_DEFAULT;
}

static int modem_pick(Ihandle *ih, char *text, int item, int state)
{
    (void)ih;
    (void)text;
    if (g_syncing || !state || item < 1 || item > NMODEMS)
        return IUP_DEFAULT;
    save_setting_str("modem", MODEMS[item - 1][0]);
    sync_settings();
    return IUP_DEFAULT;
}

static int tone_pick(Ihandle *ih, char *text, int item, int state)
{
    (void)ih;
    (void)text;
    if (g_syncing || !state || item < 1 || item > NTONES)
        return IUP_DEFAULT;
    save_setting_str("dial_tone", TONES[item - 1][0]);
    sync_settings();
    return IUP_DEFAULT;
}

static int device_done(Ihandle *ih)
{
    if (!g_syncing && strcmp(IupGetAttribute(ih, "VALUE"), jstr(g_settings, "device")) != 0)
        save_setting_str("device", IupGetAttribute(ih, "VALUE"));
    return IUP_DEFAULT;
}

static int switch_modern(Ihandle *ih)
{
    cJSON *b, *r;
    (void)ih;
    if (IupAlarm("Modern interface",
                 "Switch to the modern interface? This window closes and the full app opens. "
                 "A call in progress keeps going.", "Switch", "Cancel", NULL) != 1) {
        g_syncing = 1;
        IupSetInt(lst_iface, "VALUE", 1);
        g_syncing = 0;
        return IUP_DEFAULT;
    }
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

static int iface_pick(Ihandle *ih, char *text, int item, int state)
{
    (void)text;
    if (g_syncing || !state || item != 2)
        return IUP_DEFAULT;
    if (switch_modern(ih) == IUP_CLOSE)
        IupExitLoop();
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
    char user[4096], email[4096];
    cJSON *b;
    (void)ih;
    copystr(user, sizeof user, jstr(g_settings, "username"));
    copystr(email, sizeof email, jstr(g_settings, "email"));
    if (!IupGetParam("Edit profile", NULL, NULL,
                     "Dreamcast Now name: %s\n"
                     "Gravatar email (optional, for your picture): %s\n", user, email))
        return IUP_DEFAULT;
    b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "username", user);
    cJSON_AddStringToObject(b, "email", email);
    fetch("POST", "/api/profile", "_profile", b);
    cJSON_Delete(b);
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
    IupMessage("About DreamDial",
               "DreamDial - DreamPi and dial-up ISP for desktop.\n\n"
               "Legacy interface (C + IUP). The calls themselves run in DreamDial's engine; "
               "this window only shows and controls it.");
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
        cJSON_Delete(g_settings);
        g_settings = cJSON_DetachItemFromObject(m, "settings");
        cJSON_Delete(g_info);
        g_info = cJSON_DetachItemFromObject(m, "info");
        if (!cJSON_IsObject(g_info)) {
            cJSON_Delete(g_info);
            g_info = cJSON_CreateObject();
        }
        copystr(g_id, sizeof g_id, jstr(m, "id"));
        {
            int i;
            for (i = 0; i < 6; i++) {
                const char *val = jstr(g_info, INFO_KEYS[i][0]);
                IupSetAttribute(lbl_val[i], "TITLE", *val ? val : "-");
            }
            if (*jstr(g_info, "vmu"))
                show_info("vmu", jstr(g_info, "vmu"));
        }
        show_state(jstr(m, "state"), jstr(m, "detail"), cJSON_GetObjectItem(m, "connected_for"), jbool(m, "running"));
        log_clear();
        cJSON_ArrayForEach(v, cJSON_GetObjectItem(m, "log")) if (cJSON_IsString(v)) log_add(v->valuestring);
        sync_settings();
    } else if (!strcmp(type, "state")) {
        show_state(jstr(m, "state"), jstr(m, "detail"), cJSON_GetObjectItem(m, "connected_for"), jbool(m, "running"));
        if (!strcmp(g_state, "connected"))
            fetch("GET", "/api/players", "_players", NULL);
    } else if (!strcmp(type, "log")) {
        log_add(jstr(m, "line"));
    } else if (!strcmp(type, "info")) {
        show_info(jstr(m, "key"), jstr(m, "value"));
    } else if (!strcmp(type, "info_reset")) {
        int i;
        for (i = 0; i < 6; i++)
            show_info(INFO_KEYS[i][0], "");
    } else if (!strcmp(type, "need_password")) {
        ask_password(jstr(m, "reason"));
    } else if (!strcmp(type, "vmu")) {
        fetch("GET", "/api/vmu", "_vmu", NULL);
    } else if (!strcmp(type, "_players")) {
        v = cJSON_GetObjectItem(m, "data");
        if (v && !*jstr(v, "error"))
            load_players(v);
    } else if (!strcmp(type, "_games")) {
        v = cJSON_DetachItemFromObject(m, "data");
        if (v)
            load_games(v);
    } else if (!strcmp(type, "_vmu")) {
        v = cJSON_DetachItemFromObject(m, "data");
        if (v)
            load_vmu(v);
    } else if (!strcmp(type, "_profile")) {
        v = cJSON_GetObjectItem(m, "data");
        if (v && *jstr(v, "error"))
            IupMessage("Edit profile", jstr(v, "error"));
        else if (!v)
            IupMessage("Edit profile", jstr(m, "error"));
        {
            cJSON *s = api("POST", "/api/settings", NULL);   /* pick up the saved name */
            if (s && cJSON_IsObject(cJSON_GetObjectItem(s, "settings"))) {
                cJSON_Delete(g_settings);
                g_settings = cJSON_DetachItemFromObject(s, "settings");
            }
            cJSON_Delete(s);
            sync_settings();
        }
    } else if (!strcmp(type, "_ata_find")) {
        ata_show_found(cJSON_GetObjectItem(m, "data"));
    } else if (!strcmp(type, "_ata_report")) {
        ata_busy(0, NULL);
        ata_show_report(cJSON_GetObjectItem(m, "data"));
    } else if (!strcmp(type, "_ata_apply")) {
        v = cJSON_GetObjectItem(m, "data");
        ata_busy(0, NULL);
        if (!v || *jstr(v, "error"))
            ata_set_state(v ? jstr(v, "error") : jstr(m, "error"));
        else
            ata_check(NULL);
    } else if (!strcmp(type, "_gone")) {
        IupMessage("DreamDial", "Lost the connection to DreamDial's engine, so this window will close.");
        IupExitLoop();
    }
    cJSON_Delete(m);
}

static int pump(Ihandle *ih)
{
    char *msg;
    int n = 0;
    (void)ih;
    while (n++ < 200 && (msg = queue_pop()) != NULL) {
        handle(msg);
        free(msg);
    }
    return IUP_DEFAULT;
}

static int tick(Ihandle *ih)
{
    static int secs;
    (void)ih;
    update_statusbar();
    if (++secs % 60 == 0)
        fetch("GET", "/api/players", "_players", NULL);
    return IUP_DEFAULT;
}

/* ------------------------------------------------------------------ layout */

static Ihandle *frame(const char *title, Ihandle *child)
{
    Ihandle *f = IupFrame(child);
    IupSetAttribute(child, "EXPAND", "HORIZONTAL");   /* a container only grows if its contents may */
    IupSetAttribute(f, "EXPAND", "HORIZONTAL");
    if (title)
        IupSetAttribute(f, "TITLE", title);
    return f;
}

static Ihandle *build_status_tab(void)
{
    Ihandle *grid = IupGridBox(NULL), *v;
    int i;
    for (i = 0; i < 6; i++) {
        Ihandle *k = IupLabel(INFO_KEYS[i][1]);
        lbl_val[i] = IupLabel("-");
        IupSetAttribute(lbl_val[i], "FONTSTYLE", "Bold");
        IupSetAttribute(lbl_val[i], "EXPAND", "HORIZONTAL");
        IupSetAttribute(lbl_val[i], "RASTERSIZE", "150x");
        IupSetAttribute(lbl_val[i], "ELLIPSIS", "YES");
        IupAppend(grid, k);
        IupAppend(grid, lbl_val[i]);
    }
    IupSetAttribute(grid, "NUMDIV", "4");
    IupSetAttribute(grid, "SIZELIN", "-1");   /* column widths from every row, not just the first */
    IupSetAttribute(grid, "SIZECOL", "-1");
    IupSetAttribute(grid, "GAPLIN", "3");
    IupSetAttribute(grid, "GAPCOL", "10");
    IupSetAttribute(grid, "MARGIN", "6x4");
    IupSetAttribute(grid, "EXPANDCHILDREN", "HORIZONTAL");

    txt_log = IupText(NULL);
    IupSetAttribute(txt_log, "MULTILINE", "YES");
    IupSetAttribute(txt_log, "READONLY", "YES");
    IupSetAttribute(txt_log, "FORMATTING", "YES");
    IupSetAttribute(txt_log, "WORDWRAP", "YES");
    IupSetAttribute(txt_log, "EXPAND", "YES");
    IupSetAttribute(txt_log, "FONT", LOG_FONT);
    IupSetAttribute(txt_log, "VISIBLELINES", "12");
    IupSetAttribute(txt_log, "VISIBLECOLUMNS", "60");
    v = IupVbox(frame("Connection", grid), IupLabel("Log:"), txt_log, NULL);
    IupSetAttribute(v, "MARGIN", "8x8");
    IupSetAttribute(v, "GAP", "5");
    return v;
}

static Ihandle *build_dcnow_tab(void)
{
    Ihandle *edit = IupButton("Edit profile...", NULL), *site = IupButton("Open website", NULL),
            *refresh = IupButton("Refresh", NULL), *you, *v;
    lbl_you = IupLabel("You: ...");
    IupSetAttribute(lbl_you, "EXPAND", "HORIZONTAL");
    IupSetCallback(edit, "ACTION", (Icallback)edit_profile);
    IupSetCallback(site, "ACTION", (Icallback)open_dcnow);
    IupSetCallback(refresh, "ACTION", (Icallback)refresh_players);
    IupSetAttribute(edit, "PADDING", "10x2");
    IupSetAttribute(site, "PADDING", "10x2");
    IupSetAttribute(refresh, "PADDING", "10x2");
    you = IupHbox(lbl_you, edit, NULL);
    IupSetAttribute(you, "ALIGNMENT", "ACENTER");

    cv_bud = IupCanvas(NULL);
    IupSetAttribute(cv_bud, "EXPAND", "YES");
    IupSetAttribute(cv_bud, "SCROLLBAR", "VERTICAL");
    IupSetAttribute(cv_bud, "BORDER", "YES");
    IupSetAttribute(cv_bud, "YMIN", "0");
    IupSetAttribute(cv_bud, "RASTERSIZE", "300x200");
    IupSetCallback(cv_bud, "ACTION", (Icallback)bud_action);
    IupSetCallback(cv_bud, "BUTTON_CB", (Icallback)bud_button);
    IupSetCallback(cv_bud, "RESIZE_CB", (Icallback)bud_resize);
    IupSetCallback(cv_bud, "SCROLL_CB", (Icallback)bud_scroll);
    IupSetCallback(cv_bud, "WHEEL_CB", (Icallback)bud_wheel);

    v = IupVbox(you, cv_bud, IupHbox(IupFill(), site, refresh, NULL), NULL);
    IupSetAttribute(v, "MARGIN", "8x8");
    IupSetAttribute(v, "GAP", "6");
    return v;
}

static Ihandle *build_games_tab(void)
{
    Ihandle *refresh = IupButton("Refresh", NULL), *v;
    lst_games = IupList(NULL);
    IupSetAttribute(lst_games, "EXPAND", "YES");
    IupSetAttribute(lst_games, "VISIBLELINES", "8");
    IupSetCallback(lst_games, "ACTION", (Icallback)games_pick);
    lbl_game = IupText(NULL);                /* a read-only text box: long details scroll instead of being cut */
    IupSetAttribute(lbl_game, "MULTILINE", "YES");
    IupSetAttribute(lbl_game, "READONLY", "YES");
    IupSetAttribute(lbl_game, "WORDWRAP", "YES");
    IupSetAttribute(lbl_game, "SCROLLBAR", "VERTICAL");
    IupSetAttribute(lbl_game, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_game, "VISIBLELINES", "6");
    IupSetAttribute(lbl_game, "VALUE", "Loading the games list...");
    IupSetAttribute(refresh, "PADDING", "10x2");
    IupSetCallback(refresh, "ACTION", (Icallback)refresh_games);
    v = IupVbox(lst_games, IupLabel("Details:"), lbl_game, IupHbox(IupFill(), refresh, NULL), NULL);
    IupSetAttribute(v, "MARGIN", "8x8");
    IupSetAttribute(v, "GAP", "6");
    return v;
}

static Ihandle *build_vmu_tab(void)
{
    Ihandle *folder = IupButton("Open saves folder", NULL), *del = IupButton("Delete...", NULL),
            *refresh = IupButton("Refresh", NULL), *v;
    lst_vmu = IupList(NULL);
    IupSetAttribute(lst_vmu, "EXPAND", "YES");
    IupSetAttribute(lst_vmu, "VISIBLELINES", "8");
    lbl_vmu = IupLabel("Loading saves...");
    IupSetAttribute(lbl_vmu, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_vmu, "ELLIPSIS", "YES");
    IupSetAttribute(lbl_vmu, "RASTERSIZE", "100x");
    lbl_vmuurl = IupLabel("On the Dreamcast, open http://vmu in the web browser to load and save these.");
    IupSetAttribute(lbl_vmuurl, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_vmuurl, "WORDWRAP", "YES");
    IupSetAttribute(lbl_vmuurl, "RASTERSIZE", "100x34");
    IupSetCallback(folder, "ACTION", (Icallback)vmu_folder);
    IupSetCallback(del, "ACTION", (Icallback)vmu_delete);
    IupSetCallback(refresh, "ACTION", (Icallback)refresh_vmu);
    IupSetAttribute(folder, "PADDING", "10x2");
    IupSetAttribute(del, "PADDING", "10x2");
    IupSetAttribute(refresh, "PADDING", "10x2");
    v = IupVbox(lbl_vmuurl, lst_vmu, lbl_vmu, IupHbox(folder, IupFill(), del, refresh, NULL), NULL);
    IupSetAttribute(v, "MARGIN", "8x8");
    IupSetAttribute(v, "GAP", "6");
    return v;
}

static Ihandle *build_settings_tab(void)
{
    Ihandle *col[2], *v, *hint;
    int g, k, i;
    col[0] = IupVbox(NULL);
    col[1] = IupVbox(NULL);
    for (g = 0; g < NGROUPS; g++) {
        Ihandle *box = IupVbox(NULL);
        IupSetAttribute(box, "MARGIN", "6x3");
        IupSetAttribute(box, "GAP", "2");
        for (k = 0; k < 5 && GROUPS[g].items[k].key; k++) {
            const Toggle *t = &GROUPS[g].items[k];
            char hname[64];
            Ihandle *tg = IupToggle(t->label, NULL);
            IupSetStrAttribute(tg, "SKEY", t->key);
            IupSetStrAttribute(tg, "TIP", t->tip);
            IupSetCallback(tg, "ACTION", (Icallback)toggle_action);
            IupSetAttribute(tg, "EXPAND", "HORIZONTAL");   /* lets the group box fill its column */
            snprintf(hname, sizeof hname, "tg_%s", t->key);
            IupSetHandle(hname, tg);
            IupAppend(box, tg);
        }
        IupAppend(col[g == 0 || g == 1 ? 0 : 1], frame(GROUPS[g].title, box));
    }
    lst_modem = IupList(NULL);
    IupSetAttribute(lst_modem, "DROPDOWN", "YES");
    for (i = 0; i < NMODEMS; i++)
        IupSetAttributeId(lst_modem, "", i + 1, MODEMS[i][1]);
    IupSetAttribute(lst_modem, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lst_modem, "TIP", "Auto-detect picks the best modem found on this PC. "
                                      "Hardware modem = any modem like DreamPi uses (up to 33.6k); one without voice mode answers blind. "
                                      "Phone adapter: set it up in the Phone adapter tab.");
    IupSetCallback(lst_modem, "ACTION", (Icallback)modem_pick);
    txt_device = IupText(NULL);
    IupSetAttribute(txt_device, "EXPAND", "HORIZONTAL");
    IupSetAttribute(txt_device, "VISIBLECOLUMNS", "10");
    IupSetAttribute(txt_device, "CUEBANNER", "Auto (e.g. /dev/ttyACM0)");
    IupSetCallback(txt_device, "KILLFOCUS_CB", (Icallback)device_done);
    lst_tone = IupList(NULL);
    IupSetAttribute(lst_tone, "DROPDOWN", "YES");
    for (i = 0; i < NTONES; i++)
        IupSetAttributeId(lst_tone, "", i + 1, TONES[i][1]);
    IupSetAttribute(lst_tone, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lst_tone, "TIP", "Pick the dial tone of the Dreamcast's region if it won't dial. North America "
                                     "350 + 440 Hz, United Kingdom 350 + 450 Hz, Europe 425 Hz, France 440 Hz, Japan 400 Hz.");
    IupSetCallback(lst_tone, "ACTION", (Icallback)tone_pick);
    {
        Ihandle *grid = IupGridBox(IupLabel("Device:"), txt_device, IupLabel("Dial tone:"), lst_tone, NULL), *mb;
        IupSetAttribute(grid, "NUMDIV", "2");
        IupSetAttribute(grid, "SIZECOL", "-1");
        IupSetAttribute(grid, "SIZELIN", "-1");
        IupSetAttribute(grid, "GAPLIN", "4");
        IupSetAttribute(grid, "GAPCOL", "6");
        IupSetAttribute(grid, "ALIGNMENTLIN", "ACENTER");
        IupSetAttribute(grid, "EXPANDCHILDREN", "HORIZONTAL");
        IupSetAttribute(lst_tone, "VISIBLECOLUMNS", "8");    /* don't let the longest name set the width */
        mb = IupVbox(lst_modem, grid, NULL);
        IupSetAttribute(mb, "MARGIN", "6x3");
        IupSetAttribute(mb, "GAP", "4");
        IupAppend(col[1], frame("Modem", mb));
    }
    lst_iface = IupList(NULL);
    IupSetAttribute(lst_iface, "DROPDOWN", "YES");
    IupSetAttribute(lst_iface, "1", "Legacy (this window)");
    IupSetAttribute(lst_iface, "2", "Modern");
    IupSetAttribute(lst_iface, "VALUE", "1");
    IupSetCallback(lst_iface, "ACTION", (Icallback)iface_pick);
    IupSetAttribute(lst_iface, "EXPAND", "HORIZONTAL");
    {
        Ihandle *note = IupLabel("Modern opens the full app instead. DreamDial restarts its window.");
        Ihandle *lb;
        IupSetAttribute(note, "WORDWRAP", "YES");
        IupSetAttribute(note, "RASTERSIZE", "100x32");
        IupSetAttribute(note, "EXPAND", "HORIZONTAL");
        lb = IupVbox(IupHbox(IupLabel("Interface:"), lst_iface, NULL), note, NULL);
        IupSetAttribute(IupGetChild(lb, 0), "ALIGNMENT", "ACENTER");
        IupSetAttribute(IupGetChild(lb, 0), "GAP", "6");
        IupSetAttribute(lb, "MARGIN", "6x3");
        IupSetAttribute(lb, "GAP", "4");
        IupAppend(col[0], frame("Look", lb));
    }
    IupSetAttribute(col[0], "GAP", "6");
    IupSetAttribute(col[1], "GAP", "6");
    IupSetAttribute(col[0], "EXPANDCHILDREN", "YES");   /* boxes fill their column */
    IupSetAttribute(col[1], "EXPANDCHILDREN", "YES");
    hint = IupLabel("Changes apply the next time you press Start.");
    v = IupVbox(IupHbox(col[0], col[1], NULL), hint, NULL);
    IupSetAttribute(IupGetChild(v, 0), "GAP", "8");
    IupSetAttribute(IupGetChild(v, 0), "HOMOGENEOUS", "YES");
    IupSetAttribute(v, "MARGIN", "8x8");
    IupSetAttribute(v, "GAP", "8");
    return v;
}

static Ihandle *ata_button(const char *title, Icallback cb)
{
    Ihandle *b = IupButton(title, NULL);
    IupSetAttribute(b, "PADDING", "10x2");
    IupSetCallback(b, "ACTION", cb);
    return b;
}

static Ihandle *ata_list(const char *const *names, int n, Icallback cb)
{
    Ihandle *l = IupList(NULL);
    int i;
    IupSetAttribute(l, "DROPDOWN", "YES");
    for (i = 0; i < n; i++)
        IupSetAttributeId(l, "", i + 1, names[i]);
    IupSetAttribute(l, "EXPAND", "HORIZONTAL");
    IupSetAttribute(l, "VISIBLECOLUMNS", "8");
    if (cb)
        IupSetCallback(l, "ACTION", cb);
    return l;
}

static Ihandle *grid2(Ihandle *g)
{
    IupSetAttribute(g, "NUMDIV", "2");
    IupSetAttribute(g, "SIZECOL", "-1");
    IupSetAttribute(g, "SIZELIN", "-1");
    IupSetAttribute(g, "GAPLIN", "4");
    IupSetAttribute(g, "GAPCOL", "8");
    IupSetAttribute(g, "MARGIN", "6x3");
    IupSetAttribute(g, "ALIGNMENTLIN", "ACENTER");
    IupSetAttribute(g, "EXPANDCHILDREN", "HORIZONTAL");
    return g;
}

static Ihandle *build_ata_tab(void)
{
    Ihandle *intro, *g1, *g2, *g3, *row, *v, *mid, *st;
    const char *imp_names[NIMPS];
    int i;
    for (i = 0; i < NIMPS; i++)
        imp_names[i] = IMPS[i][1];
    intro = IupLabel("Plug the Dreamcast into the adapter's phone port, and the adapter into your router.");
    IupSetAttribute(intro, "TIP", "A phone adapter (ATA) powers the line and plays the dial tone; the softmodem "
                                  "talks to it over your home network.");

    /* Adapter: address, what answered, which port */
    txt_ata_host = IupText(NULL);
    IupSetAttribute(txt_ata_host, "EXPAND", "HORIZONTAL");
    IupSetAttribute(txt_ata_host, "VISIBLECOLUMNS", "10");
    IupSetAttribute(txt_ata_host, "CUEBANNER", "e.g. 192.168.1.20");
    btn_ata_look = ata_button("Use", (Icallback)ata_look);
    IupSetAttribute(btn_ata_look, "TIP", "Use the adapter at the address you typed.");
    btn_ata_find = ata_button("Find on my network", (Icallback)ata_find);
    IupSetAttribute(btn_ata_find, "TIP", "Look for phone adapters on your home network.");
    lst_ata_found = IupList(NULL);
    IupSetAttribute(lst_ata_found, "DROPDOWN", "YES");
    IupSetAttribute(lst_ata_found, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lst_ata_found, "VISIBLECOLUMNS", "8");
    IupSetAttribute(lst_ata_found, "VISIBLE", "NO");       /* shown when Find sees more than one */
    IupSetAttribute(lst_ata_found, "FLOATING", "IGNORE");
    IupSetAttribute(lst_ata_found, "TIP", "When Find sees more than one adapter, pick yours here.");
    IupSetCallback(lst_ata_found, "ACTION", (Icallback)ata_found_pick);
    lbl_ata_model = IupLabel("-");
    IupSetAttribute(lbl_ata_model, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_ata_model, "FONTSTYLE", "Bold");
    lst_ata_port = IupList(NULL);
    IupSetAttribute(lst_ata_port, "DROPDOWN", "YES");
    IupSetAttribute(lst_ata_port, "TIP", "The phone port the Dreamcast is plugged into.");
    IupSetCallback(lst_ata_port, "ACTION", (Icallback)ata_port_pick);
    {
        Ihandle *addr = IupHbox(txt_ata_host, btn_ata_look, btn_ata_find, lst_ata_found, NULL);
        Ihandle *which = IupHbox(lbl_ata_model, ata_button("Open its web page", (Icallback)ata_web), NULL);
        IupSetAttribute(addr, "GAP", "4");
        IupSetAttribute(addr, "ALIGNMENT", "ACENTER");
        IupSetAttribute(which, "GAP", "6");
        IupSetAttribute(which, "ALIGNMENT", "ACENTER");
        g1 = grid2(IupGridBox(IupLabel("Address:"), addr, IupLabel("Adapter:"), which, NULL));
    }

    /* login | sound and speed */
    txt_ata_user = IupText(NULL);
    IupSetAttribute(txt_ata_user, "EXPAND", "HORIZONTAL");
    IupSetAttribute(txt_ata_user, "VISIBLECOLUMNS", "6");
    txt_ata_pass = IupText(NULL);
    IupSetAttribute(txt_ata_pass, "PASSWORD", "YES");
    IupSetAttribute(txt_ata_pass, "EXPAND", "HORIZONTAL");
    IupSetAttribute(txt_ata_pass, "VISIBLECOLUMNS", "6");
    g2 = grid2(IupGridBox(IupLabel("User:"), txt_ata_user, IupLabel("Password:"), txt_ata_pass,
                          IupFill(), ata_button("Save login", (Icallback)ata_save_login), NULL));
    lst_ata_gain = ata_list(GAIN_NAMES, NGAINS, NULL);
    lst_ata_imp = ata_list(imp_names, NIMPS, NULL);
    IupSetAttribute(lst_ata_imp, "TIP", "600 ohm suits North America; Europe uses 270 + 750 ohm parallel 150 nF.");
    btn_ata_sound = ata_button("Send to the adapter...", (Icallback)ata_sound);
    IupSetAttribute(btn_ata_sound, "TIP", "Shared by all phone ports on this adapter. Sending them restarts the "
                                          "adapter. Lower the volume if calls keep slowing down.");
    lst_ata_speed = ata_list(SPEED_NAMES, NSPEEDS, (Icallback)ata_speed_pick);
    IupSetAttribute(lst_ata_speed, "TIP", "Leave it on the highest unless calls drop or slow down after a minute. "
                                          "Applies from the next call.");
    g3 = grid2(IupGridBox(IupLabel("Volume:"), lst_ata_gain, IupLabel("Line type:"), lst_ata_imp,
                          IupFill(), btn_ata_sound, NULL));
    IupSetAttribute(lst_ata_port, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lst_ata_port, "VISIBLECOLUMNS", "5");
    IupAppend(g2, IupLabel("Dreamcast on:"));
    IupAppend(g2, lst_ata_port);
    IupAppend(g2, IupLabel("Top speed:"));
    IupAppend(g2, lst_ata_speed);
    mid = IupHbox(frame("Login and line", g2), frame("Sound", g3), NULL);
    IupSetAttribute(mid, "GAP", "8");
    IupSetAttribute(mid, "HOMOGENEOUS", "YES");
    IupSetAttribute(mid, "EXPANDCHILDREN", "YES");

    /* setup: state + actions */
    btn_ata_setup = ata_button("Set it up for the Dreamcast...", (Icallback)ata_setup);
    btn_ata_check = ata_button("Check", (Icallback)ata_check);
    btn_ata_undo = ata_button("Undo DreamDial's changes...", (Icallback)ata_undo);
    btn_ata_steps = ata_button("Show steps", (Icallback)ata_steps);
    IupSetAttribute(btn_ata_steps, "TIP", "For adapters DreamDial can't set up itself: what to change in its web page.");
    lbl_ata_state = IupLabel("Press Check to see if the adapter is ready.");
    IupSetAttribute(lbl_ata_state, "WORDWRAP", "YES");
    IupSetAttribute(lbl_ata_state, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_ata_state, "RASTERSIZE", "100x36");
    row = IupHbox(btn_ata_setup, btn_ata_check, btn_ata_steps, IupFill(), btn_ata_undo, NULL);
    IupSetAttribute(row, "GAP", "4");
    st = IupVbox(lbl_ata_state, row, NULL);
    IupSetAttribute(st, "MARGIN", "6x3");
    IupSetAttribute(st, "GAP", "4");

    v = IupVbox(intro, frame("Adapter", g1), mid, frame("Setup", st), NULL);
    IupSetAttribute(v, "MARGIN", "8x8");
    IupSetAttribute(v, "GAP", "6");
    return v;
}

static Ihandle *build_menu(void)
{
    Ihandle *start = IupItem("&Start / Stop", NULL), *quit = IupItem("E&xit", NULL),
            *modern = IupItem("&Modern interface", NULL), *refresh = IupItem("&Refresh lists", NULL),
            *ab = IupItem("&About DreamDial", NULL);
    IupSetCallback(start, "ACTION", (Icallback)go_action);
    IupSetCallback(quit, "ACTION", (Icallback)quit_cb);
    IupSetCallback(modern, "ACTION", (Icallback)menu_modern);
    IupSetCallback(refresh, "ACTION", (Icallback)refresh_players);
    IupSetCallback(ab, "ACTION", (Icallback)about);
    return IupMenu(IupSubmenu("&File", IupMenu(start, IupSeparator(), quit, NULL)),
                   IupSubmenu("&View", IupMenu(modern, refresh, NULL)),
                   IupSubmenu("&Help", IupMenu(ab, NULL)), NULL);
}

/* The status box: drawn by hand so it uses the theme's text-box colours exactly
 * (IUP's background box mixes shades on some dark themes). */
static int state_action(Ihandle *ih, float px, float py)
{
    int w, h, tw = 0, th = 0, dw = 0, dh = 0;
    char big[128], detail[600];
    const char *f = IupGetGlobal("DEFAULTFONT"), *comma = f ? strchr(f, ',') : NULL;
    (void)px;
    (void)py;
    if (comma)
        snprintf(big, sizeof big, "%.*s, Bold 15", (int)(comma - f), f);
    else
        copystr(big, sizeof big, "Sans, Bold 15");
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
    IupDrawText(ih, g_st_label, (int)strlen(g_st_label), 10, 5, -1, -1);
    IupSetAttribute(ih, "DRAWFONT", f);
    IupSetAttribute(ih, "DRAWCOLOR", txt_fg());
    copystr(detail, sizeof detail, g_st_detail);
    IupDrawGetTextSize(ih, detail, (int)strlen(detail), &dw, &dh);
    if (dw > w - 20) {                       /* shorten with "..." at a character boundary */
        size_t n = strlen(detail);
        while (n > 0 && dw > w - 20) {
            do
                n--;
            while (n > 0 && ((unsigned char)detail[n] & 0xC0) == 0x80);
            strcpy(detail + n, "...");
            IupDrawGetTextSize(ih, detail, (int)strlen(detail), &dw, &dh);
        }
    }
    IupDrawText(ih, detail, (int)strlen(detail), 10, 5 + th + 1, -1, -1);
    IupDrawEnd(ih);
    return IUP_DEFAULT;
}

static Ihandle *build_dialog(void)
{
    Ihandle *buttons, *top, *tabs, *sbar, *main_v, *d;

    cv_state = IupCanvas(NULL);
    IupSetAttribute(cv_state, "BORDER", "NO");     /* GTK's border adds an inset; state_action draws one */
    IupSetAttribute(cv_state, "RASTERSIZE", "200x56");
    IupSetAttribute(cv_state, "EXPAND", "HORIZONTAL");
    IupSetCallback(cv_state, "ACTION", (Icallback)state_action);

    btn_go = IupButton("Start", NULL);
    IupSetAttribute(btn_go, "RASTERSIZE", "96x");
    IupSetAttribute(btn_go, "PADDING", "8x4");
    IupSetCallback(btn_go, "ACTION", (Icallback)go_action);
    tg_snd = IupToggle("Hear handshake", NULL);
    IupSetAttribute(tg_snd, "SKEY", "handshake_sound");
    IupSetAttribute(tg_snd, "TIP", "Play the modem handshake through your speakers (softmodem only).");
    IupSetCallback(tg_snd, "ACTION", (Icallback)toggle_action);
    buttons = IupVbox(btn_go, tg_snd, NULL);
    IupSetAttribute(buttons, "GAP", "5");
    top = IupHbox(cv_state, buttons, NULL);
    IupSetAttribute(top, "MARGIN", "0x8");
    IupSetAttribute(top, "GAP", "10");
    IupSetAttribute(top, "ALIGNMENT", "ACENTER");

    tabs = IupTabs(build_status_tab(), build_dcnow_tab(), build_games_tab(), build_vmu_tab(),
                   build_settings_tab(), build_ata_tab(), NULL);
    IupSetAttribute(tabs, "TABTITLE0", "Status");
    IupSetAttribute(tabs, "TABTITLE1", "Dreamcast Now");
    IupSetAttribute(tabs, "TABTITLE2", "Games");
    IupSetAttribute(tabs, "TABTITLE3", "VMU Cloud");
    IupSetAttribute(tabs, "TABTITLE4", "Settings");
    IupSetAttribute(tabs, "TABTITLE5", "Phone adapter");

    sb_main = IupLabel("Offline");
    IupSetAttribute(sb_main, "EXPAND", "HORIZONTAL");
    sb_speed = IupLabel("-");
    IupSetAttribute(sb_speed, "RASTERSIZE", "140x");
    sb_dcnow = IupLabel("DC Now: -");
    IupSetAttribute(sb_dcnow, "RASTERSIZE", "100x");
    {
        Ihandle *s1 = IupLabel(NULL), *s2 = IupLabel(NULL);
        IupSetAttribute(s1, "SEPARATOR", "VERTICAL");
        IupSetAttribute(s2, "SEPARATOR", "VERTICAL");
        sbar = IupHbox(sb_main, s1, sb_speed, s2, sb_dcnow, NULL);
    }
    IupSetAttribute(sbar, "GAP", "6");
    IupSetAttribute(sbar, "MARGIN", "2x0");
    IupSetAttribute(sbar, "ALIGNMENT", "ACENTER");

    main_v = IupVbox(top, tabs, sbar, NULL);
    IupSetAttribute(main_v, "MARGIN", "8x8");
    IupSetAttribute(main_v, "GAP", "6");
    d = IupDialog(main_v);
    IupSetAttribute(d, "TITLE", "DreamDial");
    IupSetAttribute(d, "RASTERSIZE", "760x700");
    IupSetAttribute(d, "SHRINK", "YES");
    IupSetAttributeHandle(d, "MENU", build_menu());
    IupSetCallback(d, "CLOSE_CB", (Icallback)quit_cb);
    return d;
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
        fprintf(stderr, "dreamdial-legacy is started by dreamdial_gui.py (needs --port and DREAMDIAL_TOKEN).\n");
        return 2;
    }
    net_init(port, token);
#ifndef _WIN32
    setenv("GDK_BACKEND", "x11", 0);   /* IUP's GTK code is X11-only; XWayland covers Wayland desktops */
    g_set_prgname("dreamdial");         /* window class = dreamdial, matching dreamdial.desktop */
#endif

    if (IupOpen(&argc, &argv) == IUP_ERROR)
        return 1;
    IupSetGlobal("UTF8MODE", "YES");
    theme_init();
    IupSetFunction("close_ok", (Icallback)close_ok);
    IupSetFunction("close_cancel", (Icallback)close_cancel);
    dlg = build_dialog();
    IupShowXY(dlg, IUP_CENTER, IUP_CENTER);
#ifndef _WIN32
    if (icon)
        gtk_window_set_icon_from_file(GTK_WINDOW(IupGetAttribute(dlg, "WID")), icon, NULL);
#else
    (void)icon;
#endif
    if (getenv("DREAMDIAL_LEGACY_TAB"))          /* for testing: open on tab N (0-4) */
        IupSetAttribute(IupGetChild(IupGetChild(dlg, 0), 1), "VALUEPOS", getenv("DREAMDIAL_LEGACY_TAB"));

    t_pump = IupTimer();
    IupSetAttribute(t_pump, "TIME", "50");
    IupSetCallback(t_pump, "ACTION_CB", (Icallback)pump);
    IupSetAttribute(t_pump, "RUN", "YES");
    t_tick = IupTimer();
    IupSetAttribute(t_tick, "TIME", "1000");
    IupSetCallback(t_tick, "ACTION_CB", (Icallback)tick);
    IupSetAttribute(t_tick, "RUN", "YES");

    events_start();
    fetch("GET", "/api/players", "_players", NULL);
    fetch("GET", "/api/games", "_games", NULL);
    fetch("GET", "/api/vmu", "_vmu", NULL);

    IupMainLoop();
    IupSetAttribute(t_pump, "RUN", "NO");
    IupSetAttribute(t_tick, "RUN", "NO");
    IupClose();
    return 0;
}
