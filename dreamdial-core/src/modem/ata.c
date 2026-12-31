/* SPDX-License-Identifier: MPL-2.0 */
/* ata.c - phone adapter (ATA) helpers for dreamdial-gui. See ata.h.
 *
 * Port of dreamdial_ata.py (archive/python-app) + the parts of src/hw/ataprov.py it uses.
 * Keep the two in step while the Python GUI still exists. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "ata_int.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../net/http.h"
#include "../platform/plat.h"
#include "../util/file.h"
#include "../util/md5.h"

const int ata_gains[ATA_NUM_GAINS] = {0, -3, -6, -9, -12};
const int ata_levels[ATA_NUM_LEVELS] = {0, -6, -8, -10, -12};
const char *const ata_impedances[ATA_NUM_IMPEDANCES] = {
    "600", "900", "600+2.16uF", "900+2.16uF", "270+750||150nF", "220+820||120nF",
    "220+820||115nF", "370+620||310nF"};

#define SIP_PORT 5060

/* Tests point us at a fake adapter on 127.0.0.1 (no root for ports 80/5060). */
uint16_t ata_test_port(const char *env, uint16_t dflt)
{
    const char *v = getenv(env);
    long n;
    char *e;
    if (!v || !*v)
        return dflt;
    n = strtol(v, &e, 10);
    return (*e || n <= 0 || n > 65535) ? dflt : (uint16_t)n;
}
static uint16_t http_port(void) { return ata_test_port("DREAMDIAL_TEST_ATA_HTTP_PORT", 80); }
static uint16_t sip_port(void) { return ata_test_port("DREAMDIAL_TEST_ATA_SIP_PORT", SIP_PORT); }

int (*ata_https)(const https_opts *o, char **text, char *err, size_t errcap);

/* ------------------------------------------------------------------ */
/* errors                                                              */
/* ------------------------------------------------------------------ */

int ata_fail(err_t *e, int kind, const char *msg, const char *arg)
{
    const char *at = strstr(msg, "%s");
    e->kind = kind;
    if (at)
        snprintf(e->text, sizeof e->text, "%.*s%s%s", (int)(at - msg), msg, arg ? arg : "", at + 2);
    else
        snprintf(e->text, sizeof e->text, "%s", msg);
    return -1;
}

/* ------------------------------------------------------------------ */
/* small text helpers                                                  */
/* ------------------------------------------------------------------ */

static int is_word(int ch) { return isalnum((unsigned char)ch) || ch == '_'; }

int ata_parse_ip(const char *s, uint32_t *ip)
{
    unsigned a[4];
    int k, n = 0;
    char tail;
    if (sscanf(s, "%3u.%3u.%3u.%3u%n%c", &a[0], &a[1], &a[2], &a[3], &n, &tail) != 4 || s[n])
        return -1;
    for (k = 0; k < 4; k++)
        if (a[k] > 255)
            return -1;
    *ip = (a[0] << 24) | (a[1] << 16) | (a[2] << 8) | a[3];
    return 0;
}

static void ip_text(uint32_t ip, char out[16])
{
    snprintf(out, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

/* html.unescape for what these pages use: named basics + numeric. */
char *ata_unescape(const char *s, size_t n)
{
    char *out = malloc(n + 1);
    size_t i = 0, o = 0;
    if (!out)
        return NULL;
    while (i < n) {
        if (s[i] == '&') {
            static const struct { const char *name; char ch; } ents[] = {
                {"amp;", '&'}, {"lt;", '<'}, {"gt;", '>'}, {"quot;", '"'}, {"apos;", '\''}};
            size_t k, left = n - i - 1;
            int done = 0;
            for (k = 0; k < sizeof ents / sizeof ents[0]; k++) {
                size_t l = strlen(ents[k].name);
                if (left >= l && !memcmp(s + i + 1, ents[k].name, l)) {
                    out[o++] = ents[k].ch;
                    i += 1 + l;
                    done = 1;
                    break;
                }
            }
            if (!done && left >= 2 && s[i + 1] == '#') {
                size_t j = i + 2;
                unsigned long cp = 0;
                int hex = j < n && (s[j] == 'x' || s[j] == 'X'), digits = 0;
                if (hex)
                    j++;
                while (j < n && digits < 7 && (hex ? isxdigit((unsigned char)s[j]) : isdigit((unsigned char)s[j]))) {
                    cp = cp * (hex ? 16 : 10) +
                         (unsigned long)(isdigit((unsigned char)s[j]) ? s[j] - '0' : (tolower((unsigned char)s[j]) - 'a' + 10));
                    j++;
                    digits++;
                }
                if (digits && cp > 0 && cp < 0x80) {    /* ASCII only: values here are plain */
                    out[o++] = (char)cp;
                    i = (j < n && s[j] == ';') ? j + 1 : j;
                    done = 1;
                }
            }
            if (done)
                continue;
        }
        out[o++] = s[i++];
    }
    out[o] = 0;
    return out;
}

/* ------------------------------------------------------------------ */
/* parsing what the adapter sends                                      */
/* ------------------------------------------------------------------ */

static int set_kv(json *obj, const char *name, size_t nl, const char *val, size_t vl)
{
    char key[128];
    char *v;
    int r;
    if (nl >= sizeof key)
        return 0;               /* no real setting is that long: skip it */
    memcpy(key, name, nl);
    key[nl] = 0;
    if (!(v = ata_unescape(val, vl)))
        return -1;
    r = json_set_str(obj, key, v);
    free(v);
    return r;
}

/* <(\w[\w-]*)\s+ua="[^"]*">([^<]*)</\1> */
json *ata_parse_flat(const char *t, size_t n)
{
    json *obj = json_new(JSON_OBJ);
    size_t i = 0;
    if (!obj)
        return NULL;
    while (i < n) {
        size_t ns, nl, j, vs, vl;
        if (t[i] != '<') {
            i++;
            continue;
        }
        ns = j = i + 1;
        if (j >= n || !is_word(t[j])) {
            i++;
            continue;
        }
        while (j < n && (is_word(t[j]) || t[j] == '-'))
            j++;
        nl = j - ns;
        if (j >= n || !isspace((unsigned char)t[j])) {
            i++;
            continue;
        }
        while (j < n && isspace((unsigned char)t[j]))
            j++;
        if (n - j < 4 || memcmp(t + j, "ua=\"", 4)) {
            i++;
            continue;
        }
        j += 4;
        while (j < n && t[j] != '"')
            j++;
        if (n - j >= 3 && t[j + 1] == '/' && t[j + 2] == '>') {     /* <Name ua="na"/> = empty */
            if (set_kv(obj, t + ns, nl, "", 0) < 0) {
                json_free(obj);
                return NULL;
            }
            i = j + 3;
            continue;
        }
        if (n - j < 2 || t[j + 1] != '>') {
            i++;
            continue;
        }
        vs = j + 2;
        j = vs;
        while (j < n && t[j] != '<')
            j++;
        vl = j - vs;
        if (n - j < nl + 3 || t[j + 1] != '/' || memcmp(t + j + 2, t + ns, nl) || t[j + 2 + nl] != '>') {
            i++;
            continue;
        }
        if (set_kv(obj, t + ns, nl, t + vs, vl) < 0) {
            json_free(obj);
            return NULL;
        }
        i = j + 3 + nl;
    }
    return obj;
}

/* <(\w+)[^>]*>([^<]*)(?=<) */
json *ata_parse_status(const char *t, size_t n)
{
    json *obj = json_new(JSON_OBJ);
    size_t i = 0;
    if (!obj)
        return NULL;
    while (i < n) {
        size_t ns, j, vs;
        if (t[i] != '<' || i + 1 >= n || !is_word(t[i + 1])) {
            i++;
            continue;
        }
        ns = j = i + 1;
        while (j < n && is_word(t[j]))
            j++;
        {
            size_t nl = j - ns;
            while (j < n && t[j] != '>')
                j++;
            if (j >= n) {
                i++;
                continue;
            }
            if (t[j - 1] == '/') {      /* <P47/> = empty, not the line break after it */
                if (set_kv(obj, t + ns, nl, "", 0) < 0) {
                    json_free(obj);
                    return NULL;
                }
                i = j + 1;
                continue;
            }
            vs = ++j;
            while (j < n && t[j] != '<')
                j++;
            if (j >= n) {
                i++;
                continue;
            }
            if (set_kv(obj, t + ns, nl, t + vs, j - vs) < 0) {
                json_free(obj);
                return NULL;
            }
            i = j;      /* Python's regex eats this '<' and so misses a first child; we don't */
        }
    }
    return obj;
}

/* \d+:\d\d:\d\d at j -> seconds (days added by the caller), -1 if not there. */
static long hms_at(const char *s, size_t n, size_t j)
{
    long h = 0;
    int digits = 0;
    while (j < n && isdigit((unsigned char)s[j])) {
        if (h < 1000000)
            h = h * 10 + (s[j] - '0');
        j++;
        digits++;
    }
    if (!digits || n - j < 6 || s[j] != ':' || !isdigit((unsigned char)s[j + 1]) ||
        !isdigit((unsigned char)s[j + 2]) || s[j + 3] != ':' || !isdigit((unsigned char)s[j + 4]) ||
        !isdigit((unsigned char)s[j + 5]))
        return -1;
    return (h * 60 + (s[j + 1] - '0') * 10 + (s[j + 2] - '0')) * 60 + (s[j + 4] - '0') * 10 + (s[j + 5] - '0');
}

/* (?:(\d+)\s*days?\D+)?(\d+):(\d\d):(\d\d), searched like re.search */
long ata_parse_uptime(const char *s)
{
    size_t i, n;
    if (!s)
        return -1;
    n = strlen(s);
    for (i = 0; i < n; i++) {
        size_t k = i;
        long d = 0, t;
        if (!isdigit((unsigned char)s[i]))
            continue;
        while (k < n && isdigit((unsigned char)s[k])) {
            if (d < 100000)
                d = d * 10 + (s[k] - '0');
            k++;
        }
        while (k < n && isspace((unsigned char)s[k]))
            k++;
        if (n - k >= 3 && !strncmp(s + k, "day", 3)) {
            size_t q = k + 3;
            if (q < n && s[q] == 's' && q + 1 < n && !isdigit((unsigned char)s[q + 1]))
                q++;
            if (q < n && !isdigit((unsigned char)s[q])) {
                while (q < n && !isdigit((unsigned char)s[q]))
                    q++;
                if ((t = hms_at(s, n, q)) >= 0)
                    return d * 86400 + t;
            }
        }
        if ((t = hms_at(s, n, i)) >= 0)
            return t;
    }
    return -1;
}

int ata_ports_in(const json *cfg)
{
    size_t k;
    int best = 0;
    if (!cfg || cfg->type != JSON_OBJ)
        return 0;
    for (k = 0; k < cfg->len; k++) {
        const char *key = cfg->keys[k];
        const char *p = key + 12;
        long v = 0;
        int digits = 0;
        if (strncmp(key, "Line_Enable_", 12))
            continue;
        while (isdigit((unsigned char)*p) && v < 100000) {
            v = v * 10 + (*p++ - '0');
            digits++;
        }
        if (!digits || strcmp(p, "_"))
            continue;
        if (v > best)
            best = (int)v;
    }
    return best > ATA_MAX_PORTS ? ATA_MAX_PORTS : best;
}

/* ------------------------------------------------------------------ */
/* what we want the adapter to be                                      */
/* ------------------------------------------------------------------ */

json *ata_wanted(int port, const char *server_ip, int gain_db, const char *impedance)
{
    static const char *const per_line[][2] = {
        {"Modem_Line", "Yes"}, {"Echo_Canc_Enable", "No"}, {"Silence_Supp_Enable", "No"},
        {"Preferred_Codec", "G711u"}, {"Use_Pref_Codec_Only", "Yes"}, {"FAX_Enable_T38", "No"},
        {"FAX_Passthru_Method", "None"}, {"FAX_CNG_Detect_Enable", "No"}, {"FAX_V21_Detect_Enable", "No"},
        {"Network_Jitter_Level", "very high"}, {"Jitter_Buffer_Adjustment", "No"}, {"Proxy", NULL},
        {"Register", "No"}, {"Make_Call_Without_Reg", "Yes"}, {"Ans_Call_Without_Reg", "Yes"},
        {"Dial_Plan", "(xx.)"}};
    json *p = json_new(JSON_OBJ);
    size_t k;
    char key[64], num[16];
    int bad = !p;
    for (k = 0; !bad && k < sizeof per_line / sizeof per_line[0]; k++) {
        snprintf(key, sizeof key, "%s_%d_", per_line[k][0], port);
        bad |= json_set_str(p, key, per_line[k][1] ? per_line[k][1] : server_ip) < 0;
    }
    /* global on this model (both ports share them); input gain stays 0 */
    snprintf(num, sizeof num, "%d", gain_db);
    if (!bad)
        bad |= json_set_str(p, "FXS_Port_Input_Gain", "0") < 0 ||
               json_set_str(p, "FXS_Port_Output_Gain", num) < 0 ||
               json_set_str(p, "FXS_Port_Impedance", impedance) < 0 ||
               json_set_str(p, "RTP_Packet_Size", "0.020") < 0;
    if (bad) {
        json_free(p);
        return NULL;
    }
    return p;
}

static int full_double(const char *s, double *v)
{
    char *e;
    while (isspace((unsigned char)*s))
        s++;
    if (!*s)
        return 0;
    *v = strtod(s, &e);
    while (isspace((unsigned char)*e))
        e++;
    return !*e;
}

static int same_value(const char *want, const char *got)
{
    size_t a = 0, b = strlen(got), k;
    double x, y;
    while (a < b && isspace((unsigned char)got[a]))
        a++;
    while (b > a && isspace((unsigned char)got[b - 1]))
        b--;
    if (strlen(want) == b - a) {
        for (k = 0; k < b - a; k++)
            if (tolower((unsigned char)want[k]) != tolower((unsigned char)got[a + k]))
                break;
        if (k == b - a)
            return 1;
    }
    return full_double(got, &y) && full_double(want, &x) && x == y;
}

json *ata_check(const json *want, const json *cfg)
{
    json *bad = json_new(JSON_ARR);
    size_t k;
    if (!bad)
        return NULL;
    for (k = 0; k < want->len; k++) {
        const json *g = json_get(cfg, want->keys[k]);
        const char *w = want->items[k].type == JSON_STR ? want->items[k].str : "";
        if (!g || g->type != JSON_STR || !same_value(w, g->str))
            if (json_push(bad, json_new_str(want->keys[k])) < 0) {
                json_free(bad);
                return NULL;
            }
    }
    return bad;
}

static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
    return !*a && !*b;
}

int ata_provider_use(const json *cfg, const char *server_ip, char *why, size_t cap)
{
    int n;
    const char *rule, *p;
    for (n = 1; n <= 3; n++) {
        char k[32], port[8];
        const char *reg, *user, *proxy;
        size_t pl;
        snprintf(port, sizeof port, n < 3 ? "%d" : "PSTN", n);      /* SPA3102: its Line socket */
        snprintf(k, sizeof k, "Register_%s_", port);
        reg = json_get_str(cfg, k, "");
        snprintf(k, sizeof k, "User_ID_%s_", port);
        user = json_get_str(cfg, k, "");
        snprintf(k, sizeof k, "Proxy_%s_", port);
        proxy = json_get_str(cfg, k, "");
        pl = strcspn(proxy, ":");
        if (ieq(reg, "yes") && *user && *proxy && (pl != strlen(server_ip) || strncmp(proxy, server_ip, pl))) {
            if (n < 3)
                snprintf(why, cap, "Phone %d is signed in to a phone service (%s).", n, proxy);
            else
                snprintf(why, cap, "Its Line socket is signed in to a phone service (%s).", proxy);
            return 1;
        }
    }
    /* \s*(\[.*\])?\s*(https?|tftp):// */
    rule = json_get_str(cfg, "Profile_Rule", "");
    if (!ieq(json_get_str(cfg, "Provision_Enable", ""), "yes"))
        return 0;
    p = rule;
    while (isspace((unsigned char)*p))
        p++;
    if (*p == '[') {
        const char *close = strrchr(p, ']');
        if (!close)
            return 0;
        p = close + 1;
        while (isspace((unsigned char)*p))
            p++;
    }
    {
        static const char *const schemes[] = {"http://", "https://", "tftp://"};
        size_t k;
        for (k = 0; k < 3; k++) {
            size_t l = strlen(schemes[k]), j;
            for (j = 0; j < l && p[j]; j++)
                if (tolower((unsigned char)p[j]) != schemes[k][j])
                    break;
            if (j == l) {
                snprintf(why, cap, "Its settings are managed remotely (%.*s).",
                         (int)(strcspn(rule, "?") < 60 ? strcspn(rule, "?") : 60), rule);
                return 1;
            }
        }
    }
    return 0;
}

static void xml_escape(jbuf *b, const char *s)
{
    for (; *s; s++) {
        if (*s == '&')
            jb_puts(b, "&amp;");
        else if (*s == '<')
            jb_puts(b, "&lt;");
        else if (*s == '>')
            jb_puts(b, "&gt;");
        else
            jb_add(b, s, 1);
    }
}

char *ata_profile_xml(const json *params)
{
    jbuf b;
    size_t k;
    jb_init(&b);
    jb_puts(&b, "<?xml version=\"1.0\"?>\n<flat-profile>\n");
    for (k = 0; k < params->len; k++) {
        jb_printf(&b, "  <%s ua=\"na\">", params->keys[k]);
        xml_escape(&b, params->items[k].type == JSON_STR ? params->items[k].str : "");
        jb_printf(&b, "</%s>\n", params->keys[k]);
    }
    jb_puts(&b, "</flat-profile>\n");
    jb_add(&b, "", 1);
    if (b.err) {
        jb_free(&b);
        return NULL;
    }
    return b.p;
}

int ata_profile_of(const char *agent, char *model, size_t cap)
{
    /* \b(?:Cisco|Linksys)/(SPA1[12]2)\b, any case */
    size_t i, n = strlen(agent);
    static const char *const brands[] = {"cisco/", "linksys/"};
    for (i = 0; i < n; i++) {
        size_t k;
        if (i && is_word(agent[i - 1]))
            continue;
        for (k = 0; k < 2; k++) {
            size_t l = strlen(brands[k]), j;
            const char *m;
            for (j = 0; j < l && i + j < n; j++)
                if (tolower((unsigned char)agent[i + j]) != brands[k][j])
                    break;
            if (j != l)
                continue;
            m = agent + i + l;
            if (n - (i + l) >= 6 && tolower((unsigned char)m[0]) == 's' && tolower((unsigned char)m[1]) == 'p' &&
                tolower((unsigned char)m[2]) == 'a' && m[3] == '1' && (m[4] == '1' || m[4] == '2') && m[5] == '2' &&
                !is_word(m[6])) {
                snprintf(model, cap, "Cisco SPA1%c2", m[4]);
                return 1;
            }
            {
                static const char *const sipura[] = {"pap2t", "spa2102", "spa3102"};
                static const char *const names[] = {"Linksys PAP2T", "Linksys SPA2102", "Linksys SPA3102"};
                size_t x, c;
                for (x = 0; x < 3; x++) {
                    size_t ml = strlen(sipura[x]);
                    for (c = 0; c < ml && i + l + c < n; c++)
                        if (tolower((unsigned char)m[c]) != sipura[x][c])
                            break;
                    if (c == ml && !is_word(m[ml])) {
                        snprintf(model, cap, "%s", names[x]);
                        return 1;
                    }
                }
            }
            /* ATA19[12]-MPP: only the multiplatform firmware (the other one is
             * for Cisco's own phone system) */
            if (n - (i + l) >= 10 && tolower((unsigned char)m[0]) == 'a' && tolower((unsigned char)m[1]) == 't' &&
                tolower((unsigned char)m[2]) == 'a' && m[3] == '1' && m[4] == '9' && (m[5] == '1' || m[5] == '2') &&
                m[6] == '-' && tolower((unsigned char)m[7]) == 'm' && tolower((unsigned char)m[8]) == 'p' &&
                tolower((unsigned char)m[9]) == 'p') {
                snprintf(model, cap, "Cisco ATA 19%c", m[5]);
                return 1;
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* the login page's password hash                                      */
/* ------------------------------------------------------------------ */

void ata_login_hash(const char *pw, char out[33])
{
    /* the login page's en_value(): pw + its length as 2 digits, repeated to 64
     * characters (characters, not bytes: JavaScript/Python count UTF-8 letters) */
    char b[160];
    size_t starts[160], nch = 0, bl, i, n = strlen(pw), chars = 0;
    char rep[64 * sizeof b]; /* bad UTF-8 can make one "character" long */
    size_t rl = 0;
    out[0] = 0;
    if (!n)
        return;
    if (n > 128)
        n = 128;
    for (i = 0; i < n; i++)
        if (((unsigned char)pw[i] & 0xc0) != 0x80)
            chars++;
    snprintf(b, sizeof b, chars < 10 ? "%.*s0%u" : "%.*s%u", (int)n, pw, (unsigned)chars);
    bl = strlen(b);
    for (i = 0; i < bl; i++)
        if (((unsigned char)b[i] & 0xc0) != 0x80)
            starts[nch++] = i;
    for (i = 0; i < 64; i++) {
        size_t k = i % nch, from = starts[k], to = k + 1 < nch ? starts[k + 1] : bl;
        memcpy(rep + rl, b + from, to - from);
        rl += to - from;
    }
    md5_hex(rep, rl, out);
}

/* ------------------------------------------------------------------ */
/* plain HTTP to the adapter                                           */
/* ------------------------------------------------------------------ */

/* Wait until s is ready for want; 0 = ready, -1 = timed out. */
static int wait_for(plat_sock s, int want, uint64_t deadline)
{
    for (;;) {
        plat_pollent pe;
        uint64_t now = plat_now_ms();
        if (now >= deadline)
            return -1;
        pe.s = s;
        pe.want = want;
        pe.got = 0;
        plat_poll(&pe, 1, (int)(deadline - now));
        if (pe.got)
            return 0;
    }
}

static int send_all(plat_sock s, const char *p, size_t n, uint64_t deadline)
{
    while (n) {
        long r = plat_send(s, p, n);
        if (r == PLAT_AGAIN) {
            if (wait_for(s, PLAT_WRITE, deadline) < 0)
                return -1;
            continue;
        }
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* One request; *body gets the reply (malloc'd, NUL-terminated). Follows up to
 * 3 redirects on the same adapter (as urllib does; a POST becomes a GET).
 * who (may be NULL): the login, if the adapter's web server asks for one. */
int ata_http_req(web_login *who, const char *host, const char *method, const char *path, const char *ctype,
                       const char *data, unsigned timeout_ms, char **body, err_t *e)
{
    char cur_path[HTTP_PATH_MAX + 1];
    const char *meth = method;
    char challenge[HTTP_CHALLENGE_MAX] = "", auth[1024];
    int hops;
    uint32_t ip;
    *body = NULL;
    if (ata_parse_ip(host, &ip) < 0)
        return ata_fail(e, E_MSG, "Type the adapter's address as numbers, like 192.168.1.50 (not \"%s\").", host);
    snprintf(cur_path, sizeof cur_path, "%s", path);
    for (hops = 0; hops < 4; hops++) {
        http_url u;
        char head[2048];
        size_t hl, dl = (data && !strcmp(meth, "POST")) ? strlen(data) : 0;
        uint64_t deadline = plat_now_ms() + timeout_ms;
        plat_sock s;
        http_resp r;
        int st = HTTP_MORE;
        memset(&u, 0, sizeof u);
        snprintf(u.host, sizeof u.host, "%s", host);
        u.port = http_port();
        snprintf(u.path, sizeof u.path, "%s", cur_path);
        {
            const char *hdrs[3] = {NULL, NULL, NULL};
            if (who && challenge[0] && ata_web_auth(challenge, who->user, who->pass, meth, cur_path, auth,
                                                    sizeof auth) == 0) {
                hdrs[0] = "Authorization";
                hdrs[1] = auth;
            }
            hl = http_build_request_h(head, sizeof head, meth, &u, "DreamDial", dl ? ctype : NULL, dl, hdrs);
        }
        if (!hl)
            return ata_fail(e, E_NET, "bad request", NULL);
        s = plat_tcp_connect(ip, u.port);
        if (s == PLAT_BADSOCK)
            return ata_fail(e, E_NET, "can't connect", NULL);
        if (wait_for(s, PLAT_WRITE, deadline) < 0) {
            plat_close(s);
            return ata_fail(e, E_NET, "timed out", NULL);
        }
        if (plat_connect_error(s)) {
            plat_close(s);
            return ata_fail(e, E_NET, "connection refused", NULL);
        }
        if (send_all(s, head, hl, deadline) < 0 || (dl && send_all(s, data, dl, deadline) < 0)) {
            plat_close(s);
            return ata_fail(e, E_NET, "connection lost", NULL);
        }
        http_resp_init(&r, ATA_MAX_REPLY, !strcmp(meth, "HEAD"));
        while (st == HTTP_MORE) {
            uint8_t tmp[8192];
            size_t used;
            long n = plat_recv(s, tmp, sizeof tmp);
            if (n == PLAT_AGAIN) {
                if (wait_for(s, PLAT_READ, deadline) < 0)
                    break;
                continue;
            }
            if (n <= 0) {
                st = http_resp_eof(&r);
                break;
            }
            st = http_resp_feed(&r, tmp, (size_t)n, &used);
        }
        plat_close(s);
        if (st != HTTP_DONE) {
            http_resp_free(&r);
            return ata_fail(e, E_NET, st == HTTP_MORE ? "timed out" : "bad reply", NULL);
        }
        if ((r.status == 301 || r.status == 302 || r.status == 303 || r.status == 307) && r.location[0]) {
            const char *loc = r.location;
            http_url lu;
            if (loc[0] == '/') {
                snprintf(cur_path, sizeof cur_path, "%s", loc);
            } else if (!http_parse_url(loc, &lu) && !lu.tls && !strcmp(lu.host, host)) {
                snprintf(cur_path, sizeof cur_path, "%s", lu.path);
            } else {
                http_resp_free(&r);
                return ata_fail(e, E_NET, "redirected elsewhere", NULL);
            }
            if (r.status != 307)
                meth = "GET";
            http_resp_free(&r);
            continue;
        }
        if (r.status == 401 && who && r.challenge[0]) {
            who->asked = 1;
            if (!challenge[0]) {        /* answer it once */
                memcpy(challenge, r.challenge, sizeof challenge);
                http_resp_free(&r);
                continue;
            }
            http_resp_free(&r);
            return ata_fail(e, E_MSG, "The adapter refused the user name or password.", NULL);
        }
        if (r.status >= 400) {
            char t[32];
            snprintf(t, sizeof t, "HTTP Error %d", r.status);
            http_resp_free(&r);
            return ata_fail(e, E_NET, "%s", t);
        }
        *body = (char *)r.body;
        r.body = NULL;
        if (!*body)
            *body = calloc(1, 1);
        http_resp_free(&r);
        if (!*body)
            return ata_fail(e, E_NET, "out of memory", NULL);
        return 0;
    }
    return ata_fail(e, E_NET, "too many redirects", NULL);
}

static int http_req(const char *host, const char *method, const char *path, const char *ctype,
                    const char *data, unsigned timeout_ms, char **body, err_t *e)
{
    return ata_http_req(NULL, host, method, path, ctype, data, timeout_ms, body, e);
}

/* ------------------------------------------------------------------ */
/* one Sipura-family adapter                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *host, *user, *pass;
    int mpp;            /* ATA 191/192: same settings; NOT TRIED ON A REAL ONE */
    int in_url;         /* it wants the login in the address (its guide's way) */
    int sipura;         /* PAP2T / SPA2102 / SPA3102 (SIPURA_*): settings are read off the
                         * web page; NOT TRIED ON A REAL ONE */
    web_login web;      /* their web server's own login question */
} spa_t;

void ata_form_add(jbuf *b, const char *key, const char *v)
{
    static const char hexd[] = "0123456789ABCDEF";
    if (b->len)
        jb_puts(b, "&");
    jb_puts(b, key);
    jb_puts(b, "=");
    for (; *v; v++) {
        unsigned char ch = (unsigned char)*v;
        if (isalnum(ch) || ch == '_' || ch == '.' || ch == '-' || ch == '~') {
            jb_add(b, (const char *)&ch, 1);
        } else if (ch == ' ') {
            jb_puts(b, "+");
        } else {
            char t[3] = {'%', hexd[ch >> 4], hexd[ch & 15]};
            jb_add(b, t, 3);
        }
    }
}

static int spa_login(const spa_t *s, err_t *e)
{
    char enc[33], *page = NULL;
    jbuf f;
    int r;
    ata_login_hash(s->pass, enc);
    jb_init(&f);
    ata_form_add(&f, "submit_button", "login");
    ata_form_add(&f, "keep_name", "0");
    ata_form_add(&f, "enc", "1");
    ata_form_add(&f, "user", s->user);
    ata_form_add(&f, "pwd", enc);
    jb_add(&f, "", 1);
    if (f.err) {
        jb_free(&f);
        return ata_fail(e, E_NET, "out of memory", NULL);
    }
    r = http_req(s->host, "POST", "/login.cgi", "application/x-www-form-urlencoded", f.p, 10000, &page, e);
    jb_free(&f);
    if (r < 0)
        return -1;
    if (strstr(page, "<title>Login Page")) {
        free(page);
        return ata_fail(e, E_MSG, "The adapter refused the user name or password.", NULL);
    }
    free(page);
    return 0;
}

/* First login of a request, so a wrong password is reported as one. The ATA
 * 191/192 may not have this login page: spa_admin finds out. */
static int spa_enter(spa_t *s, err_t *e)
{
    return s->mpp || s->sipura ? 0 : spa_login(s, e);
}

/* path + "&xuser=..&xpassword=..", as in Cisco's ATA 191/192 guide. */
static int login_url(const spa_t *s, const char *path, char *out, size_t cap)
{
    jbuf b;
    size_t k, o = 0;
    jb_init(&b);
    jb_puts(&b, path);
    ata_form_add(&b, "xuser", s->user);
    ata_form_add(&b, "xpassword", s->pass);
    if (b.err || b.len * 3 >= cap) {
        jb_free(&b);
        return -1;
    }
    for (k = 0; k < b.len; k++) {
        if (b.p[k] == '+') {        /* a space, in an address */
            memcpy(out + o, "%20", 3);
            o += 3;
        } else {
            out[o++] = b.p[k];
        }
    }
    out[o] = 0;
    jb_free(&b);
    return 0;
}

/* The same page on an ATA 191/192: like the SPA112, else with the login in the
 * address. */
static char *mpp_admin(spa_t *s, const char *path, const char *marker, err_t *e)
{
    char *t = NULL, url[3 * HTTP_PATH_MAX];
    err_t refused;
    int no = 0;
    memset(&refused, 0, sizeof refused);
    if (!s->in_url) {
        if (http_req(s->host, "GET", path, NULL, NULL, 10000, &t, e) == 0 && strstr(t, marker))
            return t;
        free(t);
        t = NULL;
        no = spa_login(s, &refused) < 0 && refused.kind == E_MSG;
        if (!no && http_req(s->host, "GET", path, NULL, NULL, 10000, &t, e) == 0 && strstr(t, marker))
            return t;
        free(t);
        t = NULL;
    }
    if (login_url(s, path, url, sizeof url) < 0) {
        ata_fail(e, E_NET, "out of memory", NULL);
        return NULL;
    }
    if (http_req(s->host, "GET", url, NULL, NULL, 10000, &t, e) < 0) {
        if (no)
            *e = refused;
        else if (strstr(e->text, "HTTP Error 40"))
            ata_fail(e, E_MSG, "The adapter didn't let DreamDial in. Check the user name and password.", NULL);
        return NULL;
    }
    if (strstr(t, marker)) {
        s->in_url = 1;
        return t;
    }
    free(t);
    if (no)
        *e = refused;
    else
        ata_fail(e, E_MSG, "The adapter didn't send its settings. Check the user name and password. If they are right, press "
                       "Change adapter, pick it again and choose \"Show the steps instead\".", NULL);
    return NULL;
}

/* GET an admin page; the login page instead: log in and read again. */
static char *spa_admin(spa_t *s, const char *path, const char *marker, err_t *e)
{
    char *t;
    if (s->mpp)
        return mpp_admin(s, path, marker, e);
    if (http_req(s->host, "GET", path, NULL, NULL, 10000, &t, e) < 0)
        return NULL;
    if (strstr(t, marker))
        return t;
    free(t);
    if (spa_login(s, e) < 0 || http_req(s->host, "GET", path, NULL, NULL, 10000, &t, e) < 0)
        return NULL;
    if (strstr(t, marker))
        return t;
    free(t);
    ata_fail(e, E_MSG, "The adapter didn't send its settings (is it a %s?).", "Cisco SPA112/SPA122");
    return NULL;
}

/* The voice pages of a PAP2T / SPA2102 / SPA3102: all of them in one reply,
 * settings and status. raw gets the settings as a flat profile (the backup). */
static json *sipura_page(spa_t *s, char **raw, err_t *e)
{
    /* the router models keep them under /admin/voice/, the PAP2T doesn't */
    static const char *const paths[2] = {"/admin/voice/advanced", "/admin/advanced"};
    int k, first = s->sipura == SIPURA_PAP2T;
    for (k = 0; k < 2; k++) {
        char *t = NULL;
        json *cfg;
        s->web.user = s->user;
        s->web.pass = s->pass;
        if (ata_http_req(&s->web, s->host, "GET", paths[k ^ first], NULL, NULL, 10000, &t, e) < 0) {
            if (e->kind == E_NET && !strcmp(e->text, "HTTP Error 404"))
                continue;
            return NULL;
        }
        cfg = ata_parse_web(t, strlen(t));
        free(t);
        if (!cfg) {
            ata_fail(e, E_NET, "out of memory", NULL);
            return NULL;
        }
        if (json_get(cfg, "Line_Enable_1_") && json_get(cfg, "FXS_Port_Impedance")) {
            if (raw && !(*raw = ata_profile_xml(cfg))) {
                json_free(cfg);
                ata_fail(e, E_NET, "out of memory", NULL);
                return NULL;
            }
            return cfg;
        }
        json_free(cfg);
    }
    ata_fail(e, E_MSG, "DreamDial couldn't read this adapter's settings page, so nothing was changed. Press Change "
                       "adapter, pick it again and choose \"Show the steps instead\".", NULL);
    return NULL;
}

/* config.xml: raw text (*raw, may be NULL) + parsed. */
static json *spa_config(spa_t *s, char **raw, err_t *e)
{
    char *t;
    json *cfg;
    if (s->sipura)
        return sipura_page(s, raw, e);
    if (!(t = spa_admin(s, "/admin/config.xml", "<flat-profile>", e)))
        return NULL;
    cfg = ata_parse_flat(t, strlen(t));
    if (!cfg) {
        free(t);
        ata_fail(e, E_NET, "out of memory", NULL);
        return NULL;
    }
    if (raw)
        *raw = t;
    else
        free(t);
    return cfg;
}

static json *spa_status(spa_t *s, err_t *e)
{
    char *t;
    json *st;
    if (s->sipura)
        return sipura_page(s, NULL, e);
    if (!(t = spa_admin(s, "/admin/status.xml", "Elapsed_Time", e)))
        return NULL;
    st = ata_parse_status(t, strlen(t));
    free(t);
    if (!st)
        ata_fail(e, E_NET, "out of memory", NULL);
    return st;
}

static long spa_uptime(spa_t *s)
{
    err_t e;
    json *st = spa_status(s, &e);
    long up = st ? ata_parse_uptime(json_get_str(st, "Elapsed_Time", "")) : -1;
    json_free(st);
    return up;
}

/* The networks to look on: the one towards the internet first (0 = none),
 * then the others: a second network card, or no internet at all. */
#define MAX_LANS 4
static int my_lans(plat_lan out[MAX_LANS])
{
    plat_lan all[16];
    uint32_t me = plat_local_ip_towards(0xc0000201u);   /* 192.0.2.1: just "the network" */
    int na = plat_lans(all, 16), n = 0, k, j;
    if (me) {
        out[n].ip = me;
        out[n].mask = 0xffffff00u;
        for (k = 0; k < na; k++)
            if (all[k].ip == me)
                out[n].mask = all[k].mask;
        n++;
    }
    for (k = 0; k < na && n < MAX_LANS; k++) {
        for (j = 0; j < n && ((all[k].ip ^ out[j].ip) & out[j].mask); j++)
            ;
        if (j == n)
            out[n++] = all[k];
    }
    return n;
}

/* Can this device call us? Not if it's behind a router from us (this PC in a
 * virtual machine with its own network, a guest Wi-Fi). */
static int on_a_lan_with(const char *host)
{
    plat_lan all[16];
    uint32_t ip = 0;
    int n = plat_lans(all, 16), k;
    if (ata_parse_ip(host, &ip) < 0 || (ip >> 24) == 127 || !n)
        return 1;
    for (k = 0; k < n; k++)
        if (!((all[k].ip ^ ip) & all[k].mask))
            return 1;
    return 0;
}

/* First and last address to ask: the whole network up to 1022 addresses, of a
 * bigger one the 254 around us. */
static void lan_range(const plat_lan *l, uint32_t *first, uint32_t *last)
{
    uint32_t mask = l->mask == 0xfffffc00u || l->mask == 0xfffffe00u ? l->mask : 0xffffff00u;
    *first = (l->ip & mask) + 1;
    *last = (l->ip | ~mask) - 1;
}

/* ---- the one-shot web server the adapter fetches our profile from ---- */

typedef struct {
    plat_sock ls;
    const char *path;
    const char *body;
    plat_mutex *mu;
    int fetched, stop;
} oneshot;

static void oneshot_serve(oneshot *o, plat_sock c)
{
    char req[4096];
    size_t n = 0;
    uint64_t deadline = plat_now_ms() + 5000;
    while (n < sizeof req - 1) {
        long r = plat_recv(c, req + n, sizeof req - 1 - n);
        if (r == PLAT_AGAIN) {
            if (wait_for(c, PLAT_READ, deadline) < 0)
                return;
            continue;
        }
        if (r <= 0)
            return;
        n += (size_t)r;
        req[n] = 0;
        if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n"))
            break;
    }
    req[n] = 0;
    {
        size_t pl = strlen(o->path);
        char head[256];
        int ok = !strncmp(req, "GET ", 4) && !strncmp(req + 4, o->path, pl) &&
                 (req[4 + pl] == ' ' || req[4 + pl] == '?');
        if (!ok) {
            static const char nf[] = "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n\r\n";
            send_all(c, nf, sizeof nf - 1, deadline);
            return;
        }
        snprintf(head, sizeof head, "HTTP/1.0 200 OK\r\nContent-Type: text/xml\r\nContent-Length: %lu\r\n\r\n",
                 (unsigned long)strlen(o->body));
        if (send_all(c, head, strlen(head), deadline) == 0 && send_all(c, o->body, strlen(o->body), deadline) == 0) {
            plat_mutex_lock(o->mu);
            o->fetched = 1;
            plat_mutex_unlock(o->mu);
        }
    }
}

static void oneshot_thread(void *ctx)
{
    oneshot *o = ctx;
    for (;;) {
        plat_pollent pe;
        plat_sock c;
        int stop;
        plat_mutex_lock(o->mu);
        stop = o->stop;
        plat_mutex_unlock(o->mu);
        if (stop)
            return;
        pe.s = o->ls;
        pe.want = PLAT_READ;
        pe.got = 0;
        plat_poll(&pe, 1, 200);
        while ((c = plat_tcp_accept(o->ls, NULL, NULL)) != PLAT_BADSOCK) {
            oneshot_serve(o, c);
            plat_shutdown_wr(c);
            plat_close(c);
        }
    }
}

static int oneshot_fetched(oneshot *o)
{
    int f;
    plat_mutex_lock(o->mu);
    f = o->fetched;
    plat_mutex_unlock(o->mu);
    return f;
}

/* Hand the adapter a profile to load, wait for it to come back, read back.
 * -> the names that didn't take. */
static json *spa_resync(spa_t *s, const json *params, const char *server_ip, err_t *e)
{
    oneshot o;
    plat_thread *th;
    char path[64], target[3 * HTTP_PATH_MAX], *xml, *reply = NULL;
    uint16_t port = 0;
    uint32_t me;
    int ok, tries;
    if (ata_parse_ip(server_ip, &me) < 0) {
        ata_fail(e, E_NET, "this PC has no address on the home network", NULL);
        return NULL;
    }
    if (!(xml = ata_profile_xml(params))) {
        ata_fail(e, E_NET, "out of memory", NULL);
        return NULL;
    }
    memset(&o, 0, sizeof o);
    snprintf(path, sizeof path, "/dreamdial-%08x.xml", (unsigned)plat_random32());
    o.path = path;
    o.body = xml;
    o.ls = plat_tcp_listen_on(me, 0, &port);
    o.mu = plat_mutex_new();
    if (o.ls == PLAT_BADSOCK || !o.mu || !(th = plat_thread_start(oneshot_thread, &o))) {
        if (o.ls != PLAT_BADSOCK)
            plat_close(o.ls);
        if (o.mu)
            plat_mutex_free(o.mu);
        free(xml);
        ata_fail(e, E_NET, "can't open a port on this PC", NULL);
        return NULL;
    }
    snprintf(target, sizeof target, "/admin/resync?http://%s:%u%s", server_ip, (unsigned)port, path);
    ok = 0;
    {
        json *in = spa_config(s, NULL, e);      /* make sure we're logged in */
        if (in) {
            char url[3 * HTTP_PATH_MAX];
            int ask;
            json_free(in);
            if (s->in_url && login_url(s, target, url, sizeof url) == 0)
                snprintf(target, sizeof target, "%s", url);
            /* Ask up to 3 times: Windows' firewall question may still be open
             * the first time, and the adapter doesn't try again by itself. */
            for (ask = 0; ask < 3 && !ok; ask++) {
                uint64_t until;
                err_t e2;
                if (ata_http_req(s->sipura ? &s->web : NULL, s->host, "GET", target, NULL, NULL, 15000, &reply,
                                ask ? &e2 : e) < 0) {
                    if (!ask)
                        break;
                } else {
                    free(reply);
                }
                until = plat_now_ms() + (uint64_t)ata_test_port("DREAMDIAL_TEST_ATA_FETCH_MS", 20000);
                while (!(ok = oneshot_fetched(&o)) && plat_now_ms() < until)
                    plat_sleep_ms(100);
                if (!ok)
                    ata_fail(e, E_MSG, on_a_lan_with(s->host)
                             ? "The adapter never picked up the new settings. A firewall on this PC may be blocking it: "
                               "if Windows asks about DreamDial, allow it, then try again. Nothing was changed."
                             : "The adapter never picked up the new settings: this PC isn't on the same network as the "
                               "adapter. In a virtual machine, set its network to Bridged. Nothing was changed.", NULL);
            }
            if (ok)
                plat_sleep_ms(1000);
        }
    }
    plat_mutex_lock(o.mu);
    o.stop = 1;
    plat_mutex_unlock(o.mu);
    plat_thread_join(th);
    plat_close(o.ls);
    plat_mutex_free(o.mu);
    free(xml);
    if (!ok)
        return NULL;
    for (tries = 0; tries < 20; tries++) {     /* applying can make it restart: wait until it answers */
        err_t e2;
        json *cfg;
        plat_sleep_ms(3000);
        if ((cfg = spa_config(s, NULL, &e2)) != NULL) {
            json *bad = ata_check(params, cfg);
            json_free(cfg);
            if (!bad)
                ata_fail(e, E_NET, "out of memory", NULL);
            return bad;
        }
    }
    ata_fail(e, E_MSG, "The adapter didn't answer again within a minute. Check its lights, then press Check settings.",
         NULL);
    return NULL;
}

/* The adapter's MAC without separators (for backup names), else its address. */
static int spa_mac(spa_t *s, char *out, size_t cap, err_t *e)
{
    json *st = spa_status(s, e);
    const char *m;
    size_t o = 0;
    if (!st)
        return -1;
    m = json_get_str(st, "MAC_Address", "");
    if (!*m)
        m = s->host;
    for (; *m && o + 1 < cap; m++)
        if (is_word(*m))
            out[o++] = (char)tolower((unsigned char)*m);
    out[o] = 0;
    json_free(st);
    return 0;
}

static int backup_path(char *out, size_t cap, const char *dir, const char *mac, const char *which)
{
    int k = snprintf(out, cap, "%s%c%s-%s.xml", dir, PLAT_DIRSEP, mac, which);
    return (k < 0 || (size_t)k >= cap) ? -1 : 0;
}

int ata_backup(const char *dir, const char *mac, const char *text, err_t *e)
{
    char first[1100], last[1100];
    plat_mkdir(dir);
    if (backup_path(first, sizeof first, dir, mac, "original") < 0 ||
        backup_path(last, sizeof last, dir, mac, "last") < 0)
        return ata_fail(e, E_MSG, "The settings folder's name is too long.", NULL);
    /* the state before DreamDial ever touched it = the Undo target */
    if ((plat_file_mtime(first) < 0 && file_write(first, text, strlen(text), 1) != 0) ||
        file_write(last, text, strlen(text), 1) != 0)
        return ata_fail(e, E_MSG, "Couldn't save a copy of the adapter's settings in %s, so nothing was changed.", dir);
    return 0;
}

char *ata_backup_read(const char *dir, const char *mac, size_t *n, err_t *e)
{
    char first[1200], *text = NULL;
    if (backup_path(first, sizeof first, dir, mac, "original") < 0 || !(text = file_read(first, ATA_MAX_REPLY, n)))
        ata_fail(e, E_MSG, "There's no saved copy of this adapter's old settings.", NULL);
    return text;
}

const char *ata_spa_impedance(const char *imp, int mpp)
{
    if (mpp && !strcmp(imp, "370+620||310nF"))          /* its guide: use this one for New Zealand */
        return "270+750||150nF";
    if (mpp && !strcmp(imp, "220+820||120nF"))
        return "220+850||120nF";
    return imp;
}

/* What we want from this adapter as it is now (cfg). NULL with e. */
static json *spa_wanted(const spa_t *s, int port, const char *me, int gain, const char *imp, const json *cfg,
                        err_t *e)
{
    json *w;
    char le[32];
    w = ata_wanted(port, me, gain, ata_spa_impedance(imp, s->mpp));
    snprintf(le, sizeof le, "Line_Enable_%d_", port);
    if (w && json_get(cfg, le) && !ieq(json_get_str(cfg, le, ""), "yes"))      /* the port is turned off */
        json_set_str(w, le, "Yes");
    if (!w) {
        ata_fail(e, E_NET, "out of memory", NULL);
    } else if (s->sipura) {
        const char *missing = NULL;
        if (!json_get(cfg, le)) {
            ata_fail(e, E_MSG, "This adapter doesn't have that phone port, so nothing was changed.", NULL);
        } else if (ata_sipura_adjust(w, port, s->sipura, cfg, &missing) < 0) {
            ata_fail(e, E_NET, "out of memory", NULL);
        } else if (missing) {
            ata_fail(e, E_MSG, "This adapter's page has no \"%s\" setting, so nothing was changed. Press Change adapter, "
                               "pick it again and choose \"Show the steps instead\".", missing);
        } else {
            return w;
        }
        json_free(w);
        return NULL;
    }
    return w;
}

static json *spa_report(spa_t *s, int port, const char *me, int gain, const char *imp, err_t *e)
{
    json *cfg, *want, *bad, *st, *out;
    char why[300];
    long up;
    if (spa_enter(s, e) < 0 || !(cfg = spa_config(s, NULL, e)))
        return NULL;
    if (!(want = spa_wanted(s, port, me, gain, imp, cfg, e))) {
        json_free(cfg);
        return NULL;
    }
    bad = ata_check(want, cfg);
    {
        err_t e2;
        st = spa_status(s, &e2);
    }
    out = json_new(JSON_OBJ);
    if (!want || !bad || !out) {
        json_free(cfg);
        json_free(want);
        json_free(bad);
        json_free(st);
        json_free(out);
        ata_fail(e, E_NET, "out of memory", NULL);
        return NULL;
    }
    json_set_str(out, "host", s->host);
    json_set_str(out, "firmware", json_get_str(st, "Software_Version", ""));
    json_set_str(out, "mac", json_get_str(st, "MAC_Address", ""));
    up = ata_parse_uptime(json_get_str(st, "Elapsed_Time", ""));
    if (up >= 0)
        json_set_int(out, "uptime", up);
    else
        json_set_null(out, "uptime");
    json_set_int(out, "total", (int64_t)want->len);
    json_set(out, "bad", bad);
    if (ata_provider_use(cfg, me, why, sizeof why))
        json_set_str(out, "provider", why);
    else
        json_set_null(out, "provider");
    if (ata_ports_in(cfg))
        json_set_int(out, "ports", ata_ports_in(cfg));
    else
        json_set_null(out, "ports");
    /* these come with no password at all */
    json_set_bool(out, "factory_password", s->sipura ? !s->web.asked
                                           : !strcmp(s->user, "admin") && !strcmp(s->pass, "admin"));
    {
        char k[32];
        snprintf(k, sizeof k, "Hook_State_%d_", port);
        json_set_str(out, "hook", json_get_str(st, k, ""));
    }
    json_free(cfg);
    json_free(want);
    json_free(st);
    return out;
}

json *ata_result(const json *params, json *bad, long uptime_before)
{
    json *out = json_new(JSON_OBJ);
    if (!out) {
        json_free(bad);
        return NULL;
    }
    json_set_int(out, "total", (int64_t)params->len);
    json_set(out, "bad", bad);
    if (uptime_before >= 0)
        json_set_int(out, "uptime_before", uptime_before);
    else
        json_set_null(out, "uptime_before");
    return out;
}

static json *spa_setup(spa_t *s, int port, const char *me, int gain, const char *imp, const char *dir,
                       err_t *e)
{
    char *before = NULL, why[300], mac[64];
    json *cfg, *want, *bad, *out;
    long up;
    if (spa_enter(s, e) < 0 || !(cfg = spa_config(s, &before, e)))
        return NULL;
    if (ata_provider_use(cfg, me, why, sizeof why)) {
        json_free(cfg);
        free(before);
        ata_fail(e, E_MSG, "DreamDial won't change this adapter: it is in use by a phone company. %s", why);
        return NULL;
    }
    want = spa_wanted(s, port, me, gain, imp, cfg, e);
    json_free(cfg);
    if (!want || spa_mac(s, mac, sizeof mac, e) < 0 || ata_backup(dir, mac, before, e) < 0) {
        free(before);
        json_free(want);
        return NULL;
    }
    free(before);
    up = spa_uptime(s);
    bad = spa_resync(s, want, me, e);
    out = bad ? ata_result(want, bad, up) : NULL;
    json_free(want);
    return out;
}

static json *spa_undo(spa_t *s, const char *me, const char *dir, err_t *e)
{
    char mac[64], *text;
    size_t n;
    json *old, *keys, *params, *bad, *out;
    int ports, p;
    size_t k;
    if (spa_mac(s, mac, sizeof mac, e) < 0)
        return NULL;
    if (!(text = ata_backup_read(dir, mac, &n, e)))
        return NULL;
    old = ata_parse_flat(text, n);
    free(text);
    if (!old) {
        ata_fail(e, E_NET, "out of memory", NULL);
        return NULL;
    }
    /* every name DreamDial may have changed, on any port */
    keys = json_new(JSON_OBJ);
    ports = ata_ports_in(old) ? ata_ports_in(old) : 2;
    for (p = 1; keys && p <= ports; p++) {
        json *w = ata_wanted(p, me, 0, "600");
        if (!w)
            break;
        for (k = 0; k < w->len; k++)
            json_set_bool(keys, w->keys[k], 1);
        if (s->sipura) {
            for (k = 0; k < SIPURA_EXTRAS; k++) {
                char x[64];
                snprintf(x, sizeof x, "%s_%d_", ata_sipura_extras[k], p);
                json_set_bool(keys, x, 1);
            }
        }
        json_free(w);
        {   /* only turned on by us if it was off */
            char le[32];
            snprintf(le, sizeof le, "Line_Enable_%d_", p);
            if (json_get(old, le) && !ieq(json_get_str(old, le, ""), "yes"))
                json_set_bool(keys, le, 1);
        }
    }
    params = json_new(JSON_OBJ);
    if (!keys || !params) {
        json_free(keys);
        json_free(params);
        json_free(old);
        ata_fail(e, E_NET, "out of memory", NULL);
        return NULL;
    }
    /* sorted names, like the Python version */
    for (;;) {
        const char *next = NULL;
        for (k = 0; k < keys->len; k++)
            if (keys->items[k].b && json_get(old, keys->keys[k]) && (!next || strcmp(keys->keys[k], next) < 0))
                next = keys->keys[k];
        if (!next)
            break;
        json_set_str(params, next, json_get_str(old, next, ""));
        for (k = 0; k < keys->len; k++)
            if (!strcmp(keys->keys[k], next))
                keys->items[k].b = 0;
    }
    json_free(keys);
    json_free(old);
    bad = spa_resync(s, params, me, e);
    out = bad ? ata_result(params, bad, -1) : NULL;
    json_free(params);
    return out;
}

/* ------------------------------------------------------------------ */
/* find                                                                */
/* ------------------------------------------------------------------ */

static uint32_t lan_ip(const char *towards)
{
    uint32_t ip = 0xc0000201u;          /* 192.0.2.1: just "the network" */
    if (towards && *towards)
        ata_parse_ip(towards, &ip);
    return plat_local_ip_towards(ip);
}

int ata_card(uint32_t ip, uint8_t mac[6])
{
    const char *t = getenv("DREAMDIAL_TEST_ATA_MAC");   /* tests: 127.x has no network card */
    unsigned m[6];
    int k;
    if (!t || (ip >> 24) != 127)
        return plat_arp_mac(ip, mac);
    if (sscanf(t, "%2x:%2x:%2x:%2x:%2x:%2x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6)
        return -1;
    for (k = 0; k < 6; k++)
        mac[k] = (uint8_t)m[k];
    return 0;
}

static int cmp_host(const void *a, const void *b)
{
    const json *x = a, *y = b;
    uint32_t i = 0, j = 0;
    ata_parse_ip(json_get_str(x, "host", ""), &i);
    ata_parse_ip(json_get_str(y, "host", ""), &j);
    return i < j ? -1 : i > j;
}

/* The Server / User-Agent header (the first one, as in the reply). */
static void sip_agent(const char *t, char *out, size_t cap)
{
    const char *line = t;
    out[0] = 0;
    while (line && *line) {
        const char *end = strpbrk(line, "\r\n");
        size_t ll = end ? (size_t)(end - line) : strlen(line);
        size_t nl = 0;
        if (ll >= 7 && !strncmp(line, "Server:", 7))
            nl = 7;
        else if (ll >= 11 && !strncmp(line, "User-Agent:", 11))
            nl = 11;
        else if (ll >= 7) {
            /* any case */
            char low[12];
            size_t k;
            for (k = 0; k < 11 && k < ll; k++)
                low[k] = (char)tolower((unsigned char)line[k]);
            low[k] = 0;
            if (!strncmp(low, "server:", 7))
                nl = 7;
            else if (!strncmp(low, "user-agent:", 11))
                nl = 11;
        }
        if (nl) {
            size_t a = nl, b = ll;
            while (a < b && isspace((unsigned char)line[a]))
                a++;
            while (b > a && isspace((unsigned char)line[b - 1]))
                b--;
            if (b > a) {
                snprintf(out, cap, "%.*s", (int)(b - a), line + a);
                return;
            }
        }
        if (!end)
            break;
        line = end + 1;
        while (*line == '\r' || *line == '\n')
            line++;
    }
}

/* [{host, agent, model, profile, ports, far, mac}] of everything that answered a SIP
 * OPTIONS. only = one address, "" = every address of this PC's networks. */
/* The Cisco SPA112/122 and Linksys login page, for one whose phone line is
 * turned off or whose SIP answers don't reach us (a firewall on this PC). */
static void find_by_web(json *found, const char *only, const plat_lan *lans, int nlans, unsigned *opened)
{
    enum { MAX = 64 };
    plat_pollent pe[MAX];
    uint32_t ip[MAX];
    uint8_t card[6];
    int n = 0, left, k, l;
    uint64_t end;
    for (l = 0; l < nlans; l++) {
        uint32_t first = 0, last = 0, h;
        if (*only) {
            ata_parse_ip(only, &first);
            last = first;
        } else {
            lan_range(&lans[l], &first, &last);
        }
        for (h = first; h <= last && h >= first && n < MAX; h++) {
            char hs[16];
            size_t f;
            ip_text(h, hs);
            for (f = 0; f < found->len && strcmp(json_get_str(&found->items[f], "host", ""), hs); f++)
                ;
            if (f < found->len || (!*only && (h == lans[l].ip || ata_card(h, card) < 0)))
                continue;
            if ((pe[n].s = plat_tcp_connect(h, http_port())) == PLAT_BADSOCK)
                continue;
            ip[n++] = h;
        }
    }
    /* all at once; only the ones that open get asked for their page */
    end = plat_now_ms() + 2000;
    for (left = n; left > 0 && plat_now_ms() < end;) {
        plat_pollent w[MAX];
        int at[MAX], m = 0;
        for (k = 0; k < n; k++)
            if (pe[k].s != PLAT_BADSOCK) {
                w[m] = pe[k];
                w[m].want = PLAT_WRITE;
                w[m].got = 0;
                at[m++] = k;
            }
        plat_poll(w, (size_t)m, (int)(end - plat_now_ms()) > 0 ? (int)(end - plat_now_ms()) : 0);
        for (k = 0; k < m; k++) {
            char hs[16], *page = NULL;
            err_t e;
            json *d;
            int open;
            if (!w[k].got)
                continue;
            open = plat_connect_error(w[k].s) == 0;
            plat_close(w[k].s);
            pe[at[k]].s = PLAT_BADSOCK;
            left--;
            if (!open)
                continue;
            ++*opened;
            ip_text(ip[at[k]], hs);
            if (http_req(hs, "GET", "/", NULL, NULL, 2000, &page, &e) == 0 &&
                strstr(page, "Phone Adapter Configuration Utility") && (d = json_new(JSON_OBJ)) != NULL) {
                json_set_str(d, "host", hs);
                json_set_str(d, "agent", "");
                json_set_str(d, "model", "Cisco SPA112 or SPA122");
                json_set_str(d, "profile", "spa");
                json_set_int(d, "ports", 2);
                json_push(found, d);
            }
            free(page);
            end = plat_now_ms() + 2000;     /* reading a page isn't the others' waiting time */
        }
    }
    for (k = 0; k < n; k++)
        if (pe[k].s != PLAT_BADSOCK)
            plat_close(pe[k].s);
}

/* A router-type OBi's address on its LAN jack, if this PC is plugged into it:
 * the first address of one of this PC's networks, with an Obihai network card
 * and its web page open. 1 = there. */
static int obi_lan_side(char out[16])
{
    const char *test = getenv("DREAMDIAL_TEST_ATA_LAN");
    plat_lan all[16];
    int n = test ? 1 : plat_lans(all, 16), k;
    for (k = 0; k < n; k++) {
        uint32_t ip;
        uint8_t card[6];
        obi_t o;
        if (test) {
            if (ata_parse_ip(test, &ip) < 0)
                return 0;
        } else {
            ip = (all[k].ip & all[k].mask) + 1;
            if (ip == all[k].ip)
                continue;
            if (ata_card(ip, card) < 0) {       /* never talked to it: a packet makes the PC learn its card */
                uint16_t port = 0;
                plat_sock s = plat_udp_open(0, &port);
                if (s == PLAT_BADSOCK)
                    continue;
                plat_sendto(s, "", 1, ip, 9);
                plat_sleep_ms(300);
                plat_close(s);
            }
        }
        ip_text(ip, out);
        memset(&o, 0, sizeof o);
        o.host = out;
        if (obi_probe(out) && obi_answers(&o))
            return 1;
    }
    return 0;
}

/* Ciscos whose web page may be closed to us: the router types keep it off on the
 * Internet jack, and an ATA 191/192 only answers https there until told otherwise. */
static int may_be_closed(const char *model)
{
    return strstr(model, "SPA122") || strstr(model, "ATA 19") || strstr(model, "SPA2102") || strstr(model, "SPA3102");
}

/* own, own_model = the adapter user/pass are for, "" = no login saved */
static json *find(const char *only, unsigned timeout_ms, const char *own, const char *own_model, const char *user, const char *pass, char *how,
                  size_t how_cap, err_t *e)
{
    unsigned asked = 0, unsent = 0, there = 0, replies = 0, web = 0;
    uint64_t t0 = plat_now_ms();
    uint32_t hosts_one = 0;
    plat_lan lans[MAX_LANS];
    int nlans, l, round;
    uint16_t lport = 0;
    plat_sock s;
    json *found = json_new(JSON_ARR);
    uint64_t end;
    size_t k;
    if (!found) {
        ata_fail(e, E_NET, "out of memory", NULL);
        return NULL;
    }
    if (*only && ata_parse_ip(only, &hosts_one) < 0) {
        json_free(found);
        ata_fail(e, E_MSG, "Type the adapter's address as numbers, like 192.168.1.50 (not \"%s\").", only);
        return NULL;
    }
    if (*only) {
        lans[0].ip = lan_ip(only);
        nlans = lans[0].ip != 0;
    } else {
        nlans = my_lans(lans);
    }
    if (!nlans) {
        json_free(found);
        ata_fail(e, E_MSG, "This PC isn't connected to a network.", NULL);
        return NULL;
    }
    s = plat_udp_open(0, &lport);
    if (s == PLAT_BADSOCK) {
        json_free(found);
        ata_fail(e, E_NET, "can't open a network port", NULL);
        return NULL;
    }
    plat_udp_burst(s);
    /* Twice, for what gets lost; then port 5061, where the
     * Ciscos' second phone port answers (the first one may be turned off).
     * After the first round only the addresses where something is: the others
     * would each make us wait for nothing. */
    for (round = 0; round < 3; round++)
    for (l = 0; l < nlans; l++) {
        uint32_t first = hosts_one, last = hosts_one, h, me = lans[l].ip;
        uint16_t to = (uint16_t)(sip_port() + (round == 2));
        char me_s[16];
        uint64_t send_until = plat_now_ms() + (l ? 3000 : 8000);     /* the others are rarely it */
        if (round == 1 && !l)
            plat_sleep_ms(500);
        ip_text(me, me_s);
        if (!*only)
            lan_range(&lans[l], &first, &last);
        for (h = first; h <= last && h >= first; h++) {
            char msg[700], hs[16], cid[33];
            int n;
            uint8_t card[6];
            if (!*only && (h == me || (round && ata_card(h, card) < 0)))
                continue;
            ip_text(h, hs);
            snprintf(cid, sizeof cid, "%08x%08x%08x%08x", (unsigned)plat_random32(), (unsigned)plat_random32(),
                     (unsigned)plat_random32(), (unsigned)plat_random32());
            n = snprintf(msg, sizeof msg,
                         "OPTIONS sip:%s SIP/2.0\r\nVia: SIP/2.0/UDP %s:%u;branch=z9hG4bK%.12s;rport\r\n"
                         "Max-Forwards: 70\r\nFrom: <sip:dreamdial@%s>;tag=%.8s\r\nTo: <sip:%s>\r\n"
                         "Call-ID: %s@%s\r\nCSeq: 1 OPTIONS\r\nUser-Agent: DreamDial\r\nContent-Length: 0\r\n\r\n",
                         hs, me_s, (unsigned)lport, cid, me_s, cid, hs, cid, me_s);
            /* Probes to empty addresses wait for ARP and fill the send buffer:
             * wait for room like a blocking socket would (Python's does). */
            if (n > 0 && (size_t)n < sizeof msg) {
                int again = 0;
                long r;
                while ((r = plat_sendto(s, msg, (size_t)n, h, to)) < 0) {
                    if (r == PLAT_AGAIN ? wait_for(s, PLAT_WRITE, send_until) < 0 : again++ > 0)
                        break;
                    if (r != PLAT_AGAIN)
                        plat_sleep_ms(2);       /* Windows can be out of buffers for a moment */
                }
                if (!round && !(asked & 15))
                    plat_sleep_ms(10);          /* not all in one gulp: small routers drop them */
                asked += !round;
                unsent += !round && r < 0;
                there += round == 1;
            }
        }
    }
    end = plat_now_ms() + timeout_ms;
    for (;;) {
        char buf[4097], agent[256], model[64], hs[16];
        uint32_t from;
        uint16_t fport;
        long n = plat_recvfrom(s, buf, sizeof buf - 1, &from, &fport);
        json *d;
        int dup = 0;
        if (n < 0) {            /* also Windows' "port unreachable" from some host: keep going */
            if (wait_for(s, PLAT_READ, end) < 0)
                break;
            continue;
        }
        buf[n] = 0;
        replies++;
        if (strncmp(buf, "SIP/2.0", 7))
            continue;
        ip_text(from, hs);
        for (k = 0; k < found->len; k++)
            if (!strcmp(json_get_str(&found->items[k], "host", ""), hs))
                dup = 1;
        if (dup)
            continue;
        sip_agent(buf, agent, sizeof agent);
        d = json_new(JSON_OBJ);
        if (!d)
            break;
        json_set_str(d, "host", hs);
        json_set_str(d, "agent", agent);
        if (ata_profile_of(agent, model, sizeof model)) {
            json_set_str(d, "model", model);
            json_set_str(d, "profile", "spa");
            /* all of these have 2, but the SPA3102; until it tells us */
            json_set_int(d, "ports", ata_sipura_of(model) == SIPURA_3102 ? 1 : 2);
        } else {
            int gs = ata_gs_model_of(agent, model, sizeof model);
            int obi = gs >= 0 ? -1 : ata_obi_model_of(agent, model, sizeof model);
            json_set_str(d, "model", gs >= 0 || obi >= 0 ? model : agent[0] ? agent : "SIP device");
            if (gs > 0) {
                json_set_str(d, "profile", "gs");
                json_set_int(d, "ports", gs);
            } else if (obi > 0) {
                json_set_str(d, "profile", "obi");
                json_set_int(d, "ports", obi);
            } else {
                json_set_null(d, "profile");
                json_set_null(d, "ports");
            }
        }
        if (json_push(found, d) < 0)
            break;
        if (found->len >= 254)
            break;
    }
    plat_close(s);
    for (k = 0; k < found->len && json_get_str(&found->items[k], "profile", "")[0] == 0; k++)
        ;
    if (k == found->len)
        find_by_web(found, only, lans, nlans, &web);
    if (how)
        snprintf(how, how_cap, "asked %u address%s (%u not sent), %u on the network, %u repl%s, %u web page%s, %.1f s", asked,
                 asked == 1 ? "" : "es", unsent, there, replies, replies == 1 ? "y" : "ies", web, web == 1 ? "" : "s",
                 (double)(plat_now_ms() - t0) / 1000);
    /* A new Grandstream or OBi doesn't answer SIP until a phone account is turned on.
     * Our probes made the PC learn everybody's network card: look for theirs. */
    for (l = 0; l < nlans; l++) {
        uint32_t first = hosts_one, last = hosts_one, h, me = lans[l].ip;
        if (!*only)
            lan_range(&lans[l], &first, &last);
        for (h = first; h <= last && h >= first && found->len < 254; h++) {
            char hs[16], model[64];
            int known = 0, kind = -1, obi;
            json *d;
            ip_text(h, hs);
            for (k = 0; k < found->len; k++)
                known |= !strcmp(json_get_str(&found->items[k], "host", ""), hs);
            if (known || (!*only && h == me))
                continue;
            if ((obi = obi_probe(hs)) != 0)
                snprintf(model, sizeof model, "Obihai OBi adapter");
            else if ((kind = gs_probe(hs, model, sizeof model)) < 0)
                continue;
            if (!(d = json_new(JSON_OBJ)))
                break;
            json_set_str(d, "host", hs);
            json_set_str(d, "agent", "");
            json_set_str(d, "model", model);
            if (obi || kind > 0)
                json_set_str(d, "profile", obi ? "obi" : "gs");
            else
                json_set_null(d, "profile");
            json_set_null(d, "ports");
            if (json_push(found, d) < 0)
                break;
        }
    }
    /* tells two of the same model apart (it's on the sticker underneath) */
    for (k = 0; k < found->len; k++) {
        uint32_t ip = 0;
        uint8_t m[6];
        char t[18];
        ata_parse_ip(json_get_str(&found->items[k], "host", ""), &ip);
        json_set_bool(&found->items[k], "far", !on_a_lan_with(json_get_str(&found->items[k], "host", "")));
        if (ata_card(ip, m) == 0) {
            snprintf(t, sizeof t, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
            json_set_str(&found->items[k], "mac", t);
        } else {
            json_set_null(&found->items[k], "mac");
        }
    }
    /* an OBi202's web page is closed to the home network at first (OBi200s have one jack) */
    for (k = 0; k < found->len; k++) {
        json *d = &found->items[k];
        obi_t o;
        memset(&o, 0, sizeof o);
        o.host = json_get_str(d, "host", "");
        if ((!strcmp(json_get_str(d, "profile", ""), "obi") ? !strstr(json_get_str(d, "model", ""), "OBi200")
             : !strcmp(json_get_str(d, "profile", ""), "spa") && may_be_closed(json_get_str(d, "model", ""))) &&
            !obi_answers(&o))       /* only "does a web page answer?": the same for every make */
            json_set_bool(d, "locked", 1);
    }
    /* our own adapter: ask it how many ports it has. The others only get our
     * login if the user picks one and types it: the model table will do */
    for (k = 0; k < found->len; k++) {
        json *d = &found->items[k];
        if (*own && !strcmp(json_get_str(d, "host", ""), own) && !strcmp(json_get_str(d, "model", ""), own_model) &&
            !strcmp(json_get_str(d, "profile", ""), "spa")) {
            spa_t sp;
            err_t e2;
            json *cfg;
            memset(&sp, 0, sizeof sp);
            sp.host = json_get_str(d, "host", "");
            sp.user = user;
            sp.pass = pass;
            sp.sipura = ata_sipura_of(json_get_str(d, "model", ""));
            if (strstr(json_get_str(d, "model", ""), "ATA 19"))
                continue;   /* both have 2; don't use up a login try */
            if ((cfg = spa_config(&sp, NULL, &e2)) != NULL) {
                if (ata_ports_in(cfg))
                    json_set_int(d, "ports", ata_ports_in(cfg));
                json_free(cfg);
            }               /* locked with another password: the model table will do */
        }
    }
    if (found->len > 1)
        qsort(found->items, found->len, sizeof(json), cmp_host);
    return found;
}

/* ------------------------------------------------------------------ */
/* the commands                                                        */
/* ------------------------------------------------------------------ */

static json *err_reply(const err_t *e, const char *host)
{
    json *v = json_new(JSON_OBJ);
    char t[512];
    if (!v)
        return NULL;
    if (e->kind == E_MSG)
        snprintf(t, sizeof t, "%s", e->text);
    else
        snprintf(t, sizeof t, "Can't reach the adapter at %s (%s).", host && *host ? host : "?", e->text);
    json_set_str(v, "error", t);
    return v;
}

static json *msg_reply(const char *msg)
{
    json *v = json_new(JSON_OBJ);
    if (v)
        json_set_str(v, "error", msg);
    return v;
}

json *ata_command(const char *cmd, const ata_args *a)
{
    err_t e;
    char me[16];
    const char *pass = a->pass[0] ? a->pass : "admin";
    const char *user = a->user[0] ? a->user : "admin";
    spa_t s;
    json *r, *v;
    memset(&e, 0, sizeof e);

    if (!strcmp(cmd, "find")) {
        char how[160] = "";
        json *found = find(a->find_host, 2500, a->pass[0] ? a->host : "", a->model, user, pass, how,
                           sizeof how, &e);
        if (!found)
            return err_reply(&e, a->find_host);
        ip_text(lan_ip(found->len ? json_get_str(&found->items[0], "host", "") : NULL), me);
        v = json_new(JSON_OBJ);
        if (!v) {
            json_free(found);
            return NULL;
        }
        json_set(v, "found", found);
        json_set_str(v, "me", me);
        json_set_str(v, "how", how);            /* for the log */
        {   /* where we looked, to say so when nothing was there */
            plat_lan lans[MAX_LANS];
            json *nets = json_new(JSON_ARR);
            int n = my_lans(lans), k;
            for (k = 0; nets && k < n; k++) {
                char t[16];
                uint32_t first, last;
                lan_range(&lans[k], &first, &last);
                ip_text(first - 1, t);
                json_push(nets, json_new_str(t));
            }
            if (nets)
                json_set(v, "nets", nets);
        }
        return v;
    }
    if (!strcmp(cmd, "lanside") || !strcmp(cmd, "unlock")) {
        char host[16] = "";
        int there = obi_lan_side(host);
        obi_t o;
        if (!strcmp(cmd, "lanside")) {
            if ((v = json_new(JSON_OBJ)) != NULL)
                json_set_bool(v, "there", there);
            return v;
        }
        if (!there)
            return msg_reply("This PC isn't connected to the adapter's LAN jack.");
        memset(&o, 0, sizeof o);
        o.host = host;
        o.user = user;
        o.pass = pass;
        if ((r = obi_unlock(&o, &e)) != NULL)
            return r;
        r = err_reply(&e, host);
        if (r && strstr(e.text, "refused the user name"))
            json_set_bool(r, "login", 1);
        return r;
    }
    if (!a->host[0] && strcmp(cmd, "steps"))        /* the guide can be read before */
        return msg_reply("No phone adapter (ATA) set up yet.");
    ip_text(lan_ip(a->host), me);
    if (!strcmp(cmd, "steps")) {
        if (!strcmp(me, "0.0.0.0"))
            snprintf(me, sizeof me, "this PC's IP");
        v = json_new(JSON_OBJ);
        if (v) {
            json_set(v, "steps", ata_guide(a->model, a->port, me, a->gain, a->impedance));
            json_set_str(v, "me", me);
        }
        return v;
    }
    if (!strcmp(a->profile, "gs") && strcmp(cmd, "steps")) {
        gs_t g;
        memset(&g, 0, sizeof g);
        g.host = a->host;
        g.user = user;
        g.pass = pass;
        if (!strcmp(cmd, "report")) {
            r = gs_report(&g, a->port, me, a->gain, a->impedance, &e);
            if (r)
                json_set_str(r, "me", me);
        } else if (!strcmp(cmd, "uptime")) {    /* only "back yet?": 0 = it answers */
            r = json_new(JSON_OBJ);
            if (r && gs_answers(&g))
                json_set_int(r, "uptime", 0);
            else if (r)
                json_set_null(r, "uptime");
            return r;
        } else if (!strcmp(cmd, "setup")) {
            r = gs_setup(&g, a->port, me, a->gain, a->impedance, a->backup_dir, &e);
        } else if (!strcmp(cmd, "undo")) {
            r = gs_undo(&g, me, a->backup_dir, &e);
        } else {
            return msg_reply("unknown request");
        }
        return r ? r : err_reply(&e, a->host);
    }
    if (!strcmp(a->profile, "obi")) {
        obi_t o;
        memset(&o, 0, sizeof o);
        o.host = a->host;
        o.user = user;
        o.pass = pass;
        if (!strcmp(cmd, "report")) {
            r = obi_report(&o, a->port, me, a->gain, a->impedance, &e);
            if (r)
                json_set_str(r, "me", me);
        } else if (!strcmp(cmd, "uptime")) {    /* only "back yet?", as above */
            r = json_new(JSON_OBJ);
            if (r && obi_answers(&o))
                json_set_int(r, "uptime", 0);
            else if (r)
                json_set_null(r, "uptime");
            return r;
        } else if (!strcmp(cmd, "setup")) {
            r = obi_setup(&o, a->port, me, a->gain, a->impedance, a->backup_dir, &e);
        } else if (!strcmp(cmd, "undo")) {
            r = obi_undo(&o, a->backup_dir, &e);
        } else {
            return msg_reply("unknown request");
        }
        return r ? r : err_reply(&e, a->host);
    }
    if (!strcmp(cmd, "report") && strcmp(a->profile, "spa")) {
        json *found = find(a->host, 2000, "", "", user, pass, NULL, 0, &e);
        if (!found)
            return err_reply(&e, a->host);
        v = json_new(JSON_OBJ);
        if (v) {
            json_set_str(v, "host", a->host);
            json_set_bool(v, "manual", 1);
            json_set_bool(v, "reachable", found->len > 0);
            json_set_str(v, "me", me);
        }
        json_free(found);
        return v;
    }
    memset(&s, 0, sizeof s);
    s.host = a->host;
    s.user = user;
    s.pass = pass;
    s.mpp = strstr(a->model, "ATA 19") != NULL;
    s.sipura = ata_sipura_of(a->model);
    if (!strcmp(cmd, "report")) {
        r = spa_report(&s, a->port, me, a->gain, a->impedance, &e);
        if (r)
            json_set_str(r, "me", me);
    } else if (!strcmp(cmd, "uptime")) {
        long up = spa_uptime(&s);
        r = json_new(JSON_OBJ);
        if (r) {
            if (up >= 0)
                json_set_int(r, "uptime", up);
            else
                json_set_null(r, "uptime");
        }
        return r;
    } else if (!strcmp(cmd, "setup")) {
        r = spa_setup(&s, a->port, me, a->gain, a->impedance, a->backup_dir, &e);
    } else if (!strcmp(cmd, "undo")) {
        r = spa_undo(&s, me, a->backup_dir, &e);
    } else {
        return msg_reply("unknown request");
    }
    if (!r && e.kind == E_NET && may_be_closed(a->model)) {
        /* the web page may be closed to us */
        char t[500];
        snprintf(t, sizeof t, "Can't reach the adapter at %s (%s). %s", a->host, e.text,
                 s.sipura ? "Its web page may be off: on a phone plugged into it, dial ****, then 7932#, and press 1."
                 : strstr(a->model, "ATA 191") ? "In its settings, Web Access Management must allow HTTP."
                 : "Its web page may be closed on the Internet jack. Press Change adapter and find it again to unlock it.");
        return msg_reply(t);
    }
    return r ? r : err_reply(&e, a->host);
}
