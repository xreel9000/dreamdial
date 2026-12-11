/* main.c - dreampi-core: DreamPi for a PC with a hardware (AT) modem.
 * Lets a Dreamcast get online through this PC: plays dial tone, answers,
 * runs PPP and shares the PC's internet connection, all in user space.
 *
 * With --gui it prints "@@key value" status lines for dreampi_gui.py and
 * stops on a "stop" line or end of stdin, like dreampi_linux.py. */
#define _POSIX_C_SOURCE 200809L

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lwip/init.h"

#include "daemon.h"
#include "dnsq.h"
#include "log.h"
#include "modem.h"
#include "plat.h"

#define VERSION "0.1"
#define MAX_REDIRECTS 512

static int g_gui, g_verbose;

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
    static const char *const names[] = { "DEBUG", "INFO", "WARNING", "ERROR" };
    char ts[16] = "";
    time_t t = time(NULL);
    struct tm tmv;
    (void)ctx;
    if (level == LOG_DEBUG && !g_verbose)
        return;
#ifdef _WIN32
    if (localtime_s(&tmv, &t) == 0)
#else
    if (localtime_r(&t, &tmv))
#endif
        strftime(ts, sizeof ts, "%H:%M:%S", &tmv);
    printf("%s %-7s %s\n", ts, names[level < 0 ? 0 : level > 3 ? 3 : level], msg);
    fflush(stdout);
}

static void nat_log(void *ctx, int level, const char *msg)
{
    (void)ctx;
    dpc_log(level, "%s", msg);
}

static void on_dns(void *ctx, const char *name)
{
    (void)ctx;
    dpc_log(LOG_INFO, "Dreamcast looked up %s", name);
    status(NULL, "dns", name);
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

static int is_private(uint32_t ip)
{
    return (ip >> 24) == 10 || (ip >> 24) == 127 || (ip >> 24) == 0 ||
           (ip >> 20) == (172u << 4 | 1) || (ip >> 16) == (192u << 8 | 168) ||
           (ip >> 16) == (169u << 8 | 254);
}

/* DreamPi's dcnat.txt: "old new [port] [tcp|udp]" per line. Targets on
 * private networks are skipped (only reachable through DreamPi's DCNet VPN). */
static size_t load_redirects(const char *path, nat_redirect_t *out, size_t max)
{
    char line[256];
    size_t n = 0;
    FILE *f = fopen(path, "r");
    if (!f) {
        dpc_log(LOG_WARN, "Can't read the redirect list %s", path);
        return 0;
    }
    while (n < max && fgets(line, sizeof line, f)) {
        char a[64], b[64], c[32] = "", d[32] = "";
        uint32_t from, to;
        if (sscanf(line, "%63s %63s %31s %31s", a, b, c, d) < 2)
            continue;
        if (parse_ip(a, &from) < 0 || parse_ip(b, &to) < 0 || is_private(to))
            continue;
        out[n].from_ip = from;
        out[n].to_ip = to;
        out[n].port = 0;
        out[n].proto = 6;
        if (c[0] >= '0' && c[0] <= '9') {
            unsigned long p = strtoul(c, NULL, 10);
            out[n].port = p <= 65535 ? (uint16_t)p : 0;
        }
        if (!strcmp(d, "udp") || !strcmp(d, "UDP"))
            out[n].proto = 17;
        n++;
    }
    fclose(f);
    dpc_log(LOG_INFO, "Loaded %u server redirects", (unsigned)n);
    return n;
}

/* Inbound UDP game ports (DreamPi's list; the TCP ones are not done yet). */
static const nat_portrange_t GAME_UDP[] = {
    { 1028, 1028 },   /* Planet Ring */
    { 1285, 1285 },   /* Planet Ring */
    { 3512, 3512 },   /* The Next Tetris: Online Edition */
    { 6001, 6001 },   /* Ooga Booga */
    { 6500, 6500 },   /* PBA Tour Bowling 2001 / Starlancer */
    { 7648, 7648 },   /* Planet Ring */
    { 7980, 7980 },   /* Alien Front Online */
    { 9789, 9789 },   /* ChuChu Rocket! */
    { 13139, 13139 }, /* PBA Tour Bowling 2001 */
    { 13713, 13713 }, /* World Series Baseball 2K2 */
    { 37171, 37171 }, /* World Series Baseball 2K2 */
    { 2300, 2400 },   /* PBA Tour Bowling 2001 / Starlancer */
};

static const char *find_modem(char *buf, size_t cap)
{
#ifdef _WIN32
    int i;
    for (i = 1; i <= 32; i++) {
        snprintf(buf, cap, "\\\\.\\COM%d", i);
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
            if (!(f = fopen(buf, "r")))
                continue;
            fclose(f);
            dpc_log(LOG_INFO, "Probing %s ...", buf);
            if (modem_probe(buf))
                return buf;
        }
#endif
    return NULL;
}

static void usage(void)
{
    printf("dreampi-core %s - lets a Dreamcast get online through this PC and a modem\n\n"
           "  --device PATH        modem (default: find one)\n"
           "  --no-dial-tone       play silence instead (Dreamcast set to blind dial)\n"
           "  --data-only          modem without voice mode: answer blind\n"
           "  --tone-level DBM0    dial tone level per tone (default -13)\n"
           "  --dns IP[:PORT]      upstream DNS server (up to 2)\n"
           "  --local-ip IP        PC end of the link (default 10.250.250.1)\n"
           "  --dc-ip IP           Dreamcast end (default 10.250.250.2)\n"
           "  --pap                ask the Dreamcast for a login (any name works)\n"
           "  --port-forwarding    let other players reach the Dreamcast's game ports\n"
           "  --no-fixes           no game packet fixes\n"
           "  --redirects FILE     server redirect list (dcnat.txt)\n"
           "  --no-redirects       ignore the redirect list\n"
           "  -v, --verbose        debug log\n", VERSION);
}

/* Options dreampi_gui.py may pass that this version doesn't do yet. */
static int ignored_option(const char *a, int *takes_value)
{
    static const char *const flags[] = { "--no-dcnow", "--listen-always", "--record-calls", "--no-vmu",
                                         "--no-dns-proxy" };
    static const char *const valued[] = { "--dcnow-id", "--listen", "--vmu-dir", "--shape", "--dial-tone" };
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
    nat_config_t *nc = &dc.link.nat;
    char devbuf[64];
    const char *redirect_file = NULL;
    int i, ndns = 0, fixes = 1, use_redirects = 1, port_fwd = 0, ret;

    memset(&dc, 0, sizeof dc);
    dc.dial_tone = 1;
    dc.tone_dbm0 = MODEM_DIAL_TONE_DBM0;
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
        } else if (!strcmp(a, "--tone-level")) {
            NEED_VALUE();
            dc.tone_dbm0 = atof(v);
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
        } else if (!strcmp(a, "--pap")) {
            dc.link.require_pap = 1;
        } else if (!strcmp(a, "--port-forwarding")) {
            port_fwd = 1;
        } else if (!strcmp(a, "--no-fixes")) {
            fixes = 0;
        } else if (!strcmp(a, "--redirects")) {
            NEED_VALUE();
            redirect_file = v;
        } else if (!strcmp(a, "--no-redirects")) {
            use_redirects = 0;
        } else if (!strcmp(a, "--modem")) {
            NEED_VALUE();
            if (strcmp(v, "at") && strcmp(v, "auto")) {
                fprintf(stderr, "--modem %s: this version only drives hardware (AT) modems\n", v);
                return 2;
            }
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
            fprintf(stderr, "Note: %s is not supported by dreampi-core yet, ignored\n", a);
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

    dpc_log_set_sink(log_sink, NULL);
    if (plat_init() != 0) {
        dpc_log(LOG_ERROR, "Network start-up failed");
        return 1;
    }
    plat_stop_watch(g_gui);
    status(NULL, "state", "starting");
    dpc_log(LOG_INFO, "dreampi-core %s", VERSION);

    if (!dc.device) {
        dc.device = find_modem(devbuf, sizeof devbuf);
        if (!dc.device) {
            status(NULL, "error", "No modem found");
            dpc_log(LOG_ERROR, "No modem found. Plug it in, or pass --device");
            return 1;
        }
    }
    dpc_log(LOG_INFO, "Using modem %s", dc.device);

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
    if (use_redirects && redirect_file) {
        nc->redirects = redirects;
        nc->nredirects = load_redirects(redirect_file, redirects, MAX_REDIRECTS);
    }
    if (port_fwd) {
        nc->udp_fwd = GAME_UDP;
        nc->nudp_fwd = sizeof GAME_UDP / sizeof GAME_UDP[0];
        dpc_log(LOG_INFO, "Port forwarding: UDP game ports go to the Dreamcast "
                "(forward them on your router too; TCP game ports and UPnP are not done yet)");
    }
    nc->log = nat_log;
    nc->dns_query = on_dns;
    {
        unsigned l = nc->local_ip, d = nc->dc_ip;
        dpc_log(LOG_INFO, "PPP link: PC %u.%u.%u.%u <-> Dreamcast %u.%u.%u.%u",
                l >> 24, l >> 16 & 255, l >> 8 & 255, l & 255, d >> 24, d >> 16 & 255, d >> 8 & 255, d & 255);
    }

    lwip_init();
    dc.status = status;
    ret = daemon_run(&dc);
    dpc_log(LOG_INFO, "Cleaned up. Bye!");
    status(NULL, "state", "stopped");
    return ret;
}
