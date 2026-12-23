/* SPDX-License-Identifier: MPL-2.0 */
/* dcnow_site.c - see dcnow_site.h. The page reading follows the Python
 * version's regular expressions. */
#include "dcnow_site.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dcnow.h"
#include "feeds.h"
#include "../net/https.h"
#include "../net/http.h"
#include "../util/md5.h"
#include "../platform/plat.h"

/* str.strip() for what people type: ASCII white space */
static int is_space(char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r') || (c >= '\x1c' && c <= '\x1f');
}

static void trim_copy(const char *s, char *out, size_t cap)
{
    size_t n;
    while (*s && is_space(*s))
        s++;
    n = strlen(s);
    while (n && is_space(s[n - 1]))
        n--;
    if (n >= cap)
        n = cap - 1;
    memcpy(out, s, n);
    out[n] = 0;
}

static int is_hex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

char *site_urlencode(const char *s)
{
    static const char hex[] = "0123456789ABCDEF";
    char *out = malloc(strlen(s) * 3 + 1), *o = out;
    if (!out)
        return NULL;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
            c == '-' || c == '~') {
            *o++ = (char)c;
        } else if (c == ' ') {
            *o++ = '+';
        } else {
            *o++ = '%';
            *o++ = hex[c >> 4];
            *o++ = hex[c & 15];
        }
    }
    *o = 0;
    return out;
}

void site_email_hash(const char *email, char out[33])
{
    char t[512];
    size_t i;
    trim_copy(email, t, sizeof t);
    for (i = 0; t[i]; i++)      /* ASCII only (Python lowercases all of Unicode) */
        if (t[i] >= 'A' && t[i] <= 'Z')
            t[i] = (char)(t[i] - 'A' + 'a');
    md5_hex(t, strlen(t), out);
}

/* re.search(name="FIELD" value="([^"]*)") (plus=1: [^"]+); malloc'd, unescaped */
static char *form_value(const char *page, const char *field, int plus)
{
    char pre[80];
    const char *p = page, *v, *q;
    snprintf(pre, sizeof pre, "name=\"%s\" value=\"", field);
    while ((p = strstr(p, pre)) != NULL) {
        v = p + strlen(pre);
        q = strchr(v, '"');
        if (!q)
            return NULL;            /* no later match can close either */
        if (q > v || !plus)
            return feeds_unescape(v, (size_t)(q - v));
        p++;
    }
    return NULL;
}

/* name="email_hash" value="([0-9a-f]{32})" */
static int email_hash_of(const char *page, char out[33])
{
    static const char pre[] = "name=\"email_hash\" value=\"";
    const char *p = page;
    size_t i;
    while ((p = strstr(p, pre)) != NULL) {
        const char *v = p + sizeof pre - 1;
        for (i = 0; i < 32 && ((v[i] >= '0' && v[i] <= '9') || (v[i] >= 'a' && v[i] <= 'f')); i++) {
        }
        if (i == 32 && v[32] == '"') {
            memcpy(out, v, 32);
            out[32] = 0;
            return 1;
        }
        p++;
    }
    out[0] = 0;
    return 0;
}

static void configure_url(const char *id, char *url, size_t ucap, char *test, size_t tcap)
{
    snprintf(url, ucap, "%s/now/configure/%s/", SITE_DCNOW, id);
    snprintf(test, tcap, "configure/%s/", id);
}

/* GET as urlopen does it: >= 400 is an error */
static char *get_page(const char *url, const char *test, unsigned timeout_ms, char *cookies, size_t ccap, char *err,
                      size_t errcap)
{
    https_opts o;
    char *t;
    int st;
    memset(&o, 0, sizeof o);
    o.url = url;
    o.timeout_ms = timeout_ms;
    o.max_redirects = 5;
    o.max_body = 4u << 20;
    o.cookies_out = cookies;
    o.cookies_cap = ccap;
    st = feeds_request(&o, test, &t, err, errcap);
    if (st >= 400) {
        snprintf(err, errcap, "HTTP Error %d", st);
        free(t);
        return NULL;
    }
    return st < 0 ? NULL : t;
}

json *site_get_profile(const char *id, char *err, size_t errcap)
{
    char url[256], test[128], hash[33];
    char *page = NULL, *name;
    json *r;
    configure_url(id, url, sizeof url, test, sizeof test);
    if (!(page = get_page(url, test, 15000, NULL, 0, err, errcap)))
        return NULL;
    name = form_value(page, "username", 0);
    if (!name) {
        snprintf(err, errcap, "the Dreamcast Now page didn't contain the expected form");
        free(page);
        return NULL;
    }
    email_hash_of(page, hash);
    free(page);
    r = json_new(JSON_OBJ);
    json_set_str(r, "username", name);
    json_set_str(r, "email_hash", hash);
    free(name);
    return r;
}

/* <[^>]+> -> " " */
static void strip_tags(const char *s, jbuf *b)
{
    while (*s) {
        const char *e;
        if (*s == '<' && s[1] && s[1] != '>' && (e = strchr(s + 1, '>')) != NULL) {
            jb_add(b, " ", 1);
            s = e + 1;
        } else {
            jb_add(b, s++, 1);
        }
    }
}

/* re.findall(r'<ul class="errorlist[^"]*">(.*?)</ul>', resp, re.S), joined, tags
 * out, unescaped, stripped. 1 = there were error lists (text may be ""). */
static int error_lists(const char *resp, char *out, size_t cap)
{
    static const char pre[] = "<ul class=\"errorlist";
    jbuf all, txt;
    const char *p = resp;
    int any = 0;
    jb_init(&all);
    while ((p = strstr(p, pre)) != NULL) {
        const char *q = p + sizeof pre - 1, *end;
        while (*q && *q != '"')
            q++;
        if (q[0] != '"' || q[1] != '>' || !(end = strstr(q + 2, "</ul>"))) {
            p++;
            continue;
        }
        if (any)
            jb_add(&all, " ", 1);
        jb_add(&all, q + 2, (size_t)(end - (q + 2)));
        any = 1;
        p = end + 5;
    }
    out[0] = 0;
    if (any && !all.err) {
        char *u;
        jb_init(&txt);
        jb_add(&all, "", 1);
        strip_tags(all.p ? all.p : "", &txt);
        jb_add(&txt, "", 1);
        if (!txt.err && (u = feeds_unescape(txt.p, strlen(txt.p))) != NULL) {
            trim_copy(u, out, cap);
            free(u);
        }
        jb_free(&txt);
    }
    jb_free(&all);
    return any;
}

int site_save_profile(const char *id, const char *username, const char *email, int keep_picture, char *err, size_t errcap)
{
    char url[256], test[128], cookies[HTTP_COOKIES_MAX], hash[33], referer[128], cookie_copy[HTTP_COOKIES_MAX];
    char *page, *token, *e1 = NULL, *e2 = NULL, *e3 = NULL, *stored, *kept;
    char trimmed[512];
    jbuf form;
    https_opts o;
    const char *hdrs[9];
    size_t h = 0;
    int st;
    configure_url(id, url, sizeof url, test, sizeof test);
    if (!(page = get_page(url, test, 15000, cookies, sizeof cookies, err, errcap)))
        return -1;
    token = form_value(page, "csrfmiddlewaretoken", 1);
    kept = keep_picture ? form_value(page, "email_hash", 0) : NULL;
    free(page);
    if (!token) {
        free(kept);
        snprintf(err, errcap, "the Dreamcast Now page didn't contain the expected form");
        return -1;
    }
    trim_copy(email, trimmed, sizeof trimmed);
    hash[0] = 0;
    if (trimmed[0])
        site_email_hash(trimmed, hash);
    else if (kept && strlen(kept) == 32 && strspn(kept, "0123456789abcdefABCDEF") == 32)
        memcpy(hash, kept, 33);         /* no email known here: the site's picture stays */
    free(kept);
    jb_init(&form);
    e1 = site_urlencode(token);
    e2 = site_urlencode(username);
    e3 = site_urlencode(hash);
    free(token);
    if (e1 && e2 && e3)
        jb_printf(&form, "csrfmiddlewaretoken=%s&username=%s&email_hash=%s", e1, e2, e3);
    free(e1);
    free(e2);
    free(e3);
    if (form.err || !form.p) {
        jb_free(&form);
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    /* sent the way the site's own page does (jQuery $.ajax from /now/configure/) */
    snprintf(referer, sizeof referer, "%s/now/configure/", SITE_DCNOW);
    snprintf(cookie_copy, sizeof cookie_copy, "%s", cookies);
    hdrs[h++] = "Referer";
    hdrs[h++] = referer;
    hdrs[h++] = "Origin";
    hdrs[h++] = SITE_DCNOW;
    hdrs[h++] = "X-Requested-With";
    hdrs[h++] = "XMLHttpRequest";
    if (cookie_copy[0]) {
        hdrs[h++] = "Cookie";
        hdrs[h++] = cookie_copy;
    }
    hdrs[h] = NULL;
    memset(&o, 0, sizeof o);
    o.method = "POST";
    o.url = url;
    o.content_type = "application/x-www-form-urlencoded";
    o.body = form.p;
    o.body_len = form.len;
    o.headers = hdrs;
    o.timeout_ms = 15000;
    o.max_body = 4u << 20;
    st = feeds_request(&o, test, &page, err, errcap);
    jb_free(&form);
    if (st >= 400)
        snprintf(err, errcap, "HTTP Error %d", st);
    if (st < 0 || st >= 400) {
        free(page);
        return -1;
    }
    if (error_lists(page, err, errcap)) {
        free(page);
        return -1;
    }
    free(page);
    /* the site answers 200 even when it doesn't store anything, so read it back */
    if (!(page = get_page(url, test, 15000, NULL, 0, err, errcap)))
        return -1;
    stored = form_value(page, "username", 0);
    free(page);
    if (!stored || strcmp(stored, username)) {
        /* the site silently drops a name another DreamPi already uses (no error shown) */
        snprintf(err, errcap,
                 "Dreamcast Now didn't keep the name '%s' (it still shows '%s'). That name is probably already "
                 "taken by another DreamPi, maybe your own Raspberry Pi DreamPi. Try a different name.",
                 username, stored ? stored : "None");
        free(stored);
        return -1;
    }
    free(stored);
    return 0;
}

json *site_gravatar(const char *email, char *err, size_t errcap)
{
    char hash[33], url[160], test[64], *body;
    https_opts o;
    json *r;
    int st;
    site_email_hash(email, hash);
    snprintf(url, sizeof url, "https://www.gravatar.com/avatar/%s?s=160&d=404", hash);
    snprintf(test, sizeof test, "gravatar/%s", hash);
    memset(&o, 0, sizeof o);
    o.url = url;
    o.timeout_ms = 10000;
    o.max_redirects = 5;
    o.max_body = 2u << 20;
    st = feeds_request(&o, test, &body, err, errcap);
    free(body);
    if (st < 0)
        return NULL;
    r = json_new(JSON_OBJ);
    if (st == 404) {
        json_set_bool(r, "registered", 0);
    } else if (st >= 400) {
        json_free(r);
        snprintf(err, errcap, "HTTP Error %d", st);
        return NULL;
    } else {
        json_set_bool(r, "registered", 1);
        json_set_str(r, "image", url);
    }
    return r;
}

int site_id_from_mac(const char *mac, char id[65])
{
    char hexd[13], s[18];
    size_t n = 0, i;
    for (; *mac; mac++)
        if (is_hex(*mac)) {
            if (n == 12)
                return -1;
            hexd[n++] = (char)(*mac >= 'a' ? *mac - 'a' + 'A' : *mac);
        }
    if (n != 12)
        return -1;
    for (i = 0; i < 6; i++) {
        s[3 * i] = hexd[2 * i];
        s[3 * i + 1] = hexd[2 * i + 1];
        s[3 * i + 2] = i < 5 ? ':' : 0;
    }
    return dcnow_sha256_hex(s, id);
}

/* [0-9A-Fa-f]{2}([:-]?[0-9A-Fa-f]{2}){5} */
static int looks_like_mac(const char *t)
{
    int k;
    if (!is_hex(t[0]) || !is_hex(t[1]))
        return 0;
    t += 2;
    for (k = 0; k < 5; k++) {
        if (*t == ':' || *t == '-')
            t++;
        if (!is_hex(t[0]) || !is_hex(t[1]))
            return 0;
        t += 2;
    }
    return *t == 0;
}

int site_resolve_id(const char *text, char id[65], char *src, size_t srccap, char *err, size_t errcap)
{
    char t[300], low[300], addr[64], url[128], why[200];
    const char *host;
    char *body = NULL;
    https_opts o;
    json *data = NULL;
    const json *mac;
    size_t i;
    int st;
    if (strlen(text) >= sizeof t) {
        snprintf(err, errcap, "Type the DreamPi's IP address (like 192.168.1.50), dreampi.local, "
                              "its MAC address or its ID, or paste the ID copied from your other PC.");
        return -1;
    }
    trim_copy(text, t, sizeof t);
    for (i = 0; t[i]; i++)
        low[i] = (char)(t[i] >= 'A' && t[i] <= 'Z' ? t[i] - 'A' + 'a' : t[i]);
    low[i] = 0;
    if (strlen(low) == DCNOW_ID_LEN && dcnow_valid_id(low)) {
        memcpy(id, low, DCNOW_ID_LEN + 1);
        snprintf(src, srccap, "ID");
        return 0;
    }
    if (looks_like_mac(t)) {
        if (site_id_from_mac(t, id) != 0) {
            snprintf(err, errcap, "couldn't work out the ID (crypto error)");
            return -1;
        }
        snprintf(src, srccap, "MAC address");
        return 0;
    }
    host = t[0] ? t : "dreampi.local";
    for (i = 0; host[i]; i++)
        if (!((host[i] >= 'A' && host[i] <= 'Z') || (host[i] >= 'a' && host[i] <= 'z') ||
              (host[i] >= '0' && host[i] <= '9') || host[i] == '.' || host[i] == '-'))
            break;
    if (host[i] || strlen(host) > 253) {
        snprintf(err, errcap, "Type the DreamPi's IP address (like 192.168.1.50), dreampi.local, "
                              "its MAC address or its ID, or paste the ID copied from your other PC.");
        return -1;
    }
    /* DreamPi's server only listens on IPv4, but dreampi.local often resolves to the
     * Pi's IPv6 address first (connection refused), so look up the IPv4 address ourselves. */
    if (plat_resolve_ipv4(host, addr, sizeof addr) != 0)
        snprintf(addr, sizeof addr, "%.63s", host);
    snprintf(url, sizeof url, "http://%s:1998/", addr);
    memset(&o, 0, sizeof o);
    o.url = url;
    o.timeout_ms = 6000;
    o.max_redirects = 5;
    o.max_body = 64 * 1024;
    why[0] = 0;
    st = feeds_request(&o, "dreampi", &body, why, sizeof why);
    if (st >= 400)
        snprintf(why, sizeof why, "HTTP Error %d", st);
    else if (st > 0 && !(data = json_parse(body, strlen(body), NULL, 0)))
        snprintf(why, sizeof why, "the answer wasn't JSON");
    free(body);
    if (st < 0 || st >= 400 || !data) {
        snprintf(err, errcap, "Couldn't reach a DreamPi at %s (%s). Make sure the Pi is on and connected to your "
                              "network, or type its IP address.", host, why);
        return -1;
    }
    mac = data->type == JSON_OBJ ? json_get(data, "mac_address") : NULL;
    if (!mac || mac->type != JSON_STR || strlen(mac->str) != DCNOW_ID_LEN || !dcnow_valid_id(mac->str)) {
        snprintf(err, errcap, "%s answered, but not like a DreamPi does.", host);
        json_free(data);
        return -1;
    }
    for (i = 0; i <= DCNOW_ID_LEN; i++)
        id[i] = (char)(mac->str[i] >= 'A' && mac->str[i] <= 'F' ? mac->str[i] - 'A' + 'a' : mac->str[i]);
    json_free(data);
    if (!strcmp(addr, host))
        snprintf(src, srccap, "DreamPi at %s", host);
    else
        snprintf(src, srccap, "DreamPi at %s (%s)", host, addr);
    return 0;
}
