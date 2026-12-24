/* SPDX-License-Identifier: MPL-2.0 */
/* upnp.c - UPnP IGD port mapping client (see upnp.h). */
#include "upnp.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../platform/plat.h"

#define SSDP_IP 0xEFFFFFFAu        /* 239.255.255.250 */
#define SSDP_PORT 1900
#define MAX_LOCATIONS 4
#define MAX_RESPONSE 65536

/* ------------------------------------------------------------ parsers */

static long find(const char *h, size_t n, size_t from, const char *needle)
{
    size_t k = strlen(needle), i;
    if (k == 0 || n < k)
        return -1;
    for (i = from; i + k <= n; i++)
        if (memcmp(h + i, needle, k) == 0)
            return (long)i;
    return -1;
}

static int ieq(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
            return 0;
    return 1;
}

/* text of the first <tag>...</tag> in [from, to); 0 = found */
static int tag_text(const char *x, size_t to, size_t from, const char *tag, char *out, size_t cap)
{
    char open[48], close[48];
    long a, b;
    size_t len;
    snprintf(open, sizeof open, "<%s>", tag);
    snprintf(close, sizeof close, "</%s>", tag);
    a = find(x, to, from, open);
    if (a < 0)
        return -1;
    a += (long)strlen(open);
    b = find(x, to, (size_t)a, close);
    if (b < 0)
        return -1;
    while (a < b && isspace((unsigned char)x[a]))
        a++;
    while (b > a && isspace((unsigned char)x[b - 1]))
        b--;
    len = (size_t)(b - a);
    if (len + 1 > cap)
        return -1;
    memcpy(out, x + a, len);
    out[len] = 0;
    return 0;
}

static int path_ok(const char *p)
{
    for (; *p; p++)
        if ((unsigned char)*p <= 0x20 || (unsigned char)*p >= 0x7F || *p == '<' || *p == '>' || *p == '"')
            return 0;
    return 1;
}

static int service_ok(const char *s)
{
    const char *p;
    if (!*s || (!strstr(s, "WANIPConnection") && !strstr(s, "WANPPPConnection")))
        return 0;
    for (p = s; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != ':' && *p != '.' && *p != '-' && *p != '_')
            return 0;
    return 1;
}

int upnp_parse_ssdp(const char *msg, size_t n, char *buf, size_t cap)
{
    size_t i = 0;
    while (i < n) {
        size_t e = i, len;
        while (e < n && msg[e] != '\r' && msg[e] != '\n')
            e++;
        if (e - i > 9 && ieq(msg + i, "location:", 9)) {
            size_t a = i + 9;
            while (a < e && (msg[a] == ' ' || msg[a] == '\t'))
                a++;
            len = e - a;
            while (len && isspace((unsigned char)msg[a + len - 1]))
                len--;
            if (len == 0 || len + 1 > cap)
                return -1;
            memcpy(buf, msg + a, len);
            buf[len] = 0;
            return 0;
        }
        i = e;
        while (i < n && (msg[i] == '\r' || msg[i] == '\n'))
            i++;
    }
    return -1;
}

int upnp_parse_url(const char *url, uint32_t *ip, uint16_t *port, char *path, size_t cap)
{
    const char *p = url;
    uint32_t a = 0;
    unsigned long pt = 80;
    int i;
    if (strlen(url) < 8 || !ieq(url, "http://", 7))
        return -1;
    p += 7;
    for (i = 0; i < 4; i++) {
        unsigned v = 0;
        int digits = 0;
        while (isdigit((unsigned char)*p) && digits < 4) {
            v = v * 10 + (unsigned)(*p++ - '0');
            digits++;
        }
        if (!digits || v > 255)
            return -1;
        a = a << 8 | v;
        if (i < 3 && *p++ != '.')
            return -1;
    }
    if (*p == ':') {
        int digits = 0;
        p++;
        pt = 0;
        while (isdigit((unsigned char)*p) && digits < 6) {
            pt = pt * 10 + (unsigned long)(*p++ - '0');
            digits++;
        }
        if (!digits || pt == 0 || pt > 65535)
            return -1;
    }
    if (*p && *p != '/')
        return -1;                      /* a hostname or junk after the address */
    if (!*p)
        p = "/";
    if (strlen(p) + 1 > cap || !path_ok(p))
        return -1;
    strcpy(path, p);
    *ip = a;
    *port = (uint16_t)pt;
    return 0;
}

int upnp_parse_desc(upnp_t *u, const char *xml, size_t n, const char *base)
{
    char urlbase[256], stype[128], ctl[256], full[512];
    const char *b = base;
    size_t from = 0;
    if (tag_text(xml, n, 0, "URLBase", urlbase, sizeof urlbase) == 0 && urlbase[0])
        b = urlbase;
    for (;;) {
        long s = find(xml, n, from, "<service>"), e;
        uint32_t ip;
        uint16_t port;
        if (s < 0)
            return -1;
        e = find(xml, n, (size_t)s, "</service>");
        if (e < 0)
            return -1;
        from = (size_t)e + 10;
        if (tag_text(xml, (size_t)e, (size_t)s, "serviceType", stype, sizeof stype) != 0 || !service_ok(stype))
            continue;
        if (tag_text(xml, (size_t)e, (size_t)s, "controlURL", ctl, sizeof ctl) != 0 || !ctl[0])
            continue;
        if (ieq(ctl, "http://", 7) && strlen(ctl) >= 7) {
            snprintf(full, sizeof full, "%s", ctl);
        } else {
            /* relative: against the base's directory, or its root for "/x" */
            char bpath[256];
            uint32_t bip;
            uint16_t bport;
            char *slash;
            if (upnp_parse_url(b, &bip, &bport, bpath, sizeof bpath) != 0)
                continue;
            if (ctl[0] != '/') {
                slash = strrchr(bpath, '/');
                slash[1] = 0;           /* bpath always starts with '/' */
            } else {
                bpath[0] = 0;
            }
            snprintf(full, sizeof full, "http://%u.%u.%u.%u:%u%s%s", (unsigned)(bip >> 24),
                     (unsigned)(bip >> 16 & 255), (unsigned)(bip >> 8 & 255), (unsigned)(bip & 255),
                     bport, bpath, ctl);
        }
        if (upnp_parse_url(full, &ip, &port, u->path, sizeof u->path) != 0)
            continue;
        u->ip = ip;
        u->port = port;
        snprintf(u->service, sizeof u->service, "%s", stype);
        return 0;
    }
}

/* ------------------------------------------------------------- HTTP */

static unsigned tmo(const upnp_t *u)
{
    return u->timeout_ms ? u->timeout_ms : 3000;
}

static int wait_sock(plat_sock s, int want, uint64_t deadline)
{
    plat_pollent e;
    uint64_t now = plat_now_ms();
    if (now >= deadline)
        return 0;
    e.s = s;
    e.want = want;
    e.got = 0;
    if (plat_poll(&e, 1, (int)(deadline - now)) <= 0)
        return 0;
    return e.got;
}

/* One request, Connection: close. Returns the HTTP status (or -1); *body is
 * malloc'd (NUL-terminated), the caller frees it. */
static int http_do(uint32_t ip, uint16_t port, const char *req, size_t reqlen, unsigned timeout_ms,
                   char **body, size_t *bodylen, uint32_t *local_ip)
{
    uint64_t deadline = plat_now_ms() + timeout_ms;
    plat_sock s = plat_tcp_connect(ip, port);
    char *resp;
    size_t n = 0, off = 0;
    int status = -1;
    long hdr;

    *body = NULL;
    *bodylen = 0;
    if (s == PLAT_BADSOCK)
        return -1;
    if (!(wait_sock(s, PLAT_WRITE, deadline) & (PLAT_WRITE | PLAT_READ)) || plat_connect_error(s) != 0) {
        plat_close(s);
        return -1;
    }
    if (local_ip)
        *local_ip = plat_sock_local_ip(s);
    while (off < reqlen) {
        long w = plat_send(s, req + off, reqlen - off);
        if (w > 0)
            off += (size_t)w;
        else if (w == PLAT_AGAIN && (wait_sock(s, PLAT_WRITE, deadline) & PLAT_WRITE))
            continue;
        else {
            plat_close(s);
            return -1;
        }
    }
    resp = malloc(MAX_RESPONSE + 1);
    if (!resp) {
        plat_close(s);
        return -1;
    }
    while (n < MAX_RESPONSE) {
        long r = plat_recv(s, resp + n, MAX_RESPONSE - n);
        if (r > 0)
            n += (size_t)r;
        else if (r == 0)
            break;
        else if (r == PLAT_AGAIN && (wait_sock(s, PLAT_READ, deadline) & PLAT_READ))
            continue;
        else
            break;              /* error or timeout: use what came */
    }
    plat_close(s);
    resp[n] = 0;
    if (n >= 12 && memcmp(resp, "HTTP/1.", 7) == 0 && isdigit((unsigned char)resp[9]) &&
        isdigit((unsigned char)resp[10]) && isdigit((unsigned char)resp[11]))
        status = (resp[9] - '0') * 100 + (resp[10] - '0') * 10 + (resp[11] - '0');
    hdr = find(resp, n, 0, "\r\n\r\n");
    if (status < 0 || hdr < 0) {
        free(resp);
        return -1;
    }
    *bodylen = n - (size_t)hdr - 4;
    memmove(resp, resp + hdr + 4, *bodylen + 1);
    *body = resp;
    return status;
}

/* ---------------------------------------------------------- discovery */

static int fetch_desc(upnp_t *u, const char *loc)
{
    uint32_t ip, lan = 0;
    uint16_t port;
    char path[256], req[512], *body;
    size_t blen;
    int st, rc = -1;
    if (upnp_parse_url(loc, &ip, &port, path, sizeof path) != 0)
        return -1;
    snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %u.%u.%u.%u:%u\r\nConnection: close\r\n\r\n",
             path, (unsigned)(ip >> 24), (unsigned)(ip >> 16 & 255), (unsigned)(ip >> 8 & 255),
             (unsigned)(ip & 255), port);
    st = http_do(ip, port, req, strlen(req), tmo(u), &body, &blen, &lan);
    if (st == 200 && upnp_parse_desc(u, body, blen, loc) == 0 && lan) {
        u->lan_ip = lan;
        rc = 0;
    }
    free(body);
    return rc;
}

int upnp_discover(upnp_t *u, uint32_t ssdp_ip, uint16_t ssdp_port, unsigned wait_ms)
{
    static const char *const st[] = {
        "urn:schemas-upnp-org:device:InternetGatewayDevice:1",
        "urn:schemas-upnp-org:device:InternetGatewayDevice:2",
    };
    char locs[MAX_LOCATIONS][256];
    int nloc = 0, i;
    uint64_t deadline;
    plat_sock s;
    unsigned keep = u->timeout_ms;

    memset(u, 0, sizeof *u);
    u->timeout_ms = keep;
    if (!ssdp_ip) {
        ssdp_ip = SSDP_IP;
        ssdp_port = SSDP_PORT;
    }
    s = plat_udp_open(0, NULL);
    if (s == PLAT_BADSOCK)
        return -1;
    for (i = 0; i < 2; i++) {
        char req[256];
        int n = snprintf(req, sizeof req, "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
                         "MAN: \"ssdp:discover\"\r\nMX: 2\r\nST: %s\r\n\r\n", st[i]);
        plat_sendto(s, req, (size_t)n, ssdp_ip, ssdp_port);
    }
    deadline = plat_now_ms() + (wait_ms ? wait_ms : 3000);
    while (nloc < MAX_LOCATIONS && (wait_sock(s, PLAT_READ, deadline) & PLAT_READ)) {
        char msg[2048], loc[256];
        uint32_t from;
        uint16_t fport;
        long r = plat_recvfrom(s, msg, sizeof msg - 1, &from, &fport);
        int dup = 0;
        if (r <= 0)
            continue;
        if (upnp_parse_ssdp(msg, (size_t)r, loc, sizeof loc) != 0)
            continue;
        for (i = 0; i < nloc; i++)
            if (!strcmp(locs[i], loc))
                dup = 1;
        if (!dup)
            strcpy(locs[nloc++], loc);
    }
    plat_close(s);
    for (i = 0; i < nloc; i++)
        if (fetch_desc(u, locs[i]) == 0)
            return 0;
    return -1;
}

/* ---------------------------------------------------------------- SOAP */

#define LEASE 86400             /* a crash leaves the ports open for a day at most */
#define RENEW_MS (LEASE / 2 * 1000ull)
#define REMOVE_MS 60000
#define REMOVERS 4

static int soap(const upnp_t *u, const char *action, const char *args)
{
    char env[2048], req[3072], *body;
    size_t blen;
    int n, st;
    n = snprintf(env, sizeof env,
                 "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                 "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>"
                 "<u:%s xmlns:u=\"%s\">%s</u:%s></s:Body></s:Envelope>",
                 action, u->service, args, action);
    if (n < 0 || (size_t)n >= sizeof env)
        return -1;
    n = snprintf(req, sizeof req,
                 "POST %s HTTP/1.0\r\nHost: %u.%u.%u.%u:%u\r\nContent-Type: text/xml; charset=\"utf-8\"\r\n"
                 "SOAPAction: \"%s#%s\"\r\nContent-Length: %u\r\nConnection: close\r\n\r\n%s",
                 u->path, (unsigned)(u->ip >> 24), (unsigned)(u->ip >> 16 & 255), (unsigned)(u->ip >> 8 & 255),
                 (unsigned)(u->ip & 255), u->port, u->service, action, (unsigned)strlen(env), env);
    if (n < 0 || (size_t)n >= sizeof req)
        return -1;
    st = http_do(u->ip, u->port, req, (size_t)n, tmo(u), &body, &blen, NULL);
    free(body);
    return st == 200 ? 0 : st;
}

/* our own description text: plain ASCII, XML-escaped */
static void xml_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (; *in && o + 7 < cap; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '&') { memcpy(out + o, "&amp;", 5); o += 5; }
        else if (c == '<') { memcpy(out + o, "&lt;", 4); o += 4; }
        else if (c == '>') { memcpy(out + o, "&gt;", 4); o += 4; }
        else if (c >= 0x20 && c < 0x7F) out[o++] = (char)c;
    }
    out[o] = 0;
}

static int add_one(const upnp_t *u, uint16_t port, uint8_t proto, const char *desc, unsigned lease)
{
    char args[1024], d[256];
    xml_escape(desc ? desc : "DreamDial", d, sizeof d);
    snprintf(args, sizeof args,
             "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort>"
             "<NewProtocol>%s</NewProtocol><NewInternalPort>%u</NewInternalPort>"
             "<NewInternalClient>%u.%u.%u.%u</NewInternalClient><NewEnabled>1</NewEnabled>"
             "<NewPortMappingDescription>%s</NewPortMappingDescription><NewLeaseDuration>%u</NewLeaseDuration>",
             port, proto == 6 ? "TCP" : "UDP", port, (unsigned)(u->lan_ip >> 24), (unsigned)(u->lan_ip >> 16 & 255),
             (unsigned)(u->lan_ip >> 8 & 255), (unsigned)(u->lan_ip & 255), d, lease);
    return soap(u, "AddPortMapping", args);
}

int upnp_add(upnp_t *u, uint16_t port, uint8_t proto, const char *desc)
{
    int st;
    if (!u->ip || !u->lan_ip || u->nadded >= UPNP_MAX_MAPS)
        return -1;
    if (!u->lease_known)
        u->lease = LEASE;
    st = add_one(u, port, proto, desc, u->lease);
    if (st > 0 && !u->lease_known) {        /* some routers only take mappings without an end */
        st = add_one(u, port, proto, desc, 0);
        if (st == 0)
            u->lease = 0;
    }
    if (st == 0) {
        u->lease_known = 1;
        u->added[u->nadded].port = port;
        u->added[u->nadded].proto = proto;
        u->nadded++;
    }
    return st;
}

/* A slow router takes a quarter of a second for each of the 230 or so: a few at once. */
typedef struct {
    upnp_t *u;
    plat_mutex *lock;
    size_t next;
    uint64_t end;
    unsigned char gone[UPNP_MAX_MAPS];
} remover;

static void remove_some(void *ctx)
{
    remover *r = ctx;
    for (;;) {
        char args[256];
        size_t i;
        int st, tries;
        plat_mutex_lock(r->lock);
        i = r->next++;
        plat_mutex_unlock(r->lock);
        if (i >= r->u->nadded)
            return;
        snprintf(args, sizeof args,
                 "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort><NewProtocol>%s</NewProtocol>",
                 r->u->added[i].port, r->u->added[i].proto == 6 ? "TCP" : "UDP");
        for (st = -1, tries = 0; st != 0 && tries < 2 && plat_now_ms() < r->end; tries++)
            st = soap(r->u, "DeletePortMapping", args);
        r->gone[i] = st == 0;
    }
}

size_t upnp_remove_all(upnp_t *u)
{
    remover r;
    plat_thread *t[REMOVERS - 1];
    size_t i, left = 0, removed;
    memset(&r, 0, sizeof r);
    if (!u->nadded || !(r.lock = plat_mutex_new()))
        return 0;
    r.u = u;
    r.end = plat_now_ms() + REMOVE_MS;
    for (i = 0; i < REMOVERS - 1; i++)
        t[i] = u->nadded > 8 ? plat_thread_start(remove_some, &r) : NULL;
    remove_some(&r);
    for (i = 0; i < REMOVERS - 1; i++)
        if (t[i])
            plat_thread_join(t[i]);
    plat_mutex_free(r.lock);
    for (i = 0; i < u->nadded; i++)
        if (!r.gone[i])
            u->added[left++] = u->added[i];
    removed = u->nadded - left;
    u->nadded = left;
    return removed;
}

static int keep_stopped(upnp_t *u)
{
    int stop;
    plat_mutex_lock(u->lock);
    stop = u->keep_stop;
    plat_mutex_unlock(u->lock);
    return stop || plat_stop_requested();
}

static void keep(void *ctx)
{
    upnp_t *u = ctx;
    uint64_t next = plat_now_ms() + RENEW_MS;
    size_t i;
    while (!keep_stopped(u)) {
        plat_sleep_ms(250);
        if (plat_now_ms() < next)
            continue;
        for (i = 0; i < u->nadded && !keep_stopped(u); i++)
            add_one(u, u->added[i].port, u->added[i].proto, "DreamDial", u->lease);
        next = plat_now_ms() + RENEW_MS;
    }
}

void upnp_keep_start(upnp_t *u)
{
    if (!u->lease || u->keeper || !(u->lock = plat_mutex_new()))
        return;
    u->keep_stop = 0;
    if (!(u->keeper = plat_thread_start(keep, u))) {
        plat_mutex_free(u->lock);
        u->lock = NULL;
    }
}

void upnp_keep_stop(upnp_t *u)
{
    if (!u->keeper)
        return;
    plat_mutex_lock(u->lock);
    u->keep_stop = 1;
    plat_mutex_unlock(u->lock);
    plat_thread_join(u->keeper);
    plat_mutex_free(u->lock);
    u->keeper = NULL;
    u->lock = NULL;
}
