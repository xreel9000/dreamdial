/* SPDX-License-Identifier: MPL-2.0 */
/* ata_gs.c - automatic setup of the Grandstream HT801 V2, HT802 V2,
 * HT812 V2, HT814 V2 and HT818 V2.
 *
 * Settings are numbered "P-values"; the numbers and their meaning come from
 * Grandstream's own configuration template (config-template.zip,
 * ht80x_v2_config_1.0.15.7.txt and ht81x_v2_config_1.0.15.7.txt). The web page of these models talks to
 * /cgi-bin/ with small JSON replies:
 *
 *   POST dologin           username, P2 = base64(password)
 *                          -> session_id cookie + session_token, both needed
 *   POST api.values.get    request=P89:P67 -> {"body": {"P89": ...}}
 *   GET  download_cfg_xml  every setting as <Pn>value</Pn> (no passwords)
 *   POST api.values.post   P47=..&apply=1 -> saved; may hand out a new token
 *   POST rs                restart
 *
 * The HT81x V2 uses the same numbers, but there they belong to two "profiles",
 * and each phone port says which one it uses. DreamDial does ports 1 and 2:
 * port 1 with profile 1, port 2 with profile 2. Their web page answers on the
 * Internet jack as long as the address there is a private one (P190 = auto).
 *
 * The first HT801/HT802/HT81x (and older software) has another web page we have no
 * confirmed way to save settings through: those get written steps.
 *
 * NOT TRIED ON A REAL ADAPTER YET (2026-12-22): written from the template and
 * from what others found on real HT802 V2 / HT812 V2 units, tested against
 * tests/fake_gs.py. So: log in once per action (five wrong logins lock the
 * adapter), check the model first, save a copy, read everything back. */
#include "ata_int.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OLDER_WEB_PAGE "This Grandstream has the older kind of web page, which DreamDial can't change by itself. " \
                       "Press Change adapter, pick it again and choose \"Show the steps instead\"."

/* ------------------------------------------------------------------ */
/* the settings                                                        */
/* ------------------------------------------------------------------ */

enum { V_TEXT, V_SERVER, V_GAIN, V_LINE, V_PROFILE };
enum { ANY, HT80, HT81 };        /* which models have it */
typedef struct {
    const char *key[2];         /* phone port (HT81x: profile) 1, 2 */
    int kind;
    const char *value;
    int must;                   /* no calls without it: refuse an adapter that lacks it */
    const char *label;
    int models;
} setting;

static const setting settings[] = {
    {{"P271", "P401"}, V_TEXT, "1", 1, "Account active", ANY},
    {{"P47", "P747"}, V_SERVER, NULL, 1, "SIP server", ANY},
    {{"P48", "P748"}, V_TEXT, "", 0, "Outbound proxy", ANY},
    {{"P35", "P735"}, V_TEXT, "dreamcast", 1, "SIP user ID", HT80},
    {{"P4060", "P4061"}, V_TEXT, "dreamcast", 1, "SIP user ID", HT81},
    {{"P4150", "P4151"}, V_PROFILE, NULL, 1, "Profile ID", HT81},
    {{"P4595", "P4596"}, V_TEXT, "1", 1, "Enable port", HT81},
    {{"P31", "P731"}, V_TEXT, "0", 1, "SIP registration", ANY},
    {{"P109", "P813"}, V_TEXT, "1", 1, "Calls without registration", ANY},
    {{"P52", "P730"}, V_TEXT, "0", 0, "NAT traversal", ANY},
    {{"P130", "P830"}, V_TEXT, "0", 1, "SIP transport", ANY},
    {{"P20501", "P20502"}, V_TEXT, "0", 0, "Random SIP port", ANY},
    {{"P29", "P729"}, V_TEXT, "0", 0, "Early dial", ANY},
    {{"P4200", "P4201"}, V_TEXT, "{ x+ | \\+x+ | *x+ | *xx*x+ }", 1, "Dial plan", ANY},
    {{"P57", "P757"}, V_TEXT, "0", 1, "Codec 1", ANY},    /* 0 = PCMU (G.711 u-law) */
    {{"P58", "P758"}, V_TEXT, "0", 0, "Codec 2", ANY},
    {{"P59", "P759"}, V_TEXT, "0", 0, "Codec 3", ANY},
    {{"P60", "P760"}, V_TEXT, "0", 0, "Codec 4", ANY},
    {{"P61", "P761"}, V_TEXT, "0", 0, "Codec 5", ANY},
    {{"P62", "P762"}, V_TEXT, "0", 0, "Codec 6", ANY},
    {{"P46", "P814"}, V_TEXT, "0", 0, "Codec 7", ANY},    /* P763 is not a codec (Tel URI) */
    {{"P98", "P815"}, V_TEXT, "0", 0, "Codec 8", ANY},
    {{"P37", "P737"}, V_TEXT, "2", 1, "Voice frames per packet", ANY},   /* 20 ms */
    {{"P50", "P750"}, V_TEXT, "0", 1, "Silence suppression (VAD)", ANY},
    {{"P228", "P710"}, V_TEXT, "1", 1, "Fax mode", ANY},  /* pass-through: never switch to T.38 */
    {{"P4416", "P4417"}, V_TEXT, "0", 0, "Re-INVITE after fax tone", ANY},
    {{"P133", "P831"}, V_TEXT, "0", 1, "Jitter buffer type", ANY},       /* fixed */
    {{"P132", "P832"}, V_TEXT, "2", 1, "Jitter buffer length", ANY},     /* high */
    {{"P183", "P443"}, V_TEXT, "0", 1, "SRTP", ANY},
    {{"P824", "P825"}, V_TEXT, "1", 1, "Line echo canceller", ANY},      /* 1 = off */
    {{"P4441", "P4442"}, V_TEXT, "1", 0, "Network echo suppressor", ANY},        /* 1 = off */
    {{"P854", "P864"}, V_LINE, NULL, 1, "Line type", ANY},
    {{"P247", "P248"}, V_TEXT, "0", 1, "Volume from the phone", ANY},
    {{"P249", "P283"}, V_GAIN, NULL, 1, "Volume to the phone", ANY},
};
#define NUM_SETTINGS (sizeof settings / sizeof settings[0])

/* "RX gain" = what the phone hears; the template's list, 1 dB steps */
static const char *gain_code(int db)
{
    switch (db) {
    case 0: return "0";
    case -3: return "14";
    case -9: return "17";
    case -12: return "9";
    default: return "6";        /* -6 dB, these models' own default */
    }
}

/* "SLIC setting": countries, each with its line impedance */
static const char *line_code(const char *impedance)
{
    static const char *const map[][2] = {
        {"600", "0"}, {"900", "1"}, {"600+2.16uF", "3"}, {"900+2.16uF", "1"}, {"270+750||150nF", "4"},
        {"220+820||120nF", "11"}, {"220+820||115nF", "9"}, {"370+620||310nF", "8"}};
    size_t k;
    for (k = 0; k < sizeof map / sizeof map[0]; k++)
        if (!strcmp(map[k][0], impedance))
            return map[k][1];
    return "0";
}

json *ata_gs_wanted(int port, int profiles, const char *server_ip, int gain_db, const char *impedance, const json *cfg)
{
    json *w = json_new(JSON_OBJ);
    size_t k;
    int which = port == 2;
    for (k = 0; w && k < NUM_SETTINGS; k++) {
        const setting *s = &settings[k];
        const char *key = s->key[which], *v = s->value;
        if (s->models == (profiles ? HT80 : HT81))
            continue;
        if (cfg && !json_get(cfg, key)) {
            if (!s->must)
                continue;
            json_free(w);
            return NULL;
        }
        if (s->kind == V_SERVER)
            v = server_ip;
        else if (s->kind == V_GAIN)
            v = gain_code(gain_db);
        else if (s->kind == V_LINE)
            v = line_code(impedance);
        else if (s->kind == V_PROFILE)
            v = which ? "1" : "0";
        if (json_set_str(w, key, v) < 0) {
            json_free(w);
            return NULL;
        }
    }
    return w;
}

static const setting *setting_of(const char *key)
{
    size_t k;
    for (k = 0; k < NUM_SETTINGS; k++)
        if (!strcmp(settings[k].key[0], key) || !strcmp(settings[k].key[1], key))
            return &settings[k];
    return NULL;
}

const char *ata_gs_label(const char *key)
{
    const setting *s = setting_of(key);
    return s ? s->label : key;
}

/* ------------------------------------------------------------------ */
/* reading what it says                                                */
/* ------------------------------------------------------------------ */

static int has_nocase(const char *text, const char *what)
{
    size_t n = strlen(what), k;
    for (; *text; text++) {
        for (k = 0; k < n && text[k] && tolower((unsigned char)text[k]) == tolower((unsigned char)what[k]); k++)
            ;
        if (k == n)
            return 1;
    }
    return 0;
}

/* HT812 V2, HT814 V2, HT818 V2: settings in two profiles. */
static int has_profiles(const char *product)
{
    return !strncmp(product, "HT812V2", 7) || !strncmp(product, "HT814V2", 7) || !strncmp(product, "HT818V2", 7);
}

/* "HT802V2" -> 2 phone ports; 0 = not one we can set up. The HT814 and HT818
 * have more, but only two profiles: DreamDial uses the first two ports. */
static int ports_of(const char *product)
{
    if (!strncmp(product, "HT801V2", 7))
        return 1;
    if (!strncmp(product, "HT802V2", 7) || has_profiles(product))
        return 2;
    return 0;
}

int ata_gs_model_of(const char *agent, char *model, size_t cap)
{
    const char *p;
    size_t n = 0;
    if (!has_nocase(agent, "grandstream"))
        return -1;
    for (p = agent; *p && strncmp(p, "HT", 2); p++)
        ;
    while (n < 16 && isalnum((unsigned char)p[n]))
        n++;
    if (!n) {
        snprintf(model, cap, "Grandstream adapter");
        return 0;
    }
    snprintf(model, cap, "Grandstream %.*s", (int)n, p);
    return n == 7 ? ports_of(p) : 0;
}

/* Has profile n (0, 1) an account? On an HT81x they're on the phone ports. A port
 * that doesn't say which profile it uses could be using this one. */
static int has_account(const json *cfg, int n, const char *user_key)
{
    int p;
    if (*json_get_str(cfg, user_key, ""))
        return 1;
    for (p = 0; p < 8; p++) {
        char user[8], profile[8];
        const char *uses;
        snprintf(user, sizeof user, "P%d", 4060 + p);
        snprintf(profile, sizeof profile, "P%d", 4150 + p);
        uses = json_get_str(cfg, profile, "");
        if (*json_get_str(cfg, user, "") && strcmp(uses, n ? "0" : "1"))
            return 1;
    }
    return 0;
}

int ata_gs_provider_use(const json *cfg, const char *server_ip, char *why, size_t cap)
{
    static const char *const keys[2][4] = {{"P271", "P31", "P35", "P47"}, {"P401", "P731", "P735", "P747"}};
    const char *path = json_get_str(cfg, "P237", ""), *acs = json_get_str(cfg, "P4503", "");
    int n;
    for (n = 0; n < 2; n++) {
        const char *server = json_get_str(cfg, keys[n][3], "");
        size_t l = strcspn(server, ":");
        if (strcmp(json_get_str(cfg, keys[n][0], ""), "0") && strcmp(json_get_str(cfg, keys[n][1], ""), "0") &&
            has_account(cfg, n, keys[n][2]) && *server &&
            (l != strlen(server_ip) || strncmp(server, server_ip, l))) {
            snprintf(why, cap, "%s %d is signed in to a phone service (%.80s).",
                     *json_get_str(cfg, keys[n][2], "") ? "Phone" : "Profile", n + 1, server);
            return 1;
        }
    }
    /* anything but Grandstream's own servers = somebody else manages it */
    if (*path && !has_nocase(path, "grandstream.com")) {
        snprintf(why, cap, "Its settings are managed remotely (%.60s).", path);
        return 1;
    }
    if (*acs && !has_nocase(acs, "gdms.cloud") && !has_nocase(acs, "grandstream.com") &&
        !strcmp(json_get_str(cfg, "P1409", ""), "1")) {
        snprintf(why, cap, "Its settings are managed remotely (%.60s).", acs);
        return 1;
    }
    return 0;
}

long ata_gs_uptime(const char *t)
{
    const char *p = t ? strstr(t, "up ") : NULL;     /* what comes before is the time of day */
    long total = 0;
    int any = 0;
    if (!p)
        return -1;
    p += 3;
    while (*p) {
        long v = 0;
        if (!isdigit((unsigned char)*p)) {
            if (*p != ' ' && *p != ',')
                break;
            p++;
            continue;
        }
        while (isdigit((unsigned char)*p)) {
            if (v < 100000)
                v = v * 10 + (*p - '0');
            p++;
        }
        if (*p == ':' && isdigit((unsigned char)p[1]) && isdigit((unsigned char)p[2]))
            return total + v * 3600 + ((p[1] - '0') * 10 + (p[2] - '0')) * 60;
        while (*p == ' ')
            p++;
        if (!strncmp(p, "day", 3))
            total += v * 86400;
        else if (!strncmp(p, "min", 3))
            total += v * 60;
        else
            break;
        any = 1;
        while (isalpha((unsigned char)*p))
            p++;
    }
    return any ? total : -1;
}

/* ------------------------------------------------------------------ */
/* talking to it                                                       */
/* ------------------------------------------------------------------ */

static void b64(const char *in, char *out, size_t cap)
{
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = strlen(in), i, o = 0;
    for (i = 0; i < n && o + 5 <= cap; i += 3) {
        unsigned long v = (unsigned long)(unsigned char)in[i] << 16;
        if (i + 1 < n)
            v |= (unsigned long)(unsigned char)in[i + 1] << 8;
        if (i + 2 < n)
            v |= (unsigned char)in[i + 2];
        out[o++] = a[v >> 18];
        out[o++] = a[(v >> 12) & 63];
        out[o++] = i + 1 < n ? a[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? a[v & 63] : '=';
    }
    out[o] = 0;
}

/* One request; form NULL = GET. The HTTP status, or -1 with e. */
static int request(gs_t *g, const char *path, const char *form, unsigned timeout_ms, char **text, err_t *e)
{
    https_opts o;
    char url[256], cookies[1024], err[200];
    const char *headers[3];
    int st;
    unsigned port = g->tls ? ata_test_port("DREAMDIAL_TEST_ATA_HTTPS_PORT", 443)
                           : ata_test_port("DREAMDIAL_TEST_ATA_HTTP_PORT", 80);
    *text = NULL;
    if (!ata_https)
        return ata_fail(e, E_NET, "no HTTPS", NULL);
    snprintf(url, sizeof url, "%s://%s:%u%s", g->tls ? "https" : "http", g->host, port, path);
    memset(&o, 0, sizeof o);
    o.url = url;
    o.user_agent = "DreamDial";
    o.timeout_ms = timeout_ms;
    o.max_body = ATA_MAX_REPLY;
    if (form) {
        o.method = "POST";
        o.content_type = "application/x-www-form-urlencoded";
        o.body = form;
        o.body_len = strlen(form);
    }
    if (g->cookie[0]) {
        headers[0] = "Cookie";
        headers[1] = g->cookie;
        headers[2] = NULL;
        o.headers = headers;
    }
    cookies[0] = 0;
    o.cookies_out = cookies;
    o.cookies_cap = sizeof cookies;
    st = ata_https(&o, text, err, sizeof err);
    if (st < 0)
        return ata_fail(e, E_NET, "%s", err);
    if (cookies[0])
        snprintf(g->cookie, sizeof g->cookie, "%s", cookies);
    return st;
}

/* Finds out whether its web page is http or https (a redirect or nothing on
 * http = https). *page gets the start page (free it). 0, or -1 with e. */
static int find_page(gs_t *g, unsigned timeout_ms, char **page, err_t *e)
{
    uint32_t ip;
    int st;
    *page = NULL;
    if (ata_parse_ip(g->host, &ip) < 0)
        return ata_fail(e, E_MSG, "Type the adapter's address as numbers, like 192.168.1.50 (not \"%s\").", g->host);
    for (g->tls = 0; g->tls < 2; g->tls++) {
        st = request(g, "/", NULL, timeout_ms, page, e);
        if (st >= 200 && st < 300)
            return 0;
        free(*page);
        *page = NULL;
    }
    if (st >= 0)
        ata_fail(e, E_NET, "its web page doesn't open", NULL);
    return -1;
}

int gs_answers(gs_t *g)
{
    err_t e;
    char *page;
    int ok = find_page(g, 3000, &page, &e) == 0;
    free(page);
    return ok;
}

/* The session token goes into addresses: plain letters and digits only. */
static void keep_token(gs_t *g, const char *t)
{
    size_t k, n = strlen(t);
    if (!n || n >= sizeof g->token)
        return;
    for (k = 0; k < n; k++)
        if (!isalnum((unsigned char)t[k]) && t[k] != '-' && t[k] != '_')
            return;
    memcpy(g->token, t, n + 1);
}

/* POST with the session; its {"response": "success", "body": ...} or NULL with e. */
static json *call(gs_t *g, const char *path, jbuf *form, err_t *e)
{
    char *text = NULL, full[64];
    json *v = NULL;
    int st;
    if (g->token[0])
        ata_form_add(form, "session_token", g->token);
    jb_add(form, "", 1);
    if (form->err) {
        ata_fail(e, E_NET, "out of memory", NULL);
        return NULL;
    }
    snprintf(full, sizeof full, "/cgi-bin/%s", path);
    st = request(g, full, form->p, 15000, &text, e);
    if (st < 0)
        return NULL;
    if (st < 400)
        v = json_parse(text, strlen(text), NULL, 0);
    free(text);
    if (!v || v->type != JSON_OBJ) {
        json_free(v);
        ata_fail(e, E_MSG, OLDER_WEB_PAGE, NULL);
        return NULL;
    }
    return v;
}

static int is_success(const json *v)
{
    return !strcmp(json_get_str(v, "response", ""), "success");
}

/* Once per action, never again by itself: wrong logins lock the adapter. */
static int login(gs_t *g, err_t *e)
{
    char *page, pw[180];
    jbuf f;
    json *v;
    const json *body;
    int ok = 0;
    if (find_page(g, 8000, &page, e) < 0)
        return -1;
    free(page);
    g->cookie[0] = g->token[0] = 0;
    b64(g->pass, pw, sizeof pw);
    jb_init(&f);
    ata_form_add(&f, "username", g->user);
    ata_form_add(&f, "P2", pw);
    v = call(g, "dologin", &f, e);
    jb_free(&f);
    if (!v)
        return -1;
    body = json_get(v, "body");
    if (is_success(v)) {
        keep_token(g, json_get_str(body, "session_token", ""));
        g->factory_password = !strcmp(json_get_str(body, "default_auth", ""), "true");
        if (!(ok = g->token[0] != 0))
            ata_fail(e, E_MSG, OLDER_WEB_PAGE, NULL);
    } else {
        const char *why = body && body->type == JSON_STR ? body->str : "";
        if (has_nocase(why, "lock"))
            ata_fail(e, E_MSG, "The adapter is locked after too many wrong logins. Wait 15 minutes, then try again.",
                     NULL);
        else
            ata_fail(e, E_MSG, "The adapter refused the user name or password. Check them before trying again: it "
                               "locks itself after 5 wrong tries.", NULL);
    }
    json_free(v);
    return ok ? 0 : -1;
}

/* Every setting it has: raw text (*raw, may be NULL) + {name: value}. */
static json *read_config(gs_t *g, char **raw, err_t *e)
{
    char path[160], *text;
    json *cfg;
    int st;
    snprintf(path, sizeof path, "/cgi-bin/download_cfg_xml?session_token=%s", g->token);
    if ((st = request(g, path, NULL, 20000, &text, e)) < 0)
        return NULL;
    cfg = st == 200 ? ata_parse_status(text, strlen(text)) : NULL;
    if (!cfg || !json_get(cfg, "P47")) {
        json_free(cfg);
        free(text);
        ata_fail(e, E_MSG, "The adapter didn't send its settings, so nothing was changed.", NULL);
        return NULL;
    }
    if (raw)
        *raw = text;
    else
        free(text);
    return cfg;
}

/* Model, firmware, uptime, hook ({"P89": ...}); refuses other models. */
static json *read_status(gs_t *g, err_t *e)
{
    jbuf f;
    json *v, *body = NULL;
    jb_init(&f);
    ata_form_add(&f, "request", "P89:P68:P67:P199:P4901:P4902");
    v = call(g, "api.values.get", &f, e);
    jb_free(&f);
    if (!v)
        return NULL;
    if (is_success(v) && json_get(v, "body") && json_get(v, "body")->type == JSON_OBJ)
        body = json_copy(json_get(v, "body"));
    json_free(v);
    if (!body || !ports_of(json_get_str(body, "P89", ""))) {
        char m[40];
        snprintf(m, sizeof m, "%.30s", json_get_str(body, "P89", ""));
        json_free(body);
        ata_fail(e, E_MSG, "DreamDial can only set up the V2 models of the HT801, HT802, HT812, HT814 and HT818 by "
                           "itself (this one says \"%s\"). Press Change adapter, pick it again and choose \"Show the steps instead\".", m);
        return NULL;
    }
    return body;
}

/* 1 = saved (says nothing about each value: read them back). */
static int write_values(gs_t *g, const json *params, err_t *e)
{
    jbuf f;
    json *v;
    size_t k;
    int ok;
    jb_init(&f);
    for (k = 0; k < params->len; k++)
        ata_form_add(&f, params->keys[k], params->items[k].type == JSON_STR ? params->items[k].str : "");
    ata_form_add(&f, "apply", "1");
    v = call(g, "api.values.post", &f, e);
    jb_free(&f);
    if (!v)
        return 0;
    if (!(ok = is_success(v)))
        ata_fail(e, E_MSG, "The adapter didn't accept the new settings.", NULL);
    else
        keep_token(g, json_get_str(json_get(v, "body"), "token", ""));
    json_free(v);
    return ok;
}

static int restart(gs_t *g)
{
    err_t e;
    jbuf f;
    json *v;
    int ok;
    jb_init(&f);
    v = call(g, "rs", &f, &e);
    jb_free(&f);
    ok = v && is_success(v);
    json_free(v);
    return ok;
}

/* ["P47", ...] -> ["SIP server", ...] (takes bad) */
static json *labels(json *bad)
{
    json *out = bad ? json_new(JSON_ARR) : NULL;
    size_t k;
    for (k = 0; out && k < bad->len; k++)
        if (json_push(out, json_new_str(ata_gs_label(bad->items[k].str))) < 0) {
            json_free(out);
            out = NULL;
        }
    json_free(bad);
    return out;
}

static json *no_memory(err_t *e)
{
    ata_fail(e, E_NET, "out of memory", NULL);
    return NULL;
}

static json *want_for(int port, const json *st, const char *me, int gain, const char *imp, const json *cfg, err_t *e)
{
    json *w = ata_gs_wanted(port, has_profiles(json_get_str(st, "P89", "")), me, gain, imp, cfg);
    if (!w)
        ata_fail(e, E_MSG, "This adapter's settings aren't the ones DreamDial knows, so nothing was changed. Press "
                           "Change adapter, pick it again and choose \"Show the steps instead\".", NULL);
    return w;
}

/* The MAC for backup names: letters and digits only, else the address. */
static void mac_name(const gs_t *g, const json *cfg, const json *st, char *out, size_t cap)
{
    const char *m = json_get_str(st, "P67", "");
    size_t o = 0;
    if (!*m)
        m = json_get_str(cfg, "mac", "");
    if (!*m)
        m = g->host;
    for (; *m && o + 1 < cap; m++)
        if (isalnum((unsigned char)*m) || *m == '.')
            out[o++] = (char)tolower((unsigned char)*m);
    out[o] = 0;
}

/* ------------------------------------------------------------------ */
/* report, setup, undo                                                 */
/* ------------------------------------------------------------------ */

json *gs_report(gs_t *g, int port, const char *me, int gain, const char *imp, err_t *e)
{
    json *st = NULL, *cfg = NULL, *want = NULL, *bad = NULL, *out = NULL;
    char why[300];
    size_t k;
    int fresh = 0, sound = 1, ports;
    long up;
    if (login(g, e) < 0 || !(st = read_status(g, e)))
        return NULL;
    ports = ports_of(json_get_str(st, "P89", ""));
    if (!(cfg = read_config(g, NULL, e)) || !(want = want_for(port > ports ? 1 : port, st, me, gain, imp, cfg, e)))
        goto done;
    if (!(bad = ata_check(want, cfg)) || !(out = json_new(JSON_OBJ))) {
        json_free(bad);
        no_memory(e);
        goto done;
    }
    for (k = 0; k < bad->len; k++) {
        const setting *s = setting_of(bad->items[k].str);
        fresh |= s && (s->kind == V_SERVER || s == &settings[0]);   /* never set up, or for another PC */
        sound &= s && (s->kind == V_GAIN || s->kind == V_LINE);     /* only picked here, not sent yet */
    }
    json_set_bool(out, "fresh", fresh);
    json_set_bool(out, "sound", bad->len && sound);
    json_set_int(out, "total", (int64_t)want->len);
    json_set(out, "bad", labels(bad));
    json_set_str(out, "host", g->host);
    json_set_str(out, "firmware", json_get_str(st, "P68", ""));
    json_set_str(out, "mac", json_get_str(st, "P67", ""));
    if ((up = ata_gs_uptime(json_get_str(st, "P199", ""))) >= 0)
        json_set_int(out, "uptime", up);
    else
        json_set_null(out, "uptime");
    if (ata_gs_provider_use(cfg, me, why, sizeof why))
        json_set_str(out, "provider", why);
    else
        json_set_null(out, "provider");
    json_set_int(out, "ports", ports);
    json_set_bool(out, "factory_password", g->factory_password);
    json_set_str(out, "hook", json_get_str(st, port == 2 ? "P4902" : "P4901", ""));
done:
    json_free(st);
    json_free(cfg);
    json_free(want);
    return out;
}

/* Send, read back, restart. */
static json *apply(gs_t *g, const json *params, err_t *e)
{
    json *cfg, *bad, *out;
    if (!write_values(g, params, e))
        return NULL;
    if (!(cfg = read_config(g, NULL, e))) {
        ata_fail(e, E_MSG, "The new settings were sent, but the adapter didn't answer when DreamDial read them back. "
                           "Press Check settings.", NULL);
        return NULL;
    }
    bad = labels(ata_check(params, cfg));
    json_free(cfg);
    if (!bad)
        return no_memory(e);
    if (!(out = ata_result(params, bad, 0)))
        return no_memory(e);
    json_set_bool(out, "restarting", restart(g));
    return out;
}

json *gs_setup(gs_t *g, int port, const char *me, int gain, const char *imp, const char *dir, err_t *e)
{
    json *st, *cfg = NULL, *want = NULL, *out = NULL;
    char *before = NULL, why[300], mac[64];
    if (login(g, e) < 0 || !(st = read_status(g, e)))
        return NULL;
    if (port > ports_of(json_get_str(st, "P89", ""))) {
        ata_fail(e, E_MSG, "This adapter only has one phone port.", NULL);
        goto done;
    }
    if (!(cfg = read_config(g, &before, e)))
        goto done;
    if (ata_gs_provider_use(cfg, me, why, sizeof why)) {
        ata_fail(e, E_MSG, "DreamDial won't change this adapter: it is in use by a phone company. %s", why);
        goto done;
    }
    if (!(want = want_for(port, st, me, gain, imp, cfg, e)))
        goto done;
    mac_name(g, cfg, st, mac, sizeof mac);
    if (ata_backup(dir, mac, before, e) == 0)
        out = apply(g, want, e);
done:
    free(before);
    json_free(st);
    json_free(cfg);
    json_free(want);
    return out;
}

json *gs_undo(gs_t *g, const char *me, const char *dir, err_t *e)
{
    json *st, *cfg = NULL, *old = NULL, *params = NULL, *out = NULL;
    char *text = NULL, mac[64];
    size_t n, k;
    int p;
    (void)me;
    if (login(g, e) < 0 || !(st = read_status(g, e)))
        return NULL;
    if (!(cfg = read_config(g, NULL, e)))
        goto done;
    mac_name(g, cfg, st, mac, sizeof mac);
    if (!(text = ata_backup_read(dir, mac, &n, e)))
        goto done;
    old = ata_parse_status(text, n);
    params = json_new(JSON_OBJ);
    if (!old || !params) {
        no_memory(e);
        goto done;
    }
    /* every setting DreamDial may have changed, on both ports */
    for (p = 0; p < 2; p++)
        for (k = 0; k < NUM_SETTINGS; k++) {
            const char *key = settings[k].key[p];
            if (json_get(old, key) && json_get(cfg, key))
                json_set_str(params, key, json_get_str(old, key, ""));
        }
    out = apply(g, params, e);
done:
    free(text);
    json_free(st);
    json_free(cfg);
    json_free(old);
    json_free(params);
    return out;
}

/* ------------------------------------------------------------------ */
/* finding one that doesn't answer SIP                                 */
/* ------------------------------------------------------------------ */

int gs_probe(const char *host, char *model, size_t cap)
{
    /* Grandstream's network card prefixes (IEEE list) */
    static const uint8_t oui[][3] = {{0x00, 0x0B, 0x82}, {0x14, 0x4C, 0xFF}, {0xC0, 0x74, 0xAD}, {0xEC, 0x74, 0xD7}};
    uint8_t mac[6];
    uint32_t ip;
    size_t k;
    gs_t g;
    err_t e;
    char *page;
    int older;
    if (ata_parse_ip(host, &ip) < 0 || ata_card(ip, mac) < 0)
        return -1;
    for (k = 0; k < sizeof oui / sizeof oui[0] && memcmp(oui[k], mac, 3); k++)
        ;
    if (k == sizeof oui / sizeof oui[0])
        return -1;
    memset(&g, 0, sizeof g);
    g.host = host;
    if (find_page(&g, 3000, &page, &e) < 0) {
        snprintf(model, cap, "Grandstream device");
        return 0;
    }
    /* the older page is a plain login form */
    older = strstr(page, "gnkey") || strstr(page, "cgi-bin/dologin") || strstr(page, "cgi-bin/login");
    free(page);
    snprintf(model, cap, older ? "Grandstream adapter (older web page)" : "Grandstream adapter");
    return !older;
}

/* ------------------------------------------------------------------ */
/* written steps                                                       */
/* ------------------------------------------------------------------ */

const char *ata_gs_line_name(const char *impedance)
{
    static const char *const names[][2] = {
        {"0", "USA (Bellcore 600 ohms)"}, {"1", "Standard 900 ohms"}, {"3", "USA 2 (Bellcore 600 ohms + 2.16uF)"},
        {"4", "European CTR21"}, {"8", "India/New Zealand"}, {"9", "Germany"}, {"11", "Australia"}};
    const char *code = line_code(impedance);
    size_t k;
    for (k = 0; k < sizeof names / sizeof names[0]; k++)
        if (!strcmp(names[k][0], code))
            return names[k][1];
    return names[0][1];
}
