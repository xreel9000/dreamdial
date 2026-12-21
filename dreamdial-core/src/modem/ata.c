/* ata.c - phone adapter (ATA) helpers for dreamdial-gui. See ata.h.
 *
 * Port of dreamdial/dreamdial_ata.py + the parts of src/hw/ataprov.py it uses.
 * Keep the two in step while the Python GUI still exists. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "ata.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../gui/gui.h"
#include "../net/http.h"
#include "../platform/plat.h"

const int ata_gains[ATA_NUM_GAINS] = {0, -3, -6, -9, -12};
const char *const ata_impedances[ATA_NUM_IMPEDANCES] = {
    "600", "900", "600+2.16uF", "900+2.16uF", "270+750||150nF", "220+820||120nF",
    "220+820||115nF", "370+620||310nF"};

#define MAX_REPLY (1u << 20)        /* config.xml is ~60 KB */
#define SIP_PORT 5060

/* Tests point us at a fake adapter on 127.0.0.1 (no root for ports 80/5060). */
static uint16_t test_port(const char *env, uint16_t dflt)
{
    const char *v = getenv(env);
    long n;
    char *e;
    if (!v || !*v)
        return dflt;
    n = strtol(v, &e, 10);
    return (*e || n <= 0 || n > 65535) ? dflt : (uint16_t)n;
}
static uint16_t http_port(void) { return test_port("DREAMDIAL_TEST_ATA_HTTP_PORT", 80); }
static uint16_t sip_port(void) { return test_port("DREAMDIAL_TEST_ATA_SIP_PORT", SIP_PORT); }

/* ------------------------------------------------------------------ */
/* errors                                                              */
/* ------------------------------------------------------------------ */

/* NET = couldn't talk to it (shown as "Can't reach the adapter at ..."),
 * MSG = something to show as is. */
enum { E_OK, E_NET, E_MSG };
typedef struct {
    int kind;
    char text[300];
} err_t;

/* msg may hold one "%s", replaced by arg (done by hand: msg is never a printf format). */
static int fail(err_t *e, int kind, const char *msg, const char *arg)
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

static int parse_ip(const char *s, uint32_t *ip)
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
static char *unescape(const char *s, size_t n)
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
    if (!(v = unescape(val, vl)))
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
    for (n = 1; n <= 2; n++) {
        char k[32];
        const char *reg, *user, *proxy;
        size_t pl;
        snprintf(k, sizeof k, "Register_%d_", n);
        reg = json_get_str(cfg, k, "");
        snprintf(k, sizeof k, "User_ID_%d_", n);
        user = json_get_str(cfg, k, "");
        snprintf(k, sizeof k, "Proxy_%d_", n);
        proxy = json_get_str(cfg, k, "");
        pl = strcspn(proxy, ":");
        if (ieq(reg, "yes") && *user && *proxy && (pl != strlen(server_ip) || strncmp(proxy, server_ip, pl))) {
            snprintf(why, cap, "Phone %d is signed in to a phone service (%s).", n, proxy);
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
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* MD5 (RFC 1321) for the login page's password hash                   */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t h[4];
    uint64_t len;
    uint8_t buf[64];
    size_t n;
} md5_ctx;

static uint32_t rol(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }

static void md5_block(md5_ctx *c, const uint8_t *p)
{
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int R[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
    uint32_t w[16], a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    int i;
    for (i = 0; i < 16; i++)
        w[i] = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) | ((uint32_t)p[i * 4 + 2] << 16) |
               ((uint32_t)p[i * 4 + 3] << 24);
    for (i = 0; i < 64; i++) {
        uint32_t f, t;
        int g;
        if (i < 16) {
            f = (b & cc) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & cc);
            g = (5 * i + 1) & 15;
        } else if (i < 48) {
            f = b ^ cc ^ d;
            g = (3 * i + 5) & 15;
        } else {
            f = cc ^ (b | ~d);
            g = (7 * i) & 15;
        }
        t = d;
        d = cc;
        cc = b;
        b = b + rol(a + f + K[i] + w[g], R[(i >> 4) * 4 + (i & 3)]);
        a = t;
    }
    c->h[0] += a;
    c->h[1] += b;
    c->h[2] += cc;
    c->h[3] += d;
}

static void md5_init(md5_ctx *c)
{
    c->h[0] = 0x67452301;
    c->h[1] = 0xefcdab89;
    c->h[2] = 0x98badcfe;
    c->h[3] = 0x10325476;
    c->len = 0;
    c->n = 0;
}

static void md5_add(md5_ctx *c, const void *data, size_t n)
{
    const uint8_t *p = data;
    c->len += n;
    while (n) {
        size_t take = 64 - c->n < n ? 64 - c->n : n;
        memcpy(c->buf + c->n, p, take);
        c->n += take;
        p += take;
        n -= take;
        if (c->n == 64) {
            md5_block(c, c->buf);
            c->n = 0;
        }
    }
}

static void md5_hex(md5_ctx *c, char out[33])
{
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80, len8[8];
    int i;
    md5_add(c, &pad, 1);
    pad = 0;
    while (c->n != 56)
        md5_add(c, &pad, 1);
    for (i = 0; i < 8; i++)
        len8[i] = (uint8_t)(bits >> (8 * i));
    md5_add(c, len8, 8);
    for (i = 0; i < 16; i++)
        snprintf(out + i * 2, 3, "%02x", (c->h[i / 4] >> (8 * (i % 4))) & 255);
}

void ata_login_hash(const char *pw, char out[33])
{
    /* the login page's en_value(): pw + its length as 2 digits, repeated to 64
     * characters (characters, not bytes: JavaScript/Python count UTF-8 letters) */
    char b[160];
    size_t starts[160], nch = 0, bl, i, n = strlen(pw), chars = 0;
    md5_ctx c;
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
    md5_init(&c);
    for (i = 0; i < 64; i++) {
        size_t k = i % nch, from = starts[k], to = k + 1 < nch ? starts[k + 1] : bl;
        md5_add(&c, b + from, to - from);
    }
    md5_hex(&c, out);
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
 * 3 redirects on the same adapter (as urllib does; a POST becomes a GET). */
static int http_req(const char *host, const char *method, const char *path, const char *ctype,
                    const char *data, unsigned timeout_ms, char **body, err_t *e)
{
    char cur_path[HTTP_PATH_MAX + 1];
    const char *meth = method;
    int hops;
    uint32_t ip;
    *body = NULL;
    if (parse_ip(host, &ip) < 0)
        return fail(e, E_MSG, "Type the adapter's address as numbers, like 192.168.1.50 (not \"%s\").", host);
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
        hl = http_build_request(head, sizeof head, meth, &u, "DreamDial", dl ? ctype : NULL, dl);
        if (!hl)
            return fail(e, E_NET, "bad request", NULL);
        s = plat_tcp_connect(ip, u.port);
        if (s == PLAT_BADSOCK)
            return fail(e, E_NET, "can't connect", NULL);
        if (wait_for(s, PLAT_WRITE, deadline) < 0) {
            plat_close(s);
            return fail(e, E_NET, "timed out", NULL);
        }
        if (plat_connect_error(s)) {
            plat_close(s);
            return fail(e, E_NET, "connection refused", NULL);
        }
        if (send_all(s, head, hl, deadline) < 0 || (dl && send_all(s, data, dl, deadline) < 0)) {
            plat_close(s);
            return fail(e, E_NET, "connection lost", NULL);
        }
        http_resp_init(&r, MAX_REPLY, !strcmp(meth, "HEAD"));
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
            return fail(e, E_NET, st == HTTP_MORE ? "timed out" : "bad reply", NULL);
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
                return fail(e, E_NET, "redirected elsewhere", NULL);
            }
            if (r.status != 307)
                meth = "GET";
            http_resp_free(&r);
            continue;
        }
        if (r.status >= 400) {
            char t[32];
            snprintf(t, sizeof t, "HTTP Error %d", r.status);
            http_resp_free(&r);
            return fail(e, E_NET, "%s", t);
        }
        *body = (char *)r.body;
        r.body = NULL;
        if (!*body)
            *body = calloc(1, 1);
        http_resp_free(&r);
        if (!*body)
            return fail(e, E_NET, "out of memory", NULL);
        return 0;
    }
    return fail(e, E_NET, "too many redirects", NULL);
}

/* ------------------------------------------------------------------ */
/* one Sipura-family adapter                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *host, *user, *pass;
} spa_t;

static void form_add(jbuf *b, const char *key, const char *v)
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
    form_add(&f, "submit_button", "login");
    form_add(&f, "keep_name", "0");
    form_add(&f, "enc", "1");
    form_add(&f, "user", s->user);
    form_add(&f, "pwd", enc);
    jb_add(&f, "", 1);
    if (f.err) {
        jb_free(&f);
        return fail(e, E_NET, "out of memory", NULL);
    }
    r = http_req(s->host, "POST", "/login.cgi", "application/x-www-form-urlencoded", f.p, 10000, &page, e);
    jb_free(&f);
    if (r < 0)
        return -1;
    if (strstr(page, "<title>Login Page")) {
        free(page);
        return fail(e, E_MSG, "The adapter refused the user name or password.", NULL);
    }
    free(page);
    return 0;
}

/* GET an admin page; the login page instead: log in and read again. */
static char *spa_admin(const spa_t *s, const char *path, const char *marker, err_t *e)
{
    char *t;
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
    fail(e, E_MSG, "The adapter didn't send its settings (is it a %s?).", "Cisco SPA112/SPA122");
    return NULL;
}

/* config.xml: raw text (*raw, may be NULL) + parsed. */
static json *spa_config(const spa_t *s, char **raw, err_t *e)
{
    char *t = spa_admin(s, "/admin/config.xml", "<flat-profile>", e);
    json *cfg;
    if (!t)
        return NULL;
    cfg = ata_parse_flat(t, strlen(t));
    if (!cfg) {
        free(t);
        fail(e, E_NET, "out of memory", NULL);
        return NULL;
    }
    if (raw)
        *raw = t;
    else
        free(t);
    return cfg;
}

static json *spa_status(const spa_t *s, err_t *e)
{
    char *t = spa_admin(s, "/admin/status.xml", "Elapsed_Time", e);
    json *st;
    if (!t)
        return NULL;
    st = ata_parse_status(t, strlen(t));
    free(t);
    if (!st)
        fail(e, E_NET, "out of memory", NULL);
    return st;
}

static long spa_uptime(const spa_t *s)
{
    err_t e;
    json *st = spa_status(s, &e);
    long up = st ? ata_parse_uptime(json_get_str(st, "Elapsed_Time", "")) : -1;
    json_free(st);
    return up;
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
static json *spa_resync(const spa_t *s, const json *params, const char *server_ip, err_t *e)
{
    oneshot o;
    plat_thread *th;
    char path[64], target[256], *xml, *reply = NULL;
    uint16_t port = 0;
    uint32_t me;
    int ok, tries;
    if (parse_ip(server_ip, &me) < 0) {
        fail(e, E_NET, "this PC has no address on the home network", NULL);
        return NULL;
    }
    if (!(xml = ata_profile_xml(params))) {
        fail(e, E_NET, "out of memory", NULL);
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
        fail(e, E_NET, "can't open a port on this PC", NULL);
        return NULL;
    }
    snprintf(target, sizeof target, "/admin/resync?http://%s:%u%s", server_ip, (unsigned)port, path);
    ok = 0;
    {
        char *t = spa_admin(s, "/admin/config.xml", "<flat-profile>", e);      /* make sure we're logged in */
        if (t) {
            free(t);
            if (http_req(s->host, "GET", target, NULL, NULL, 15000, &reply, e) == 0) {
                uint64_t until = plat_now_ms() + 30000;
                free(reply);
                while (!(ok = oneshot_fetched(&o)) && plat_now_ms() < until)
                    plat_sleep_ms(100);
                if (!ok)
                    fail(e, E_MSG, "The adapter never picked up the new settings. A firewall on this PC may be "
                                   "blocking it. Nothing was changed.", NULL);
                else
                    plat_sleep_ms(1000);
            }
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
                fail(e, E_NET, "out of memory", NULL);
            return bad;
        }
    }
    fail(e, E_MSG, "The adapter didn't answer again within a minute. Check its lights, then press Check settings.",
         NULL);
    return NULL;
}

/* The adapter's MAC without separators (for backup names), else its address. */
static int spa_mac(const spa_t *s, char *out, size_t cap, err_t *e)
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

static json *spa_report(const spa_t *s, int port, const char *me, int gain, const char *imp, err_t *e)
{
    json *cfg, *want, *bad, *st, *out;
    char why[300];
    long up;
    if (spa_login(s, e) < 0 || !(cfg = spa_config(s, NULL, e)))
        return NULL;
    want = ata_wanted(port, me, gain, imp);
    bad = want ? ata_check(want, cfg) : NULL;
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
        fail(e, E_NET, "out of memory", NULL);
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
    json_set_bool(out, "factory_password", !strcmp(s->user, "admin") && !strcmp(s->pass, "admin"));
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

static json *resync_result(json *params, json *bad, long uptime_before)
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

static json *spa_setup(const spa_t *s, int port, const char *me, int gain, const char *imp, const char *dir,
                       err_t *e)
{
    char *before = NULL, why[300], mac[64], first[1100], last[1100];
    json *cfg, *want, *bad, *out;
    long up;
    if (spa_login(s, e) < 0 || !(cfg = spa_config(s, &before, e)))
        return NULL;
    if (ata_provider_use(cfg, me, why, sizeof why)) {
        json_free(cfg);
        free(before);
        fail(e, E_MSG, "DreamDial won't change this adapter: it is in use by a phone company. %s", why);
        return NULL;
    }
    json_free(cfg);
    if (spa_mac(s, mac, sizeof mac, e) < 0) {
        free(before);
        return NULL;
    }
    plat_mkdir(dir);
    if (backup_path(first, sizeof first, dir, mac, "original") < 0 ||
        backup_path(last, sizeof last, dir, mac, "last") < 0) {
        free(before);
        fail(e, E_MSG, "The settings folder's name is too long.", NULL);
        return NULL;
    }
    /* the state before DreamDial ever touched it = the Undo target */
    if ((plat_file_mtime(first) < 0 && gui_write_file(first, before, strlen(before), 1) != 0) ||
        gui_write_file(last, before, strlen(before), 1) != 0) {
        free(before);
        fail(e, E_MSG, "Couldn't save a copy of the adapter's settings in %s, so nothing was changed.", dir);
        return NULL;
    }
    free(before);
    up = spa_uptime(s);
    if (!(want = ata_wanted(port, me, gain, imp))) {
        fail(e, E_NET, "out of memory", NULL);
        return NULL;
    }
    bad = spa_resync(s, want, me, e);
    out = bad ? resync_result(want, bad, up) : NULL;
    json_free(want);
    return out;
}

static json *spa_undo(const spa_t *s, const char *me, const char *dir, err_t *e)
{
    char mac[64], first[1200], *text;
    size_t n;
    json *old, *keys, *params, *bad, *out;
    int ports, p;
    size_t k;
    if (spa_mac(s, mac, sizeof mac, e) < 0)
        return NULL;
    if (backup_path(first, sizeof first, dir, mac, "original") < 0 || !(text = gui_read_file(first, MAX_REPLY, &n))) {
        fail(e, E_MSG, "There's no saved copy of this adapter's old settings.", NULL);
        return NULL;
    }
    old = ata_parse_flat(text, n);
    free(text);
    if (!old) {
        fail(e, E_NET, "out of memory", NULL);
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
        json_free(w);
    }
    params = json_new(JSON_OBJ);
    if (!keys || !params) {
        json_free(keys);
        json_free(params);
        json_free(old);
        fail(e, E_NET, "out of memory", NULL);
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
    out = bad ? resync_result(params, bad, -1) : NULL;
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
        parse_ip(towards, &ip);
    return plat_local_ip_towards(ip);
}

static int cmp_host(const void *a, const void *b)
{
    const json *x = a, *y = b;
    uint32_t i = 0, j = 0;
    parse_ip(json_get_str(x, "host", ""), &i);
    parse_ip(json_get_str(y, "host", ""), &j);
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

/* [{host, agent, model, profile, ports}] of everything that answered a SIP
 * OPTIONS. only = one address, "" = every address of this PC's /24. */
static json *find(const char *only, unsigned timeout_ms, const char *user, const char *pass, err_t *e)
{
    uint32_t me = lan_ip(only), hosts_one = 0;
    char me_s[16];
    uint16_t lport = 0;
    plat_sock s;
    json *found = json_new(JSON_ARR);
    uint64_t end;
    size_t k;
    if (!found) {
        fail(e, E_NET, "out of memory", NULL);
        return NULL;
    }
    if (*only && parse_ip(only, &hosts_one) < 0) {
        json_free(found);
        fail(e, E_MSG, "Type the adapter's address as numbers, like 192.168.1.50 (not \"%s\").", only);
        return NULL;
    }
    if (!me) {
        json_free(found);
        fail(e, E_MSG, "This PC isn't connected to a network.", NULL);
        return NULL;
    }
    ip_text(me, me_s);
    s = plat_udp_open(0, &lport);
    if (s == PLAT_BADSOCK) {
        json_free(found);
        fail(e, E_NET, "can't open a network port", NULL);
        return NULL;
    }
    {
        uint32_t first = *only ? hosts_one : (me & 0xffffff00u) + 1;
        uint32_t last = *only ? hosts_one : (me & 0xffffff00u) + 254;
        uint32_t h;
        uint64_t send_until = plat_now_ms() + 8000;
        for (h = first; h <= last && h >= first; h++) {
            char msg[700], hs[16], cid[33];
            int n;
            if (!*only && h == me)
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
            while (n > 0 && (size_t)n < sizeof msg &&
                   plat_sendto(s, msg, (size_t)n, h, sip_port()) == PLAT_AGAIN &&
                   wait_for(s, PLAT_WRITE, send_until) == 0) {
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
            json_set_int(d, "ports", 2);        /* SPA112/SPA122, until it tells us */
        } else {
            json_set_str(d, "model", agent[0] ? agent : "SIP device");
            json_set_null(d, "profile");
            json_set_null(d, "ports");
        }
        if (json_push(found, d) < 0)
            break;
        if (found->len >= 254)
            break;
    }
    plat_close(s);
    /* known models: ask the adapter itself how many ports */
    for (k = 0; k < found->len; k++) {
        json *d = &found->items[k];
        if (!strcmp(json_get_str(d, "profile", ""), "spa")) {
            spa_t sp;
            err_t e2;
            json *cfg;
            sp.host = json_get_str(d, "host", "");
            sp.user = user;
            sp.pass = pass;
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
/* manual steps                                                        */
/* ------------------------------------------------------------------ */

static json *manual_steps(const char *me, int gain, const char *imp)
{
    json *a = json_new(JSON_ARR);
    char t[600];
    if (!a)
        return NULL;
    json_push(a, json_new_str("Open the adapter's web page (type its address in a browser) and log in as the "
                              "administrator."));
    snprintf(t, sizeof t,
             "Find the settings of the phone port the Dreamcast is plugged into (often called Line, Phone, Tel or "
             "FXS, with the number printed next to the port): turn off sign-in/registration, and set the proxy or "
             "SIP server to %s, port 5060. Allow calls without registration.", me);
    json_push(a, json_new_str(t));
    json_push(a, json_new_str("Dial plan for that port: accept any digits, e.g. (xx.) or x.T"));
    json_push(a, json_new_str("Audio: G.711 \xc2\xb5-law (PCMU) only. Turn off echo cancelling, silence suppression / "
                              "VAD, comfort noise, and fax detection, T.38 and fax pass-through. If there's a 'modem "
                              "line' or 'modem mode' option, turn it on."));
    json_push(a, json_new_str("Jitter buffer: fixed and large (or 'very high'), not adaptive. RTP packet size 20 ms."));
    snprintf(t, sizeof t, "Volume to the phone (output gain): %d dB is a good start. Line impedance: %s.", gain, imp);
    json_push(a, json_new_str(t));
    json_push(a, json_new_str("Save, then restart the adapter."));
    return a;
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
        json *found = find(a->find_host, 2500, user, pass, &e);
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
        return v;
    }
    if (!a->host[0])
        return msg_reply("No phone adapter set up yet.");
    ip_text(lan_ip(a->host), me);
    if (!strcmp(cmd, "steps")) {
        v = json_new(JSON_OBJ);
        if (v) {
            json_set(v, "steps", manual_steps(me, a->gain, a->impedance));
            json_set_str(v, "me", me);
        }
        return v;
    }
    if (!strcmp(cmd, "report") && strcmp(a->profile, "spa")) {
        json *found = find(a->host, 2000, user, pass, &e);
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
    s.host = a->host;
    s.user = a->user;
    s.pass = pass;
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
    return r ? r : err_reply(&e, a->host);
}
