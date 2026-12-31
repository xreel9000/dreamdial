/* SPDX-License-Identifier: MPL-2.0 */
/* ata_tab.c - Settings > Phone adapter: find it, set it up, sound and speed */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "legacy.h"

#define NGAINS 5
static const int GAINS[NGAINS] = {0, -3, -6, -9, -12};
static const char *GAIN_NAMES[NGAINS] = {"0 dB", "-3 dB", "-6 dB (recommended)", "-9 dB", "-12 dB"};
#define NIMPS 8
static const char *IMPS[NIMPS] = {"600", "900", "600+2.16uF", "900+2.16uF", "270+750||150nF",
                                  "220+820||120nF", "220+820||115nF", "370+620||310nF"};
static const char *IMP_NAMES[NIMPS] = {
    "600 \xce\xa9 (N. America)", "900 \xce\xa9", "600 \xce\xa9 + 2.16 \xc2\xb5" "F", "900 \xce\xa9 + 2.16 \xc2\xb5" "F",
    "270+750 || 150n (Europe)", "220+820 || 120n", "220+820 || 115n", "370+620 || 310n"};
#define NSPEEDS 8
static const int SPEEDS[NSPEEDS] = {33600, 0, 52000, 48000, 46667, 44000, 42667, 40000};
static const char *SPEED_NAMES[NSPEEDS] = {"33.6k (V.34, recommended)", "Highest (V.90)", "52k (V.90)", "48k (V.90)",
                                           "46.7k (V.90)", "44k (V.90)", "42.7k (V.90)", "40k (V.90)"};
#define NUPS 7
static const int UPS[NUPS] = {0, 31200, 28800, 26400, 24000, 21600, 19200};
static const char *UP_NAMES[NUPS] = {"Highest", "31.2k", "28.8k", "26.4k (recommended)", "24k", "21.6k", "19.2k"};
#define NLEVELS 5
static const int LEVELS[NLEVELS] = {0, -6, -8, -10, -12};
static const char *LEVEL_NAMES[NLEVELS] = {"-4.5 dBm0 (loudest)", "-6 dBm0", "-8 dBm0 (recommended)", "-10 dBm0", "-12 dBm0"};

static Ihandle *txt_host, *lst_found, *lbl_model, *txt_user, *txt_pass, *lst_port, *lbl_state, *btn_setup,
               *btn_undo, *btn_check, *lst_gain, *lst_imp, *btn_sound, *lst_speed, *lst_up, *btn_find, *btn_look,
               *btn_web, *row_fw, *lbl_fw, *btn_fw, *lst_level;
static cJSON *g_found, *g_report;
static int g_busy;                      /* a check or a change is on its way */

/* the search: asked again for up to 2 minutes, as a new adapter takes that long to start */
static int g_run, g_searching, g_again;
static time_t g_search_start;
static char g_search_host[100];

/* after a change: waiting for the adapter to restart */
static int g_waiting, g_wait_gone, g_wait_auto;
static double g_wait_before;

static char g_kind[8];                  /* "setup" or "undo", while its report is on its way */
static int g_sound_only;

static void state(const char *text, int colour)
{
    IupSetStrAttribute(lbl_state, "TITLE", text);
    IupSetStrAttribute(lbl_state, "FGCOLOR", colour < 0 ? IupGetGlobal("DLGFGCOLOR") : col(colour));
}

static int automatic(void)              /* a model DreamDial can set up by itself */
{
    const char *p = jstr(g_settings, "ata_profile");
    return !strcmp(p, "spa") || !strcmp(p, "gs") || !strcmp(p, "obi");
}

static int untested(const cJSON *o, const char *profile, const char *model)
{
    const char *m = jstr(o, model);
    return !strcmp(jstr(o, profile), "gs") || !strcmp(jstr(o, profile), "obi") || strstr(m, "ATA 19") || strstr(m, "PAP2T") || strstr(m, "SPA2102") ||
           strstr(m, "SPA3102");
}

static int port_no(void)
{
    int p = (int)jnum(g_settings, "ata_port");
    return p >= 1 ? p : 1;
}

static void buttons(void)
{
    int have = *jstr(g_settings, "ata_host") != 0, idle = !g_busy && !g_searching;
    const char *can = have && automatic() && idle ? "YES" : "NO";
    IupSetAttribute(btn_setup, "ACTIVE", can);
    IupSetAttribute(btn_undo, "ACTIVE", can);
    IupSetAttribute(btn_sound, "ACTIVE", can);
    IupSetAttribute(btn_check, "ACTIVE", have && idle ? "YES" : "NO");
    IupSetAttribute(btn_web, "ACTIVE", have ? "YES" : "NO");
    IupSetAttribute(btn_look, "ACTIVE", idle ? "YES" : "NO");
    IupSetAttribute(btn_find, "ACTIVE", g_busy ? "NO" : "YES");
    IupSetAttribute(btn_find, "TITLE", g_searching ? "Stop looking" : "Find my adapter");
}

static void busy(int on, const char *text)
{
    g_busy = on;
    if (text)
        state(text, -1);
    buttons();
}

static int check(Ihandle *ih)
{
    (void)ih;
    if (!*jstr(g_settings, "ata_host"))
        return IUP_DEFAULT;
    g_waiting = 0;
    busy(1, "Checking...");
    fetch("POST", "/api/ata/report", "_ata_report", NULL);
    return IUP_DEFAULT;
}

void ata_sync(void)
{
    int i, ports = (int)jnum(g_settings, "ata_ports"), port = port_no();
    const char *model = jstr(g_settings, "ata_model");
    char buf[200];
    if (IupGetFocus() != txt_host && !g_searching)
        IupSetStrAttribute(txt_host, "VALUE", jstr(g_settings, "ata_host"));
    if (!*jstr(g_settings, "ata_host"))
        copystr(buf, sizeof buf, "none yet");
    else
        snprintf(buf, sizeof buf, "%s%s", *model ? model : "Phone adapter (ATA)",
                 !automatic() ? " (set up by hand)" : untested(g_settings, "ata_profile", "ata_model")
                 ? " (automatic setup, untested)" : "");
    IupSetStrAttribute(lbl_model, "TITLE", buf);
    if (IupGetFocus() != txt_user)
        IupSetStrAttribute(txt_user, "VALUE", *jstr(g_settings, "ata_user") ? jstr(g_settings, "ata_user") : "admin");
    IupSetAttribute(txt_pass, "CUEBANNER", jbool(g_settings, "ata_has_pass") ? "(saved)" : "See the sticker");
    if (ports < 1)
        ports = 1;
    IupSetAttribute(lst_port, "REMOVEITEM", "ALL");
    for (i = 1; i <= ports; i++) {
        snprintf(buf, sizeof buf, "Phone %d", i);
        IupSetStrAttributeId(lst_port, "", i, buf);
    }
    IupSetInt(lst_port, "VALUE", port <= ports ? port : 1);
    IupSetAttribute(lst_port, "ACTIVE", ports > 1 ? "YES" : "NO");
    IupSetInt(lst_gain, "VALUE", 3);
    for (i = 0; i < NGAINS; i++)
        if ((int)jnum(g_settings, "ata_gain") == GAINS[i])
            IupSetInt(lst_gain, "VALUE", i + 1);
    IupSetInt(lst_imp, "VALUE", 1);
    for (i = 0; i < NIMPS; i++)
        if (!strcmp(jstr(g_settings, "ata_impedance"), IMPS[i]))
            IupSetInt(lst_imp, "VALUE", i + 1);
    IupSetInt(lst_speed, "VALUE", 1);
    for (i = 0; i < NSPEEDS; i++)
        if ((int)jnum(g_settings, "ata_down_max") == SPEEDS[i])
            IupSetInt(lst_speed, "VALUE", i + 1);
    IupSetInt(lst_up, "VALUE", 4);
    IupSetInt(lst_level, "VALUE", 3);
    for (i = 0; i < NLEVELS; i++)
        if (cJSON_GetObjectItem(g_settings, "ata_level") && (int)jnum(g_settings, "ata_level") == LEVELS[i])
            IupSetInt(lst_level, "VALUE", i + 1);
    for (i = 0; i < NUPS; i++)
        if (cJSON_GetObjectItem(g_settings, "ata_up_max") && (int)jnum(g_settings, "ata_up_max") == UPS[i])
            IupSetInt(lst_up, "VALUE", i + 1);
    buttons();
    {
        static int first = 1;
        if (first) {
            first = 0;
            fetch("POST", "/api/firewall", "_firewall", NULL);
            if (*jstr(g_settings, "ata_host") && !strcmp(jstr(g_settings, "modem"), "ata"))
                check(NULL);
            else if (!*jstr(g_settings, "ata_host"))
                state("Plug the Dreamcast into the adapter's phone port and the adapter into your router, "
                      "then press Find my adapter.", -1);
            else
                state("Press Check to see if the adapter is ready.", -1);
        }
    }
}

/* POST /api/ata/save; 1 if it went well. Takes body. */
static int save(cJSON *body)
{
    cJSON *r = api("POST", "/api/ata/save", body);
    int ok = cJSON_IsObject(cJSON_GetObjectItem(r, "settings"));
    cJSON_Delete(body);
    if (ok)
        take_settings(r);
    else
        IupMessage("Phone adapter (ATA)", r && *jstr(r, "error") ? jstr(r, "error") : "DreamDial didn't answer.");
    cJSON_Delete(r);
    return ok;
}

static int save_number(const char *key, double v)
{
    cJSON *b = cJSON_CreateObject();
    cJSON_AddNumberToObject(b, key, v);
    return save(b);
}

/* ------------------------------------------------------------------ the settings guide */

static void add(char **out, size_t *len, const char *a, const char *b, const char *c)
{
    char *n = realloc(*out, *len + strlen(a) + strlen(b) + strlen(c) + 1);
    if (!n)
        return;
    *out = n;
    *len += (size_t)sprintf(n + *len, "%s%s%s", a, b, c);
}

/* the engine's steps as text: each setting, its value and what it does. malloc'd or NULL */
static char *guide(const char *model, int port)
{
    cJSON *b = cJSON_CreateObject(), *r;
    const cJSON *g, *x;
    char *t = NULL, no[16];
    size_t len = 0;
    int n = 0;
    if (model)
        cJSON_AddStringToObject(b, "model", model);
    if (port)
        cJSON_AddNumberToObject(b, "port", port);
    r = api("POST", "/api/ata/steps", b);
    cJSON_Delete(b);
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(r, "steps")) {
        snprintf(no, sizeof no, "%d. ", ++n);
        add(&t, &len, no, jstr(g, "title"), "\n");
        add(&t, &len, jstr(g, "text"), "\n", "");
        cJSON_ArrayForEach(x, cJSON_GetObjectItem(g, "set")) {
            add(&t, &len, "\n    ", jstr(x, "name"), " = ");
            add(&t, &len, *jstr(x, "value") ? jstr(x, "value") : "(leave empty)", "\n        ", jstr(x, "why"));
        }
        add(&t, &len, "\n\n", "", "");
    }
    cJSON_Delete(r);
    return t;
}

static const char HELP[] =
    "WHAT IT IS\n"
    "A phone adapter (ATA, also called a VoIP adapter) connects a phone line to your home network. You don't need a line "
    "inducer or USB modem.\n\n"
    "Don't use an adapter from your phone company. Changing it could stop your home phone from working, including "
    "emergency calls.\n\n"
    "PLUGGING IT IN\n"
    "Dreamcast modem port -> phone cord -> adapter, Phone 1 -> network cable -> your router. "
    "The PC and the adapter must be on the same network.\n\n"
    "SETTING IT UP\n"
    "1. Connect everything and wait a minute for the adapter to start.\n"
    "2. Press Find my adapter, or enter its address and press Use.\n"
    "3. Cisco SPA112 / SPA122 (untested: ATA 191 / 192, PAP2T, SPA2102 / 3102, Grandstream HT801 / 802 / 812 / 814 / 818 V2, OBi200 / OBi202): enter its login, then press "
    "Set it up.\n"
    "4. Other models: press Open its web page and enter the settings listed below.\n"
    "5. Restart the adapter when asked, then press Start and dial from the Dreamcast.\n\n"
    "IF IT DOESN'T WORK\n"
    "No dial tone: check the adapter's power, and that the cord is in the phone jack.\n"
    "Dials but nothing answers: make sure DreamDial is started. If the adapter's address changed, press Find my "
    "adapter again. Allow UDP ports 5060 and 40000-40001 in your firewall.\n"
    "Connects but slow, or drops: try a lower volume or a lower top speed.\n\n";

static int help(Ihandle *ih)
{
    char *t = NULL, *g = guide(NULL, 0);
    const char *m = jstr(g_settings, "ata_model");
    size_t len = 0;
    (void)ih;
    add(&t, &len, HELP, "EVERY SETTING, FOR ", *m ? m : "THE CISCO SPA112");
    add(&t, &len, "\n\n", g ? g : "DreamDial didn't answer.", "");
    show_text("Phone adapter (ATA) guide", t ? t : HELP);
    free(g);
    free(t);
    return IUP_DEFAULT;
}

/* ------------------------------------------------------------------ is it ready? */

static void uptime(double s, char *out, size_t n)
{
    if (s < 120)
        snprintf(out, n, "%.0f s", s);
    else if (s < 7200)
        snprintf(out, n, "%.0f min", s / 60);
    else if (s < 172800)
        snprintf(out, n, "%.0f h", s / 3600);
    else
        snprintf(out, n, "%.0f days", s / 86400);
}

static int bad_has(const cJSON *r, const char *name)
{
    const cJSON *b;
    cJSON_ArrayForEach(b, cJSON_GetObjectItem(r, "bad"))
        if (cJSON_IsString(b) && !strcmp(b->valuestring, name))
            return 1;
    return 0;
}

static void show_report(const cJSON *r)
{
    char t[900], up[40];
    const cJSON *f;
    int nbad, fresh, sound, total, volume, line, ports = (int)jnum(r, "ports");
    size_t o;
    if (!r || *jstr(r, "error")) {
        state(r ? jstr(r, "error") : "DreamDial didn't answer.", C_ERR);
        return;
    }
    if (jbool(r, "manual")) {
        if (jbool(r, "reachable"))
            state("Answers on the network. It's set up by hand: the Guide lists every setting.", C_OK);
        else
            state("Not answering on the network.", C_ERR);
        return;
    }
    if (*jstr(r, "provider")) {
        snprintf(t, sizeof t, "In use by a phone company: DreamDial won't change it. %s "
                 "Use an adapter of your own for the Dreamcast.", jstr(r, "provider"));
        state(t, C_ERR);
        return;
    }
    if (ports >= 1 && ports != (int)jnum(g_settings, "ata_ports")) {   /* its own count beats the model table */
        save_number("ata_ports", ports);
        sync_settings();
    }
    if (ports >= 1 && port_no() > ports) {
        snprintf(t, sizeof t, "This adapter only has %d phone port%s: pick the Dreamcast's, then press Set it up.",
                 ports, ports > 1 ? "s" : "");
        state(t, C_ERR);
        return;
    }
    nbad = cJSON_GetArraySize(cJSON_GetObjectItem(r, "bad"));
    total = (int)jnum(r, "total");
    snprintf(t, sizeof t, "Proxy_%d_", port_no());
    f = cJSON_GetObjectItem(r, "fresh");
    fresh = nbad && (cJSON_IsBool(f) ? cJSON_IsTrue(f) : bad_has(r, t));
    volume = bad_has(r, "FXS_Port_Output_Gain") || bad_has(r, "Volume to the phone");
    line = bad_has(r, "FXS_Port_Impedance");
    f = cJSON_GetObjectItem(r, "sound");
    sound = nbad && !fresh && (cJSON_IsBool(f) ? cJSON_IsTrue(f) : volume + line == nbad);
    if (!nbad)
        o = (size_t)snprintf(t, sizeof t, "Ready: settings match.");
    else if (fresh)
        o = (size_t)snprintf(t, sizeof t, "Not set up for the Dreamcast yet: press Set it up.");
    else if (sound)
        o = (size_t)snprintf(t, sizeof t, "The %s on the adapter yet: press Send to the adapter.",
                             nbad > 1 ? "volume and line type aren't" : volume ? "volume isn't" : "line type isn't");
    else
        o = (size_t)snprintf(t, sizeof t, "%d of %d settings were changed since it was set up: press Set it up "
                             "to put them back.", nbad, total);
    {                                   /* which ones: hold the mouse over the text */
        char tip[600] = "";
        size_t k = 0;
        const cJSON *b;
        cJSON_ArrayForEach(b, cJSON_GetObjectItem(r, "bad"))
            if (cJSON_IsString(b) && k + 60 < sizeof tip)
                k += (size_t)snprintf(tip + k, sizeof tip - k, "%s%.50s", k ? "\n" : "Not as they should be:\n", b->valuestring);
        IupSetStrAttribute(lbl_state, "TIP", *tip ? tip : NULL);
    }
    if (cJSON_IsNumber(f = cJSON_GetObjectItem(r, "uptime")) && o < sizeof t) {
        uptime(f->valuedouble, up, sizeof up);
        o += (size_t)snprintf(t + o, sizeof t - o, " On for %s.", up);
    }
    if (*jstr(r, "firmware") && o < sizeof t)
        o += (size_t)snprintf(t + o, sizeof t - o, " Firmware %s.", jstr(r, "firmware"));
    if (jbool(r, "factory_password") && o < sizeof t)
        snprintf(t + o, sizeof t - o, " Still the factory password: fine on a home network you trust.");
    state(t, !nbad ? C_OK : C_WARN);
}

/* ------------------------------------------------------------------ finding it */

static void search_send(void)
{
    char tag[24];
    cJSON *b = cJSON_CreateObject();
    if (*g_search_host)
        cJSON_AddStringToObject(b, "host", g_search_host);
    snprintf(tag, sizeof tag, "_ata_find:%d", g_run);
    g_again = 0;
    fetch("POST", "/api/ata/find", tag, b);
    cJSON_Delete(b);
}

static void search_stop(const char *text)
{
    g_searching = 0;
    g_run++;                            /* an answer still on its way is for the old search */
    if (text)
        state(text, -1);
    buttons();
}

static void search(const char *host)
{
    char t[200];
    copystr(g_search_host, sizeof g_search_host, host);
    g_waiting = 0;
    g_searching = 1;
    g_run++;
    g_search_start = time(NULL);
    if (*host)
        snprintf(t, sizeof t, "Asking %s...", host);
    else
        snprintf(t, sizeof t, "Looking on your home network (takes a few seconds)...");
    state(t, C_BUSY);
    buttons();
    search_send();
}

static int do_find(Ihandle *ih)
{
    (void)ih;
    if (g_searching)
        search_stop("Stopped. You can type its address and press Use.");
    else
        search("");
    return IUP_DEFAULT;
}

static int do_look(Ihandle *ih)
{
    char h[100];
    char *p = h;
    size_t l;
    (void)ih;
    copystr(h, sizeof h, IupGetAttribute(txt_host, "VALUE"));
    while (isspace((unsigned char)*p))
        p++;
    for (l = strlen(p); l && isspace((unsigned char)p[l - 1]); l--)
        p[l - 1] = 0;
    if (*p && !g_busy && !g_searching)
        search(p);
    return IUP_DEFAULT;
}

static int host_key(Ihandle *ih, int k)
{
    if (k != K_CR)
        return IUP_CONTINUE;
    do_look(ih);
    return IUP_IGNORE;
}

/* use adapter i of the last search */
static void use(int i)
{
    const cJSON *f = cJSON_GetArrayItem(g_found, i);
    cJSON *b;
    int ports = (int)jnum(f, "ports");
    char model[64];
    if (!f)
        return;
    copystr(model, sizeof model - 3, jstr(f, "model"));
    b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "ata_host", jstr(f, "host"));
    cJSON_AddStringToObject(b, "ata_model", model);
    cJSON_AddStringToObject(b, "ata_profile", jstr(f, "profile"));
    if (ports >= 1) {
        cJSON_AddNumberToObject(b, "ata_ports", ports);
        cJSON_AddNumberToObject(b, "ata_port", port_no() < ports ? port_no() : ports);
    } else {
        cJSON_AddNullToObject(b, "ata_ports");
    }
    cJSON_AddStringToObject(b, "modem", "ata");
    if (save(b)) {
        sync_settings();
        IupSetStrAttribute(txt_host, "VALUE", jstr(g_settings, "ata_host"));
        check(NULL);
    }
}

static int found_pick(Ihandle *ih, char *text, int item, int on)
{
    (void)ih;
    (void)text;
    if (!g_syncing && on && item >= 1)
        use(item - 1);
    return IUP_DEFAULT;
}

static void search_answer(const cJSON *d)
{
    const cJSON *f, *list = cJSON_GetObjectItem(d, "found"), *n0;
    int n = cJSON_GetArraySize(list), i, best = -1;
    long secs = (long)(time(NULL) - g_search_start);
    char t[600], nets[200] = "";
    size_t o = 0;
    if (!d || *jstr(d, "error")) {
        search_stop(NULL);
        state(d ? jstr(d, "error") : "DreamDial didn't answer.", C_ERR);
        return;
    }
    cJSON_ArrayForEach(n0, cJSON_GetObjectItem(d, "nets"))
        if (cJSON_IsString(n0) && o + 20 < sizeof nets) {
            size_t l = strlen(n0->valuestring);
            if (l > 2 && !strcmp(n0->valuestring + l - 2, ".0"))
                l -= 2;
            o += (size_t)snprintf(nets + o, sizeof nets - o, "%s%.*s.x", o ? ", " : "", (int)l, n0->valuestring);
        }
    if (!n && secs < 120) {             /* one that was just plugged in answers after a minute or two */
        snprintf(t, sizeof t, "%s yet, still looking (%ld s): one that was just plugged in takes a minute or two "
                 "to start.%s%s", *g_search_host ? "No answer" : "Not found", secs,
                 *nets && !*g_search_host ? " Looking on " : "", *g_search_host ? "" : nets);
        state(t, C_BUSY);
        g_again = 4;
        return;
    }
    search_stop(NULL);
    if (!n && !*g_search_host) {
        snprintf(t, sizeof t, "Found nothing%s%s. Is it plugged in? You can type its address and press Use. If it "
                 "starts differently, this PC is on another network.", *nets ? " on " : "", nets);
        state(t, C_ERR);
        return;
    }
    cJSON_Delete(g_found);
    if (n) {
        g_found = cJSON_Duplicate(list, 1);
    } else {                            /* a typed address that doesn't answer can still be used */
        cJSON *x = cJSON_CreateObject();
        if (IupAlarm("Phone adapter (ATA)", "Nothing answers like a phone adapter (ATA) at that address. Use it anyway? "
                     "You'd set it up by hand, with the Guide.", "Use it", "Cancel", NULL) != 1) {
            cJSON_Delete(x);
            g_found = NULL;
            state("No phone adapter (ATA) answered there.", C_ERR);
            return;
        }
        cJSON_AddStringToObject(x, "host", g_search_host);
        cJSON_AddStringToObject(x, "model", "Phone adapter");
        g_found = cJSON_CreateArray();
        cJSON_AddItemToArray(g_found, x);
    }
    n = cJSON_GetArraySize(g_found);
    g_syncing = 1;
    IupSetAttribute(lst_found, "REMOVEITEM", "ALL");
    i = 0;
    cJSON_ArrayForEach(f, g_found) {
        const char *mac = jstr(f, "mac");
        size_t l = strlen(mac);
        snprintf(t, sizeof t, "%s  %s%s%s%s", jstr(f, "host"), jstr(f, "model"),
                 *jstr(f, "profile") ? "" : " (by hand)", l > 5 ? ", sticker ends in " : "", l > 5 ? mac + l - 5 : "");
        IupSetStrAttributeId(lst_found, "", ++i, t);
        if (best < 0 && *jstr(f, "profile"))
            best = i - 1;               /* one DreamDial can set up goes first */
    }
    if (best < 0)
        best = 0;
    IupSetInt(lst_found, "VALUE", best + 1);
    g_syncing = 0;
    set_shown(lst_found, n > 1);
    if (n > 1)
        IupMessage("Phone adapter (ATA)", "Found more than one adapter. Pick yours in the list next to Adapter: "
                   "the end of its MAC address is on the sticker underneath.");
    use(best);
}

/* ------------------------------------------------------------------ changing it */

static void apply(const char *kind, int sound_only)
{
    if (g_running) {
        IupMessage("Phone adapter (ATA)", "Press Disconnect first. The adapter can't be changed while DreamDial is running.");
        return;
    }
    copystr(g_kind, sizeof g_kind, kind);
    g_sound_only = sound_only;
    g_waiting = 0;
    busy(1, "Looking at the adapter's settings first...");
    fetch("POST", "/api/ata/report", "_ata_pre", NULL);
}

/* its settings are known: ask, then change them */
static void apply_ask(const cJSON *r)
{
    char path[40], t[1500];
    int ok, ports = (int)jnum(r, "ports"), n;
    if (!r || *jstr(r, "error") || *jstr(r, "provider")) {
        show_report(r);
        IupMessage("Phone adapter (ATA)", IupGetAttribute(lbl_state, "TITLE"));
        return;
    }
    if (ports < 1)
        ports = (int)jnum(g_settings, "ata_ports") >= 1 ? (int)jnum(g_settings, "ata_ports") : 1;
    n = port_no() <= ports ? port_no() : 1;
    if (!strcmp(g_kind, "undo")) {
        ok = IupAlarm("Undo DreamDial's changes?", "All ports go back to the settings they had before "
                      "DreamDial. The adapter needs a restart.",
                      "Undo", "Cancel", NULL) == 1;
    } else if (g_sound_only) {
        snprintf(t, sizeof t, "Volume %d dB, line type %s. "
                 "The adapter needs a restart.", (int)jnum(g_settings, "ata_gain"),
                 jstr(g_settings, "ata_impedance"));
        ok = IupAlarm("Send to the adapter?", t, "Send", "Cancel", NULL) == 1;
    } else {
        Ihandle *txt = textbox(12), *list = IupList(NULL), *row, *d;
        char *g = guide(NULL, n), *all = NULL;
        size_t len = 0;
        int i;
        snprintf(t, sizeof t, "%sCalls from the Dreamcast's phone port come to this PC (%s); no phone company account "
                 "is needed. %s, as they break modem sounds. "
                 "Plain phone-quality sound only.\n\nFor the whole adapter: volume %d dB, line type %s.\n\nA copy of its "
                 "settings is saved on this PC first, so Undo can put them back.\n\nEVERY SETTING AND WHAT IT DOES\n\n",
                 untested(g_settings, "ata_profile", "ata_model")
                 ? "Not tried on a real one of this model yet; DreamDial reads everything back.\n\n" : "",
                 jstr(r, "me"), !strcmp(jstr(g_settings, "ata_profile"), "obi")
                 ? "Silence removal and fax mode go off" : "Echo cancelling, silence removal and fax detection go off",
                 (int)jnum(g_settings, "ata_gain"), jstr(g_settings, "ata_impedance"));
        add(&all, &len, t, g ? g : "", "");
        IupSetStrAttribute(txt, "VALUE", all ? all : t);
        free(all);
        free(g);
        IupSetAttribute(list, "DROPDOWN", "YES");
        for (i = 1; i <= ports; i++) {
            snprintf(t, sizeof t, "Phone %d", i);
            IupSetStrAttributeId(list, "", i, t);
        }
        IupSetInt(list, "VALUE", n);
        IupSetAttribute(list, "ACTIVE", ports > 1 ? "YES" : "NO");
        row = IupHbox(IupLabel("The Dreamcast is plugged into:"), list, NULL);
        IupSetAttribute(row, "ALIGNMENT", "ACENTER");
        d = modal("Set up the phone adapter (ATA) for the Dreamcast?", IupVbox(row, txt, NULL), "Set it up", "Cancel", NULL);
        ok = modal_run(d) == 1;
        n = IupGetInt(list, "VALUE");
        IupDestroy(d);
        if (ok && n != port_no()) {
            ok = save_number("ata_port", n);
            sync_settings();
        }
    }
    if (!ok) {
        show_report(r);
        return;
    }
    snprintf(path, sizeof path, "/api/ata/%s", g_kind);
    busy(1, "Sending the settings. This takes a minute or two. Keep the Dreamcast hung up.");
    fetch("POST", path, "_ata_apply", NULL);
}

static void applied(const cJSON *r)
{
    const cJSON *up = cJSON_GetObjectItem(r, "uptime_before");
    int nbad = cJSON_GetArraySize(cJSON_GetObjectItem(r, "bad"));
    char t[400];
    if (!r || *jstr(r, "error")) {
        state(r ? jstr(r, "error") : "DreamDial didn't answer.", C_ERR);
        IupMessage("Phone adapter (ATA)", r ? jstr(r, "error") : "DreamDial didn't answer.");
        return;
    }
    g_wait_auto = jbool(r, "restarting");
    g_wait_before = cJSON_IsNumber(up) ? up->valuedouble : -1;
    g_wait_gone = 0;
    g_waiting = 1;
    state(g_wait_auto ? "Settings sent. The adapter is restarting..."
                      : "Settings sent. Unplug the adapter's power for 5 seconds, then plug it back in.", C_BUSY);
    if (nbad) {
        snprintf(t, sizeof t, "%d of %d settings didn't stick on the adapter. Try again after it restarts.\n\n",
                 nbad, (int)jnum(r, "total"));
    } else {
        t[0] = 0;
    }
    if (!g_wait_auto) {
        size_t o = strlen(t);
        snprintf(t + o, sizeof t - o, "Restart the adapter: unplug its power for 5 seconds, "
                 "then plug it back in.");
    }
    if (*t)
        IupMessage("Phone adapter (ATA)", t);
}

static void uptime_answer(const cJSON *d)
{
    const cJSON *u = cJSON_GetObjectItem(d, "uptime");
    if (!g_waiting)
        return;
    if (!cJSON_IsNumber(u)) {
        if (d) {
            g_wait_gone = 1;
            state("The adapter is off or restarting...", C_BUSY);
        }
        return;
    }
    if (g_wait_before < 0)
        g_wait_before = u->valuedouble;
    if (g_wait_gone || u->valuedouble < g_wait_before)
        check(NULL);                    /* it's back */
    else
        g_wait_before = u->valuedouble;
}

void ata_tick(void)
{
    static int n;
    if (g_searching && g_again && !--g_again)
        search_send();
    if (g_waiting && ++n % 4 == 0)
        fetch("POST", "/api/ata/uptime", "_ata_uptime", NULL);
}

/* ------------------------------------------------------------------ controls */

static int do_setup(Ihandle *ih) { (void)ih; apply("setup", 0); return IUP_DEFAULT; }
static int do_undo(Ihandle *ih) { (void)ih; apply("undo", 0); return IUP_DEFAULT; }

static int do_sound(Ihandle *ih)
{
    cJSON *b = cJSON_CreateObject();
    int g = IupGetInt(lst_gain, "VALUE"), i = IupGetInt(lst_imp, "VALUE");
    (void)ih;
    cJSON_AddNumberToObject(b, "ata_gain", GAINS[g >= 1 && g <= NGAINS ? g - 1 : 2]);
    cJSON_AddStringToObject(b, "ata_impedance", IMPS[i >= 1 && i <= NIMPS ? i - 1 : 0]);
    if (!save(b))
        return IUP_DEFAULT;
    sync_settings();
    apply("setup", 1);
    return IUP_DEFAULT;
}

static int do_login(Ihandle *ih)
{
    cJSON *b = cJSON_CreateObject();
    const char *u = IupGetAttribute(txt_user, "VALUE"), *pw = IupGetAttribute(txt_pass, "VALUE");
    (void)ih;
    cJSON_AddStringToObject(b, "ata_user", u && *u ? u : "admin");
    if (pw && *pw)
        cJSON_AddStringToObject(b, "ata_pass", pw);
    if (!save(b))
        return IUP_DEFAULT;
    IupSetAttribute(txt_pass, "VALUE", "");
    sync_settings();
    if (!g_busy && !g_searching)
        check(NULL);
    return IUP_DEFAULT;
}

static int port_pick(Ihandle *ih, char *text, int item, int on)
{
    (void)ih;
    (void)text;
    if (g_syncing || !on || item < 1)
        return IUP_DEFAULT;
    save_number("ata_port", item);
    sync_settings();
    if (!g_busy && !g_searching)
        check(NULL);
    return IUP_DEFAULT;
}

static int speed_pick(Ihandle *ih, char *text, int item, int on)
{
    (void)ih;
    (void)text;
    if (g_syncing || !on || item < 1 || item > NSPEEDS)
        return IUP_DEFAULT;
    save_number("ata_down_max", SPEEDS[item - 1]);
    sync_settings();
    return IUP_DEFAULT;
}

static int level_pick(Ihandle *ih, char *text, int item, int on)
{
    (void)ih;
    (void)text;
    if (g_syncing || !on || item < 1 || item > NLEVELS)
        return IUP_DEFAULT;
    save_number("ata_level", LEVELS[item - 1]);
    sync_settings();
    return IUP_DEFAULT;
}

static int up_pick(Ihandle *ih, char *text, int item, int on)
{
    (void)ih;
    (void)text;
    if (g_syncing || !on || item < 1 || item > NUPS)
        return IUP_DEFAULT;
    save_number("ata_up_max", UPS[item - 1]);
    sync_settings();
    return IUP_DEFAULT;
}

static int do_web(Ihandle *ih)
{
    char url[160];
    (void)ih;
    snprintf(url, sizeof url, "http://%s/", jstr(g_settings, "ata_host"));
    IupHelp(url);
    return IUP_DEFAULT;
}

/* Windows' firewall: 1 = private networks only, 2 = not decided, 3 = blocked */
static void firewall(int s)
{
    static const char *TEXT[] = {
        "Windows Firewall only lets DreamDial in on private networks: calls may not come in.",
        "Windows Firewall may block calls from your phone adapter (ATA).",
        "Windows Firewall is blocking DreamDial: calls can't come in."};
    if (s >= 1 && s <= 3)
        IupSetAttribute(lbl_fw, "TITLE", TEXT[s - 1]);
    set_shown(row_fw, s >= 1 && s <= 3);
}

static int do_firewall(Ihandle *ih)
{
    cJSON *b = cJSON_CreateObject();
    (void)ih;
    cJSON_AddBoolToObject(b, "allow", 1);
    IupSetAttribute(btn_fw, "ACTIVE", "NO");
    IupSetAttribute(lbl_fw, "TITLE", "Waiting for Windows... answer Yes if it asks.");
    fetch("POST", "/api/firewall", "_firewall_set", b);
    cJSON_Delete(b);
    return IUP_DEFAULT;
}

int ata_message(const char *type, const cJSON *m)
{
    const cJSON *d = cJSON_GetObjectItem(m, "data");
    if (!strncmp(type, "_ata_find:", 10)) {
        if (g_searching && atoi(type + 10) == g_run)
            search_answer(d);
    } else if (!strcmp(type, "_ata_report")) {
        busy(0, NULL);
        cJSON_Delete(g_report);
        g_report = d ? cJSON_Duplicate(d, 1) : NULL;
        show_report(g_report);
    } else if (!strcmp(type, "_ata_pre")) {
        busy(0, NULL);
        apply_ask(d);
    } else if (!strcmp(type, "_ata_apply")) {
        busy(0, NULL);
        applied(d);
    } else if (!strcmp(type, "_ata_uptime")) {
        uptime_answer(d);
    } else if (!strcmp(type, "_firewall")) {
        firewall((int)jnum(d, "state"));
    } else if (!strcmp(type, "_firewall_set")) {
        IupSetAttribute(btn_fw, "ACTIVE", "YES");
        if (!jbool(d, "allowed"))
            IupMessage("Windows Firewall", "Windows didn't change anything: its question was refused, or this "
                       "account isn't allowed to.");
        fetch("POST", "/api/firewall", "_firewall", NULL);
    } else {
        return 0;
    }
    return 1;
}

Ihandle *build_ata_tab(void)
{
    Ihandle *addr, *which, *acts, *top, *g2, *g3, *mid;

    lbl_fw = IupLabel("");
    IupSetAttribute(lbl_fw, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_fw, "ELLIPSIS", "YES");
    IupSetAttribute(lbl_fw, "FONTSTYLE", "Bold");
    btn_fw = button("Allow DreamDial...", (Icallback)do_firewall);
    row_fw = IupHbox(lbl_fw, btn_fw, NULL);
    IupSetAttribute(row_fw, "ALIGNMENT", "ACENTER");
    set_shown(row_fw, 0);

    txt_host = IupText(NULL);
    IupSetAttribute(txt_host, "EXPAND", "HORIZONTAL");
    IupSetAttribute(txt_host, "VISIBLECOLUMNS", "10");
    IupSetAttribute(txt_host, "CUEBANNER", "e.g. 192.168.1.20");
    IupSetCallback(txt_host, "K_ANY", (Icallback)host_key);
    btn_look = button("Use", (Icallback)do_look);
    IupSetAttribute(btn_look, "TIP", "Use the adapter at the address you typed.");
    btn_find = button("Find my adapter", (Icallback)do_find);
    IupSetStrf(btn_find, "RASTERSIZE", "%dx", dp(120));
    IupSetAttribute(btn_find, "TIP", "Look for phone adapters (ATAs) on your home network.");
    addr = IupHbox(btn_find, IupLabel("or its address:"), txt_host, btn_look, NULL);
    IupSetAttribute(addr, "NGAP", "6");
    IupSetAttribute(addr, "ALIGNMENT", "ACENTER");

    lbl_model = IupLabel("-");
    IupSetAttribute(lbl_model, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_model, "ELLIPSIS", "YES");
    IupSetAttribute(lbl_model, "FONTSTYLE", "Bold");
    lst_found = IupList(NULL);
    IupSetAttribute(lst_found, "DROPDOWN", "YES");
    IupSetAttribute(lst_found, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lst_found, "VISIBLECOLUMNS", "8");
    IupSetCallback(lst_found, "ACTION", (Icallback)found_pick);
    set_shown(lst_found, 0);
    btn_web = button("Open its web page", (Icallback)do_web);
    which = IupHbox(IupLabel("Adapter:"), lbl_model, lst_found, btn_web, NULL);
    IupSetAttribute(which, "NGAP", "6");
    IupSetAttribute(which, "ALIGNMENT", "ACENTER");

    lbl_state = note("", 2);
    btn_setup = button("Set it up...", (Icallback)do_setup);
    btn_check = button("Check", (Icallback)check);
    btn_undo = button("Undo...", (Icallback)do_undo);
    IupSetAttribute(btn_undo, "TIP", "Put the adapter back the way it was before DreamDial set it up.");
    acts = IupHbox(btn_setup, btn_check, btn_undo, IupFill(), button("Guide...", (Icallback)help), NULL);
    IupSetAttribute(IupGetChild(acts, 4), "TIP", "How to plug it in, and every setting with what it does.");
    IupSetAttribute(acts, "NGAP", "4");
    top = IupVbox(addr, which, lbl_state, acts, NULL);
    IupSetAttribute(top, "NMARGIN", "6x3");
    IupSetAttribute(top, "NGAP", "5");

    txt_user = IupText(NULL);
    IupSetAttribute(txt_user, "EXPAND", "HORIZONTAL");
    IupSetAttribute(txt_user, "VISIBLECOLUMNS", "6");
    txt_pass = IupText(NULL);
    IupSetAttribute(txt_pass, "PASSWORD", "YES");
    IupSetAttribute(txt_pass, "EXPAND", "HORIZONTAL");
    IupSetAttribute(txt_pass, "VISIBLECOLUMNS", "6");
    IupSetAttribute(txt_pass, "TIP", "Often on a sticker underneath. Only used to change the adapter's settings; "
                                     "saved on this PC.");
    lst_port = droplist(NULL, 0, (Icallback)port_pick);
    IupSetAttribute(lst_port, "TIP", "The phone port the Dreamcast is plugged into.");
    g2 = grid2(IupGridBox(IupLabel("User:"), txt_user, IupLabel("Password:"), txt_pass,
                          IupFill(), button("Save login", (Icallback)do_login),
                          IupLabel("Dreamcast on:"), lst_port, NULL));
    lst_gain = droplist(GAIN_NAMES, NGAINS, NULL);
    lst_imp = droplist(IMP_NAMES, NIMPS, NULL);
    IupSetAttribute(lst_imp, "TIP", "600 ohm suits North America; Europe uses 270 + 750 ohm parallel 150 nF.");
    btn_sound = button("Send to the adapter...", (Icallback)do_sound);
    IupSetAttribute(btn_sound, "TIP", "Every phone port on this adapter shares them.");
    lst_speed = droplist(SPEED_NAMES, NSPEEDS, (Icallback)speed_pick);
    IupSetAttribute(lst_speed, "VISIBLECOLUMNS", NULL);     /* room for the longest: it's the usual choice */
    IupSetAttribute(lst_speed, "TIP", "V.34 is the most stable. V.90 downloads faster but can retrain more: if it does, try a "
                                      "lower speed or another line type. Applies after Disconnect, then Start.");
    lst_up = droplist(UP_NAMES, NUPS, (Icallback)up_pick);
    IupSetAttribute(lst_up, "TIP", "Only for V.90 calls. 26.4k held up better than 28.8k in our tests. Applies after Disconnect, then Start.");
    lst_level = droplist(LEVEL_NAMES, NLEVELS, (Icallback)level_pick);
    IupSetAttribute(lst_level, "TIP", "Only for V.90 calls. A loud signal gets distorted in the adapter and makes calls retrain. A "
                                      "quieter one is steadier but can connect a bit slower. Applies after Disconnect, then Start.");
    g3 = grid2(IupGridBox(IupLabel("Volume:"), lst_gain, IupLabel("Line type:"), lst_imp,
                          IupFill(), btn_sound, IupLabel("Top download:"), lst_speed,
                          IupLabel("Top upload:"), lst_up, IupLabel("Signal level:"), lst_level, NULL));
    mid = IupHbox(frame("Login and port", g2), frame("Sound and speed", g3), NULL);
    IupSetAttribute(mid, "NGAP", "8");
    IupSetAttribute(mid, "EXPANDCHILDREN", "YES");
    return page(IupVbox(row_fw, frame("Phone adapter (ATA, experimental)", top), mid, NULL));
}
