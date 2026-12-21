/* main.c - dreamdial-core: DreamDial's engine for a PC with a hardware (AT) modem.
 * Lets a Dreamcast get online through this PC: plays dial tone, answers,
 * runs PPP and shares the PC's internet connection, all in user space.
 *
 * With --gui it prints "@@key value" status lines for dreamdial_gui.py and
 * stops on a "stop" line or end of stdin, like dreamdial_engine.py. */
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
#include "../modem/modem.h"
#include "../platform/plat.h"
#include "../net/shaper.h"
#include "../net/upnp.h"
#include "../services/vmu.h"

#define VERSION "0.1"
#define MAX_REDIRECTS 512

static int g_gui, g_verbose;
static FILE *g_logf;   /* full debug log of this run (always DEBUG level) */

static void status(void *ctx, const char *key, const char *value)
{
    (void)ctx;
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
 * then %TEMP%), made if missing. A folder per day in it: that day's log
 * (dreamdial.log), applemodem.log and the recorded calls. Never a shared /tmp
 * name: the program runs as an ordinary user. */
static int default_logs_dir(char *out, size_t cap)
{
    char dir[400];
    const char *base;
#ifdef _WIN32
    if (!(base = getenv("LOCALAPPDATA")) && !(base = getenv("APPDATA")) && !(base = getenv("TEMP")))
        return -1;
    snprintf(dir, sizeof dir, "%s\\DreamDial", base);
    make_dir(dir);
    snprintf(out, cap, "%s\\logs", dir);
#else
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

/* Default log file: logs/<today>/dreamdial.log */
static int default_log_path(char *out, size_t cap)
{
    char dir[440], date[16] = "";
    time_t t = time(NULL);
    struct tm tmv;
    if (default_logs_dir(dir, sizeof dir) != 0)
        return -1;
#ifdef _WIN32
    if (localtime_s(&tmv, &t) == 0)
#else
    if (localtime_r(&t, &tmv))
#endif
        strftime(date, sizeof date, "%Y-%m-%d", &tmv);
    snprintf(dir + strlen(dir), sizeof dir - strlen(dir), "%c%s", PLAT_DIRSEP, date);
    make_dir(dir);
    snprintf(out, cap, "%s%cdreamdial.log", dir, PLAT_DIRSEP);
    return 0;
}

/* Each run adds to the day's log (a blank line between runs), so the runs
 * before a crash report are still there. */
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

/* Same folder as dreamdial_engine.py / the GUI on Linux
 * ($XDG_DATA_HOME or ~/.local/share/dreamdial/vmu), so saves are shared.
 * Windows: %LOCALAPPDATA%\DreamDial\vmu (XP: %APPDATA%). */
static int default_vmu_dir(char *out, size_t cap)
{
    const char *base;
#ifdef _WIN32
    if (!(base = getenv("LOCALAPPDATA")) && !(base = getenv("APPDATA")))
        return -1;
    snprintf(out, cap, "%s\\DreamDial\\vmu", base);
#else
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
static int redirect_cache_path(char *out, size_t cap)
{
    char dir[400];
    const char *base;
#ifdef _WIN32
    if (!(base = getenv("LOCALAPPDATA")) && !(base = getenv("APPDATA")))
        return -1;
    snprintf(dir, sizeof dir, "%s\\DreamDial", base);
    plat_mkdir(dir);
    snprintf(out, cap, "%s\\dcnat.txt", dir);
#else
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
    snprintf(out, cap, "%s/dcnat.txt", dir);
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
 * limit), else the copy from the last good download. */
static size_t load_redirects(const char *file, int have_https, nat_redirect_t *out, size_t max)
{
    char cache[520], err[200];
    char *text = NULL;
    size_t len = 0, n = 0;
    int have_cache = redirect_cache_path(cache, sizeof cache) == 0;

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
        dpc_log(LOG_INFO, "Using the saved redirect list (%u redirects)", (unsigned)n);
    } else {
        dpc_log(LOG_INFO, "No server redirect list: games whose servers moved may not connect");
    }
    return n;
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
        dpc_log(LOG_INFO, "Port forwarding: no UPnP router found; forward the game ports to this PC "
                "on your router by hand if a game needs them");
        status(NULL, "upnp", "none");
        return 0;
    }
    for (i = 0; i < NGAME_PORTS && !plat_stop_requested(); i++) {
        unsigned p;
        char desc[80];
        snprintf(desc, sizeof desc, "DreamDial: %s", GAME_PORTS[i].game);
        for (p = GAME_PORTS[i].lo; p <= GAME_PORTS[i].hi; p++) {
            if (upnp_add(u, (uint16_t)p, GAME_PORTS[i].proto, desc) == 0)
                ok++;
            else
                refused++;
        }
    }
    snprintf(a, sizeof a, "%u.%u.%u.%u", (unsigned)(u->lan_ip >> 24), (unsigned)(u->lan_ip >> 16 & 255),
             (unsigned)(u->lan_ip >> 8 & 255), (unsigned)(u->lan_ip & 255));
    dpc_log(LOG_INFO, "Port forwarding: router accepted %u UPnP mappings to %s (%u refused)", ok, a, refused);
    status(NULL, "upnp", ok ? "on" : "refused");
    return 1;
}


#ifndef _WIN32
static char g_denied[64];   /* first modem port we weren't allowed to open */

static int same_port(const char *a, const char *b);

/* The program runs as the desktop user, so a modem port it may not open is the
 * usual first-run problem on Linux. advice.c picks the fix: DreamDial's modem rule
 * if it lists this modem, else the port's group. */
static void no_permission(const char *path)
{
    plat_usb_modem m[16];
    int n = plat_usb_modems(m, 16), i;
    unsigned vid = 0, pid = 0;
    for (i = 0; i < n; i++)
        if (m[i].port[0] && same_port(path, m[i].port) && !strcmp(m[i].bus, "USB")) {
            vid = m[i].vid;
            pid = m[i].pid;
        }
    status(NULL, "error", advice_no_permission(path, vid, pid));
}
#endif

/* "COM3" and "\\.\COM3" are the same port */
static int same_port(const char *a, const char *b)
{
    if (!strncmp(a, "\\\\.\\", 4))
        a += 4;
    if (!strncmp(b, "\\\\.\\", 4))
        b += 4;
#ifdef _WIN32
    return !_stricmp(a, b);
#else
    return !strcmp(a, b);
#endif
}

/* The modem's name and USB ID in the log (and its name on Home), or - when
 * none was found - the USB modems that have no driver yet, with their IDs. */
static void describe_modems(const char *device, char *label, size_t cap)
{
    plat_usb_modem m[16];
    int n = plat_usb_modems(m, 16), i;
    if (label)
        label[0] = 0;
    for (i = 0; i < n; i++) {
        if (device && m[i].port[0] && same_port(device, m[i].port)) {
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
        else if (!m[i].port[0] && m[i].vid != 0x05ac)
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
    int i;
    for (i = 1; i <= 32; i++) {
        snprintf(buf, cap, "COM%d", i);     /* plat_serial_open adds the \\\\.\\ prefix */
        if (modem_probe(buf))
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
           "  --modem ata          the Dreamcast is on a phone adapter (SIP ATA); the PC's\n"
           "                       softmodem answers its call\n"
           "  --ata-host IP        the adapter's address (for the log)\n"
           "  --modem apple        the Apple USB Modem: the PC's softmodem (SoftV90) answers,\n"
           "                       with our dial tone (--dial-tone, --no-dial-tone)\n"
           "  --down-max BPS       cap the downstream (33600 or less = V.34 only)\n"
           "  --up-max BPS         experiment: cap the upstream the client may pick\n"
           "                       (4800-33600, steps of 2400; default 33600)\n"
           "  --info1-add-pwr-red DB  experiment: let the client transmit up to DB (0-7) dB quieter\n"
           "  --reneg-trn2d MS     experiment: TRN2d before our MP in a rate renegotiation, ms\n"
           "                       (1-2000; default 255): a client still training on it\n"
           "                       may not read the MP\n"
           "  --step-down-retrain  when the client steps the speed down, retrain fully instead\n"
           "                       (new echo canceller; at most 3 a call, 60 s apart)\n"
           "  --retrain-at SECS    test: force one full retrain SECS seconds into each call\n"
           "  --reneg-at SECS      test: force one rate renegotiation SECS seconds into each call\n"
           "  --listen FIFO        softmodem: write the call's handshake audio (8 kHz mono s16;\n"
           "                       Apple modem: from the dial tone) to this FIFO (Windows: named\n"
           "                       pipe), like a modem speaker (the GUI plays it)\n"
           "  --listen-always      keep that on for the whole call\n"
           "  --record-calls       phone adapter: save every call's line audio (last 30 min)\n"
           "                       and log; without it only dropped calls (last 30 s)\n"
           "  --captures-dir DIR   where those go, in a folder per day (default: the logs folder)\n"
           "  --sip-port / --rtp-port PORT   ports the adapter calls (default 5060 / 40000)\n"
           "  --dial-tone REGION   north-america (default; also \"standard\"), uk, europe,\n"
           "                       france or japan\n"
           "  --tone-level DBM0    dial tone level per tone (default -13; -10 for one-tone regions)\n"
           "  --dns IP[:PORT]      upstream DNS server (up to 2)\n"
           "  --local-ip IP        PC end of the link (default 10.250.250.1)\n"
           "  --dc-ip IP           Dreamcast end (default 10.250.250.2)\n"
           "  --pap                ask the Dreamcast for a login (any name works)\n"
           "  --shape FRACTION     shape downloads to FRACTION x the line speed so game packets\n"
           "                       don't wait behind a download (experimental; default 0 = off,\n"
           "                       0.85 suggested)\n"
           "  --port-forwarding    let other players reach the Dreamcast's game ports\n"
           "                       (asks the router by UPnP)\n"
           "  --no-upnp            ... but don't ask the router (you forwarded them by hand)\n"
           "  --no-fixes           no game packet fixes\n"
           "  --redirects FILE     server redirect list (default: download DreamPi's)\n"
           "  --no-redirects       ignore the redirect list\n"
           "  --no-dcnow           don't show the Dreamcast on Dreamcast Now\n"
           "  --dcnow-id ID        Dreamcast Now ID to report as (64 hex digits;\n"
           "                       default: this PC's own)\n"
           "  --vmu-dir DIR        folder for VMU saves (default: shared with the DreamDial app)\n"
           "  --no-vmu             no VMU saves page (http://vmu.local) for the Dreamcast\n"
           "  --dead-sites-to-vmu  in-game browser redirect: web pages (and dead sites) open the VMU page\n"
           "  --log-file PATH      full debug log of this run (default: per-user folder;\n"
           "                       the run before is kept as PATH.1)\n"
           "  --no-log-file        don't write one\n"
           "  -v, --verbose        debug log on the console too\n", VERSION);
}

/* Options dreamdial_gui.py may pass that this version doesn't do yet. */
static int ignored_option(const char *a, int *takes_value)
{
    static const char *const flags[] = { "--no-dns-proxy" };
    static const char *const valued[] = { "--no-such-option" };
    size_t i;
    for (i = 0; i < sizeof flags / sizeof flags[0]; i++)
        if (!strcmp(a, flags[i])) {
            *takes_value = 0;
            return 1;
        }
    for (i = 0; i < sizeof valued / sizeof valued[0]; i++)
        if (!strcmp(a, valued[i])) {
            *takes_value = 1;
            return 1;
        }
    return 0;
}

int main(int argc, char **argv)
{
    static nat_redirect_t redirects[MAX_REDIRECTS];
    daemon_config_t dc;
    static softdaemon_config_t sd;
    static char capbuf[512];
    int use_ata = 0, use_apple = 0;
    nat_config_t *nc = &dc.link.nat;
    char devbuf[64];
    static vmu_store vmu;
    static nat_service_t vmu_svc;
    static nat_portrange_t game_udp[NGAME_PORTS], game_tcp[NGAME_PORTS];
    static upnp_t upnp;
    static const char *const vmu_names[] = { "vmu.local", "vmu", "vmu.dreampi", "dreampi.vmu" };
    const char *redirect_file = NULL, *log_file = NULL, *vmu_dir = NULL, *dcnow_id_opt = NULL;
    char dcnow_id[DCNOW_ID_LEN + 1] = "", tlserr[200];
    int use_dcnow = 1, have_https = 0;
    char logbuf[520], vmubuf[480];
    int i, no_log_file = 0, no_vmu = 0, dead_to_vmu = 0, level_set = 0, ndns = 0, fixes = 1, use_redirects = 1, port_fwd = 0, use_upnp = 1, have_upnp = 0, ret;

    memset(&dc, 0, sizeof dc);
    /* phone adapter softmodem: the Dreamcast settings of src/hw/pppbridge.py */
    sd.call.max_pwr = -4.5;
    /* the adapter's digital mu-law path: the session puts out ucode_linear(u) x
     * 4000 / 8031, so gain 8031 / 4000 makes every PCM sample an exact mu-law
     * level and the adapter sends the very Ucode the Dreamcast trained on
     * (pppbridge.py, 2026-12-06). 1.4 is the Apple modem's analog value: on the
     * adapter it re-quantizes TRN1d / Jd and the downstream (phase 3 stalls). */
    sd.call.gain = 8031.0 / 4000.0;
    sd.call.v42 = sd.call.v42bis = 1;
    dc.dial_tone = 1;
    dc.tone_dbm0 = MODEM_DIAL_TONE_DBM0;
    dc.shape = 0;                               /* shaper off unless asked (experimental) */
    nc->local_ip = 0x0AFAFA01;   /* 10.250.250.1 */
    nc->dc_ip = 0x0AFAFA02;      /* 10.250.250.2 */

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        int takes;
#define NEED_VALUE() do { if (!v) { fprintf(stderr, "%s needs a value\n", a); return 2; } i++; } while (0)
        if (!strcmp(a, "--device")) {
            NEED_VALUE();
            dc.device = v;
        } else if (!strcmp(a, "--no-dial-tone")) {
            dc.dial_tone = 0;
        } else if (!strcmp(a, "--data-only")) {
            dc.data_only = 1;
        } else if (!strcmp(a, "--dial-tone")) {
            NEED_VALUE();
            if (!strcmp(v, "recording")) {
                /* the Python app's DreamPi-recording option: this program only makes its own */
                fprintf(stderr, "Note: --dial-tone recording is not in dreamdial-core; using the standard tone\n");
                dc.tone_region = NULL;
            } else if (!(dc.tone_region = modem_find_tone_region(v))) {
                fprintf(stderr, "--dial-tone: north-america, uk, europe, france or japan\n");
                return 2;
            }
        } else if (!strcmp(a, "--log-file")) {
            NEED_VALUE();
            log_file = v;
        } else if (!strcmp(a, "--vmu-dir")) {
            NEED_VALUE();
            vmu_dir = v;
        } else if (!strcmp(a, "--no-vmu")) {
            no_vmu = 1;
        } else if (!strcmp(a, "--dead-sites-to-vmu")) {
            dead_to_vmu = 1;
        } else if (!strcmp(a, "--no-log-file")) {
            no_log_file = 1;
        } else if (!strcmp(a, "--tone-level")) {
            NEED_VALUE();
            dc.tone_dbm0 = atof(v);
            level_set = 1;
            if (dc.tone_dbm0 < -40 || dc.tone_dbm0 > -3) {
                fprintf(stderr, "--tone-level: use -40 to -3\n");
                return 2;
            }
        } else if (!strcmp(a, "--dns")) {
            char ipbuf[32];
            const char *colon;
            NEED_VALUE();
            /* IP or IP:PORT (one port for both servers) */
            colon = strchr(v, ':');
            snprintf(ipbuf, sizeof ipbuf, "%.*s", colon ? (int)(colon - v) : (int)strlen(v), v);
            if (ndns >= 2 || parse_ip(ipbuf, &nc->dns[ndns]) < 0) {
                fprintf(stderr, "--dns: up to two IPv4 addresses\n");
                return 2;
            }
            if (colon) {
                unsigned long p = strtoul(colon + 1, NULL, 10);
                if (p == 0 || p > 65535) {
                    fprintf(stderr, "--dns: bad port\n");
                    return 2;
                }
                nc->dns_port = (uint16_t)p;
            }
            ndns++;
        } else if (!strcmp(a, "--local-ip") || !strcmp(a, "--dc-ip")) {
            NEED_VALUE();
            if (parse_ip(v, a[2] == 'l' ? &nc->local_ip : &nc->dc_ip) < 0) {
                fprintf(stderr, "%s: not an IPv4 address\n", a);
                return 2;
            }
        } else if (!strcmp(a, "--shape")) {
            char *end;
            NEED_VALUE();
            dc.shape = strtod(v, &end);
            if (end == v || *end || dc.shape < 0 || dc.shape > 1) {
                fprintf(stderr, "--shape: a fraction from 0 (off) to 1\n");
                return 2;
            }
        } else if (!strcmp(a, "--pap")) {
            dc.link.require_pap = 1;
        } else if (!strcmp(a, "--port-forwarding")) {
            port_fwd = 1;
        } else if (!strcmp(a, "--no-upnp")) {
            use_upnp = 0;
        } else if (!strcmp(a, "--no-fixes")) {
            fixes = 0;
        } else if (!strcmp(a, "--redirects")) {
            NEED_VALUE();
            redirect_file = v;
        } else if (!strcmp(a, "--no-redirects")) {
            use_redirects = 0;
        } else if (!strcmp(a, "--no-dcnow")) {
            use_dcnow = 0;
        } else if (!strcmp(a, "--dcnow-id")) {
            NEED_VALUE();
            if (!dcnow_valid_id(v)) {
                fprintf(stderr, "--dcnow-id: a Dreamcast Now ID is 64 hex digits\n");
                return 2;
            }
            dcnow_id_opt = v;
        } else if (!strcmp(a, "--modem")) {
            NEED_VALUE();
            if (!strcmp(v, "ata")) {
                use_ata = 1;
            } else if (!strcmp(v, "apple") || !strcmp(v, "softv90")) {
                use_apple = 1;
            } else if (strcmp(v, "at") && strcmp(v, "auto")) {
                fprintf(stderr, "--modem %s: use at (hardware modem), apple (Apple USB Modem) or ata (phone adapter)\n", v);
                return 2;
            }
        } else if (!strcmp(a, "--ata-host")) {
            NEED_VALUE();
            sd.ata_host = v;
        } else if (!strcmp(a, "--down-max")) {
            char *end;
            long bps;
            NEED_VALUE();
            bps = strtol(v, &end, 10);
            if (end == v || *end || bps < 0 || bps > 56000) {
                fprintf(stderr, "--down-max: bit/s, 0 = no cap\n");
                return 2;
            }
            if (bps && bps <= 33600)
                sd.call.v34_only = 1;       /* V.90's lowest rates are above this: V.34 only */
            else
                sd.call.down_max = (int)bps;
        } else if (!strcmp(a, "--up-max")) {
            char *end;
            long bps;
            NEED_VALUE();
            bps = strtol(v, &end, 10);
            if (*end || bps < 4800 || bps > 33600 || bps % 2400) {
                fprintf(stderr, "--up-max: 4800 to 33600, in steps of 2400 (bit/s)\n");
                return 2;
            }
            sd.call.up_max = (int)(bps / 2400);
        } else if (!strcmp(a, "--reneg-trn2d")) {
            char *end;
            long ms;
            NEED_VALUE();
            ms = strtol(v, &end, 10);
            if (*end || ms < 1 || ms > 2000) {
                fprintf(stderr, "--reneg-trn2d: 1 to 2000 (ms)\n");
                return 2;
            }
            sd.call.reneg_trn2d_ms = (unsigned)ms;
        } else if (!strcmp(a, "--step-down-retrain")) {
            sd.call.step_down_retrain = 1;
        } else if (!strcmp(a, "--retrain-at") || !strcmp(a, "--reneg-at")) {
            char *end;
            long secs;
            NEED_VALUE();
            secs = strtol(v, &end, 10);
            if (end == v || *end || secs < 1 || secs > 86400) {
                fprintf(stderr, "%s: seconds, 1-86400\n", a);
                return 2;
            }
            sd.call.force_at = (unsigned)secs;
            sd.call.force_kind = strcmp(a, "--retrain-at") ? 2 : 1;
        } else if (!strcmp(a, "--info1-add-pwr-red")) {
            char *end;
            long db;
            NEED_VALUE();
            db = strtol(v, &end, 10);
            if (end == v || *end || db < 0 || db > 7) {
                fprintf(stderr, "--info1-add-pwr-red: 0-7 dB\n");
                return 2;
            }
            sd.call.info1_add_pwr_red = (int)db;
        } else if (!strcmp(a, "--listen")) {
            NEED_VALUE();
            sd.call.listen = v;
        } else if (!strcmp(a, "--listen-always")) {
            sd.call.listen_always = 1;
        } else if (!strcmp(a, "--record-calls")) {
            sd.record_all = 1;
        } else if (!strcmp(a, "--captures-dir")) {
            NEED_VALUE();
            sd.captures_dir = v;
        } else if (!strcmp(a, "--sip-port") || !strcmp(a, "--rtp-port")) {
            unsigned long p;
            NEED_VALUE();
            p = strtoul(v, NULL, 10);
            if (p == 0 || p > 65535) {
                fprintf(stderr, "%s: a port number\n", a);
                return 2;
            }
            if (a[2] == 's')
                sd.sip_port = (uint16_t)p;
            else
                sd.rtp_port = (uint16_t)p;
        } else if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) {
            g_verbose = 1;
        } else if (!strcmp(a, "--gui")) {
            g_gui = 1;
        } else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage();
            return 0;
        } else if (ignored_option(a, &takes)) {
            if (takes)
                NEED_VALUE();
            fprintf(stderr, "Note: %s is not supported by dreamdial-core yet, ignored\n", a);
        } else {
            fprintf(stderr, "Unknown option %s (see --help)\n", a);
            return 2;
        }
#undef NEED_VALUE
    }
    if (nc->local_ip == nc->dc_ip) {
        fprintf(stderr, "--local-ip and --dc-ip must differ\n");
        return 2;
    }
    if (!ndns) {
        parse_ip("46.101.91.123", &nc->dns[0]);    /* DreamPi's defaults */
        parse_ip("209.50.50.129", &nc->dns[1]);
    }

    if (!no_log_file) {
        if (!log_file && default_log_path(logbuf, sizeof logbuf) == 0)
            log_file = logbuf;
        if (log_file)
            open_log_file(log_file);
    }
    dpc_log_set_sink(log_sink, NULL);
    if (plat_init() != 0) {
        dpc_log(LOG_ERROR, "Network start-up failed");
        return 1;
    }
    plat_stop_watch(g_gui);
    status(NULL, "state", "starting");
    dpc_log(LOG_INFO, "dreamdial-core %s", VERSION);

    /* Dreamcast Now ID: shown in the GUI even with Dreamcast Now off */
    if (dcnow_id_opt) {
        size_t k;
        for (k = 0; k <= DCNOW_ID_LEN; k++)
            dcnow_id[k] = (char)((dcnow_id_opt[k] >= 'A' && dcnow_id_opt[k] <= 'F') ? dcnow_id_opt[k] - 'A' + 'a'
                                                                                   : dcnow_id_opt[k]);
    } else if (dcnow_default_id(dcnow_id) != 0) {
        dcnow_id[0] = 0;
    }
    if (dcnow_id[0])
        status(NULL, "dcnow_id", dcnow_id);

    /* HTTPS for Dreamcast Now and the redirect list; without it both are off,
     * calls work the same */
    if (use_dcnow || (use_redirects && !redirect_file)) {
        int roots = https_init(NULL, tlserr, sizeof tlserr);
        if (roots > 0) {
            have_https = 1;
            /* the OS's DNS servers first, --dns ones if it has none */
            https_set_dns(nc->dns, (size_t)(ndns ? ndns : 2), nc->dns_port, 1);
        } else {
            dpc_log(LOG_WARN, "No HTTPS (%s): Dreamcast Now and the redirect list download are off", tlserr);
        }
    }

    if (!use_ata && !use_apple && !dc.device) {
        dc.device = find_modem(devbuf, sizeof devbuf);
        if (!dc.device) {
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
    if (!use_ata && !use_apple && access(dc.device, R_OK | W_OK) != 0 && errno == EACCES) {
        no_permission(dc.device);
        return 1;
    }
#endif
    if (!use_ata && !use_apple) {
        static char label[160];
        describe_modems(dc.device, label, sizeof label);
        if (label[0])
            dc.device_name = label;
    }
    if (g_logf)
        dpc_log(LOG_DEBUG, "Log file: %s", log_file);
    if (dc.dial_tone && !use_ata) {
        const modem_tone_region *r = dc.tone_region ? dc.tone_region : &MODEM_TONE_REGIONS[0];
        if (r->f2 <= 0 && !level_set)
            dc.tone_dbm0 += 3.0;          /* one tone: same total power as two */
        dpc_log(LOG_TECH, "Dial tone: %s at %.1f dBm0%s", r->label, dc.tone_dbm0, r->f2 > 0 ? " per tone" : "");
    }

    nc->fixes = fixes;
    if (fixes) {
        uint32_t opendns;
        parse_ip("208.67.222.222", &opendns);
        if (dnsq_a(opendns, 53, "myip.opendns.com", 3000, &nc->public_ip) == 0)
            /* not the address itself: people share screenshots of the log */
            dpc_log(LOG_INFO, "Found your public IP (for Planet Ring voice chat)");
        else
            dpc_log(LOG_INFO, "Could not find public IP; Planet Ring voice chat runs one-way");
        dpc_log(LOG_INFO, "Game packet fixes active (NBA 2K2, Planet Ring voice; GameSpy needs none)");
        status(NULL, "fixes", "on");
    } else {
        status(NULL, "fixes", "off");
    }
    if (use_redirects) {
        nc->redirects = redirects;
        nc->nredirects = load_redirects(redirect_file, have_https, redirects, MAX_REDIRECTS);
    }
    if (use_dcnow && have_https) {
        dcnow_config dn;
        memset(&dn, 0, sizeof dn);
        dn.id = dcnow_id;
        dn.status = status;
        if (!dcnow_id[0])
            dpc_log(LOG_WARN, "Dreamcast Now off: this PC has no network adapter to make an ID from (pass --dcnow-id)");
        else if (!(g_dcnow = dcnow_new(&dn)))
            dpc_log(LOG_WARN, "Dreamcast Now off (out of memory)");
    }
    if (g_dcnow) {
        dc.link.on_up = call_up;
        dc.link.on_down = call_down;
        dc.link.task_fill = call_task_fill;
        dc.link.task_done = call_task_done;
    }
    if (port_fwd) {
        size_t nu = 0, nt = 0;
        for (i = 0; i < (int)NGAME_PORTS; i++) {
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
        if (use_upnp)
            have_upnp = upnp_setup(&upnp);
    }
    if (!no_vmu) {
        if (!vmu_dir && default_vmu_dir(vmubuf, sizeof vmubuf) == 0)
            vmu_dir = vmubuf;
        if (vmu_dir) {
            /* served in this process on the PC's end of the link: no port to open */
            vmu_init(&vmu, vmu_dir);
            vmu.on_change = on_vmu_change;
            vmu_svc.port = 80;
            vmu_svc.max_request = VMU_MAX_REQUEST;
            vmu_svc.ctx = &vmu;
            vmu_svc.handle = vmu_http;
            nc->services = &vmu_svc;
            nc->nservices = 1;
            nc->local_names = vmu_names;
            nc->nlocal_names = sizeof vmu_names / sizeof vmu_names[0];
            {
                char sp[1100];
                dpc_log(LOG_INFO, "VMU saves page: http://vmu.local/ in the Dreamcast's browser (saves in %s)",
                        dpc_short_path(vmu_dir, sp, sizeof sp));
            }
            status(NULL, "vmu_url", "http://vmu.local/");
            nc->dead_names_local = plat_dead_sites;
            if (dead_to_vmu) {
                plat_set_dead_sites(1);
                dpc_log(LOG_INFO, "In-game browser redirect on: web pages open the VMU page");
            }
        } else {
            dpc_log(LOG_WARN, "VMU saves page off: no folder for the saves (pass --vmu-dir)");
        }
    }
    nc->log = nat_log;
    nc->dns_query = on_dns;
    {
        unsigned l = nc->local_ip, d = nc->dc_ip;
        dpc_log(LOG_TECH, "PPP link: PC %u.%u.%u.%u <-> Dreamcast %u.%u.%u.%u",
                l >> 24, l >> 16 & 255, l >> 8 & 255, l & 255, d >> 24, d >> 16 & 255, d >> 8 & 255, d & 255);
    }

    lwip_init();
    if (use_ata || use_apple) {
        if (use_apple) {
            const modem_tone_region *r = dc.tone_region ? dc.tone_region : &MODEM_TONE_REGIONS[0];
            static char amlog[540];
            sd.apple = 1;
            /* the Apple modem's analog line: src/hw/pppbridge.py's Dreamcast values (gain 1.4,
             * INFO0d -4.5 dBm0), and line.py's 0.5 s between the last digit and the answer */
            sd.call.gain = 1.4;
            sd.call.answer_delay_ms = 500;
            sd.apple_line.dial_tone = dc.dial_tone;
            sd.apple_line.f1 = r->f1;
            sd.apple_line.f2 = r->f2;
            sd.apple_line.tone_dbm0 = dc.tone_dbm0;
            /* applemodem's own messages (USB packets, DAA, dropouts) next to the log file */
            if (g_logf && log_file) {
                const char *sl = strrchr(log_file, '/');
                snprintf(amlog, sizeof amlog, "%.*sapplemodem.log", sl ? (int)(sl + 1 - log_file) : 0, log_file);
                sd.apple_line.log_path = amlog;
            }
        }
        sd.link = dc.link;
        sd.shape = dc.shape;
        sd.status = status;
        sd.gui = g_gui;
        sd.log_path = g_logf ? log_file : NULL;
        sd.call.ring_secs = sd.record_all ? 1800 : 30;
        if (!sd.captures_dir && default_logs_dir(capbuf, sizeof capbuf) == 0)
            sd.captures_dir = capbuf;       /* recorded calls go in the day's folder */
        ret = softdaemon_run(&sd);
    } else {
        dc.status = status;
        dc.gui = g_gui;
        ret = daemon_run(&dc);
    }
    if (have_upnp && upnp.nadded) {
        size_t n = upnp_remove_all(&upnp);
        dpc_log(LOG_INFO, "Removed %u UPnP port mappings from the router", (unsigned)n);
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
