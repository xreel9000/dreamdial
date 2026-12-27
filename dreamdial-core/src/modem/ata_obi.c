/* SPDX-License-Identifier: MPL-2.0 */
/* ata_obi.c - Obihai / Polycom OBi200 and OBi202.
 *
 * Its web page is a set of XML pages behind an HTTP login (admin / admin on a
 * new one). Each setting is <parameter name=".."> with a <value hash=".."
 * default=".." current="..">: the hash is what a change is addressed to, and
 * current is only there once it differs from the default. A change is a POST
 * to /result.html; the reply is the same whether it took or not, so everything
 * is read back. The value "default" puts a setting back to its default.
 *
 * Setting names: the OBi Device Administration Guide. Page names and the way
 * to write: github.com/campbell-r-e/obicfg (MIT), tried by its author on an
 * OBi200 with firmware 3.2.2; no code copied. NOT TRIED BY US ON A REAL ONE:
 * anything not as expected stops before a change.
 *
 * It can't turn its echo canceller off for good, only for the next call (star
 * code *01 "Modem Call" on newer firmware): the guide says how. */
#include "ata_int.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STATUS "DI_S_"
#define PROVISIONING "DM_S_"
#define CODECS "VS_1_CODEC_1_"
#define SIP_PAGE "VS_1_VP_1_SIP_"
#define SP1 "VS_1_VP_1_L_1_"
#define ADMIN "DM_MISC_"          /* holds its passwords: never in a backup */

#define NOT_KNOWN "This adapter's settings aren't the ones DreamDial knows (%s), so nothing was changed. Press " \
                  "Change adapter, pick it again and choose \"Show the steps instead\"."

typedef enum { V_TEXT, V_SERVER, V_GAIN, V_LINE } vkind;

/* label = the name in the guide (ata_guide.c). A "#" in page is the phone port. */
static const struct {
    const char *page, *name, *label, *value;
    vkind kind;
    int must;               /* no such setting = not an adapter we know */
} settings[] = {
    {"VS_1_VP_1_", "SignalingProtocol", "SignalingProtocol", "SIP", V_TEXT, 0},
    {SIP_PAGE, "ProxyServer", "ProxyServer", NULL, V_SERVER, 1},
    {SIP_PAGE, "ProxyServerPort", "ProxyServerPort", "5060", V_TEXT, 1},
    {SIP_PAGE, "ProxyServerTransport", "ProxyServerTransport", "UDP", V_TEXT, 0},
    {SIP_PAGE, "OutboundProxy", "OutboundProxy", "", V_TEXT, 0},
    {SP1, "Enable", "Enable", "true", V_TEXT, 1},
    {SP1, "X_ServProvProfile", "X_ServProvProfile", "A", V_TEXT, 1},
    {SP1, "X_RegisterEnable", "X_RegisterEnable", "false", V_TEXT, 1},
    {SP1, "X_NoRegNoCall", "X_NoRegNoCall", "false", V_TEXT, 0},
    {SP1, "AuthUserName", "AuthUserName", "dreamcast", V_TEXT, 1},
    {SP1, "X_CodecProfile", "X_CodecProfile", "A", V_TEXT, 1},
    {CODECS, "G711U/Enable", "Enable (G711U)", "true", V_TEXT, 1},
    {CODECS, "G711U/Priority", "Priority (G711U)", "1", V_TEXT, 1},
    {CODECS, "G711U/SilenceSuppression", "SilenceSuppression", "false", V_TEXT, 1},
    {CODECS, "G711U/PacketizationPeriod", "PacketizationPeriod", "20", V_TEXT, 1},
    {CODECS, "T38Enable", "T38Enable", "false", V_TEXT, 1},
    {"VS_1_X_FXS_#_", "PrimaryLine", "PrimaryLine", "SP1 Service", V_TEXT, 1},
    {"VS_1_X_FXS_#_", "Impedance", "Impedance", NULL, V_LINE, 1},
    {"VS_1_X_FXS_#_", "ChannelRxGain", "ChannelRxGain", "0", V_TEXT, 1},
    {"VS_1_X_FXS_#_", "ChannelTxGain", "ChannelTxGain", NULL, V_GAIN, 1},
};
#define NUM_SETTINGS (sizeof settings / sizeof settings[0])

/* "VS_1_X_FXS_2_/Impedance" */
static void key_of(size_t k, int port, char *out, size_t cap)
{
    const char *at = strchr(settings[k].page, '#');
    if (at)
        snprintf(out, cap, "%.*s%d%s/%s", (int)(at - settings[k].page), settings[k].page, port, at + 1,
                 settings[k].name);
    else
        snprintf(out, cap, "%s/%s", settings[k].page, settings[k].name);
}

/* ------------------------------------------------------------------ */
/* reading a page                                                      */
/* ------------------------------------------------------------------ */

static int tag_is(const char *s, size_t n, size_t i, const char *name)
{
    size_t l = strlen(name);
    return n - i > l && !memcmp(s + i, name, l) && !isalnum((unsigned char)s[i + l]) && s[i + l] != '_';
}

/* An attribute's value with entities undone. 1 = there. */
static int attr_text(const char *s, size_t n, const char *name, char *out, size_t cap)
{
    const char *v;
    size_t vl;
    char *t;
    out[0] = 0;
    if (!ata_attr(s, n, name, &v, &vl) || !(t = ata_unescape(v, vl)))
        return 0;
    snprintf(out, cap, "%s", t);
    free(t);
    return 1;
}

/* "PAGE/Name" and "PAGE/Object/Name" -> {"h": hash, "v": value in use, "d": default,
 * "c": it was changed, "rw": can be changed, "o": [choices]}. The first one that
 * can be changed keeps the short name. The object is its first word, or
 * the codec's name. */
int ata_obi_parse(json *cfg, const char *page, const char *s, size_t n)
{
    char obj[48] = "", name[64] = "", key[160], a[1024], d[1024];
    char pg[32];
    json *choices = NULL;
    size_t i = 0;
    int rw = 0, err = 0, found = 0;
    snprintf(pg, sizeof pg, "%s", page);
    while (i < n && !err) {
        size_t t, e;
        const char *at;
        size_t al;
        if (s[i] != '<') {
            i++;
            continue;
        }
        t = i + 1;
        e = ata_tag_end(s, n, t);
        i = e < n ? e + 1 : n;
        for (at = s + t; at < s + e && !isspace((unsigned char)*at); at++)
            ;
        al = (size_t)(s + e - at);
        if (tag_is(s, n, t, "page")) {              /* our own backup file */
            attr_text(at, al, "name", pg, sizeof pg);
            obj[0] = name[0] = 0;
        } else if (tag_is(s, n, t, "object")) {
            attr_text(at, al, "name", obj, sizeof obj);
            if (strncmp(pg, STATUS, sizeof STATUS))
                obj[strcspn(obj, " ")] = 0;
            name[0] = 0;
        } else if (tag_is(s, n, t, "parameter")) {
            attr_text(at, al, "name", name, sizeof name);
            attr_text(at, al, "access", a, sizeof a);
            rw = strcmp(a, "readOnly") != 0;
            json_free(choices);
            if (!(choices = json_new(JSON_ARR)))
                err = 1;
        } else if (tag_is(s, n, t, "enumeration") && name[0] && choices && choices->len < 100) {
            attr_text(at, al, "value", a, sizeof a);
            err |= json_push(choices, json_new_str(a)) < 0;
        } else if (tag_is(s, n, t, "value") && name[0]) {
            char hash[20];
            const json *had;
            json *p;
            int k, changed;
            attr_text(at, al, "hash", hash, sizeof hash);
            for (k = 0; hash[k] && isxdigit((unsigned char)hash[k]); k++)
                ;
            attr_text(at, al, "default", d, sizeof d);
            changed = attr_text(at, al, "current", a, sizeof a);
            if (!changed)
                memcpy(a, d, sizeof a);
            if (!strcmp(name, "Codec") && a[0])     /* what this block is about */
                snprintf(obj, sizeof obj, "%.40s", a);
            if (k && !hash[k] && found < 2000 && (p = json_new(JSON_OBJ)) != NULL) {
                found++;
                err |= json_set_str(p, "h", hash) < 0 || json_set_str(p, "v", a) < 0 ||
                       json_set_str(p, "d", d) < 0 || json_set_bool(p, "c", changed) < 0 ||
                       json_set_bool(p, "rw", rw) < 0;
                if (choices && choices->len) {
                    err |= json_set(p, "o", choices) < 0;
                    choices = NULL;
                }
                snprintf(key, sizeof key, "%s/%s", pg, name);
                had = json_get(cfg, key);
                if (!had || (rw && !json_get_bool(had, "rw", 0)))
                    err |= json_set(cfg, key, json_copy(p)) < 0;
                snprintf(key, sizeof key, "%s/%s/%s", pg, obj, name);
                if (obj[0] && !json_get(cfg, key))
                    err |= json_set(cfg, key, p) < 0;
                else
                    json_free(p);
            }
            name[0] = 0;
        }
    }
    json_free(choices);
    return err ? -1 : found;
}

static const char *value_of(const json *cfg, const char *key)
{
    const char *v = json_get_str(json_get(cfg, key), "v", "");
    while (isspace((unsigned char)*v))
        v++;
    return v;
}

/* Same, whatever the spaces and capitals. */
static int same(const char *a, const char *b)
{
    for (;; a++, b++) {
        while (isspace((unsigned char)*a))
            a++;
        while (isspace((unsigned char)*b))
            b++;
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        if (!*a)
            return 1;
    }
}

/* ------------------------------------------------------------------ */
/* the settings we want                                                */
/* ------------------------------------------------------------------ */

/* Adds one, spelled the way the adapter lists it. 0, or -1: it can't have it. */
static int want_one(json *w, const json *cfg, const char *key, const char *v)
{
    const json *p = json_get(cfg, key), *o = json_get(p, "o");
    size_t k;
    if (!p || !json_get_bool(p, "rw", 0))
        return -1;
    for (k = 0; o && k < o->len; k++)
        if (same(o->items[k].str, v))
            break;
    if (o && k == o->len)
        return -1;
    return json_set_str(w, key, o ? o->items[k].str : v);
}

/* The codec of ".../<codec>/Enable", but G711U and the phone keys. 1 = one to turn off. */
static int other_codec(const char *key, char *codec, size_t cap)
{
    static const char *const keep[] = {"G711U", "telephone-event"};
    const char *b, *e;
    size_t k;
    if (strncmp(key, CODECS "/", sizeof CODECS) || !(e = strchr(b = key + sizeof CODECS, '/')) ||
        strcmp(e, "/Enable"))
        return 0;
    snprintf(codec, cap, "%.*s", (int)(e - b), b);
    for (k = 0; k < sizeof keep / sizeof *keep; k++)
        if (same(codec, keep[k]))
            return 0;
    return 1;
}

json *ata_obi_wanted(int port, const char *server_ip, int gain_db, const char *impedance, const json *cfg,
                     const char **missing)
{
    json *w = json_new(JSON_OBJ);
    char key[160], num[16], codec[48];
    size_t k;
    *missing = NULL;
    snprintf(num, sizeof num, "%d", gain_db);
    for (k = 0; w && k < NUM_SETTINGS; k++) {
        const char *v = settings[k].kind == V_SERVER ? server_ip : settings[k].kind == V_GAIN ? num
                        : settings[k].kind == V_LINE ? ata_obi_line(impedance) : settings[k].value;
        key_of(k, port, key, sizeof key);
        if (want_one(w, cfg, key, v) < 0 && settings[k].must) {
            *missing = settings[k].label;
            json_free(w);
            return NULL;
        }
    }
    for (k = 0; w && cfg && k < cfg->len; k++)
        if (other_codec(cfg->keys[k], codec, sizeof codec) && json_get_bool(&cfg->items[k], "rw", 0) &&
            want_one(w, cfg, cfg->keys[k], "false") < 0) {
            *missing = "Enable";
            json_free(w);
            return NULL;
        }
    return w;
}

/* The guide's names of the settings that aren't as wanted. */
static json *check(const json *want, const json *cfg, int *server, int *sound)
{
    json *bad = json_new(JSON_ARR);
    size_t k, i;
    *server = 0;
    *sound = 1;
    for (k = 0; bad && k < want->len; k++) {
        char key[160], label[80] = "", codec[48];
        vkind kind = V_TEXT;
        int p;
        if (json_get(cfg, want->keys[k]) && same(value_of(cfg, want->keys[k]), want->items[k].str))
            continue;
        for (i = 0; i < NUM_SETTINGS && !label[0]; i++)
            for (p = 1; p <= 2; p++) {
                key_of(i, p, key, sizeof key);
                if (!strcmp(key, want->keys[k])) {
                    snprintf(label, sizeof label, "%s", settings[i].label);
                    kind = settings[i].kind;
                }
            }
        if (!label[0] && other_codec(want->keys[k], codec, sizeof codec))
            snprintf(label, sizeof label, "Enable (%s)", codec);
        *server |= kind == V_SERVER;
        *sound &= kind == V_GAIN || kind == V_LINE;
        if (json_push(bad, json_new_str(label[0] ? label : want->keys[k])) < 0) {
            json_free(bad);
            return NULL;
        }
    }
    *sound &= bad && bad->len > 0;
    return bad;
}

int ata_obi_provider_use(const json *cfg, const char *server_ip, char *why, size_t cap)
{
    char key[80];
    const json *p;
    const char *url;
    int n;
    for (n = 1; n <= 4; n++) {
        const char *proxy;
        int prof;
        snprintf(key, sizeof key, "VS_1_VP_1_L_%d_/Enable", n);
        if (json_get(cfg, key) && !same(value_of(cfg, key), "true"))        /* doesn't say = could be on */
            continue;
        snprintf(key, sizeof key, "VS_1_VP_1_L_%d_/AuthUserName", n);
        if (!*value_of(cfg, key))
            continue;
        snprintf(key, sizeof key, "VS_1_VP_1_L_%d_/X_ServProvProfile", n);
        prof = toupper((unsigned char)*value_of(cfg, key)) - 'A' + 1;
        snprintf(key, sizeof key, "VS_1_VP_%d_/SignalingProtocol", prof);
        if (same(value_of(cfg, key), "Google Voice")) {
            snprintf(why, cap, "SP%d is set up for Google Voice.", n);
            return 1;
        }
        snprintf(key, sizeof key, "VS_1_VP_%d_SIP_/ProxyServer", prof);
        proxy = value_of(cfg, key);
        snprintf(key, sizeof key, "VS_1_VP_1_L_%d_/X_RegisterEnable", n);
        if (*proxy && !same(proxy, server_ip) && (!json_get(cfg, key) || same(value_of(cfg, key), "true"))) {
            snprintf(why, cap, "SP%d is signed in to a phone service (%.100s).", n, proxy);
            return 1;
        }
    }
    p = json_get(cfg, PROVISIONING "/ITSP/ConfigURL");
    url = value_of(cfg, PROVISIONING "/ITSP/ConfigURL");
    if (p && json_get_bool(p, "c", 0) && strstr(url, "://") && !strstr(url, "$DHCPOPT") &&
        !same(value_of(cfg, PROVISIONING "/ITSP/Method"), "Disabled")) {
        snprintf(why, cap, "It is managed remotely (%.100s).", url);
        return 1;
    }
    return 0;
}

int ata_obi_model_of(const char *agent, char *model, size_t cap)
{
    const char *p;
    for (p = agent; *p; p++)
        if (tolower((unsigned char)p[0]) == 'o' && tolower((unsigned char)p[1]) == 'b' &&
            tolower((unsigned char)p[2]) == 'i' && isdigit((unsigned char)p[3])) {
            int n = atoi(p + 3);
            snprintf(model, cap, "Obihai OBi%d", n % 100000);
            return n == 200 ? 1 : n == 202 ? 2 : 0;
        }
    return -1;
}

long ata_obi_uptime(const char *t)
{
    int d = 0, h, m, s;
    while (isspace((unsigned char)*t))
        t++;
    if (sscanf(t, "%5d %*[Ddays] %3d:%2d:%2d", &d, &h, &m, &s) != 4) {
        d = 0;
        if (sscanf(t, "%3d:%2d:%2d", &h, &m, &s) != 3)
            return -1;
    }
    return d < 0 || h < 0 || m < 0 || s < 0 ? -1 : d * 86400L + h * 3600L + m * 60L + s;
}

/* ------------------------------------------------------------------ */
/* talking to it                                                       */
/* ------------------------------------------------------------------ */

static json *no_memory(err_t *e)
{
    ata_fail(e, E_NET, "out of memory", NULL);
    return NULL;
}

static int request(obi_t *g, const char *method, const char *path, const char *form, char **text, err_t *e)
{
    web_login who;
    int r;
    memset(&who, 0, sizeof who);
    who.user = g->user;
    who.pass = g->pass;
    r = ata_http_req(&who, g->host, method, path, form ? "application/x-www-form-urlencoded" : NULL, form, 10000,
                     text, e);
    /* the OBi202 is a router: closed on its Internet socket until told otherwise */
    if (r < 0 && e->kind == E_NET && !g->reached && strncmp(e->text, "HTTP", 4)) {
        char t[60];
        snprintf(t, sizeof t, "%.50s", e->text);
        ata_fail(e, E_MSG, "The adapter's web page doesn't open (%s). On an OBi202 it's off at first: connect a PC to "
                           "its LAN jack, open 192.168.10.1, log in and turn on AccessFromWAN.", t);
    }
    g->reached |= r == 0;
    return r;
}

/* Adds one page to cfg (and to raw, the backup). 1 = no such page. */
static int read_page(obi_t *g, const char *page, json *cfg, jbuf *raw, err_t *e)
{
    char path[64], *text = NULL;
    int n;
    snprintf(path, sizeof path, "/%s.xml", page);
    if (request(g, "GET", path, NULL, &text, e) < 0)
        return e->kind == E_NET && !strcmp(e->text, "HTTP Error 404") ? 1 : -1;
    n = ata_obi_parse(cfg, page, text, strlen(text));
    if (raw && n > 0) {
        const char *body = strstr(text, "<model");
        jb_printf(raw, "<page name=\"%s\">\n", page);
        jb_puts(raw, body ? body : text);
        jb_puts(raw, "\n</page>\n");
    }
    free(text);
    if (n < 0) {
        no_memory(e);
        return -1;
    }
    return n ? 0 : 1;
}

/* A page that tells whether a phone company uses the adapter: without it we can't know. */
static int read_needed(obi_t *g, const char *page, json *cfg, err_t *e)
{
    int r = read_page(g, page, cfg, NULL, e);
    return r > 0 ? ata_fail(e, E_MSG, NOT_KNOWN, page) : r;
}

/* How many phone ports its menu lists. 0 with e: not a page we know. */
static int read_menu(obi_t *g, err_t *e)
{
    char *text = NULL;
    int ports;
    if (request(g, "GET", "/menu.htm", NULL, &text, e) < 0)
        return 0;
    ports = strstr(text, "VS_1_X_FXS_2_") ? 2 : strstr(text, "VS_1_X_FXS_1_") ? 1 : 0;
    free(text);
    if (!ports)
        ata_fail(e, E_MSG, NOT_KNOWN, "its menu");
    return ports;
}

/* The pages with our settings; raw gets them as they are. */
static int read_ours(obi_t *g, int ports, json *cfg, jbuf *raw, err_t *e)
{
    static const char *const pages[] = {"VS_1_VP_1_", SIP_PAGE, SP1, CODECS, "VS_1_X_FXS_1_", "VS_1_X_FXS_2_"};
    int k, r;
    for (k = 0; k < 4 + ports; k++)
        if ((r = read_page(g, pages[k], cfg, raw, e)) != 0)
            return r < 0 ? -1 : ata_fail(e, E_MSG, NOT_KNOWN, pages[k]);
    return 0;
}

/* Who it is, what it's set to, and who else uses it. *ports; raw may be NULL. */
static json *read_all(obi_t *g, int *ports, jbuf *raw, err_t *e)
{
    json *cfg;
    char model[40], page[32], key[80];
    int n, r;
    if (!(*ports = read_menu(g, e)))
        return NULL;
    if (!(cfg = json_new(JSON_OBJ)))
        return no_memory(e);
    if ((r = read_page(g, STATUS, cfg, NULL, e)) < 0)
        goto fail;
    if (r || ata_obi_model_of(value_of(cfg, STATUS "/ModelName"), model, sizeof model) <= 0) {
        snprintf(model, sizeof model, "%.30s", value_of(cfg, STATUS "/ModelName"));
        ata_fail(e, E_MSG, "DreamDial can only set up the OBi200 and OBi202 by itself (this one says \"%s\"). Press "
                           "Change adapter, pick it again and choose \"Show the steps instead\".", model);
        goto fail;
    }
    if (read_ours(g, *ports, cfg, raw, e) < 0)
        goto fail;
    /* its other phone services, and who may change it from outside */
    for (n = 2; n <= 4; n++) {
        snprintf(page, sizeof page, "VS_1_VP_1_L_%d_", n);
        if (read_needed(g, page, cfg, e) < 0)
            goto fail;
    }
    for (n = 1; n <= 4; n++) {
        int prof;
        snprintf(key, sizeof key, "VS_1_VP_1_L_%d_/AuthUserName", n);
        if (!*value_of(cfg, key))
            continue;
        snprintf(key, sizeof key, "VS_1_VP_1_L_%d_/X_ServProvProfile", n);
        prof = toupper((unsigned char)*value_of(cfg, key)) - 'A' + 1;
        if (prof == 1)
            continue;               /* read above */
        if (prof < 1 || prof > 4) {
            ata_fail(e, E_MSG, NOT_KNOWN, "X_ServProvProfile");
            goto fail;
        }
        snprintf(page, sizeof page, "VS_1_VP_%d_", prof);
        if (read_needed(g, page, cfg, e) < 0)
            goto fail;
        snprintf(page, sizeof page, "VS_1_VP_%d_SIP_", prof);
        if (read_needed(g, page, cfg, e) < 0)
            goto fail;
    }
    if (read_needed(g, PROVISIONING, cfg, e) < 0)
        goto fail;
    return cfg;
fail:
    json_free(cfg);
    return NULL;
}

/* encodeURIComponent: a space must be %20 here, not + */
static void add_encoded(jbuf *b, const char *v)
{
    for (; *v; v++)
        if (isalnum((unsigned char)*v) || strchr("-_.~", *v))
            jb_add(b, v, 1);
        else
            jb_printf(b, "%%%02X", (unsigned)(unsigned char)*v);
}

/* Sends what differs, one page at a time as its own web page does. The value is
 * encoded twice: once in the list, once as a form field. 0 / -1 with e. */
static int write_values(obi_t *g, const json *want, const json *cfg, err_t *e)
{
    size_t k = 0;
    while (k < want->len) {
        size_t pl = strcspn(want->keys[k], "/"), first = k;
        jbuf list, form;
        char *reply = NULL;
        int r;
        jb_init(&list);
        jb_init(&form);
        for (; k < want->len && !strncmp(want->keys[k], want->keys[first], pl + 1); k++) {
            const json *p = json_get(cfg, want->keys[k]);
            const char *v = want->items[k].str;
            if (!p || same(value_of(cfg, want->keys[k]), v))
                continue;
            if (list.len)
                jb_puts(&list, "&");
            jb_puts(&list, json_get_str(p, "h", ""));
            jb_puts(&list, "=");
            add_encoded(&list, same(json_get_str(p, "d", ""), v) ? "default" : v);
        }
        if (!list.len) {
            jb_free(&list);
            jb_free(&form);
            continue;
        }
        jb_add(&list, "", 1);
        if (!list.err)
            ata_form_add(&form, "ParameterList", list.p);
        jb_add(&form, "", 1);
        if (list.err || form.err)
            r = ata_fail(e, E_NET, "out of memory", NULL);
        else
            r = request(g, "POST", "/result.html", form.p, &reply, e);
        free(reply);
        jb_free(&list);
        jb_free(&form);
        if (r < 0)
            return -1;
    }
    return 0;
}

/* It often hangs up while going down: that's a restart too. */
static int restart(obi_t *g)
{
    char *text = NULL;
    err_t e;
    int r = request(g, "GET", "/rebootgetconfig.htm", NULL, &text, &e);
    free(text);
    return r == 0 || !strcmp(e.text, "timed out") || !strcmp(e.text, "bad reply") || !strcmp(e.text, "connection lost");
}

/* Send, read back, restart. */
static json *apply(obi_t *g, const json *want, const json *cfg, int ports, err_t *e)
{
    json *now, *bad, *out;
    int a, b;
    if (write_values(g, want, cfg, e) < 0) {
        char t[200];
        snprintf(t, sizeof t, "%.190s", e->text);
        ata_fail(e, E_MSG, "The adapter stopped answering while its settings were being sent (%s). Press Check settings.", t);
        return NULL;
    }
    if (!(now = json_new(JSON_OBJ)))
        return no_memory(e);
    if (read_ours(g, ports, now, NULL, e) < 0) {
        json_free(now);
        ata_fail(e, E_MSG, "The new settings were sent, but the adapter didn't answer when DreamDial read them back. "
                           "Press Check settings.", NULL);
        return NULL;
    }
    bad = check(want, now, &a, &b);
    json_free(now);
    if (!bad || !(out = ata_result(want, bad, 0)))
        return no_memory(e);
    json_set_bool(out, "restarting", restart(g));
    return out;
}

static json *want_for(int port, const char *me, int gain, const char *imp, const json *cfg, err_t *e)
{
    const char *missing;
    json *w = ata_obi_wanted(port, me, gain, imp, cfg, &missing);
    if (!w)
        ata_fail(e, E_MSG, NOT_KNOWN, missing ? missing : "out of memory");
    return w;
}

static void mac_name(const obi_t *g, const json *cfg, char *out, size_t cap)
{
    const char *m = value_of(cfg, STATUS "/Product Information/MACAddress");
    size_t o = 0;
    if (!*m)
        m = value_of(cfg, STATUS "/MACAddress");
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

json *obi_report(obi_t *g, int port, const char *me, int gain, const char *imp, err_t *e)
{
    json *cfg, *want, *bad, *out = NULL;
    char why[300], page[32], key[64], mac[64];
    int ports, server, sound;
    long up;
    err_t e2;
    if (!(cfg = read_all(g, &ports, NULL, e)))
        return NULL;
    if (port > ports)
        port = 1;
    if (!(want = want_for(port, me, gain, imp, cfg, e))) {
        json_free(cfg);
        return NULL;
    }
    bad = check(want, cfg, &server, &sound);
    if (!bad || !(out = json_new(JSON_OBJ))) {
        json_free(bad);
        no_memory(e);
        goto done;
    }
    json_set_bool(out, "fresh", server);
    json_set_bool(out, "sound", sound);
    json_set_int(out, "total", (int64_t)want->len);
    json_set(out, "bad", bad);
    json_set_str(out, "host", g->host);
    json_set_str(out, "firmware", value_of(cfg, STATUS "/SoftwareVersion"));
    mac_name(g, cfg, mac, sizeof mac);
    json_set_str(out, "mac", mac);
    if ((up = ata_obi_uptime(value_of(cfg, STATUS "/UpTime"))) >= 0)
        json_set_int(out, "uptime", up);
    else
        json_set_null(out, "uptime");
    if (ata_obi_provider_use(cfg, me, why, sizeof why))
        json_set_str(out, "provider", why);
    else
        json_set_null(out, "provider");
    json_set_int(out, "ports", ports);
    json_set_bool(out, "factory_password", !strcmp(g->pass, "admin"));
    snprintf(page, sizeof page, "PI_FXS_%d_Stats", port);
    snprintf(key, sizeof key, "%s/State", page);
    (void)read_page(g, page, cfg, NULL, &e2);       /* nice to have */
    json_set_str(out, "hook", value_of(cfg, key));
done:
    json_free(cfg);
    json_free(want);
    return out;
}

json *obi_setup(obi_t *g, int port, const char *me, int gain, const char *imp, const char *dir, err_t *e)
{
    json *cfg, *want = NULL, *out = NULL;
    char why[300], mac[64];
    jbuf raw;
    int ports;
    jb_init(&raw);
    if (!(cfg = read_all(g, &ports, &raw, e)))
        goto done;
    if (port > ports) {
        ata_fail(e, E_MSG, "This adapter only has one phone port.", NULL);
        goto done;
    }
    if (ata_obi_provider_use(cfg, me, why, sizeof why)) {
        ata_fail(e, E_MSG, "DreamDial won't change this adapter: it is in use by a phone company. %s If it's an old "
                           "account, reset the adapter to factory settings first.", why);
        goto done;
    }
    if (!(want = want_for(port, me, gain, imp, cfg, e)))
        goto done;
    jb_add(&raw, "", 1);
    if (raw.err) {
        no_memory(e);
        goto done;
    }
    mac_name(g, cfg, mac, sizeof mac);
    if (ata_backup(dir, mac, raw.p, e) == 0)
        out = apply(g, want, cfg, ports, e);
done:
    jb_free(&raw);
    json_free(cfg);
    json_free(want);
    return out;
}

json *obi_undo(obi_t *g, const char *dir, err_t *e)
{
    json *cfg, *old = NULL, *want = NULL, *out = NULL;
    char *text = NULL, mac[64], key[160], codec[48];
    size_t n, k;
    int ports, p;
    if (!(cfg = read_all(g, &ports, NULL, e)))
        return NULL;
    mac_name(g, cfg, mac, sizeof mac);
    if (!(text = ata_backup_read(dir, mac, &n, e)))
        goto done;
    old = json_new(JSON_OBJ);
    want = json_new(JSON_OBJ);
    if (!old || !want || ata_obi_parse(old, "", text, n) < 0) {
        no_memory(e);
        goto done;
    }
    /* every setting DreamDial may have changed, on both ports */
    for (k = 0; k < NUM_SETTINGS; k++)
        for (p = 1; p <= ports; p++) {
            key_of(k, p, key, sizeof key);
            if (json_get(old, key) && json_get(cfg, key))
                json_set_str(want, key, value_of(old, key));
        }
    for (k = 0; k < old->len; k++)
        if (other_codec(old->keys[k], codec, sizeof codec) && json_get_bool(&old->items[k], "rw", 0) &&
            json_get(cfg, old->keys[k]))
            json_set_str(want, old->keys[k], value_of(old, old->keys[k]));
    out = apply(g, want, cfg, ports, e);
done:
    free(text);
    json_free(cfg);
    json_free(old);
    json_free(want);
    return out;
}

json *obi_unlock(obi_t *g, err_t *e)
{
    static const char key[] = ADMIN "/AccessFromWAN";
    json *cfg, *want = NULL, *out = NULL;
    char why[300];
    int ports;
    if (!(cfg = read_all(g, &ports, NULL, e)))
        return NULL;
    if (ata_obi_provider_use(cfg, "", why, sizeof why)) {
        if ((out = json_new(JSON_OBJ)) != NULL)
            json_set_str(out, "provider", why);
        goto done;
    }
    if (read_page(g, ADMIN, cfg, NULL, e) < 0)
        goto done;
    if (!(want = json_new(JSON_OBJ)) || !(out = json_new(JSON_OBJ))) {
        no_memory(e);
        goto done;
    }
    if (same(value_of(cfg, key), "true")) {
        json_set_bool(out, "already", 1);
        goto done;
    }
    if (want_one(want, cfg, key, "true") < 0) {
        ata_fail(e, E_MSG, "This adapter has no setting to unlock it (AccessFromWAN), so nothing was changed.", NULL);
        goto fail;
    }
    if (write_values(g, want, cfg, e) < 0)
        goto fail;
    json_free(cfg);
    if (!(cfg = json_new(JSON_OBJ))) {
        no_memory(e);
        goto fail;
    }
    if (read_page(g, ADMIN, cfg, NULL, e) < 0)
        goto fail;
    if (!same(value_of(cfg, key), "true")) {
        ata_fail(e, E_MSG, "The adapter didn't accept the change (AccessFromWAN).", NULL);
        goto fail;
    }
    json_set_bool(out, "restarting", restart(g));
    goto done;
fail:
    json_free(out);
    out = NULL;
done:
    json_free(cfg);
    json_free(want);
    return out;
}

int obi_answers(const obi_t *g)
{
    char *text = NULL;
    err_t e;
    int r = ata_http_req(NULL, g->host, "GET", "/", NULL, NULL, 3000, &text, &e);
    free(text);
    return r == 0 || !strncmp(e.text, "HTTP Error 4", 12);      /* asking for the login = awake */
}

int obi_probe(const char *host)
{
    static const uint8_t obihai[3] = {0x9C, 0xAD, 0xEF};
    uint8_t mac[6];
    uint32_t ip;
    return ata_parse_ip(host, &ip) == 0 && ata_card(ip, mac) == 0 && !memcmp(mac, obihai, 3);
}

/* The impedance as an OBi lists it. */
const char *ata_obi_line(const char *imp)
{
    static const char *const names[][2] = {
        {"600+2.16uF", "600+2.16 uF"}, {"900+2.16uF", "900+2.16 uF"}, {"270+750||150nF", "270+(750||150 nF)"},
        {"220+820||120nF", "220+(820||120 nF)"}, {"220+820||115nF", "220+(820||115 nF)"},
        {"370+620||310nF", "370+(620||310 nF)"}};
    size_t k;
    for (k = 0; k < sizeof names / sizeof *names; k++)
        if (!strcmp(imp, names[k][0]))
            return names[k][1];
    return imp;
}
