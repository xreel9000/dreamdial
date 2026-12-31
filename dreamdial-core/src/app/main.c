/* SPDX-License-Identifier: MPL-2.0 */
/* main.c - dreamdial-core: DreamDial's engine, for a hardware (AT) modem, the Apple
 * USB Modem or a phone adapter (the last two answered by SoftV90).
 * Lets a Dreamcast get online through this PC: plays dial tone, answers,
 * runs PPP and shares the PC's internet connection, all in user space.
 *
 * With --gui it prints "@@key value" status lines for dreamdial-gui and
 * stops on a "stop" line or end of stdin. */
#define _POSIX_C_SOURCE 200809L

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <errno.h>
#include <grp.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "lwip/init.h"

#include "advice.h"
#include "daemon.h"
#include "softdaemon.h"
#include "../net/dcnat.h"
#include "../services/dcnow.h"
#include "../net/dnsq.h"
#include "../net/https.h"
#include "log.h"
#include "../modem/ata.h"
#include "../modem/callsound.h"
#include "../modem/modem.h"
#include "../platform/plat.h"
#include "../net/shaper.h"
#include "../net/saturn.h"
#include "../net/upnp.h"
#include "../services/vmu.h"
#include "../util/logs.h"
#include "../util/version.h"

#define VERSION DREAMDIAL_VERSION
#define MAX_REDIRECTS 512

static int g_gui, g_verbose;
static FILE *g_logf;   /* full debug log of this run (always DEBUG level) */

static void status(void *ctx, const char *key, const char *value)
{
    (void)ctx;
    if (!strcmp(key, "state") && value && !strcmp(value, "listening"))
        callsound_new_call();
    if (g_gui) {
        printf("@@%s %s\n", key, value ? value : "");
        fflush(stdout);
    }
}

static void log_sink(void *ctx, int level, const char *msg)
{
    static const char *const names[] = { "DEBUG", "TECH", "INFO", "WARNING", "ERROR" };
    char ts[16] = "";
    time_t t = time(NULL);
    struct tm tmv;
    const char *name = names[level < 0 ? 0 : level > 4 ? 4 : level];
    (void)ctx;
#ifdef _WIN32
    if (localtime_s(&tmv, &t) == 0)
#else
    if (localtime_r(&t, &tmv))
#endif
        strftime(ts, sizeof ts, "%H:%M:%S", &tmv);
    if (g_logf) {
        fprintf(g_logf, "%s %-7s %s\n", ts, name, msg);
        fflush(g_logf);
    }
    if (level == LOG_DEBUG && !g_verbose)
        return;
    printf("%s %-7s %s\n", ts, name, msg);
    fflush(stdout);
}

static void make_dir(const char *path)
{
#ifdef _WIN32
    _mkdir(path);
#else
    mkdir(path, 0700);
#endif
}

/* The logs folder: Linux ~/.local/state/dreamdial/logs ($XDG_STATE_HOME),
 * Windows %LOCALAPPDATA%\DreamDial\logs (XP has no LOCALAPPDATA: %APPDATA%,
 * then %TEMP%), made if missing. A folder per day in it: a log per run
 * (session-HH-MM-SS.log), applemodem.log and the recorded calls. Never a shared /tmp
 * name: the program runs as an ordinary user. */
static int default_logs_dir(char *out, size_t cap)
{
    char dir[400];
#ifdef _WIN32
    if (plat_user_dir(dir, sizeof dir) != 0) {
        const char *tmp = getenv("TEMP");
        if (!tmp)
            return -1;
        snprintf(dir, sizeof dir, "%s\\DreamDial", tmp);
    }
    make_dir(dir);
    snprintf(out, cap, "%s\\logs", dir);
#else
    const char *base;
    if ((base = getenv("XDG_STATE_HOME")) && base[0] == '/') {
        snprintf(dir, sizeof dir, "%s", base);
    } else if ((base = getenv("HOME")) && base[0] == '/') {
        snprintf(dir, sizeof dir, "%s/.local", base);
        make_dir(dir);
        snprintf(dir, sizeof dir, "%s/.local/state", base);
    } else {
        return -1;
    }
    make_dir(dir);
    snprintf(dir + strlen(dir), sizeof dir - strlen(dir), "/dreamdial");
    make_dir(dir);
    snprintf(out, cap, "%s/logs", dir);
#endif
    make_dir(out);
    return 0;
}

/* Default log file: a new logs/<today>/session-HH-MM-SS.log, after the
 * clean-up of old days (logs.h) */
static int default_log_path(char *out, size_t cap)
{
    char dir[440];
    time_t now = time(NULL);
    if (default_logs_dir(dir, sizeof dir) != 0)
        return -1;
    logs_prune(dir, now);
    return logs_session_path(dir, now, out, cap);
}

/* Appends: a --log-file given twice keeps both runs (a blank line between). */
static void open_log_file(const char *path)
{
    if (!(g_logf = fopen(path, "a")))
        fprintf(stderr, "Note: can't write the log file %s\n", path);
    else if (fseek(g_logf, 0, SEEK_END) == 0 && ftell(g_logf) > 0)
        fputs("\n", g_logf);
}

static void on_vmu_change(void *ctx, const char *what)
{
    (void)ctx;
    status(NULL, "vmu", what);
}

/* Same folder as the app's VMU tab (and the earlier Python app) on Linux
 * ($XDG_DATA_HOME or ~/.local/share/dreamdial/vmu), so saves are shared.
 * Windows: %LOCALAPPDATA%\DreamDial\vmu (XP: %APPDATA%). */
static int default_vmu_dir(char *out, size_t cap)
{
#ifdef _WIN32
    char dir[400];
    if (plat_user_dir(dir, sizeof dir) != 0)
        return -1;
    snprintf(out, cap, "%s\\vmu", dir);
#else
    const char *base;
    if ((base = getenv("XDG_DATA_HOME")) && base[0] == '/')
        snprintf(out, cap, "%s/dreamdial/vmu", base);
    else if ((base = getenv("HOME")) && base[0] == '/')
        snprintf(out, cap, "%s/.local/share/dreamdial/vmu", base);
    else
        return -1;
#endif
    return 0;
}

static void nat_log(void *ctx, int level, const char *msg)
{
    (void)ctx;
    dpc_log(level, "%s", msg);
}

static dcnow *g_dcnow;

static void on_dns(void *ctx, const char *name)
{
    /* a browser asks again for every image (DreamPi's DNS answers with TTL 0):
     * a name once in the main log, again after another name or a quiet minute */
    static char last[256];
    static uint64_t last_ms;
    uint64_t now = plat_now_ms();
    (void)ctx;
    if (strcmp(name, last) || now - last_ms > 60000)
        dpc_log(LOG_INFO, "Dreamcast looked up %s", name);
    else
        dpc_log(LOG_DEBUG, "Dreamcast looked up %s", name);
    snprintf(last, sizeof last, "%s", name);
    last_ms = now;
    status(NULL, "dns", name);
    if (g_dcnow)
        dcnow_saw_query(g_dcnow, name);
}

/* Dreamcast Now rides along in the call's event loop */
static void call_up(void *ctx)
{
    (void)ctx;
    if (g_dcnow)
        dcnow_online(g_dcnow);
}

static void call_down(void *ctx)
{
    (void)ctx;
    if (g_dcnow)
        dcnow_offline(g_dcnow);
}

static size_t call_task_fill(void *ctx, plat_pollent *e, size_t max, int *timeout_ms)
{
    (void)ctx;
    return dcnow_poll_fill(g_dcnow, e, max, timeout_ms);
}

static void call_task_done(void *ctx, const plat_pollent *e, size_t n)
{
    (void)ctx;
    dcnow_poll_done(g_dcnow, e, n);
}

static int parse_ip(const char *s, uint32_t *ip)
{
    unsigned a, b, c, d;
    char tail;
    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
        return -1;
    *ip = a << 24 | b << 16 | c << 8 | d;
    return 0;
}

#define REDIRECTS_MAX_BYTES (1024 * 1024)

/* Whole file into a malloc'd buffer (at most REDIRECTS_MAX_BYTES). */
static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    size_t n;
    if (!f)
        return NULL;
    if (!(buf = malloc(REDIRECTS_MAX_BYTES + 1))) {
        fclose(f);
        return NULL;
    }
    n = fread(buf, 1, REDIRECTS_MAX_BYTES, f);
    fclose(f);
    buf[n] = 0;
    *len = n;
    return buf;
}

/* Where the downloaded list is kept for when the server is down: next to the
 * VMU saves (Linux ~/.local/share/dreamdial/dcnat.txt, Windows
 * %LOCALAPPDATA%\DreamDial\dcnat.txt). */
static int cache_path(char *out, size_t cap, const char *name)
{
    char dir[400];
#ifdef _WIN32
    if (plat_user_dir(dir, sizeof dir) != 0)
        return -1;
    plat_mkdir(dir);
    snprintf(out, cap, "%s\\%s", dir, name);
#else
    const char *base;
    if ((base = getenv("XDG_DATA_HOME")) && base[0] == '/') {
        snprintf(dir, sizeof dir, "%s/dreamdial", base);
    } else if ((base = getenv("HOME")) && base[0] == '/') {
        snprintf(dir, sizeof dir, "%s/.local", base);
        plat_mkdir(dir);
        snprintf(dir, sizeof dir, "%s/.local/share", base);
        plat_mkdir(dir);
        snprintf(dir, sizeof dir, "%s/.local/share/dreamdial", base);
    } else {
        return -1;
    }
    plat_mkdir(dir);
    snprintf(out, cap, "%s/%s", dir, name);
#endif
    return 0;
}

/* Write via a temporary file so a crash never leaves half a list. */
static void save_cache(const char *path, const char *text, size_t n)
{
    char tmp[540];
    FILE *f;
    snprintf(tmp, sizeof tmp, "%s.new", path);
    if (!(f = fopen(tmp, "wb")))
        return;
    if (fwrite(text, 1, n, f) != n || fclose(f) != 0) {
        remove(tmp);
        return;
    }
#ifdef _WIN32
    remove(path);       /* Windows rename() won't replace a file */
#endif
    if (rename(tmp, path) != 0)
        remove(tmp);
}

/* DreamPi's redirect list: from --redirects FILE, else downloaded (5 s
 * limit), else the copy from the last good download, else the app's own list. */
static size_t load_redirects(const char *file, const char *shipped, int have_https, nat_redirect_t *out, size_t max)
{
    char cache[520], err[200];
    char *text = NULL;
    size_t len = 0, n = 0;
    int have_cache = cache_path(cache, sizeof cache, "dcnat.txt") == 0;

    if (file) {
        if (!(text = read_file(file, &len))) {
            dpc_log(LOG_WARN, "Can't read the redirect list %s", file);
            return 0;
        }
        n = dcnat_parse(text, len, out, max);
        free(text);
        dpc_log(LOG_INFO, "Loaded %u server redirects from %s", (unsigned)n, file);
        return n;
    }
    if (have_https) {
        https_opts o;
        int st;
        memset(&o, 0, sizeof o);
        o.url = DCNAT_URL;
        o.max_body = REDIRECTS_MAX_BYTES;
        o.timeout_ms = 5000;
        o.max_redirects = 3;
        st = https_fetch(&o, &text, &len, err, sizeof err);
        if (st == 200 && (n = dcnat_parse(text, len, out, max)) > 0) {
            if (have_cache)
                save_cache(cache, text, len);
            free(text);
            dpc_log(LOG_INFO, "Downloaded %u server redirects", (unsigned)n);
            return n;
        }
        if (st == 200)
            snprintf(err, sizeof err, "no usable lines in it");
        else if (st > 0)
            snprintf(err, sizeof err, "server said %d", st);
        free(text);
        text = NULL;
        dpc_log(LOG_INFO, "Could not download the server redirect list (%s)", err);
    }
    if (have_cache && (text = read_file(cache, &len))) {
        n = dcnat_parse(text, len, out, max);
        free(text);
        if (n)
            dpc_log(LOG_INFO, "Using the saved redirect list (%u redirects)", (unsigned)n);
    }
    if (!n && shipped && (text = read_file(shipped, &len))) {
        n = dcnat_parse(text, len, out, max);
        free(text);
        if (n)
            dpc_log(LOG_INFO, "Using the redirect list that came with DreamDial (%u redirects)", (unsigned)n);
    }
    if (!n) {
        dpc_log(LOG_INFO, "No server redirect list: games whose servers moved may not connect");
    }
    return n;
}

/* The Saturn game servers and the numbers that reach them: the list DreamPi
 * downloads too, else the copy from the last good download. */
#define SATURN_LIST_URL "https://raw.githubusercontent.com/eaudunord/Netlink/main/tunnel/netlink_config.ini"
static void load_saturn_servers(int have_https)
{
    static sat_server list[SAT_MAX_SERVERS];
    char cache[520], err[200] = "no HTTPS";
    char *text = NULL;
    size_t len = 0;
    int n = 0, have_cache = cache_path(cache, sizeof cache, "saturn-servers.ini") == 0;
    if (have_https) {
        https_opts o;
        memset(&o, 0, sizeof o);
        o.url = SATURN_LIST_URL;
        o.max_body = REDIRECTS_MAX_BYTES;
        o.timeout_ms = 5000;
        o.max_redirects = 3;
        if (https_fetch(&o, &text, &len, err, sizeof err) == 200 &&
            (n = saturn_parse_servers(text, len, list, SAT_MAX_SERVERS)) > 0 && have_cache)
            save_cache(cache, text, len);
        free(text);
        text = NULL;
    }
    if (!n && have_cache && (text = read_file(cache, &len))) {
        n = saturn_parse_servers(text, len, list, SAT_MAX_SERVERS);
        free(text);
    }
    if (n)
        dpc_log(LOG_DEBUG, "Saturn game servers: %d", n);
    else
        dpc_log(LOG_DEBUG, "No list of Saturn game servers (%s)", err);
    saturn_set_servers(list, n);
}

/* Inbound game ports (DreamPi's list). */
typedef struct {
    uint16_t lo, hi;
    uint8_t proto;
    const char *game;
} game_port_t;

static const game_port_t GAME_PORTS[] = {
    { 1028, 1028, 17, "Planet Ring" },
    { 1285, 1285, 17, "Planet Ring" },
    { 3512, 3512, 6, "The Next Tetris: Online Edition" },
    { 3512, 3512, 17, "The Next Tetris: Online Edition" },
    { 6001, 6001, 17, "Ooga Booga" },
    { 6500, 6500, 17, "PBA Tour Bowling 2001 / Starlancer" },
    { 7648, 7648, 17, "Planet Ring" },
    { 7980, 7980, 17, "Alien Front Online" },
    { 9789, 9789, 17, "ChuChu Rocket!" },
    { 13139, 13139, 17, "PBA Tour Bowling 2001" },
    { 13713, 13713, 17, "World Series Baseball 2K2" },
    { 17219, 17219, 6, "Worms World Party" },
    { 37171, 37171, 17, "World Series Baseball 2K2" },
    { 47624, 47624, 6, "PBA Tour Bowling 2001 / Starlancer" },
    { 2300, 2400, 6, "PBA Tour Bowling 2001 / Starlancer" },
    { 2300, 2400, 17, "PBA Tour Bowling 2001 / Starlancer" },
};
#define NGAME_PORTS (sizeof GAME_PORTS / sizeof GAME_PORTS[0])

/* Ask the router to send the game ports to this PC. Returns 1 if a router
 * answered (u then holds what to remove on exit). */
static int upnp_setup(upnp_t *u)
{
    unsigned ok = 0, refused = 0;
    size_t i;
    char a[16];
    memset(u, 0, sizeof *u);
    dpc_log(LOG_INFO, "Port forwarding: looking for a UPnP router...");
    if (upnp_discover(u, 0, 0, 3000) != 0) {
        dpc_log(LOG_INFO, "Port forwarding: no UPnP router found. If a game needs it, forward its ports "
                "to this PC on your router");
        status(NULL, "upnp", "none");
        return 0;
    }
    for (i = 0; i < NGAME_PORTS && !plat_stop_requested(); i++) {
        unsigned p;
        char desc[80];
        snprintf(desc, sizeof desc, "DreamDial: %s", GAME_PORTS[i].game);
        for (p = GAME_PORTS[i].lo; p <= GAME_PORTS[i].hi && !plat_stop_requested(); p++) {
            if (upnp_add(u, (uint16_t)p, GAME_PORTS[i].proto, desc) == 0)
                ok++;
            else
                refused++;
        }
    }
    for (i = 0; i < 3 && !plat_stop_requested(); i++) {     /* Saturn players reach this PC itself */
        static const uint16_t port[3] = { 20001, 20002, 65432 };
        if (upnp_add(u, port[i], i < 2 ? 17 : 6, "DreamDial: Saturn NetLink") == 0)
            ok++;
        else
            refused++;
    }
    snprintf(a, sizeof a, "%u.%u.%u.%u", (unsigned)(u->lan_ip >> 24), (unsigned)(u->lan_ip >> 16 & 255),
             (unsigned)(u->lan_ip >> 8 & 255), (unsigned)(u->lan_ip & 255));
    dpc_log(LOG_INFO, "Port forwarding: router accepted %u UPnP mappings to %s (%u refused)", ok, a, refused);
    status(NULL, "upnp", ok ? "on" : "refused");
    if (ok)
        upnp_keep_start(u);
    return 1;
}


#ifndef _WIN32
static char g_denied[64];   /* first modem port we weren't allowed to open */

/* The program runs as the desktop user, so a modem port it may not open is the
 * usual first-run problem on Linux. advice.c picks the fix: DreamDial's modem rule
 * if it lists this modem, else the port's group. */
static void no_permission(const char *path)
{
    plat_usb_modem m[16];
    int n = plat_usb_modems(m, 16), i;
    unsigned vid = 0, pid = 0;
    for (i = 0; i < n; i++)
        if (m[i].port[0] && plat_same_port(path, m[i].port) && !strcmp(m[i].bus, "USB")) {
            vid = m[i].vid;
            pid = m[i].pid;
        }
    status(NULL, "error", advice_no_permission(path, vid, pid));
}
#endif

/* The modem's name and USB ID in the log (and its name on Home), or - when
 * none was found - the USB modems that have no driver yet, with their IDs. */
static void describe_modems(const char *device, char *label, size_t cap)
{
    plat_usb_modem m[16];
    int n = plat_usb_modems(m, 16), i;
    if (label)
        label[0] = 0;
    for (i = 0; i < n; i++) {
        if (device && m[i].port[0] && plat_same_port(device, m[i].port)) {
            if (m[i].vid)
                dpc_log(LOG_INFO, "Using modem %s (%s, %s ID %04X:%04X)", device, m[i].name, m[i].bus, m[i].vid, m[i].pid);
            else
                dpc_log(LOG_INFO, "Using modem %s (%s)", device, m[i].name);
            if (label)
                snprintf(label, cap, "%s (%s)", m[i].name, m[i].port);
            return;
        }
    }
    if (device) {
        dpc_log(LOG_INFO, "Using modem %s", device);
        return;
    }
    for (i = 0; i < n; i++) {
        if (!m[i].has_driver)
            dpc_log(LOG_WARN, "%s device without a driver: %s (%s ID %04X:%04X). If it is the modem, install its "
                    "driver%s", m[i].bus[0] ? m[i].bus : "A", m[i].name, m[i].bus[0] ? m[i].bus : "device", m[i].vid,
                    m[i].pid, strcmp(m[i].bus, "USB") ? "" : " (Windows XP: drivers\\conexant-usb-modem.inf for Conexant modems)");
        else if (!m[i].port[0])
            dpc_log(LOG_INFO, "%s modem %s has a driver but no modem port (a winmodem): DreamDial can't use it yet",
                    m[i].bus[0] ? m[i].bus : "The", m[i].name);
        else if (m[i].port[0])
            dpc_log(LOG_INFO, "%s modem %s on %s did not answer AT commands", m[i].bus[0] ? m[i].bus : "The", m[i].name,
                    m[i].port);
    }
}

static const char *find_modem(char *buf, size_t cap)
{
#ifdef _WIN32
    plat_usb_modem m[16];
    char why[200];
    int n = plat_usb_modems(m, 16), i, k, gone, silent = -1;
    /* the modems Windows knows first, whatever their port number, with patience */
    for (i = 0; i < n; i++) {
        if (!m[i].port[0])
            continue;
        snprintf(buf, cap, "%s", m[i].port);
        /* the Apple USB Modem: Motorola's driver often freezes when its port is opened
         * twice in a row (seen on Windows XP), and we know what it is */
        if (m[i].vid == 0x05ac && m[i].pid == 0x1401)
            return buf;
        dpc_log(LOG_INFO, "Trying %s (%s)...", buf, m[i].name);
        if (modem_probe_why(buf, 3, why, sizeof why, &gone))
            return buf;
        dpc_log(LOG_WARN, "%s (%s): %s", buf, m[i].name, why);
        if (silent < 0 && m[i].is_modem && !strncmp(why, "no answer", 9))
            silent = i;
    }
    for (i = 1; i <= 32; i++) {
        snprintf(buf, cap, "COM%d", i);     /* plat_serial_open adds the \\\\.\\ prefix */
        for (k = 0; k < n && !(m[k].port[0] && plat_same_port(buf, m[k].port)); k++)
            ;
        if (k < n)
            continue;                       /* tried above */
        if (modem_probe_why(buf, 1, why, sizeof why, &gone))
            return buf;
        if (!gone)
            dpc_log(LOG_INFO, "%s: %s", buf, why);
    }
    if (silent >= 0) {
        /* Windows says it's a modem and it opens: the real start resets it more thoroughly */
        snprintf(buf, cap, "%s", m[silent].port);
        dpc_log(LOG_INFO, "Using %s (%s) anyway: it's listed as a modem", buf, m[silent].name);
        return buf;
    }
#else
    static const char *const kinds[] = { "/dev/ttyACM", "/dev/ttyUSB" };
    size_t k;
    int i;
    for (k = 0; k < 2; k++)
        for (i = 0; i < 10; i++) {
            FILE *f;
            snprintf(buf, cap, "%s%d", kinds[k], i);
            if (!(f = fopen(buf, "r"))) {
                if (errno == EACCES && !g_denied[0])
                    snprintf(g_denied, sizeof g_denied, "%s", buf);
                continue;
            }
            fclose(f);
            dpc_log(LOG_INFO, "Probing %s ...", buf);
            if (modem_probe(buf))
                return buf;
        }
    {   /* PCI hardware modems (a ttyS under a PCI modem card). Not the PC's
         * own serial ports: those are usually empty or have other gear on
         * them; a modem there is set under Settings > Advanced. */
        plat_usb_modem m[16];
        int n = plat_usb_modems(m, 16);
        for (i = 0; i < n; i++) {
            FILE *f;
            if (strcmp(m[i].bus, "PCI") || !m[i].port[0])
                continue;
            snprintf(buf, cap, "%s", m[i].port);
            if (!(f = fopen(buf, "r"))) {
                if (errno == EACCES && !g_denied[0])
                    snprintf(g_denied, sizeof g_denied, "%s", buf);
                continue;
            }
            fclose(f);
            dpc_log(LOG_INFO, "Probing %s (%s) ...", buf, m[i].name);
            if (modem_probe(buf))
                return buf;
        }
    }
#endif
    return NULL;
}

static void usage(void)
{
    printf("dreamdial-core %s - lets a Dreamcast get online through this PC and a modem\n\n"
           "  --device PATH        modem (default: find one)\n"
           "  --no-dial-tone       play silence instead (Dreamcast set to blind dial)\n"
           "  --data-only          modem without voice mode: answer blind\n"
           "  --modem-speaker WHEN hardware modem's speaker: off, connect (until connected,\n"
           "                       default) or always\n"
           "  --modem-volume N     its volume, 1 (low) to 3 (high); default 2\n"
           "  --modem ata          the Dreamcast is on a phone adapter (SIP ATA); the PC's\n"
           "                       softmodem answers its call\n"
           "  --ata-host IP        the adapter's address (for the log)\n"
           "  --modem apple        the Apple USB Modem: the PC's softmodem (SoftV90) answers,\n"
           "                       with our dial tone (--dial-tone, --no-dial-tone)\n"
           "  --down-max BPS       cap the downstream (33600 or less = V.34 only)\n"
           "  --up-max BPS         cap the upstream the client may pick\n"
           "                       (4800-33600, steps of 2400; default 33600)\n"
           "  --max-pwr DBM0       the loudest V.90 signal the client may ask us for\n"
           "                       (-16 to -0.5; default -4.5, with --modem ata -8)\n"
           "  --info1-add-pwr-red DB  experiment: let the client transmit up to DB (0-7) dB quieter\n"
           "  --reneg-trn2d MS     experiment: TRN2d before our MP in a rate renegotiation, ms\n"
           "                       (1-2000; default 255): a client still training on it\n"
           "                       may not read the MP\n"
           "  --idle-timeout MIN   end the call after MIN minutes without traffic from the Dreamcast\n"
           "                       (default: never)\n"
           "  --no-line-recovery   don't renegotiate or retrain when the line gets bad during a call\n"
           "  --up-trellis N       experiment: ask for the 32- or 64-state trellis code (default 16)\n"
           "  --jd-lookahead N     experiment: offer spectral shaping look-ahead 1-3 (default 1)\n"
           "  --echo-tracking      test: the echo canceller follows slow changes of the line during the call\n"
           "  --step-down-retrain  when the client steps the speed down, retrain fully instead\n"
           "                       (new echo canceller; at most 3 a call, 60 s apart)\n"
           "  --retrain-at SECS    test: force one full retrain SECS seconds into each call\n"
           "  --reneg-at SECS      test: force one rate renegotiation SECS seconds into each call\n"
           "  --fake-dropout SECS[:LOST]  test: fake an Apple modem audio dropout every SECS\n"
           "                       seconds (LOST samples, default 320)\n"
           "  --fake-shift MS      test: with --fake-dropout: only move the playback, and back after MS\n"
           "  --line-check-always  test: Apple modem: keep reading the loop current in a healthy call\n"
           "  --listen FIFO        softmodem: write the call's handshake audio (8 kHz mono s16;\n"
           "                       Apple modem: from the dial tone) to this FIFO (Windows: named\n"
           "                       pipe), like a modem speaker (the GUI plays it)\n"
           "  --listen-always      keep that on for the whole call\n"
           "  --record-calls       phone adapter (ATA): save every call's line audio (last 30 min)\n"
           "                       and log; without it no audio is kept\n"
           "  --captures-dir DIR   where those go, in a folder per day (default: the logs folder)\n"
           "  --sip-port / --rtp-port PORT   ports the adapter calls (default 5060 / 40000)\n"
           "  --dial-tone REGION   north-america (default; also \"standard\"), uk, europe,\n"
           "                       france or japan\n"
           "  --tone-level DBM0    dial tone level per tone (default -13; -10 for one-tone regions)\n"
           "  --dns IP[:PORT]      upstream DNS server (up to 2)\n"
           "  --local-ip IP        PC end of the link (default 10.250.250.1)\n"
           "  --dc-ip IP           Dreamcast end (default 10.250.250.2)\n"
           "  --pap                ask the Dreamcast for a login (any name works)\n"
           "  --dcnet              pass calls on to DCNet (flyinghead's service) instead of\n"
           "                       serving them here; dialling *69 first does it for one call\n"
           "  --shape FRACTION     shape downloads to FRACTION x the line speed so game packets\n"
           "                       don't wait behind a download (experimental; default 0 = off,\n"
           "                       0.85 suggested)\n"
           "  --port-forwarding    let other players reach the Dreamcast's game ports\n"
           "                       (asks the router by UPnP)\n"
           "  --no-upnp            ... but don't ask the router (you forwarded them by hand)\n"
           "  --no-fixes           no game packet fixes\n"
           "  --redirects FILE     server redirect list (default: download DreamPi's)\n"
           "  --redirects-fallback FILE  list to use when there's no download and no saved copy\n"
           "  --no-redirects       ignore the redirect list\n"
           "  --no-dcnow           don't show the Dreamcast on Dreamcast Now\n"
           "  --dcnow-id ID        Dreamcast Now ID to report as (64 hex digits;\n"
           "                       default: this PC's own)\n"
           "  --vmu-dir DIR        folder for VMU saves (default: shared with the DreamDial app)\n"
           "  --no-vmu             no VMU saves page (http://vmu) for the Dreamcast\n"
           "  --dead-sites-to-vmu  in-game browser redirect: web pages (and dead sites) open the VMU page\n"
           "  --vmu-photos         photos of VMUs on that page instead of the 2D drawings\n"
           "  --vmu-blue           blue instead of orange on that page (the app's colour setting)\n"
           "  --log-file PATH      full debug log of this run (default: a new file per run\n"
           "                       in the per-user logs folder, one folder per day)\n"
           "  --no-log-file        don't write one\n"
           "  -v, --verbose        debug log on the console too\n", VERSION);
}

#define COUNT(a) (sizeof (a) / sizeof (a)[0])

/* Everything the command line sets. */
typedef struct {
    daemon_config_t dc;                 /* the hardware-modem call loop */
    softdaemon_config_t sd;             /* the softmodem one (phone adapter, Apple modem) */
    int use_ata, use_apple;
    const char *redirect_file, *redirect_shipped, *log_file, *vmu_dir, *dcnow_id_opt;
    int use_dcnow, use_redirects, fixes, port_fwd, use_upnp;
    int no_log_file, no_vmu, dead_to_vmu, vmu_photos, vmu_blue, level_set, ndns;
} options;

static void set_defaults(options *o)
{
    nat_config_t *nc = &o->dc.link.nat;
    memset(o, 0, sizeof *o);
    /* phone adapter softmodem: the Dreamcast settings of src/hw/pppbridge.py */
    o->sd.call.max_pwr = 0;                 /* 0 = not given: main picks it for the modem */
    /* the adapter's digital mu-law path: the session puts out ucode_linear(u) x
     * 4000 / 8031, so gain 8031 / 4000 makes every PCM sample an exact mu-law
     * level and the adapter sends the very Ucode the Dreamcast trained on
     * (pppbridge.py, 2026-12-06). 1.4 is the Apple modem's analog value: on the
     * adapter it re-quantizes TRN1d / Jd and the downstream (phase 3 stalls). */
    o->sd.call.gain = 8031.0 / 4000.0;
    o->sd.call.v42 = o->sd.call.v42bis = 1;
    o->dc.dial_tone = 1;
    o->dc.speaker = MODEM_SPK_CONNECT;
    o->dc.speaker_volume = 2;
    o->dc.tone_dbm0 = MODEM_DIAL_TONE_DBM0;
    o->dc.shape = 0;                            /* shaper off unless asked (experimental) */
    nc->local_ip = 0x0AFAFA01;   /* 10.250.250.1 */
    nc->dc_ip = 0x0AFAFA02;      /* 10.250.250.2 */
    o->use_dcnow = o->use_redirects = o->fixes = o->use_upnp = 1;
}

/* v as a whole number from lo to hi: 0, or -1 if it isn't one */
static int whole_number(const char *v, long lo, long hi, long *out)
{
    char *end;
    long n = strtol(v, &end, 10);
    if (end == v || *end || n < lo || n > hi)
        return -1;
    *out = n;
    return 0;
}

/* --dns IP or IP:PORT (one port for both servers), up to twice */
static int parse_dns(options *o, const char *v)
{
    nat_config_t *nc = &o->dc.link.nat;
    char ipbuf[32];
    const char *colon = strchr(v, ':');
    snprintf(ipbuf, sizeof ipbuf, "%.*s", colon ? (int)(colon - v) : (int)strlen(v), v);
    if (o->ndns >= 2 || parse_ip(ipbuf, &nc->dns[o->ndns]) < 0) {
        fprintf(stderr, "--dns: up to two IPv4 addresses\n");
        return -1;
    }
    if (colon) {
        unsigned long p = strtoul(colon + 1, NULL, 10);
        if (p == 0 || p > 65535) {
            fprintf(stderr, "--dns: bad port\n");
            return -1;
        }
        nc->dns_port = (uint16_t)p;
    }
    o->ndns++;
    return 0;
}

/* Reads the command line into o. Returns -1 to go on, else the exit code
 * (0 after --help, 2 for a bad option). */
static int parse_options(int argc, char **argv, options *o)
{
    nat_config_t *nc = &o->dc.link.nat;
    softcall_cfg *call = &o->sd.call;
    /* switches: the option sets *flag to value */
    const struct { const char *name; int *flag; int value; } switches[] = {
        { "--no-dial-tone", &o->dc.dial_tone, 0 },
        { "--data-only", &o->dc.data_only, 1 },
        { "--no-vmu", &o->no_vmu, 1 },
        { "--dead-sites-to-vmu", &o->dead_to_vmu, 1 },
        { "--vmu-photos", &o->vmu_photos, 1 },
        { "--vmu-blue", &o->vmu_blue, 1 },
        { "--no-log-file", &o->no_log_file, 1 },
        { "--pap", &o->dc.link.require_pap, 1 },
        { "--dcnet", &o->dc.link.dcnet, 1 },
        { "--port-forwarding", &o->port_fwd, 1 },
        { "--no-upnp", &o->use_upnp, 0 },
        { "--no-fixes", &o->fixes, 0 },
        { "--no-redirects", &o->use_redirects, 0 },
        { "--no-dcnow", &o->use_dcnow, 0 },
        { "--step-down-retrain", &call->step_down_retrain, 1 },
        { "--no-line-recovery", &call->no_auto_reneg, 1 },
        { "--line-check-always", &call->line_check_always, 1 },
        { "--echo-tracking", &call->echo_tracking, 1 },
        { "--listen-always", &call->listen_always, 1 },
        { "--record-calls", &o->sd.record_all, 1 },
        { "-v", &g_verbose, 1 },
        { "--verbose", &g_verbose, 1 },
        { "--gui", &g_gui, 1 },
    };
    /* options taking a text value, kept as given */
    const struct { const char *name; const char **value; } texts[] = {
        { "--device", &o->dc.device },
        { "--log-file", &o->log_file },
        { "--vmu-dir", &o->vmu_dir },
        { "--redirects", &o->redirect_file },
        { "--redirects-fallback", &o->redirect_shipped },
        { "--ata-host", &o->sd.ata_host },
        { "--listen", &call->listen },
        { "--captures-dir", &o->sd.captures_dir },
    };
    int i;

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        size_t k;
        long n;
#define NEED_VALUE() do { if (!v) { fprintf(stderr, "%s needs a value\n", a); return 2; } i++; } while (0)
#define BAD(...) do { fprintf(stderr, __VA_ARGS__); return 2; } while (0)
        for (k = 0; k < COUNT(switches) && strcmp(a, switches[k].name); k++)
            ;
        if (k < COUNT(switches)) {
            *switches[k].flag = switches[k].value;
            continue;
        }
        for (k = 0; k < COUNT(texts) && strcmp(a, texts[k].name); k++)
            ;
        if (k < COUNT(texts)) {
            NEED_VALUE();
            *texts[k].value = v;
            continue;
        }
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage();
            return 0;
        }
        if (!strcmp(a, "--dial-tone")) {
            NEED_VALUE();
            if (!strcmp(v, "recording")) {
                /* the Python app's DreamPi-recording option: this program only makes its own */
                fprintf(stderr, "Note: --dial-tone recording is not in dreamdial-core; using the standard tone\n");
                o->dc.tone_region = NULL;
            } else if (!(o->dc.tone_region = modem_find_tone_region(v))) {
                BAD("--dial-tone: north-america, uk, europe, france or japan\n");
            }
        } else if (!strcmp(a, "--tone-level")) {
            NEED_VALUE();
            o->dc.tone_dbm0 = atof(v);
            o->level_set = 1;
            if (o->dc.tone_dbm0 < -40 || o->dc.tone_dbm0 > -3)
                BAD("--tone-level: use -40 to -3\n");
        } else if (!strcmp(a, "--dns")) {
            NEED_VALUE();
            if (parse_dns(o, v) < 0)
                return 2;
        } else if (!strcmp(a, "--local-ip") || !strcmp(a, "--dc-ip")) {
            NEED_VALUE();
            if (parse_ip(v, a[2] == 'l' ? &nc->local_ip : &nc->dc_ip) < 0)
                BAD("%s: not an IPv4 address\n", a);
        } else if (!strcmp(a, "--shape")) {
            NEED_VALUE();
            char *end;
            o->dc.shape = strtod(v, &end);
            if (end == v || *end || o->dc.shape < 0 || o->dc.shape > 1)
                BAD("--shape: a fraction from 0 (off) to 1\n");
        } else if (!strcmp(a, "--dcnow-id")) {
            NEED_VALUE();
            if (!dcnow_valid_id(v))
                BAD("--dcnow-id: a Dreamcast Now ID is 64 hex digits\n");
            o->dcnow_id_opt = v;
        } else if (!strcmp(a, "--modem")) {
            NEED_VALUE();
            if (!strcmp(v, "ata"))
                o->use_ata = 1;
            else if (!strcmp(v, "apple") || !strcmp(v, "softv90"))
                o->use_apple = 1;
            else if (strcmp(v, "at") && strcmp(v, "auto"))
                BAD("--modem %s: use at (hardware modem), apple (Apple USB Modem) or ata (phone adapter)\n", v);
        } else if (!strcmp(a, "--modem-speaker")) {
            NEED_VALUE();
            if (!strcmp(v, "off"))
                o->dc.speaker = MODEM_SPK_OFF;
            else if (!strcmp(v, "connect"))
                o->dc.speaker = MODEM_SPK_CONNECT;
            else if (!strcmp(v, "always"))
                o->dc.speaker = MODEM_SPK_ALWAYS;
            else
                BAD("--modem-speaker: off, connect or always\n");
        } else if (!strcmp(a, "--modem-volume")) {
            NEED_VALUE();
            if (whole_number(v, 1, 3, &n) < 0)
                BAD("--modem-volume: 1 to 3\n");
            o->dc.speaker_volume = (int)n;
        } else if (!strcmp(a, "--down-max")) {
            NEED_VALUE();
            if (whole_number(v, 0, 56000, &n) < 0)
                BAD("--down-max: bit/s, 0 = no cap\n");
            if (n && n <= 33600)
                call->v34_only = 1;     /* V.90's lowest rates are above this: V.34 only */
            else
                call->down_max = (int)n;
        } else if (!strcmp(a, "--up-max")) {
            NEED_VALUE();
            if (whole_number(v, 4800, 33600, &n) < 0 || n % 2400)
                BAD("--up-max: 4800 to 33600, in steps of 2400 (bit/s)\n");
            call->up_max = (int)(n / 2400);
        } else if (!strcmp(a, "--reneg-trn2d")) {
            NEED_VALUE();
            if (whole_number(v, 1, 2000, &n) < 0)
                BAD("--reneg-trn2d: 1 to 2000 (ms)\n");
            call->reneg_trn2d_ms = (unsigned)n;
        } else if (!strcmp(a, "--up-trellis")) {
            NEED_VALUE();
            if (whole_number(v, 16, 64, &n) < 0 || (n != 16 && n != 32 && n != 64))
                BAD("--up-trellis: 16, 32 or 64\n");
            call->up_trellis = (int)n;
        } else if (!strcmp(a, "--jd-lookahead")) {
            NEED_VALUE();
            if (whole_number(v, 1, 3, &n) < 0)
                BAD("--jd-lookahead: 1 to 3\n");
            call->jd_lookahead = (int)n;
        } else if (!strcmp(a, "--idle-timeout")) {
            NEED_VALUE();
            if (whole_number(v, 0, 1440, &n) < 0)
                BAD("--idle-timeout: minutes, 0 (never) to 1440\n");
            o->dc.link.idle_ms = (unsigned)n * 60000u;
        } else if (!strcmp(a, "--retrain-at") || !strcmp(a, "--reneg-at")) {
            NEED_VALUE();
            if (whole_number(v, 1, 86400, &n) < 0)
                BAD("%s: seconds, 1-86400\n", a);
            call->force_at = (unsigned)n;
            call->force_kind = strcmp(a, "--retrain-at") ? 2 : 1;
        } else if (!strcmp(a, "--fake-dropout")) {
            const char *colon;
            char secs[12];
            NEED_VALUE();
            colon = strchr(v, ':');
            snprintf(secs, sizeof secs, "%.*s", colon ? (int)(colon - v) : (int)strlen(v), v);
            if (whole_number(secs, 5, 86400, &n) < 0)
                BAD("--fake-dropout: SECS[:LOST], SECS 5-86400\n");
            call->drop_every = (unsigned)n;
            n = 320;
            if (colon && (whole_number(colon + 1, 8, 2232, &n) < 0 || n % 8))
                BAD("--fake-dropout: LOST is a multiple of 8, 8-2232\n");
            call->drop_lost = (unsigned)n;
        } else if (!strcmp(a, "--fake-shift")) {
            NEED_VALUE();
            if (whole_number(v, 50, 10000, &n) < 0)
                BAD("--fake-shift: 50-10000 ms\n");
            call->shift_ms = (unsigned)n;
            if (!call->drop_every)
                call->drop_every = 20;
        } else if (!strcmp(a, "--max-pwr")) {
            char *end;
            double db;
            NEED_VALUE();
            db = strtod(v, &end);
            if (end == v || *end || !(db >= -16.0 && db <= -0.5))
                BAD("--max-pwr: -16 to -0.5 dBm0\n");
            o->sd.call.max_pwr = db;
        } else if (!strcmp(a, "--info1-add-pwr-red")) {
            NEED_VALUE();
            if (whole_number(v, 0, 7, &n) < 0)
                BAD("--info1-add-pwr-red: 0-7 dB\n");
            call->info1_add_pwr_red = (int)n;
        } else if (!strcmp(a, "--sip-port") || !strcmp(a, "--rtp-port")) {
            NEED_VALUE();
            if (whole_number(v, 1, 65535, &n) < 0)
                BAD("%s: a port number\n", a);
            if (a[2] == 's')
                o->sd.sip_port = (uint16_t)n;
            else
                o->sd.rtp_port = (uint16_t)n;
        } else {
            BAD("Unknown option %s (see --help)\n", a);
        }
#undef BAD
#undef NEED_VALUE
    }
    if (nc->local_ip == nc->dc_ip) {
        fprintf(stderr, "--local-ip and --dc-ip must differ\n");
        return 2;
    }
    if (!o->ndns) {
        parse_ip("46.101.91.123", &nc->dns[0]);    /* DreamPi's defaults */
        parse_ip("209.50.50.129", &nc->dns[1]);
    }
    return -1;
}

/* The log file, the log sink and the network. Returns -1 to go on, else the exit code. */
static int start_up(options *o)
{
    static char logbuf[520];
    if (!o->no_log_file) {
        if (!o->log_file && default_log_path(logbuf, sizeof logbuf) == 0)
            o->log_file = logbuf;
        if (o->log_file)
            open_log_file(o->log_file);
    }
    dpc_log_set_sink(log_sink, NULL);
    if (plat_init() != 0) {
        dpc_log(LOG_ERROR, "Network start-up failed");
        return 1;
    }
    plat_stop_watch(g_gui);
    status(NULL, "state", "starting");
    dpc_log(LOG_INFO, "dreamdial-core %s", VERSION);
    return -1;
}

/* Dreamcast Now ID: --dcnow-id in lower case, else made from this PC; shown in
 * the GUI even with Dreamcast Now off */
static void make_dcnow_id(const options *o, char id[DCNOW_ID_LEN + 1])
{
    if (o->dcnow_id_opt) {
        size_t k;
        for (k = 0; k <= DCNOW_ID_LEN; k++) {
            char c = o->dcnow_id_opt[k];
            id[k] = (char)(c >= 'A' && c <= 'F' ? c - 'A' + 'a' : c);
        }
    } else if (dcnow_default_id(id) != 0) {
        id[0] = 0;
    }
    if (id[0])
        status(NULL, "dcnow_id", id);
}

/* HTTPS for Dreamcast Now, the redirect list and the Saturn's match service;
 * without it they are off, other calls work the same. Returns 1 if it's there. */
static int start_https(const options *o)
{
    const nat_config_t *nc = &o->dc.link.nat;
    char err[200];
    if (https_init(NULL, err, sizeof err) <= 0) {
        dpc_log(LOG_WARN, "No HTTPS (%s): Dreamcast Now, the redirect list download and Saturn matchmaking are off", err);
        return 0;
    }
    /* the OS's DNS servers first, --dns ones if it has none */
    https_set_dns(nc->dns, (size_t)(o->ndns ? o->ndns : 2), nc->dns_port, 1);
    return 1;
}

/* Hardware modem: find it (no --device), check we may open it, name it for
 * Home. Returns -1 to go on, else the exit code. */
static int pick_modem(options *o)
{
    static char devbuf[64], label[160];
    if (o->use_ata || o->use_apple)
        return -1;
    if (!o->dc.device) {
        o->dc.device = find_modem(devbuf, sizeof devbuf);
        if (!o->dc.device) {
#ifndef _WIN32
            if (g_denied[0]) {
                no_permission(g_denied);
                return 1;
            }
#endif
            describe_modems(NULL, NULL, 0);
            status(NULL, "error", advice_no_modem());
            return 1;
        }
    }
#ifndef _WIN32
    if (access(o->dc.device, R_OK | W_OK) != 0 && errno == EACCES) {
        no_permission(o->dc.device);
        return 1;
    }
#endif
    describe_modems(o->dc.device, label, sizeof label);
    if (label[0])
        o->dc.device_name = label;
    return -1;
}

static void log_dial_tone(options *o)
{
    const modem_tone_region *r = o->dc.tone_region ? o->dc.tone_region : &MODEM_TONE_REGIONS[0];
    if (!o->dc.dial_tone || o->use_ata)
        return;
    if (r->f2 <= 0 && !o->level_set)
        o->dc.tone_dbm0 += 3.0;           /* one tone: same total power as two */
    dpc_log(LOG_TECH, "Dial tone: %s at %.1f dBm0%s", r->label, o->dc.tone_dbm0, r->f2 > 0 ? " per tone" : "");
}

/* game packet fixes; Planet Ring's voice chat needs our public IP */
static void setup_fixes(options *o)
{
    nat_config_t *nc = &o->dc.link.nat;
    uint32_t opendns;
    nc->fixes = o->fixes;
    if (!o->fixes) {
        status(NULL, "fixes", "off");
        return;
    }
    parse_ip("208.67.222.222", &opendns);
    if (dnsq_a(opendns, 53, "myip.opendns.com", 3000, &nc->public_ip) == 0)
        /* not the address itself: people share screenshots of the log */
        dpc_log(LOG_INFO, "Found your public IP (for Planet Ring voice chat)");
    else
        dpc_log(LOG_INFO, "Could not find public IP; Planet Ring voice chat runs one-way");
    dpc_log(LOG_INFO, "Game packet fixes active (NBA 2K2, Planet Ring voice)");
    status(NULL, "fixes", "on");
}

static void setup_redirects(options *o, int have_https)
{
    static nat_redirect_t redirects[MAX_REDIRECTS];
    nat_config_t *nc = &o->dc.link.nat;
    load_saturn_servers(o->redirect_file ? 0 : have_https);     /* a Saturn needs them with the fixes off too */
    if (!o->use_redirects)
        return;
    nc->redirects = redirects;
    nc->nredirects = load_redirects(o->redirect_file, o->redirect_shipped, have_https, redirects, MAX_REDIRECTS);
}

static void setup_dcnow(options *o, char *id, int have_https)
{
    dcnow_config dn;
    if (!o->use_dcnow || !have_https)
        return;
    memset(&dn, 0, sizeof dn);
    dn.id = id;
    dn.status = status;
    if (!id[0])
        dpc_log(LOG_WARN, "Dreamcast Now off: this PC has no network adapter to make an ID from (pass --dcnow-id)");
    else if (!(g_dcnow = dcnow_new(&dn)))
        dpc_log(LOG_WARN, "Dreamcast Now off (out of memory)");
    if (g_dcnow) {
        o->dc.link.on_up = call_up;
        o->dc.link.on_down = call_down;
        o->dc.link.task_fill = call_task_fill;
        o->dc.link.task_done = call_task_done;
    }
}

/* inbound game ports to the Dreamcast, and asking the router for them.
 * Returns 1 if a UPnP router answered (u holds what to remove on exit). */
static int setup_port_forwarding(options *o, upnp_t *u)
{
    static nat_portrange_t game_udp[NGAME_PORTS], game_tcp[NGAME_PORTS];
    nat_config_t *nc = &o->dc.link.nat;
    size_t i, nu = 0, nt = 0;
    if (!o->port_fwd)
        return 0;
    for (i = 0; i < NGAME_PORTS; i++) {
        nat_portrange_t r;
        r.lo = GAME_PORTS[i].lo;
        r.hi = GAME_PORTS[i].hi;
        if (GAME_PORTS[i].proto == 6)
            game_tcp[nt++] = r;
        else
            game_udp[nu++] = r;
    }
    nc->udp_fwd = game_udp;
    nc->nudp_fwd = nu;
    nc->tcp_fwd = game_tcp;
    nc->ntcp_fwd = nt;
    dpc_log(LOG_INFO, "Port forwarding: game ports (UDP and TCP) on this PC go to the Dreamcast during a call");
    return o->use_upnp ? upnp_setup(u) : 0;
}

/* the VMU saves page, served in this process on the PC's end of the link: no port to open */
static void setup_vmu(options *o)
{
    static vmu_store vmu;
    static nat_service_t vmu_svc;
    static char vmubuf[480];
    static const char *const vmu_names[] = { "vmu.local", "vmu", "vmu.dreampi", "dreampi.vmu" };
    nat_config_t *nc = &o->dc.link.nat;
    char sp[1100];
    if (o->no_vmu)
        return;
    if (!o->vmu_dir && default_vmu_dir(vmubuf, sizeof vmubuf) == 0)
        o->vmu_dir = vmubuf;
    if (!o->vmu_dir) {
        dpc_log(LOG_WARN, "VMU saves page off: no folder for the saves (pass --vmu-dir)");
        return;
    }
    vmu_init(&vmu, o->vmu_dir);
    vmu.on_change = on_vmu_change;
    vmu_svc.port = 80;
    vmu_svc.max_request = VMU_MAX_REQUEST;
    vmu_svc.ctx = &vmu;
    vmu_svc.handle = vmu_http;
    nc->services = &vmu_svc;
    nc->nservices = 1;
    nc->local_names = vmu_names;
    nc->nlocal_names = COUNT(vmu_names);
    dpc_log(LOG_INFO, "VMU saves page: http://vmu in the Dreamcast's browser (saves in %s)",
            dpc_short_path(o->vmu_dir, sp, sizeof sp));
    status(NULL, "vmu_url", "http://vmu/");
    nc->dead_names_local = plat_dead_sites;
    plat_set_vmu_2d(!o->vmu_photos);
    plat_set_vmu_blue(o->vmu_blue);
    if (o->dead_to_vmu) {
        plat_set_dead_sites(1);
        dpc_log(LOG_INFO, "In-game browser redirect on: web pages open the VMU page");
    }
}

/* a hardware modem's own sound, for the GUI's speaker (Linux; Windows drivers play it themselves) */
static void start_callsound(options *o)
{
    static char port[300], capbuf[512];
    char err[200];
    const char *dir = o->sd.captures_dir;
    if (!o->sd.call.listen && !o->sd.record_all)
        return;
    if (!o->sd.record_all)
        dir = NULL;
    else if (!dir)
        dir = default_logs_dir(capbuf, sizeof capbuf) == 0 ? capbuf : NULL;
    if (dir)
        plat_mkdirs(dir);
    if (callsound_start(o->dc.device, o->dc.speaker_volume ? o->dc.speaker_volume : 2, o->sd.call.listen, dir, port, sizeof port, err, sizeof err) == 0) {
        dpc_log(LOG_INFO, "Modem sound: on");
        o->dc.speaker = MODEM_SPK_ALWAYS;       /* all of it; the GUI decides what is heard */
        if (!o->dc.speaker_volume)
            o->dc.speaker_volume = 2;
    } else {
        dpc_log(LOG_DEBUG, "No modem sound: %s", err);
    }
    o->dc.device = port;
}

/* the softmodem's call loop (phone adapter or Apple modem) */
static int run_softmodem(options *o)
{
    static char capbuf[512], amlog[540];
    softdaemon_config_t *sd = &o->sd;
    if (o->use_apple) {
        const modem_tone_region *r = o->dc.tone_region ? o->dc.tone_region : &MODEM_TONE_REGIONS[0];
        sd->apple = 1;
        /* the Apple modem's analog line: src/hw/pppbridge.py's Dreamcast values (gain 1.4,
         * INFO0d -4.5 dBm0), and line.py's 0.5 s between the last digit and the answer */
        sd->call.gain = 1.4;
        sd->call.answer_delay_ms = 500;
        sd->apple_line.dial_tone = o->dc.dial_tone;
        sd->apple_line.f1 = r->f1;
        sd->apple_line.f2 = r->f2;
        sd->apple_line.tone_dbm0 = o->dc.tone_dbm0;
        /* applemodem's own messages (USB packets, DAA, dropouts) next to the log file */
        if (g_logf && o->log_file) {
            const char *sl = strrchr(o->log_file, '/');
            snprintf(amlog, sizeof amlog, "%.*sapplemodem.log", sl ? (int)(sl + 1 - o->log_file) : 0, o->log_file);
            sd->apple_line.log_path = amlog;
        }
    }
    sd->link = o->dc.link;
    sd->shape = o->dc.shape;
    sd->status = status;
    sd->gui = g_gui;
    sd->log_path = g_logf ? o->log_file : NULL;
    sd->call.ring_secs = sd->record_all ? 1800 : 0;
    if (!sd->captures_dir && default_logs_dir(capbuf, sizeof capbuf) == 0)
        sd->captures_dir = capbuf;          /* recorded calls go in the day's folder */
    return softdaemon_run(sd);
}

int main(int argc, char **argv)
{
    static options o;
    static upnp_t upnp;
    nat_config_t *nc = &o.dc.link.nat;
    char dcnow_id[DCNOW_ID_LEN + 1];
    int have_https, have_upnp, ret;

    set_defaults(&o);
    if ((ret = parse_options(argc, argv, &o)) >= 0 || (ret = start_up(&o)) >= 0)
        return ret;
    make_dcnow_id(&o, dcnow_id);
    have_https = start_https(&o);
    if ((ret = pick_modem(&o)) >= 0)
        return ret;
    if (g_logf)
        dpc_log(LOG_DEBUG, "Log file: %s", o.log_file);
    log_dial_tone(&o);
    setup_fixes(&o);
    setup_redirects(&o, have_https);
    setup_dcnow(&o, dcnow_id, have_https);
    have_upnp = setup_port_forwarding(&o, &upnp);
    setup_vmu(&o);
    nc->log = nat_log;
    nc->dns_query = on_dns;
    dpc_log(LOG_TECH, "PPP link: PC %u.%u.%u.%u <-> Dreamcast %u.%u.%u.%u",
            nc->local_ip >> 24, nc->local_ip >> 16 & 255, nc->local_ip >> 8 & 255, nc->local_ip & 255,
            nc->dc_ip >> 24, nc->dc_ip >> 16 & 255, nc->dc_ip >> 8 & 255, nc->dc_ip & 255);

    lwip_init();
    if (!o.sd.call.max_pwr)
        o.sd.call.max_pwr = o.use_ata ? ATA_LEVEL_DEFAULT : -4.5;
    if (o.use_ata || o.use_apple) {
        ret = run_softmodem(&o);
    } else {
        o.dc.status = status;
        o.dc.gui = g_gui;
        start_callsound(&o);
        ret = daemon_run(&o.dc);
        callsound_stop();
    }

    if (have_upnp) {
        size_t n;
        upnp_keep_stop(&upnp);
        n = upnp_remove_all(&upnp);
        if (n)
            dpc_log(LOG_INFO, "Removed %u UPnP port mappings from the router", (unsigned)n);
        if (upnp.nadded)
            dpc_log(LOG_WARN, "%u port mappings are still on the router: it didn't answer. %s", (unsigned)upnp.nadded,
                    upnp.lease ? "It removes them itself within a day"
                               : "To remove them, start and stop DreamDial again, or use the router's page");
    }
    dcnow_free(g_dcnow);
    if (have_https)
        https_cleanup();
    dpc_log(LOG_INFO, "Cleaned up. Bye!");
    status(NULL, "state", "stopped");
    if (g_logf)
        fclose(g_logf);
    return ret;
}
