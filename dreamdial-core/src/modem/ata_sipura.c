/* SPDX-License-Identifier: MPL-2.0 */
/* ata_sipura.c - Linksys PAP2T, SPA2102 and SPA3102. The SPA112's older
 * relatives: the same setting names and /admin/resync (Linksys ATA
 * Administration Guide), but no config.xml we can count on, so the settings
 * are read off the web page, by the names printed on it, and a login is the
 * web server's own (HTTP authentication). The page layout follows a saved
 * PAP2T 5.1.6 page. NOT TRIED ON A REAL ONE: anything not as expected stops
 * before a change. */
#include "ata_int.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../platform/plat.h"
#include "../util/md5.h"

const char *const ata_sipura_extras[SIPURA_EXTRAS] = {"Echo_Supp_Enable", "FAX_CED_Detect_Enable",
                                                      "Use_Outbound_Proxy"};

int ata_sipura_of(const char *model)
{
    return strstr(model, "PAP2T") ? SIPURA_PAP2T : strstr(model, "SPA2102") ? SIPURA_2102
           : strstr(model, "SPA3102") ? SIPURA_3102 : 0;
}

/* ---- the settings ---- */

int ata_sipura_adjust(json *want, int port, int sipura, const json *cfg, const char **missing)
{
    static char name[64];       /* only names one of ours, for the message */
    /* not every one of them has these (the PAP2T has no fax relay) */
    static const char *const maybe[] = {"Modem_Line", "FAX_V21_Detect_Enable", "FAX_Enable_T38"};
    char key[64];
    size_t k;
    *missing = NULL;
    for (k = 0; k < SIPURA_EXTRAS; k++) {
        snprintf(key, sizeof key, "%s_%d_", ata_sipura_extras[k], port);
        if (json_set_str(want, key, "No") < 0)
            return -1;
    }
    snprintf(key, sizeof key, "Jitter_Buffer_Adjustment_%d_", port);
    if (json_set_str(want, key, "disable") < 0)     /* their word for "No" */
        return -1;
    for (k = 0; k < sizeof maybe / sizeof *maybe; k++) {
        if (k == 2 && sipura != SIPURA_PAP2T)
            continue;
        snprintf(key, sizeof key, "%s_%d_", maybe[k], port);
        if (!json_get(cfg, key))
            json_remove(want, key);
    }
    for (k = 0; k < want->len; k++)
        if (!json_get(cfg, want->keys[k])) {
            size_t i;
            snprintf(name, sizeof name, "%s", want->keys[k]);
            i = strlen(name);
            if (i > 3 && name[i - 1] == '_' && isdigit((unsigned char)name[i - 2]) && name[i - 3] == '_')
                name[i - 3] = 0;
            for (i = 0; name[i]; i++)
                if (name[i] == '_')
                    name[i] = ' ';
            *missing = name;
            break;
        }
    return 0;
}

/* ---- the login ---- */

/* name="value" (or unquoted) out of a Digest challenge; 0 = not there. */
static int challenge_item(const char *c, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name), o;
    out[0] = 0;
    while (*c) {
        const char *n;
        size_t l;
        int hit;
        while (*c == ' ' || *c == ',')
            c++;
        n = c;
        while (*c && *c != '=' && *c != ',' && *c != ' ')
            c++;
        l = (size_t)(c - n);
        if (*c != '=') {            /* the word "Digest" */
            continue;
        }
        c++;
        hit = l == nl;
        for (o = 0; hit && o < nl; o++)
            hit = tolower((unsigned char)n[o]) == name[o];
        o = 0;
        if (*c == '"') {
            for (c++; *c && *c != '"'; c++)
                if (o + 1 < cap && hit)
                    out[o++] = *c;
            if (*c)
                c++;
        } else {
            for (; *c && *c != ',' && *c != ' '; c++)
                if (o + 1 < cap && hit)
                    out[o++] = *c;
        }
        if (hit) {
            out[o] = 0;
            return 1;
        }
    }
    return 0;
}

static void md5_of(char out[33], const char *a, const char *b, const char *c)
{
    char t[1600];
    int n = snprintf(t, sizeof t, "%s:%s%s%s", a, b, c ? ":" : "", c ? c : "");
    md5_hex(t, n < 0 ? 0 : (size_t)n < sizeof t ? (size_t)n : sizeof t - 1, out);
}

int ata_web_auth(const char *challenge, const char *user, const char *pass, const char *method, const char *path,
                 char *out, size_t cap)
{
    char realm[128], nonce[256], opaque[256], qop[64], alg[32], ha1[33], ha2[33], resp[33], cnonce[9], mid[400];
    char scheme[7] = "";
    size_t k;
    int n, auth;
    for (k = 0; k < 6 && challenge[k]; k++)
        scheme[k] = (char)tolower((unsigned char)challenge[k]);
    if (!strncmp(scheme, "basic", 5)) {
        static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        unsigned char in[200];
        size_t o = 6, len;
        n = snprintf((char *)in, sizeof in, "%s:%s", user, pass);
        if (n < 0 || (size_t)n >= sizeof in || cap < 8 + ((size_t)n + 2) / 3 * 4)
            return -1;
        len = (size_t)n;
        memcpy(out, "Basic ", 6);
        for (k = 0; k < len; k += 3) {
            unsigned v = (unsigned)in[k] << 16 | (k + 1 < len ? (unsigned)in[k + 1] << 8 : 0) |
                         (k + 2 < len ? in[k + 2] : 0);
            out[o++] = b64[v >> 18];
            out[o++] = b64[(v >> 12) & 63];
            out[o++] = k + 1 < len ? b64[(v >> 6) & 63] : '=';
            out[o++] = k + 2 < len ? b64[v & 63] : '=';
        }
        out[o] = 0;
        return 0;
    }
    if (strcmp(scheme, "digest") || !challenge_item(challenge + 6, "nonce", nonce, sizeof nonce))
        return -1;
    challenge += 6;
    challenge_item(challenge, "realm", realm, sizeof realm);
    challenge_item(challenge, "opaque", opaque, sizeof opaque);
    if (challenge_item(challenge, "algorithm", alg, sizeof alg) && strcmp(alg, "MD5") && strcmp(alg, "md5"))
        return -1;
    auth = challenge_item(challenge, "qop", qop, sizeof qop) && strstr(qop, "auth");
    snprintf(cnonce, sizeof cnonce, "%08x", (unsigned)plat_random32());
    md5_of(ha1, user, realm, pass);
    md5_of(ha2, method, path, NULL);
    if (auth)
        snprintf(mid, sizeof mid, "%s:00000001:%s:auth", nonce, cnonce);
    else
        snprintf(mid, sizeof mid, "%s", nonce);
    md5_of(resp, ha1, mid, ha2);
    n = snprintf(out, cap, "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\"%s%s%s",
                 user, realm, nonce, path, resp, opaque[0] ? ", opaque=\"" : "", opaque, opaque[0] ? "\"" : "");
    if (n < 0 || (size_t)n >= cap)
        return -1;
    if (auth) {
        int m = snprintf(out + n, cap - (size_t)n, ", qop=auth, nc=00000001, cnonce=\"%s\"", cnonce);
        if (m < 0 || (size_t)m >= cap - (size_t)n)
            return -1;
    }
    return 0;
}

/* ---- reading the page ---- */

static int ci_at(const char *s, size_t n, size_t i, const char *word)
{
    for (; *word; word++, i++)
        if (i >= n || tolower((unsigned char)s[i]) != *word)
            return 0;
    return 1;
}

/* The '>' closing the tag opened at i (quoted values may hold one), or n. */
size_t ata_tag_end(const char *s, size_t n, size_t i)
{
    char q = 0, last = 0;
    for (; i < n; i++) {
        if (q) {
            if (s[i] == q)
                q = 0;
        } else if ((s[i] == '"' || s[i] == '\'') && last == '=') {
            q = s[i];
        } else if (s[i] == '>') {
            return i;
        }
        if (!isspace((unsigned char)s[i]))
            last = s[i];
    }
    return n;
}

/* An attribute of the tag text s[0..n) (after the tag's name): its value's
 * place. 0 = not there. */
int ata_attr(const char *s, size_t n, const char *want, const char **val, size_t *vl)
{
    size_t i = 0;
    *val = "";
    *vl = 0;
    while (i < n) {
        size_t ns, nl, vs = 0, ve = 0;
        int hit;
        while (i < n && (isspace((unsigned char)s[i]) || s[i] == '/'))
            i++;
        ns = i;
        while (i < n && !isspace((unsigned char)s[i]) && s[i] != '=' && s[i] != '/')
            i++;
        nl = i - ns;
        while (i < n && isspace((unsigned char)s[i]))
            i++;
        if (i < n && s[i] == '=') {
            i++;
            while (i < n && isspace((unsigned char)s[i]))
                i++;
            if (i < n && (s[i] == '"' || s[i] == '\'')) {
                char q = s[i++];
                vs = i;
                while (i < n && s[i] != q)
                    i++;
                ve = i;
                if (i < n)
                    i++;
            } else {
                vs = i;
                while (i < n && !isspace((unsigned char)s[i]))
                    i++;
                ve = i;
            }
        } else if (!nl) {
            i++;
            continue;
        }
        hit = nl == strlen(want) && ci_at(s, n, ns, want);
        if (hit) {
            *val = s + vs;
            *vl = ve - vs;
            return 1;
        }
    }
    return 0;
}

/* Trimmed, entities undone, "yes"/"no" as a profile writes them. */
static void clean(const char *s, size_t n, char *out, size_t cap)
{
    static const struct { const char *name; char ch; } ents[] = {
        {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}, {"&#39;", '\''},
        {"&nbsp;", ' '}};
    size_t i = 0, o = 0, k;
    while (i < n && o + 1 < cap) {
        for (k = 0; k < sizeof ents / sizeof *ents; k++)
            if (s[i] == '&' && ci_at(s, n, i, ents[k].name))
                break;
        if (k < sizeof ents / sizeof *ents) {
            out[o++] = ents[k].ch;
            i += strlen(ents[k].name);
        } else {
            out[o++] = s[i++];
        }
    }
    while (o && isspace((unsigned char)out[o - 1]))
        o--;
    out[o] = 0;
    for (i = 0; isspace((unsigned char)out[i]); i++)
        ;
    memmove(out, out + i, o - i + 1);
    if (!strcmp(out, "yes"))
        out[0] = 'Y';
    else if (!strcmp(out, "no"))
        out[0] = 'N';
}

typedef struct {
    json *obj;
    char suffix[8];         /* "_1_" on a line's tab */
    int skip;               /* a tab we don't read */
    char label[64];         /* "Line_Enable", waiting for its box */
    int status_line;        /* "Line 2 Status" was last */
    int err;
} page;

static void put(page *p, const char *val, size_t vl)
{
    char key[80], v[1024];
    if (!p->label[0] || p->skip) {
        p->label[0] = 0;
        return;
    }
    if (!strcmp(p->label, "Hook_State") && p->status_line)
        snprintf(key, sizeof key, "Hook_State_%d_", p->status_line);
    else
        snprintf(key, sizeof key, "%s%s", p->label, p->suffix);
    clean(val, vl, v, sizeof v);
    if (!json_get(p->obj, key) && json_set_str(p->obj, key, v) < 0)
        p->err = 1;
    p->label[0] = 0;
}

static void text(page *p, const char *s, size_t n)
{
    char t[80];
    size_t k, l;
    int line;
    if (n >= sizeof t)
        return;
    clean(s, n, t, sizeof t);
    l = strlen(t);
    if (sscanf(t, "Line %d Status", &line) == 1 && line > 0 && line < 10)
        p->status_line = line;
    if (l < 2 || l >= sizeof p->label || t[l - 1] != ':')
        return;
    t[--l] = 0;
    for (k = 0; k < l; k++) {
        if (t[k] == ' ')
            t[k] = '_';
        else if (!isalnum((unsigned char)t[k]) && t[k] != '-' && t[k] != '_')
            return;
    }
    memcpy(p->label, t, l + 1);
}

/* Which tab starts here. The names are part of the key, or the tab is skipped:
 * router pages and the User tabs aren't ours to read. */
static void tab(page *p, const char *id, size_t n)
{
    static const struct { const char *id, *suffix; } tabs[] = {
        {"info", ""}, {"sip", ""}, {"provisioning", ""}, {"regional", ""}, {"line 1", "_1_"}, {"line 2", "_2_"},
        {"pstn line", "_PSTN_"}};
    size_t k;
    p->label[0] = 0;
    p->suffix[0] = 0;
    p->skip = 1;
    for (k = 0; k < sizeof tabs / sizeof *tabs; k++)
        if (n == strlen(tabs[k].id) && ci_at(id, n, 0, tabs[k].id)) {
            snprintf(p->suffix, sizeof p->suffix, "%s", tabs[k].suffix);
            p->skip = 0;
        }
}

json *ata_parse_web(const char *s, size_t n)
{
    page p;
    size_t i = 0;
    int in_select = 0, got = 0;
    const char *opt = NULL, *first = NULL;
    size_t opt_len = 0, first_len = 0;
    memset(&p, 0, sizeof p);
    p.skip = 1;                         /* nothing before the first tab */
    if (!(p.obj = json_new(JSON_OBJ)))
        return NULL;
    while (i < n && !p.err) {
        size_t ts, te, ns;
        const char *a, *v;
        size_t an, vl;
        if (s[i] != '<') {
            ts = i;
            while (i < n && s[i] != '<')
                i++;
            if (!in_select)
                text(&p, s + ts, i - ts);
            continue;
        }
        if (ci_at(s, n, i, "<!--")) {
            for (i += 4; i < n && !ci_at(s, n, i, "-->"); i++)
                ;
            continue;
        }
        if (ci_at(s, n, i, "<script") || ci_at(s, n, i, "<style")) {
            const char *close = ci_at(s, n, i, "<script") ? "</script" : "</style";
            for (i++; i < n && !ci_at(s, n, i, close); i++)
                ;
            continue;
        }
        ns = i + 1;
        te = ata_tag_end(s, n, ns);
        a = s + ns;
        while (a < s + te && !isspace((unsigned char)*a))
            a++;
        an = (size_t)(s + te - a);
        i = te < n ? te + 1 : n;
        if (ci_at(s, n, ns, "div")) {
            if (ata_attr(a, an, "class", &v, &vl) && vl >= 8 && ci_at(v, vl, 0, "tab-page") &&
                ata_attr(a, an, "id", &v, &vl))
                tab(&p, v, vl);
        } else if (ci_at(s, n, ns, "input")) {
            if (ata_attr(a, an, "type", &v, &vl) && (ci_at(v, vl, 0, "password") || ci_at(v, vl, 0, "hidden") ||
                                                  ci_at(v, vl, 0, "submit") || ci_at(v, vl, 0, "button"))) {
                p.label[0] = 0;
            } else {
                ata_attr(a, an, "value", &v, &vl);
                put(&p, v, vl);
            }
        } else if (ci_at(s, n, ns, "select")) {
            in_select = 1;
            got = 0;
            first = NULL;
        } else if (in_select && ci_at(s, n, ns, "option")) {
            size_t e = i;
            while (e < n && s[e] != '<')
                e++;
            opt = s + i;
            opt_len = e - i;
            if (!first) {
                first = opt;
                first_len = opt_len;
            }
            if (!got && ata_attr(a, an, "selected", &v, &vl)) {
                got = 1;
                put(&p, opt, opt_len);
            }
        } else if (ci_at(s, n, ns, "/select")) {
            in_select = 0;
            if (!got && first)
                put(&p, first, first_len);
            p.label[0] = 0;
        } else if (ci_at(s, n, ns, "font") && p.label[0]) {      /* a status value, maybe empty */
            size_t e = i;
            while (e < n && s[e] != '<')
                e++;
            put(&p, s + i, e - i);
            i = e;
        } else if (ci_at(s, n, ns, "/tr")) {
            p.label[0] = 0;
        }
    }
    if (p.err) {
        json_free(p.obj);
        return NULL;
    }
    return p.obj;
}
