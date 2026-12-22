/* SPDX-License-Identifier: MPL-2.0 */
/* https.c - see https.h. */
#include "https.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>    /* MBEDTLS_ERR_NET_* only */
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include "dnsq.h"
#include "http.h"

#define DEFAULT_MAX_BODY (256u * 1024)
#define DEFAULT_TIMEOUT_MS 15000u
#define DNS_RETRY_MS 1500u
#define MAX_DNS 4

/* ------------------------------------------------------------ shared state */

static struct {
    int ready;
    mbedtls_x509_crt ca;
    mbedtls_ssl_config conf;
    mbedtls_ssl_config lan_conf;    /* devices on the home network: certificate not checked */
    uint32_t fallback_dns[MAX_DNS];
    size_t nfallback;
    uint16_t dns_port;
    int no_system_dns;
} G;

static void add_ca(void *ctx, const uint8_t *data, size_t n)
{
    int *ok = ctx;
    int ret = mbedtls_x509_crt_parse(&G.ca, data, n);
    /* > 0 = that many certificates in a bundle were unusable (e.g. a curve
     * we don't build in); the rest are loaded */
    if (ret >= 0)
        (*ok)++;
}

static size_t count_ca(void)
{
    size_t n = 0;
    const mbedtls_x509_crt *c;
    for (c = &G.ca; c && c->raw.len; c = c->next)
        n++;
    return n;
}

int https_init(const char *ca_file, char *err, size_t errlen)
{
    int ok = 0, ret;
    size_t n;
    https_cleanup();
    if (psa_crypto_init() != PSA_SUCCESS) {
        snprintf(err, errlen, "no random numbers from the system");
        return -1;
    }
    mbedtls_x509_crt_init(&G.ca);
    mbedtls_ssl_config_init(&G.conf);
    mbedtls_ssl_config_init(&G.lan_conf);
    if (ca_file) {
        FILE *f = fopen(ca_file, "rb");
        uint8_t *buf = NULL;
        long sz = -1;
        if (f && fseek(f, 0, SEEK_END) == 0 && (sz = ftell(f)) >= 0 && sz < (8L << 20) &&
            fseek(f, 0, SEEK_SET) == 0 && (buf = malloc((size_t)sz + 1)) &&
            fread(buf, 1, (size_t)sz, f) == (size_t)sz) {
            buf[sz] = 0;
            add_ca(&ok, buf, (size_t)sz + 1);
        }
        free(buf);
        if (f)
            fclose(f);
    } else {
        plat_ca_certs(add_ca, &ok);
    }
    n = count_ca();
    if (!ok || !n) {
        snprintf(err, errlen, ca_file ? "no certificates in %s" : "no trusted root certificates found on this system",
                 ca_file);
        goto fail;
    }
    ret = mbedtls_ssl_config_defaults(&G.conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (!ret)
        ret = mbedtls_ssl_config_defaults(&G.lan_conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret) {
        mbedtls_strerror(ret, err, errlen);
        goto fail;
    }
    mbedtls_ssl_conf_authmode(&G.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&G.conf, &G.ca, NULL);
    mbedtls_ssl_conf_min_tls_version(&G.conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_authmode(&G.lan_conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_min_tls_version(&G.lan_conf, MBEDTLS_SSL_VERSION_TLS1_2);
    G.ready = 1;
    return (int)n;
fail:
    mbedtls_ssl_config_free(&G.conf);
    mbedtls_ssl_config_free(&G.lan_conf);
    mbedtls_x509_crt_free(&G.ca);
    mbedtls_psa_crypto_free();
    return -1;
}

void https_cleanup(void)
{
    if (!G.ready)
        return;
    mbedtls_ssl_config_free(&G.conf);
    mbedtls_ssl_config_free(&G.lan_conf);
    mbedtls_x509_crt_free(&G.ca);
    mbedtls_psa_crypto_free();
    G.ready = 0;
}

void https_set_dns(const uint32_t *servers, size_t n, uint16_t port, int use_system)
{
    G.no_system_dns = !use_system;
    if (n > MAX_DNS)
        n = MAX_DNS;
    memcpy(G.fallback_dns, servers, n * sizeof *servers);
    G.nfallback = n;
    G.dns_port = port;
}

/* ---------------------------------------------------------------- requests */

enum { R_DNS, R_CONNECT, R_HANDSHAKE, R_SEND, R_RECV, R_DONE, R_FAILED };

struct https_req {
    int state;
    http_url u;
    char method[16];
    char *ctype, *ua;
    char **hdrs;                /* extra headers (NULL-terminated pairs) or NULL */
    size_t hdrs_len;            /* their total length */
    uint8_t *body;
    size_t body_len, max_body;
    uint64_t deadline;
    int redirects_left;
    int lan_device;

    /* DNS */
    uint32_t dns[MAX_DNS + 2];
    size_t ndns, dns_try;
    uint16_t dns_port, dns_id;
    uint64_t dns_next;
    uint32_t ip;

    plat_sock s;
    int want;                   /* PLAT_READ / PLAT_WRITE */
    mbedtls_ssl_context ssl;
    int ssl_on;

    char *out;                  /* request head + body */
    size_t out_len, out_pos;
    http_resp resp;
    char err[200];
};

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static int set_failed(https_req *r, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->err, sizeof r->err, fmt, ap);
    va_end(ap);
    r->state = R_FAILED;
    return HTTPS_FAILED;
}

static char *dupstr(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d)
        memcpy(d, s, n);
    return d;
}

static void tls_error(https_req *r, const char *what, int ret)
{
    char m[120];
    uint32_t flags;
    if (ret == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED &&
        (flags = mbedtls_ssl_get_verify_result(&r->ssl)) != 0) {
        mbedtls_x509_crt_verify_info(m, sizeof m, "", flags);
        m[strcspn(m, "\n")] = 0;
        snprintf(r->err, sizeof r->err, "%s: certificate not trusted (%s)", r->u.host, m);
    } else {
        mbedtls_strerror(ret, m, sizeof m);
        snprintf(r->err, sizeof r->err, "%s: %s failed (%s)", r->u.host, what, m);
    }
    r->state = R_FAILED;
}

static void close_conn(https_req *r)
{
    if (r->ssl_on) {
        mbedtls_ssl_free(&r->ssl);
        r->ssl_on = 0;
    }
    if (r->s != PLAT_BADSOCK) {
        plat_close(r->s);
        r->s = PLAT_BADSOCK;
    }
}

/* ---- BIO: mbedTLS reads and writes through our non-blocking socket ---- */

static int bio_send(void *ctx, const unsigned char *p, size_t n)
{
    https_req *r = ctx;
    long k = plat_send(r->s, p, n);
    if (k == PLAT_AGAIN)
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    if (k < 0)
        return MBEDTLS_ERR_NET_SEND_FAILED;
    return (int)k;
}

static int bio_recv(void *ctx, unsigned char *p, size_t n)
{
    https_req *r = ctx;
    long k = plat_recv(r->s, p, n);
    if (k == PLAT_AGAIN)
        return MBEDTLS_ERR_SSL_WANT_READ;
    if (k < 0)
        return MBEDTLS_ERR_NET_RECV_FAILED;
    return (int)k;          /* 0 = closed */
}

/* ---- steps ---- */

static int is_ipv4(const char *h, uint32_t *ip)
{
    unsigned v[4];
    char end;
    if (sscanf(h, "%3u.%3u.%3u.%3u%c", &v[0], &v[1], &v[2], &v[3], &end) != 4 ||
        v[0] > 255 || v[1] > 255 || v[2] > 255 || v[3] > 255)
        return 0;
    *ip = (uint32_t)v[0] << 24 | v[1] << 16 | v[2] << 8 | v[3];
    return 1;
}

static int dns_send(https_req *r)
{
    uint8_t q[300];
    size_t qn;
    if (r->dns_try >= r->ndns * 2)
        return set_failed(r, "could not look up %s", r->u.host);
    r->dns_id = (uint16_t)plat_random32();
    qn = dnsq_build(q, sizeof q, r->dns_id, r->u.host);
    if (!qn)
        return set_failed(r, "bad host name %s", r->u.host);
    plat_sendto(r->s, q, qn, r->dns[r->dns_try % r->ndns], r->dns_port);
    r->dns_try++;
    r->dns_next = plat_now_ms() + DNS_RETRY_MS;
    return HTTPS_BUSY;
}

static int start_connect(https_req *r);

static int begin(https_req *r)
{
    uint16_t bound;
    r->state = R_DNS;
    if (is_ipv4(r->u.host, &r->ip))
        return start_connect(r);
    if (!strcmp(r->u.host, "localhost")) {
        r->ip = 0x7F000001;
        return start_connect(r);
    }
    if (!r->ndns)
        return set_failed(r, "no DNS server to look up %s", r->u.host);
    r->dns_try = 0;
    r->s = plat_udp_open(0, &bound);
    if (r->s == PLAT_BADSOCK)
        return set_failed(r, "no network (%s)", r->u.host);
    return dns_send(r);
}

static int dns_reply(https_req *r)
{
    uint8_t a[1500];
    uint32_t from;
    uint16_t fport;
    long n;
    int i;
    for (i = 0; i < 8; i++) {
        size_t k;
        int from_ours = 0;
        n = plat_recvfrom(r->s, a, sizeof a, &from, &fport);
        if (n <= 0)
            return HTTPS_BUSY;
        for (k = 0; k < r->ndns; k++)
            if (from == r->dns[k] && fport == r->dns_port)
                from_ours = 1;
        if (from_ours && dnsq_parse_a(a, (size_t)n, r->dns_id, &r->ip) == 0) {
            plat_close(r->s);
            r->s = PLAT_BADSOCK;
            return start_connect(r);
        }
    }
    return HTTPS_BUSY;
}

static int start_connect(https_req *r)
{
    r->s = plat_tcp_connect(r->ip, r->u.port);
    if (r->s == PLAT_BADSOCK)
        return set_failed(r, "could not connect to %s", r->u.host);
    r->state = R_CONNECT;
    r->want = PLAT_WRITE;
    return HTTPS_BUSY;
}

static int start_send(https_req *r)
{
    r->state = R_SEND;
    r->out_pos = 0;
    r->want = PLAT_WRITE;
    return HTTPS_BUSY;
}

static int connected(https_req *r)
{
    int ret;
    if (plat_connect_error(r->s) != 0)
        return set_failed(r, "could not connect to %s", r->u.host);
    if (!r->u.tls)
        return start_send(r);
    mbedtls_ssl_init(&r->ssl);
    r->ssl_on = 1;
    if ((ret = mbedtls_ssl_setup(&r->ssl, r->lan_device ? &G.lan_conf : &G.conf)) != 0 ||
        (ret = mbedtls_ssl_set_hostname(&r->ssl, r->u.host)) != 0) {
        tls_error(r, "TLS setup", ret);
        return HTTPS_FAILED;
    }
    mbedtls_ssl_set_bio(&r->ssl, r, bio_send, bio_recv, NULL);
    r->state = R_HANDSHAKE;
    r->want = PLAT_WRITE;
    return HTTPS_BUSY;
}

static int handshake(https_req *r)
{
    int ret = mbedtls_ssl_handshake(&r->ssl);
    if (ret == 0)
        return start_send(r);
    if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
        r->want = PLAT_READ;
        return HTTPS_BUSY;
    }
    if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
        r->want = PLAT_WRITE;
        return HTTPS_BUSY;
    }
    tls_error(r, "TLS handshake", ret);
    return HTTPS_FAILED;
}

static int send_more(https_req *r)
{
    while (r->out_pos < r->out_len) {
        size_t n = r->out_len - r->out_pos;
        long k;
        if (r->u.tls) {
            int ret = mbedtls_ssl_write(&r->ssl, (const unsigned char *)r->out + r->out_pos, n);
            if (ret == MBEDTLS_ERR_SSL_WANT_WRITE || ret == MBEDTLS_ERR_SSL_WANT_READ) {
                r->want = ret == MBEDTLS_ERR_SSL_WANT_READ ? PLAT_READ : PLAT_WRITE;
                return HTTPS_BUSY;
            }
            if (ret < 0) {
                tls_error(r, "sending", ret);
                return HTTPS_FAILED;
            }
            k = ret;
        } else {
            k = plat_send(r->s, r->out + r->out_pos, n);
            if (k == PLAT_AGAIN) {
                r->want = PLAT_WRITE;
                return HTTPS_BUSY;
            }
            if (k < 0)
                return set_failed(r, "%s closed the connection", r->u.host);
        }
        r->out_pos += (size_t)k;
    }
    r->state = R_RECV;
    r->want = PLAT_READ;
    return HTTPS_BUSY;
}

static int follow_redirect(https_req *r);

static int got_reply(https_req *r)
{
    int st = r->resp.status;
    close_conn(r);
    if (r->redirects_left > 0 && (st == 301 || st == 302 || st == 303 || st == 307 || st == 308) &&
        r->resp.location[0] && (!strcmp(r->method, "GET") || !strcmp(r->method, "HEAD")))
        return follow_redirect(r);
    r->state = R_DONE;
    return HTTPS_DONE;
}

static int recv_more(https_req *r)
{
    unsigned char buf[4096];
    /* read until the socket is empty: data mbedTLS has already decrypted
     * wouldn't wake plat_poll again. Bounded by max_body. */
    for (;;) {
        long k;
        int ret;
        if (r->u.tls) {
            int t = mbedtls_ssl_read(&r->ssl, buf, sizeof buf);
            if (t == MBEDTLS_ERR_SSL_WANT_READ || t == MBEDTLS_ERR_SSL_WANT_WRITE) {
                r->want = t == MBEDTLS_ERR_SSL_WANT_WRITE ? PLAT_WRITE : PLAT_READ;
                return HTTPS_BUSY;
            }
            if (t == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
                continue;
            if (t == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || t == 0)
                k = 0;
            else if (t < 0) {
                /* many servers just drop the TCP connection after the
                 * reply instead of a close_notify: fine if the reply is
                 * complete (http_resp_eof decides) */
                if (t == MBEDTLS_ERR_NET_RECV_FAILED || t == MBEDTLS_ERR_SSL_CONN_EOF)
                    k = 0;
                else {
                    tls_error(r, "receiving", t);
                    return HTTPS_FAILED;
                }
            } else
                k = t;
        } else {
            k = plat_recv(r->s, buf, sizeof buf);
            if (k == PLAT_AGAIN) {
                r->want = PLAT_READ;
                return HTTPS_BUSY;
            }
            if (k < 0)
                k = 0;
        }
        if (k == 0)
            ret = http_resp_eof(&r->resp);
        else
            ret = http_resp_feed(&r->resp, buf, (size_t)k, NULL);
        if (ret == HTTP_DONE)
            return got_reply(r);
        if (ret == HTTP_ERR)
            return set_failed(r, "bad reply: %s", r->resp.error);
    }
}

static int build_request(https_req *r)
{
    size_t cap = 512 + HTTP_HOST_MAX + HTTP_PATH_MAX + (r->ua ? strlen(r->ua) : 0) +
                 (r->ctype ? strlen(r->ctype) : 0) + r->hdrs_len;
    size_t head;
    free(r->out);
    r->out = malloc(cap + r->body_len);
    if (!r->out)
        return set_failed(r, "out of memory");
    head = http_build_request_h(r->out, cap, r->method, &r->u, r->ua, r->ctype, r->body_len,
                                (const char *const *)r->hdrs);
    if (!head)
        return set_failed(r, "bad request for %s", r->u.host);
    if (r->body_len)
        memcpy(r->out + head, r->body, r->body_len);
    r->out_len = head + r->body_len;
    http_resp_free(&r->resp);
    http_resp_init(&r->resp, r->max_body, !strcmp(r->method, "HEAD"));
    return HTTPS_BUSY;
}

static int follow_redirect(https_req *r)
{
    http_url nu;
    char loc[HTTP_LOCATION_MAX];
    memcpy(loc, r->resp.location, sizeof loc);
    if (loc[0] == '/' && loc[1] != '/') {      /* same server, new path */
        nu = r->u;
        if (strlen(loc) > HTTP_PATH_MAX)
            return set_failed(r, "redirect too long from %s", r->u.host);
        memcpy(nu.path, loc, strlen(loc) + 1);
        if (strchr(nu.path, '#'))
            *strchr(nu.path, '#') = 0;
    } else if (http_parse_url(loc, &nu) != 0) {
        return set_failed(r, "bad redirect from %s", r->u.host);
    }
    if (r->u.tls && !nu.tls)
        return set_failed(r, "%s redirected from https to plain http", r->u.host);
    r->redirects_left--;
    r->u = nu;
    if (build_request(r) == HTTPS_FAILED)
        return HTTPS_FAILED;
    return begin(r);
}

https_req *https_start(const https_opts *o)
{
    https_req *r = calloc(1, sizeof *r);
    const char *method;
    uint32_t sys[MAX_DNS];
    size_t i, nsys;
    if (!r)
        return NULL;
    r->s = PLAT_BADSOCK;
    r->max_body = o->max_body ? o->max_body : DEFAULT_MAX_BODY;
    r->deadline = plat_now_ms() + (o->timeout_ms ? o->timeout_ms : DEFAULT_TIMEOUT_MS);
    r->redirects_left = o->max_redirects;
    http_resp_init(&r->resp, r->max_body, 0);
    method = o->method ? o->method : (o->body_len || o->content_type) ? "POST" : "GET";
    if (strlen(method) >= sizeof r->method) {
        set_failed(r, "bad method");
        return r;
    }
    strcpy(r->method, method);
    if (!G.ready) {
        set_failed(r, "HTTPS not set up");
        return r;
    }
    if (!o->url || http_parse_url(o->url, &r->u) != 0) {
        set_failed(r, "bad URL");
        return r;
    }
    if (o->lan_device) {
        uint32_t ip;
        if (!is_ipv4(r->u.host, &ip) || !(ip >> 24 == 10 || ip >> 24 == 127 || ip >> 20 == 0xAC1 ||
                                          ip >> 16 == 0xC0A8 || ip >> 16 == 0xA9FE)) {
            set_failed(r, "%s is not on the home network", r->u.host);
            return r;
        }
        r->lan_device = 1;
        r->redirects_left = 0;
    }
    if ((o->content_type && !(r->ctype = dupstr(o->content_type))) ||
        (o->user_agent && !(r->ua = dupstr(o->user_agent))) ||
        (o->body_len && !(r->body = malloc(o->body_len)))) {
        https_free(r);
        return NULL;
    }
    if (o->body_len)
        memcpy(r->body, o->body, o->body_len);
    r->body_len = o->body_len;
    if (o->headers) {
        size_t n = 0, k;
        if (!http_headers_ok(o->headers)) {
            set_failed(r, "bad request header");
            return r;
        }
        while (o->headers[n])
            n++;
        if (!(r->hdrs = calloc(n + 1, sizeof *r->hdrs))) {
            https_free(r);
            return NULL;
        }
        for (k = 0; k < n; k++) {
            if (!(r->hdrs[k] = dupstr(o->headers[k]))) {
                https_free(r);
                return NULL;
            }
            r->hdrs_len += strlen(o->headers[k]) + 4;
        }
    }

    nsys = G.no_system_dns ? 0 : plat_system_dns(sys, MAX_DNS);
    for (i = 0; i < nsys; i++)
        r->dns[r->ndns++] = sys[i];
    for (i = 0; i < G.nfallback && r->ndns < sizeof r->dns / sizeof r->dns[0]; i++)
        r->dns[r->ndns++] = G.fallback_dns[i];
    r->dns_port = G.dns_port ? G.dns_port : 53;

    if (build_request(r) != HTTPS_FAILED)
        begin(r);
    return r;
}

size_t https_poll_fill(https_req *r, plat_pollent *e, size_t max, int *timeout_ms)
{
    uint64_t now = plat_now_ms(), next;
    if (!r || r->state == R_DONE || r->state == R_FAILED || r->s == PLAT_BADSOCK || !max)
        return 0;
    next = r->deadline;
    if (r->state == R_DNS && r->dns_next < next)
        next = r->dns_next;
    if (timeout_ms) {
        int64_t left = next > now ? (int64_t)(next - now) : 0;
        if (left < *timeout_ms)
            *timeout_ms = (int)left;
    }
    e[0].s = r->s;
    e[0].want = r->state == R_DNS ? PLAT_READ : r->want;
    e[0].got = 0;
    return 1;
}

int https_poll_done(https_req *r, const plat_pollent *e, size_t n)
{
    int got = n ? e[0].got : 0;
    uint64_t now;
    if (!r)
        return HTTPS_FAILED;
    if (r->state == R_DONE)
        return HTTPS_DONE;
    if (r->state == R_FAILED)
        return HTTPS_FAILED;
    now = plat_now_ms();
    if (now >= r->deadline) {
        close_conn(r);
        return set_failed(r, "%s did not answer in time", r->u.host);
    }
    switch (r->state) {
    case R_DNS:
        if (got & PLAT_READ)
            dns_reply(r);
        if (r->state == R_DNS && plat_now_ms() >= r->dns_next)
            dns_send(r);
        break;
    case R_CONNECT:
        if (got)
            connected(r);
        break;
    case R_HANDSHAKE:
        if (got)
            handshake(r);
        break;
    case R_SEND:
        if (got)
            send_more(r);
        break;
    case R_RECV:
        if (got)
            recv_more(r);
        break;
    }
    /* a step may finish the next one at once (e.g. TLS handshake -> send) */
    if (r->state == R_SEND && got)
        send_more(r);
    if (r->state == R_FAILED)
        close_conn(r);
    return https_state(r);
}

int https_state(const https_req *r)
{
    if (!r || r->state == R_FAILED)
        return HTTPS_FAILED;
    return r->state == R_DONE ? HTTPS_DONE : HTTPS_BUSY;
}

int https_status(const https_req *r)
{
    return r && r->state == R_DONE ? r->resp.status : 0;
}

const char *https_body(const https_req *r, size_t *len)
{
    if (!r || r->state != R_DONE)
        return NULL;
    if (len)
        *len = r->resp.len;
    return (const char *)r->resp.body;
}

const char *https_error(const https_req *r)
{
    if (!r)
        return "out of memory";
    return r->state == R_FAILED ? r->err : "";
}

void https_free(https_req *r)
{
    if (!r)
        return;
    close_conn(r);
    http_resp_free(&r->resp);
    free(r->out);
    free(r->body);
    free(r->ctype);
    free(r->ua);
    if (r->hdrs) {
        size_t i;
        for (i = 0; r->hdrs[i]; i++)
            free(r->hdrs[i]);
        free(r->hdrs);
    }
    free(r);
}

const char *https_cookies(const https_req *r)
{
    return r->resp.cookies;
}

int https_fetch(const https_opts *o, char **body, size_t *len, char *err, size_t errlen)
{
    https_req *r = https_start(o);
    int ret = -1;
    if (body)
        *body = NULL;
    if (o->cookies_out && o->cookies_cap)
        o->cookies_out[0] = 0;
    if (!r) {
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    while (https_state(r) == HTTPS_BUSY) {
        plat_pollent e[1];
        int timeout = 1000;
        size_t n = https_poll_fill(r, e, 1, &timeout);
        if (n)
            plat_poll(e, n, timeout);
        else
            plat_sleep_ms((unsigned)timeout);
        https_poll_done(r, e, n);
    }
    if (https_state(r) == HTTPS_DONE) {
        size_t n;
        const char *b = https_body(r, &n);
        ret = https_status(r);
        if (o->cookies_out && o->cookies_cap)
            snprintf(o->cookies_out, o->cookies_cap, "%s", https_cookies(r));
        if (body) {
            *body = malloc(n + 1);
            if (!*body) {
                snprintf(err, errlen, "out of memory");
                ret = -1;
            } else {
                memcpy(*body, b, n + 1);
                if (len)
                    *len = n;
            }
        }
    } else {
        snprintf(err, errlen, "%s", https_error(r));
    }
    https_free(r);
    return ret;
}
