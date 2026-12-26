/* SPDX-License-Identifier: MPL-2.0 */
/* settings_tab.c - Settings: General, Online profile, Phone adapter, Advanced, About */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "legacy.h"

typedef struct { const char *key, *label, *tip, *needs; } Toggle;

static const Toggle SOUND[] = {
    {"handshake_sound", "Hear modem sounds",
     "Play the modem sounds through the PC speakers. For a hardware modem, also turn on its sounds under Modem.", NULL},
    {"listen_always", "Keep listening during the call",
     "Keep the modem sound on for the whole call.", "handshake_sound"},
    {"hear_retrains", "Hear retrains",
     "Play the modem sound when the line retrains during a call (softmodem or ATA only).", "handshake_sound"},
}, HWSOUND[] = {
    {"hw_modem_sound", "Hardware modem sounds (experimental)",
     "The sound quality is poor. Doesn't work with every modem.", NULL},
}, DCNET[] = {
    {"dcnet", "Play on DCNet",
     "For games on DCNet, such as Marvel vs. Capcom 2 and Power Stone 2. Turn it off for other games. "
     "The Dreamcast's internet password must be: password. Applies the next time you press Start.", NULL},
}, CONNECTION[] = {
    {"fixes", "DreamPi game fixes",
     "Fixes for GameSpy games, NBA 2K2 and Planet Ring, and redirects to replacement servers. Leave "
     "on for the Dreamcast.", NULL},
    {"download_shaper", "Download shaper (experimental)", "Prioritizes small packets, such as game data, "
     "over large downloads to reduce lag.", NULL},
    {"port_forwarding", "Port forwarding (UPnP)",
     "For peer-to-peer games. Uses UPnP if your router supports it.", NULL},
    {"pap", "Ask for a login (PAP)", "Try this if a game fails while logging in.", NULL},
    {"data_only", "Data-only answer (blind dial)",
     "Answers without a dial tone. The Dreamcast must be set to blind dial. Some games, such as Quake "
     "III Arena, don't support it. Used automatically for modems without voice mode.", NULL},
}, DIAGNOSIS[] = {
    {"record_calls", "Record calls",
     "Save the line audio (last 30 minutes) and log of each call in the logs folder for up to 30 days, "
     "for troubleshooting (softmodem or ATA only). When off, no audio is kept.", NULL},
    {"verbose", "Verbose log",
     "Show modem commands and debug details in the log.", NULL},
    {"ata_step_retrain", "Retrain when the speed drops (test)",
     "Phone adapter (ATA): retrain the line when the speed drops during a call. Interrupts the connection "
     "for about 14 seconds. For testing only.", NULL},
}, UPDATE[] = {
    {"update_check", "Check for updates at start",
     "Check GitHub for a new version at start. Nothing is installed automatically.", NULL},
};
#define COUNT(a) ((int)(sizeof(a) / sizeof(a)[0]))

#ifdef _WIN32       /* the Apple modem as a softmodem is Linux only */
#  define NMODEMS 3
static const char *MODEMS[NMODEMS] = {"auto", "ata", "at"};
static const char *MODEM_NAMES[NMODEMS] = {"Auto-detect", "Phone adapter (ATA, softmodem)", "Hardware modem (like DreamPi)"};
#else
#  define NMODEMS 4
static const char *MODEMS[NMODEMS] = {"auto", "ata", "softv90", "at"};
static const char *MODEM_NAMES[NMODEMS] = {"Auto-detect", "Phone adapter (ATA, softmodem)", "Apple USB Modem (softmodem)",
                                           "Hardware modem (like DreamPi)"};
#endif
#define NTONES 5
static const char *TONES[NTONES] = {"north-america", "uk", "europe", "france", "japan"};
static const char *TONE_NAMES[NTONES] = {"North America", "United Kingdom", "Europe", "France", "Japan"};
#define NVOLUMES 3
static const char *VOLUMES[NVOLUMES] = {"low", "medium", "high"};
static const char *VOLUME_NAMES[NVOLUMES] = {"Low", "Medium", "High"};
#define NLAYOUTS 3
static const char *LAYOUTS[NLAYOUTS] = {"list", "under", "grouped"};
static const char *LAYOUT_NAMES[NLAYOUTS] = {"List", "Tech underneath", "Grouped by call"};

static Ihandle *g_toggles[COUNT(SOUND) + COUNT(HWSOUND) + COUNT(DCNET) + COUNT(CONNECTION) + COUNT(DIAGNOSIS) + COUNT(UPDATE)];
static const Toggle *g_tinfo[COUNT(g_toggles)];
static int g_ntoggles;
static Ihandle *lst_modem, *lst_tone, *lst_volume, *lst_style, *lst_layout, *lst_iface, *txt_device, *lbl_modems, *txt_name,
               *txt_email, *lbl_profile, *lbl_id, *lbl_idname, *btn_show, *btn_restore, *btn_logs, *btn_conf, *tg_dcnow, *g_tabs;
static int g_id_shown;
static Ihandle *lbl_apple;               /* the inducer note, shown with the Apple USB Modem */
static int g_apple_found;                /* Detect saw one */
static char g_named[96];                /* the ID whose name was asked for */

/* ------------------------------------------------------------------ general and advanced */

static int toggled(Ihandle *ih, int on)
{
    if (!g_syncing) {
        save_setting(IupGetAttribute(ih, "SKEY"), cJSON_CreateBool(on));
        sync_settings();
    }
    return IUP_DEFAULT;
}

static Ihandle *toggles(const Toggle *t, int n)
{
    Ihandle *box = IupVbox(NULL);
    int i;
    for (i = 0; i < n; i++) {
        Ihandle *tg = IupToggle(t[i].label, NULL);
        IupSetStrAttribute(tg, "SKEY", t[i].key);
        IupSetStrAttribute(tg, "TIP", t[i].tip);
        IupSetAttribute(tg, "EXPAND", "HORIZONTAL");
        IupSetCallback(tg, "ACTION", (Icallback)toggled);
        g_toggles[g_ntoggles] = tg;
        g_tinfo[g_ntoggles++] = &t[i];
        IupAppend(box, tg);
    }
    IupSetAttribute(box, "NMARGIN", "6x3");
    IupSetAttribute(box, "NGAP", "4");
    return box;
}

/* a dropdown whose choices are a setting's values */
static int picked(Ihandle *ih, char *text, int item, int on)
{
    const char *key = IupGetAttribute(ih, "SKEY"), *const *values = (const char *const *)IupGetAttribute(ih, "VALUES");
    (void)text;
    if (g_syncing || !on || item < 1)
        return IUP_DEFAULT;
    save_setting(key, cJSON_CreateString(values[item - 1]));
    sync_settings();
    if (!strcmp(key, "log_layout"))
        refill_log();
    return IUP_DEFAULT;
}

static Ihandle *choice(const char *key, const char *const *values, const char *const *names, int n)
{
    Ihandle *l = droplist(names, n, (Icallback)picked);
    IupSetStrAttribute(l, "SKEY", key);
    IupSetAttribute(l, "VALUES", (const char *)values);
    IupSetInt(l, "NVALUES", n);
    return l;
}

static void show_choice(Ihandle *l)
{
    const char *const *values = (const char *const *)IupGetAttribute(l, "VALUES");
    const char *v = jstr(g_settings, IupGetAttribute(l, "SKEY"));
    int i, n = IupGetInt(l, "NVALUES");
    IupSetInt(l, "VALUE", 1);
    for (i = 0; i < n; i++)
        if (!strcmp(values[i], v))
            IupSetInt(l, "VALUE", i + 1);
}

static int iface_pick(Ihandle *ih, char *text, int item, int on)
{
    (void)text;
    if (!g_syncing && on && item == 2 && switch_modern(ih) == IUP_CLOSE)
        IupExitLoop();
    IupSetInt(lst_iface, "VALUE", 1);
    return IUP_DEFAULT;
}

static int device_done(Ihandle *ih)
{
    if (!g_syncing && strcmp(IupGetAttribute(ih, "VALUE"), jstr(g_settings, "device")))
        save_setting("device", cJSON_CreateString(IupGetAttribute(ih, "VALUE")));
    return IUP_DEFAULT;
}

static int do_detect(Ihandle *ih)
{
    (void)ih;
    IupSetAttribute(lbl_modems, "TITLE", "Looking...");
    fetch("GET", "/api/modems", "_modems", NULL);
    return IUP_DEFAULT;
}

static void apple_note(void)
{
    const char *modem = jstr(g_settings, "modem");
    int on = !strcmp(modem, "softv90") ||
             (!strcmp(modem, "auto") && !*jstr(g_settings, "device") && g_apple_found);
#ifdef _WIN32
    on = 0;
#endif
    IupSetAttribute(lbl_apple, "FLOATING", on ? "NO" : "IGNORE");
    IupSetAttribute(lbl_apple, "VISIBLE", on ? "YES" : "NO");
    IupRefresh(lbl_apple);
}

/* Windows: a modem its own driver does the work for; each driver behaves differently */
static int driver_softmodem(const cJSON *m)
{
#ifdef _WIN32
    return *jstr(m, "port") && (!strcmp(jstr(m, "bus"), "PCI") || !strcmp(jstr(m, "id"), "05AC:1401"));
#else
    (void)m;
    return 0;
#endif
}

static void show_modems(const cJSON *d)
{
    const cJSON *m;
    char t[300] = "";
    size_t o = 0;
    cJSON_ArrayForEach(m, cJSON_GetObjectItem(d, "modems"))
        if (o < sizeof t)
            o += (size_t)snprintf(t + o, sizeof t - o, "%s%s%s%s%s%s", o ? "\n" : "Found: ", jstr(m, "name"),
                                  driver_softmodem(m) ? " (softmodem, experimental)" : "",
                                  *jstr(m, "port") ? " on " : "", jstr(m, "port"),
                                  cJSON_IsFalse(cJSON_GetObjectItem(m, "driver")) ? " (no driver)" : "");
    IupSetStrAttribute(lbl_modems, "TITLE", !d ? "DreamDial didn't answer." : *t ? t : "No modem plugged into this PC.");
    g_apple_found = 0;
    cJSON_ArrayForEach(m, cJSON_GetObjectItem(d, "modems"))
        if (!strcmp(jstr(m, "id"), "05AC:1401") && !*jstr(m, "port"))
            g_apple_found = 1;
    apple_note();
}

static Ihandle *columns(Ihandle *a, Ihandle *b)
{
    Ihandle *h = IupHbox(a, b, NULL);
    IupSetAttribute(a, "NGAP", "6");
    IupSetAttribute(b, "NGAP", "6");
    IupSetAttribute(a, "EXPANDCHILDREN", "YES");
    IupSetAttribute(b, "EXPANDCHILDREN", "YES");
    IupSetAttribute(h, "NGAP", "8");
    IupSetAttribute(h, "HOMOGENEOUS", "YES");
    return h;
}

static Ihandle *general_page(void)
{
    static const char *STYLES[] = {"flat", "real"}, *STYLE_NAMES[] = {"2D", "Real"};
    static const char *IFACES[] = {"Lite (this window)", "Modern"};
    Ihandle *look, *modem, *row;
    lst_iface = droplist(IFACES, 2, (Icallback)iface_pick);
    IupSetAttribute(lst_iface, "VALUE", "1");
    IupSetAttribute(lst_iface, "TIP", "Modern opens the full app instead of this window. A call in progress keeps going.");
    lst_style = choice("vmu_style", STYLES, STYLE_NAMES, 2);
    IupSetAttribute(lst_style, "TIP", "In VMU Cloud here and on the Dreamcast's page. 2D loads faster over dial-up.");
    look = grid2(IupGridBox(IupLabel("Interface:"), lst_iface, IupLabel("VMU style:"), lst_style, NULL));

    lst_modem = choice("modem", MODEMS, MODEM_NAMES, NMODEMS);
    IupSetAttribute(lst_modem, "TIP", "Auto-detect picks the best modem found on this PC. Hardware modem = any modem like "
                                      "DreamPi uses (up to 33.6k). "
#ifdef _WIN32
                                      "Softmodems with a Windows driver are experimental. "
#endif
                                      "Phone adapter (ATA): see its tab.");
    row = IupHbox(lst_modem, button("Detect", (Icallback)do_detect), NULL);
    IupSetAttribute(row, "NGAP", "4");
    IupSetAttribute(row, "ALIGNMENT", "ACENTER");
    txt_device = IupText(NULL);
    IupSetAttribute(txt_device, "EXPAND", "HORIZONTAL");
#ifdef _WIN32
    IupSetAttribute(txt_device, "CUEBANNER", "Automatic (e.g. COM5)");
#else
    IupSetAttribute(txt_device, "CUEBANNER", "Automatic (e.g. /dev/ttyACM0)");
#endif
    IupSetAttribute(txt_device, "TIP", "Leave empty to detect automatically. Enter a port (e.g. COM5 or "
                                       "/dev/ttyS0) only if your modem isn't found.");
    IupSetCallback(txt_device, "KILLFOCUS_CB", (Icallback)device_done);
    lst_tone = choice("dial_tone", TONES, TONE_NAMES, NTONES);
    IupSetAttribute(lst_tone, "TIP", "Pick the dial tone of the Dreamcast's region if it won't dial.");
    lst_volume = choice("modem_volume", VOLUMES, VOLUME_NAMES, NVOLUMES);
    IupSetAttribute(lst_volume, "TIP", "For hardware modem sounds. For the softmodem and the ATA, use the PC's volume.");
    lbl_modems = note("Detect lists the modems plugged into this PC.", 2);
    lbl_apple = note("The Apple USB Modem needs an inducer of about 22-23 V. 9 V isn't enough.", 2);
    IupSetAttribute(lbl_apple, "FLOATING", "IGNORE");
    IupSetAttribute(lbl_apple, "VISIBLE", "NO");
    modem = IupVbox(row, lbl_modems, lbl_apple, grid2(IupGridBox(IupLabel("Port:"), txt_device, IupLabel("Dial tone:"), lst_tone,
                                                                  IupLabel("Modem volume:"), lst_volume, NULL)),
                    toggles(HWSOUND, COUNT(HWSOUND)), NULL);
    IupSetAttribute(IupGetChild(modem, 3), "NMARGIN", "0x0");
    IupSetAttribute(modem, "NMARGIN", "6x3");
    IupSetAttribute(modem, "NGAP", "5");
    return page(IupVbox(columns(IupVbox(frame("Look", look), frame("Sound", toggles(SOUND, COUNT(SOUND))),
                                        frame("DCNet", toggles(DCNET, COUNT(DCNET))), NULL),
                                IupVbox(frame("Modem", modem), NULL)),
                        IupLabel("Modem changes, and sound changes for hardware modems, apply the next time you press Start."), NULL));
}

static Ihandle *advanced_page(void)
{
    Ihandle *diag;
    lst_layout = choice("log_layout", LAYOUTS, LAYOUT_NAMES, NLAYOUTS);
    IupSetAttribute(lst_layout, "TIP", "List: one line each. Tech underneath: technical lines indented under the line they "
                                       "belong to. Grouped by call: each call in its own section, with a summary.");
    diag = toggles(DIAGNOSIS, COUNT(DIAGNOSIS));
    IupAppend(diag, IupHbox(IupLabel("Log layout:"), lst_layout, NULL));
    IupSetAttribute(IupGetChild(diag, COUNT(DIAGNOSIS)), "ALIGNMENT", "ACENTER");
    IupSetAttribute(IupGetChild(diag, COUNT(DIAGNOSIS)), "NGAP", "8");
    return page(IupVbox(IupLabel("The defaults suit almost everyone. Change these only to troubleshoot a game or a modem."),
                        columns(IupVbox(frame("Connection", toggles(CONNECTION, COUNT(CONNECTION))), NULL),
                                IupVbox(frame("Diagnosis", diag), NULL)), NULL));
}

/* ------------------------------------------------------------------ online profile */

static void show_id(void)
{
    char t[120];
    snprintf(t, sizeof t, g_id_shown ? "%s" : "%.6s............", g_id);
    IupSetStrAttribute(lbl_id, "TITLE", t);
    IupSetAttribute(btn_show, "TITLE", g_id_shown ? "Hide" : "Show");
    set_shown(btn_restore, !g_own_id);
    if (*g_id && strcmp(g_named, g_id)) {
        copystr(g_named, sizeof g_named, g_id);
        fetch("POST", "/api/dcnow/profile", "_idname", NULL);
    }
}

static void show_name(const cJSON *r)
{
    char t[200];
    const char *u = jstr(r, "username");
    if (cJSON_IsObject(cJSON_GetObjectItem(r, "settings"))) {   /* the name was only on Dreamcast Now: saved here too */
        cJSON *copy = cJSON_Duplicate(r, 1);
        take_settings(copy);
        cJSON_Delete(copy);
        sync_settings();
    }
    if (!r || *jstr(r, "error"))
        snprintf(t, sizeof t, "%s; couldn't check its name", g_own_id ? "This PC's own ID" : "Imported ID");
    else
        snprintf(t, sizeof t, "%s; name: %s", g_own_id ? "This PC's own ID" : "Imported ID",
                 !*u || !strncmp(u, "Unnamed_", 8) ? "none saved yet" : u);
    IupSetStrAttribute(lbl_idname, "TITLE", t);
}

static int do_show(Ihandle *ih) { (void)ih; g_id_shown = !g_id_shown; show_id(); return IUP_DEFAULT; }

static int do_copy(Ihandle *ih)
{
    Ihandle *c = IupClipboard();
    (void)ih;
    IupSetStrAttribute(c, "TEXT", g_id);
    IupDestroy(c);
    IupSetAttribute(lbl_idname, "TITLE", "Copied. Keep it private: anyone with it can rename you.");
    return IUP_DEFAULT;
}

static void set_id(cJSON *b)
{
    IupSetAttribute(lbl_idname, "TITLE", "Looking...");
    fetch("POST", "/api/dcnow/id", "_newid", b);
    cJSON_Delete(b);
}

static int do_change(Ihandle *ih)
{
    Ihandle *txt = IupText(NULL), *d;
    cJSON *b;
    char v[200];
    int go;
    (void)ih;
    IupSetAttribute(txt, "EXPAND", "HORIZONTAL");
    IupSetAttribute(txt, "CUEBANNER", "e.g. 192.168.1.50 or a copied ID");
    d = modal("Use another ID", IupVbox(note("Have a DreamPi? Find my DreamPi looks for it on your network and uses its ID, "
                                             "so you're the same player on both. Or type its address, or paste an ID "
                                             "copied from another PC.", 4), txt, NULL),
              "Find my DreamPi", "Use what I typed", "Cancel");
    go = modal_run(d);
    copystr(v, sizeof v, IupGetAttribute(txt, "VALUE"));
    IupDestroy(d);
    if (go != 1 && (go != 2 || !*v))
        return IUP_DEFAULT;
    b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "from", go == 1 ? "" : v);
    set_id(b);
    return IUP_DEFAULT;
}

static int do_restore(Ihandle *ih)
{
    cJSON *b;
    (void)ih;
    if (IupAlarm("Restore this PC's ID?", "Dreamcast Now goes back to this PC's own ID and name. Copy the ID you use now "
                 "first if you want it back later.", "Restore", "Cancel", NULL) != 1)
        return IUP_DEFAULT;
    b = cJSON_CreateObject();
    cJSON_AddBoolToObject(b, "reset", 1);
    set_id(b);
    return IUP_DEFAULT;
}

static void new_id(const cJSON *r)
{
    if (!r || *jstr(r, "error")) {
        IupMessage("Dreamcast Now ID", r ? jstr(r, "error") : "DreamDial didn't answer.");
        g_named[0] = 0;
        show_id();
        return;
    }
    copystr(g_id, sizeof g_id, jstr(r, "id"));
    copystr(g_named, sizeof g_named, g_id);
    g_own_id = jbool(r, "own_id");
    if (cJSON_IsObject(cJSON_GetObjectItem(r, "settings"))) {
        cJSON *copy = cJSON_Duplicate(r, 1);
        take_settings(copy);
        cJSON_Delete(copy);
    }
    sync_settings();
    show_name(cJSON_GetObjectItem(r, "profile"));
    IupMessage("Dreamcast Now ID", jbool(r, "running") ? "Done. It applies the next time you press Start." : "Done.");
}

static int do_save(Ihandle *ih)
{
    cJSON *b = cJSON_CreateObject();
    (void)ih;
    cJSON_AddStringToObject(b, "username", IupGetAttribute(txt_name, "VALUE"));
    cJSON_AddStringToObject(b, "email", IupGetAttribute(txt_email, "VALUE"));
    IupSetAttribute(lbl_profile, "TITLE", "Saving...");
    fetch("POST", "/api/profile", "_profile", b);
    cJSON_Delete(b);
    return IUP_DEFAULT;
}

static int do_gravatar(Ihandle *ih)
{
    cJSON *b = cJSON_CreateObject();
    (void)ih;
    cJSON_AddStringToObject(b, "email", IupGetAttribute(txt_email, "VALUE"));
    IupSetAttribute(lbl_profile, "TITLE", "Checking...");
    fetch("POST", "/api/gravatar", "_gravatar", b);
    cJSON_Delete(b);
    return IUP_DEFAULT;
}

static int do_picture(Ihandle *ih) { (void)ih; IupHelp("https://gravatar.com/profile/avatars"); return IUP_DEFAULT; }

static Ihandle *online_page(void)
{
    Ihandle *g, *a, *b, *row, *ids;
    tg_dcnow = IupToggle("Report to Dreamcast Now", NULL);
    IupSetAttribute(tg_dcnow, "SKEY", "dcnow");
    IupSetAttribute(tg_dcnow, "TIP", "Show up on dreamcast.online/now while you play.");
    IupSetCallback(tg_dcnow, "ACTION", (Icallback)toggled);
    txt_name = IupText(NULL);
    IupSetAttribute(txt_name, "EXPAND", "HORIZONTAL");
    IupSetAttribute(txt_name, "CUEBANNER", "Shown on Dreamcast Now");
    txt_email = IupText(NULL);
    IupSetAttribute(txt_email, "EXPAND", "HORIZONTAL");
    IupSetAttribute(txt_email, "TIP", "Gravatar email, for your picture (optional). Only a hash of it is sent.");
    g = grid2(IupGridBox(IupLabel("Username:"), txt_name, IupLabel("Gravatar email:"), txt_email, NULL));
    IupSetAttribute(g, "NMARGIN", "0x0");
    row = IupHbox(button("Save", (Icallback)do_save), button("Check picture", (Icallback)do_gravatar),
                  button("Change picture", (Icallback)do_picture), NULL);
    IupSetAttribute(row, "NGAP", "4");
    lbl_profile = note("The email is optional: it gives you a picture from gravatar.com.", 2);
    a = IupVbox(tg_dcnow, g, row, lbl_profile, NULL);
    IupSetAttribute(a, "NMARGIN", "6x3");
    IupSetAttribute(a, "NGAP", "6");
    lbl_id = IupLabel("");
    IupSetAttribute(lbl_id, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_id, "ELLIPSIS", "YES");
    IupSetAttribute(lbl_id, "FONTSTYLE", "Bold");
    btn_show = button("Show", (Icallback)do_show);
    btn_restore = button("Restore this PC's ID...", (Icallback)do_restore);
    set_shown(btn_restore, 0);
    ids = IupHbox(btn_show, button("Copy", (Icallback)do_copy), button("Change...", (Icallback)do_change), NULL);
    IupSetAttribute(ids, "NGAP", "4");
    lbl_idname = note("", 2);
    b = IupVbox(lbl_id, lbl_idname, ids, btn_restore,
                note("Moving to another PC? Copy it here, then press Change on that PC. Keep it private: anyone with it "
                     "can rename you.", 3), NULL);
    IupSetAttribute(b, "NMARGIN", "6x3");
    IupSetAttribute(b, "NGAP", "6");
    return page(IupVbox(columns(IupVbox(frame("Dreamcast Now", a), NULL), IupVbox(frame("Your ID", b), NULL)), NULL));
}

/* ------------------------------------------------------------------ about */

static int do_logs(Ihandle *ih)
{
    cJSON *b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "which", IupGetAttribute(ih, "WHICH"));
    fetch("POST", "/api/about/folder", "_folder", b);
    cJSON_Delete(b);
    return IUP_DEFAULT;
}

#define NFACTS 5
static const char *FACTS[NFACTS][2] = {{"Modem", "modem"}, {"System", "os"}, {"DreamPi", "dreampi"},
                                       {"Game list", "games"}, {"Server list", "servers"}};
static const char *CREDITS[][2] = {     /* what, who */
    {"DreamPi", "Kazade (Luke Benstead), MIT: where DreamDial grew from"},
    {"Game fixes", "after dcgamespy, dc2k2, dcvoip by Jonas Karlsson, MIT"},
    {"VMU page", "after dreamcast-cloud-vmu by Robert Dale Smith and dreamuploader by ticky, MIT"},
    {"2D VMUs", "drawn by DecyGenus"},
    {"Players, events", "Dreamcast Now, Dreamcast Live, Sylverant"},
    {"Built with", "lwIP (BSD), Mbed TLS (Apache 2.0), IUP, WinDrawLib, cJSON (MIT), stb_image"},
};
static Ihandle *lbl_fact[NFACTS], *lbl_version, *cv_logo, *btn_update, *lbl_update;
static int g_update_ready;              /* a newer version is out: the button opens its page */

static int logo_draw(Ihandle *ih, float px, float py)
{
    int w, h;
    (void)px;
    (void)py;
    IupDrawBegin(ih);
    IupDrawParentBackground(ih);
    IupDrawGetSize(ih, &w, &h);
    pic_draw(ih, "/logo", 0, 0, w, h);
    IupDrawEnd(ih);
    return IUP_DEFAULT;
}

/* u: the last look for a new version; NULL or null = none yet */
static void show_update(const cJSON *u)
{
    char t[400] = "", b[64] = "Check for updates";
    g_update_ready = u && jbool(u, "newer");
    if (u && !*jstr(u, "error"))
        welcome_update(g_update_ready ? jstr(u, "latest") : "");
    if (g_update_ready) {
        snprintf(b, sizeof b, "Get version %s", jstr(u, "latest"));
        copystr(t, sizeof t, *jstr(u, "note") ? jstr(u, "note") : "A new version is out.");
    } else if (u && *jstr(u, "error")) {
        snprintf(t, sizeof t, "Couldn't check: %s.", jstr(u, "error"));
    } else if (u && *jstr(u, "latest")) {
        copystr(t, sizeof t, "You have the newest version.");
    }
    IupSetStrAttribute(btn_update, "TITLE", b);
    IupSetAttribute(btn_update, "ACTIVE", "YES");
    IupSetStrAttribute(lbl_update, "TITLE", t);
    IupSetStrAttribute(lbl_update, "TIP", t);
    IupRefresh(btn_update);
}

static int do_update(Ihandle *ih)
{
    cJSON *b = cJSON_CreateObject();
    if (g_update_ready) {
        fetch("POST", "/api/update/open", "_updateopen", b);
    } else {
        IupSetAttribute(ih, "ACTIVE", "NO");
        IupSetAttribute(lbl_update, "TITLE", "Checking...");
        fetch("POST", "/api/update/check", "_update", b);
    }
    cJSON_Delete(b);
    return IUP_DEFAULT;
}

static void show_about(const cJSON *d)
{
    char t[80];
    int i;
    snprintf(t, sizeof t, "Version %s (%s)", jstr(d, "version"), jstr(d, "build"));
    IupSetStrAttribute(lbl_version, "TITLE", t);
    for (i = 0; i < NFACTS; i++) {
        IupSetStrAttribute(lbl_fact[i], "TITLE", jstr(d, FACTS[i][1]));
        IupSetStrAttribute(lbl_fact[i], "TIP", jstr(d, FACTS[i][1]));
    }
    IupSetStrAttribute(btn_logs, "TIP", jstr(d, "logs"));
    IupSetStrAttribute(btn_conf, "TIP", jstr(d, "config"));
    if (IupGetInt(btn_update, "ACTIVE"))        /* not while it is checking */
        show_update(cJSON_GetObjectItem(d, "update"));
    IupRefresh(lbl_version);
}

/* the icon, name and version on top; this PC; who made what */
static Ihandle *about_page(void)
{
    Ihandle *name = IupLabel("DreamDial"), *head, *text, *g = IupGridBox(NULL), *c = IupGridBox(NULL), *b, *up;
    size_t i;
    btn_logs = button("Open logs folder", (Icallback)do_logs);
    btn_conf = button("Open settings folder", (Icallback)do_logs);
    IupSetAttribute(btn_logs, "WHICH", "logs");
    IupSetAttribute(btn_conf, "WHICH", "config");
    cv_logo = IupCanvas(NULL);
    IupSetAttribute(cv_logo, "BORDER", "NO");
    IupSetAttribute(cv_logo, "EXPAND", "NO");
    IupSetAttribute(cv_logo, "CANFOCUS", "NO");
    IupSetStrf(cv_logo, "RASTERSIZE", "%dx%d", dp(64), dp(64));
    IupSetCallback(cv_logo, "ACTION", (Icallback)logo_draw);
    pics_canvas(cv_logo);
    IupSetAttribute(name, "FONTSTYLE", "Bold");
    IupSetAttribute(name, "FONTSIZE", "16");
    lbl_version = IupLabel("");
    text = IupVbox(name, lbl_version, IupLabel("Made by Xreel, with the SoftV90 modem. Free software (MPL 2.0)."), NULL);
    IupSetAttribute(text, "NGAP", "1");
    b = IupVbox(btn_logs, btn_conf, NULL);
    IupSetAttribute(b, "NGAP", "4");
    IupSetAttribute(b, "NORMALIZESIZE", "HORIZONTAL");
    head = IupHbox(cv_logo, text, IupFill(), b, NULL);
    IupSetAttribute(head, "ALIGNMENT", "ACENTER");
    IupSetAttribute(head, "NGAP", "12");
    for (i = 0; i < NFACTS; i++) {
        IupAppend(g, IupLabel(FACTS[i][0]));
        lbl_fact[i] = IupLabel("");
        IupSetAttribute(lbl_fact[i], "EXPAND", "HORIZONTAL");
        IupSetAttribute(lbl_fact[i], "ELLIPSIS", "YES");
        IupAppend(g, lbl_fact[i]);
    }
    for (i = 0; i < sizeof CREDITS / sizeof CREDITS[0]; i++) {
        Ihandle *who = IupLabel(CREDITS[i][1]);
        IupSetAttribute(who, "EXPAND", "HORIZONTAL");
        IupAppend(c, IupLabel(CREDITS[i][0]));
        IupAppend(c, who);
    }
    grid2(g);
    grid2(c);
    IupSetAttribute(g, "GAPLIN", "2");
    IupSetAttribute(c, "GAPLIN", "2");
    btn_update = button("Check for updates", (Icallback)do_update);
    lbl_update = IupLabel("");
    IupSetAttribute(lbl_update, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_update, "ELLIPSIS", "YES");
    up = IupHbox(btn_update, lbl_update, NULL);
    IupSetAttribute(up, "ALIGNMENT", "ACENTER");
    IupSetAttribute(up, "NGAP", "8");
    IupSetAttribute(up, "NMARGIN", "6x0");
    return page(IupVbox(head, frame("Updates", IupVbox(up, toggles(UPDATE, COUNT(UPDATE)), NULL)), frame("This PC", g), frame("Credits", c), NULL));
}

/* ------------------------------------------------------------------ the tab */

/* the saved text, unless the box holds something typed and not saved yet */
static void fill_text(Ihandle *txt, char *was, size_t cap, const char *now)
{
    const char *v = IupGetAttribute(txt, "VALUE");
    if (v && *v && strcmp(v, was) && strcmp(v, now))
        return;
    if (!v || strcmp(v, now))
        IupSetStrAttribute(txt, "VALUE", now);
    copystr(was, cap, now);
}

void settings_sync(void)
{
    static char name_was[300], email_was[300];
    const char *modem = jstr(g_settings, "modem");
    int i;
    for (i = 0; i < g_ntoggles; i++) {
        IupSetAttribute(g_toggles[i], "VALUE", jbool(g_settings, g_tinfo[i]->key) ? "ON" : "OFF");
        if (g_tinfo[i]->needs)
            IupSetAttribute(g_toggles[i], "ACTIVE", jbool(g_settings, g_tinfo[i]->needs) ? "YES" : "NO");
    }
    IupSetAttribute(tg_dcnow, "VALUE", jbool(g_settings, "dcnow") ? "ON" : "OFF");
    show_choice(lst_modem);
    show_choice(lst_tone);
    show_choice(lst_volume);
    IupSetAttribute(lst_volume, "ACTIVE", jbool(g_settings, "hw_modem_sound") ? "YES" : "NO");
    show_choice(lst_style);
    show_choice(lst_layout);
    apple_note();
    if (IupGetFocus() != txt_device)
        IupSetStrAttribute(txt_device, "VALUE", jstr(g_settings, "device"));
    /* the softmodem has no serial port; the phone adapter plays its own dial tone */
    IupSetAttribute(txt_device, "ACTIVE", strcmp(modem, "softv90") && strcmp(modem, "ata") ? "YES" : "NO");
    IupSetAttribute(lst_tone, "ACTIVE", strcmp(modem, "ata") ? "YES" : "NO");
    fill_text(txt_name, name_was, sizeof name_was, jstr(g_settings, "username"));
    fill_text(txt_email, email_was, sizeof email_was, jstr(g_settings, "email"));
    show_id();
    ata_sync();
}

int settings_message(const char *type, const cJSON *m)
{
    const cJSON *d = cJSON_GetObjectItem(m, "data");
    if (!strcmp(type, "_modems")) {
        show_modems(d);
    } else if (!strcmp(type, "_folder")) {
        if (d && !jbool(d, "ok"))       /* it couldn't be opened: say where it is */
            IupMessage("DreamDial", jstr(d, "dir"));
    } else if (!strcmp(type, "update")) {
        show_update(cJSON_GetObjectItem(m, "found"));
    } else if (!strcmp(type, "_update")) {
        cJSON *none = d ? NULL : cJSON_CreateObject();
        if (none)
            cJSON_AddStringToObject(none, "error", "DreamDial didn't answer");
        show_update(d ? d : none);
        cJSON_Delete(none);
    } else if (!strcmp(type, "_updateopen")) {
        if (d && !jbool(d, "ok"))       /* no browser: say where it is */
            IupMessage("DreamDial", jstr(d, "url"));
    } else if (!strcmp(type, "_about")) {
        show_about(d);
    } else if (!strcmp(type, "_idname")) {
        show_name(d);
    } else if (!strcmp(type, "_newid")) {
        new_id(d);
    } else if (!strcmp(type, "_gravatar")) {
        IupSetStrAttribute(lbl_profile, "TITLE", !d ? "DreamDial didn't answer." : *jstr(d, "error") ? jstr(d, "error")
                           : jbool(d, "registered") ? "This email's picture shows on Dreamcast Now."
                           : "No picture for this email yet: press Change picture to add one.");
    } else if (!strcmp(type, "_profile")) {
        char t[300];
        cJSON *s = api("POST", "/api/settings", NULL);      /* pick up the saved name */
        if (s)
            take_settings(s);
        cJSON_Delete(s);
        if (d && !*jstr(d, "error"))
            copystr(t, sizeof t, "Saved! Your name shows on Dreamcast Now.");
        else
            snprintf(t, sizeof t, "Couldn't save: %s", d ? jstr(d, "error") : "DreamDial didn't answer.");
        IupSetStrAttribute(lbl_profile, "TITLE", t);
        g_named[0] = 0;
        sync_settings();
        fetch("GET", "/api/players", "_players", NULL);
    } else {
        return ata_message(type, m);
    }
    return 1;
}

Ihandle *build_settings_tab(void)
{
    static const char *NAMES[] = {"General", "Online profile", "Phone adapter (ATA)", "Advanced", "About"};
    Ihandle *box;
    int i;
    g_tabs = IupTabs(general_page(), online_page(), build_ata_tab(), advanced_page(), about_page(), NULL);
    for (i = 0; i < 5; i++)
        IupSetAttributeId(g_tabs, "TABTITLE", i, NAMES[i]);
    IupSetHandle("settings_tabs", g_tabs);
    box = IupVbox(g_tabs, NULL);
    IupSetAttribute(box, "NMARGIN", "6x6");
    return box;
}
