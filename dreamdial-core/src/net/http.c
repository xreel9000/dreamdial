/* SPDX-License-Identifier: MPL-2.0 */
/* http.c - see http.h. */
#include "http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- URLs */

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int prefix_nocase(const char *s, const char *pre)
{
    while (*pre)
        if (lower((unsigned char)*s++) != *pre++)
            return 0;
    return 1;
}

static int host_char(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '.' || c == '-';
}

/* printable ASCII, no space (also no DEL / 8-bit) */
static int path_char(int c) { return c > 0x20 && c < 0x7F; }

int http_parse_url(const char *url, http_url *u)
{
    const char *p, *h;
    size_t hl, pl;
    memset(u, 0, sizeof *u);
    if (prefix_nocase(url, "https://")) {
        u->tls = 1;
        u->port = 443;
        p = url + 8;
    } else if (prefix_nocase(url, "http://")) {
        u->port = 80;
        p = url + 7;
    } else {
        return -1;
    }
    h = p;
    while (host_char((unsigned char)*p))
        p++;
    hl = (size_t)(p - h);
    if (hl == 0 || hl > HTTP_HOST_MAX || h[0] == '.' || h[0] == '-')
        return -1;
    memcpy(u->host, h, hl);
    u->host[hl] = 0;
    if (*p == ':') {
        unsigned long port = 0;
        int digits = 0;
        p++;
        while (*p >= '0' && *p <= '9' && digits < 6) {
            port = port * 10 + (unsigned long)(*p++ - '0');
            digits++;
        }
        if (!digits || port == 0 || port > 65535)
            return -1;
        u->port = (uint16_t)port;
    }
    if (*p != 0 && *p != '/' && *p != '?' && *p != '#')
        return -1;          /* "@", "[", junk after the port... */
    if (*p == '?')
        u->path[0] = '/';   /* "http://h?q" -> "/?q" */
    pl = strlen(u->path);
    while (*p && *p != '#') {
        if (!path_char((unsigned char)*p) || pl >= HTTP_PATH_MAX)
            return -1;
        u->path[pl++] = *p++;
    }
    if (pl == 0)
        u->path[pl++] = '/';
    u->path[pl] = 0;
    return 0;
}

/* --------------------------------------------------------------- requests */

/* No CR, LF or other control characters: a header value can't start a new
 * header line. */
static int clean_value(const char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || *s == 0x7F)
            return 0;
    return 1;
}

static int clean_method(const char *s)
{
    if (!*s)
        return 0;
    for (; *s; s++)
        if (*s < 'A' || *s > 'Z')
            return 0;
    return 1;
}

static int token_char(int c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
}

static int eq_nocase(const char *a, const char *b);

int http_headers_ok(const char *const *hdrs)
{
    static const char *const OURS[] = {"host", "user-agent", "accept", "connection", "content-type",
                                       "content-length", "transfer-encoding"};
    size_t i, k;
    for (i = 0; hdrs && hdrs[i]; i += 2) {
        const char *n = hdrs[i];
        if (!hdrs[i + 1] || !*n || !clean_value(hdrs[i + 1]))
            return 0;
        for (k = 0; n[k]; k++)
            if (!token_char((unsigned char)n[k]))
                return 0;
        for (k = 0; k < sizeof OURS / sizeof OURS[0]; k++)
            if (eq_nocase(n, OURS[k]))
                return 0;
    }
    return 1;
}

size_t http_build_request(char *out, size_t cap, const char *method, const http_url *u,
                          const char *user_agent, const char *ctype, size_t body_len)
{
    return http_build_request_h(out, cap, method, u, user_agent, ctype, body_len, NULL);
}

size_t http_build_request_h(char *out, size_t cap, const char *method, const http_url *u,
                            const char *user_agent, const char *ctype, size_t body_len,
                            const char *const *hdrs)
{
    size_t i;
    char hostport[HTTP_HOST_MAX + 8];
    int n, has_body;
    size_t len;
    if (!clean_method(method) || !clean_value(u->host) || !clean_value(u->path) ||
        (user_agent && !clean_value(user_agent)) || (ctype && !clean_value(ctype)) || !http_headers_ok(hdrs))
        return 0;
    if (u->port == (u->tls ? 443 : 80))
        n = snprintf(hostport, sizeof hostport, "%s", u->host);
    else
        n = snprintf(hostport, sizeof hostport, "%s:%u", u->host, (unsigned)u->port);
    if (n < 0 || (size_t)n >= sizeof hostport)
        return 0;
    n = snprintf(out, cap,
                 "%s %s HTTP/1.1\r\n"
                 "Host: %s\r\n"
                 "User-Agent: %s\r\n"
                 "Accept: */*\r\n"
                 "Connection: close\r\n",
                 method, u->path, hostport, user_agent ? user_agent : "dreamdial-core");
    if (n < 0 || (size_t)n >= cap)
        return 0;
    len = (size_t)n;
    has_body = ctype || body_len || (strcmp(method, "GET") && strcmp(method, "HEAD"));
    if (ctype) {
        n = snprintf(out + len, cap - len, "Content-Type: %s\r\n", ctype);
        if (n < 0 || (size_t)n >= cap - len)
            return 0;
        len += (size_t)n;
    }
    if (has_body) {
        n = snprintf(out + len, cap - len, "Content-Length: %lu\r\n", (unsigned long)body_len);
        if (n < 0 || (size_t)n >= cap - len)
            return 0;
        len += (size_t)n;
    }
    for (i = 0; hdrs && hdrs[i]; i += 2) {
        n = snprintf(out + len, cap - len, "%s: %s\r\n", hdrs[i], hdrs[i + 1]);
        if (n < 0 || (size_t)n >= cap - len)
            return 0;
        len += (size_t)n;
    }
    if (cap - len < 3)
        return 0;
    memcpy(out + len, "\r\n", 3);
    return len + 2;
}

/* --------------------------------------------------------------- responses */

enum {
    S_STATUS, S_HEADERS, S_BODY_LEN, S_BODY_EOF, S_CHUNK_SIZE, S_CHUNK_DATA,
    S_CHUNK_END, S_TRAILERS, S_DONE, S_ERR
};

void http_resp_init(http_resp *r, size_t max_body, int head_only)
{
    memset(r, 0, sizeof *r);
    r->state = S_STATUS;
    r->content_length = -1;
    r->max = max_body;
    r->head_only = head_only;
}

void http_resp_free(http_resp *r)
{
    free(r->body);
    r->body = NULL;
    r->len = r->cap = 0;
}

static int fail(http_resp *r, const char *why)
{
    r->state = S_ERR;
    r->error = why;
    return HTTP_ERR;
}

/* room for k more bytes plus the NUL */
static int body_room(http_resp *r, size_t k)
{
    size_t need, cap;
    uint8_t *nb;
    if (k > r->max - r->len)
        return 0;
    need = r->len + k + 1;
    if (need <= r->cap)
        return 1;
    cap = r->cap ? r->cap : 4096;
    while (cap < need)
        cap = cap > r->max / 2 + 1 ? r->max + 1 : cap * 2;
    nb = realloc(r->body, cap);
    if (!nb)
        return 0;
    r->body = nb;
    r->cap = cap;
    return 1;
}

static int finish(http_resp *r)
{
    if (!body_room(r, 0))
        return fail(r, "out of memory");
    r->body[r->len] = 0;
    r->state = S_DONE;
    return HTTP_DONE;
}

static const char *skip_ows(const char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

static int eq_nocase(const char *a, const char *b)
{
    while (*a && *b)
        if (lower((unsigned char)*a++) != lower((unsigned char)*b++))
            return 0;
    return *a == *b;
}

/* value with trailing spaces cut (in place: r->line is ours) */
static char *header_value(char *v)
{
    char *e;
    v = (char *)skip_ows(v);
    e = v + strlen(v);
    while (e > v && (e[-1] == ' ' || e[-1] == '\t'))
        *--e = 0;
    return v;
}

static int parse_status(http_resp *r, const char *l)
{
    int st;
    if (strncmp(l, "HTTP/1.", 7) || l[7] < '0' || l[7] > '9' || l[8] != ' ')
        return fail(r, "not an HTTP reply");
    if (l[9] < '1' || l[9] > '5' || l[10] < '0' || l[10] > '9' || l[11] < '0' || l[11] > '9' ||
        (l[12] != 0 && l[12] != ' '))
        return fail(r, "bad HTTP status line");
    st = (l[9] - '0') * 100 + (l[10] - '0') * 10 + (l[11] - '0');
    if (st == 101)
        return fail(r, "server switched protocols");
    r->status = st;
    r->state = S_HEADERS;
    return HTTP_MORE;
}

/* "name=value; Path=/; ..." -> name=value into r->cookies */
static void add_cookie(http_resp *r, const char *v)
{
    char next[HTTP_COOKIES_MAX];
    const char *semi = strchr(v, ';'), *eq = strchr(v, '='), *p, *q;
    size_t n = semi ? (size_t)(semi - v) : strlen(v), name_len, len = 0, k;
    int m;
    while (n && (v[n - 1] == ' ' || v[n - 1] == '\t'))
        n--;
    if (!eq || eq >= v + n || eq == v)
        return;
    name_len = (size_t)(eq - v);
    for (k = 0; k < n; k++)            /* cookie-octets only: no spaces, quotes-safe, no ',' ';' '\\' */
        if ((unsigned char)v[k] <= 0x20 || v[k] == 0x7F || v[k] == ',' || v[k] == ';' || v[k] == '\\' ||
            (k < name_len && !token_char((unsigned char)v[k]) && v[k] != '_' && v[k] != '.'))
            return;
    next[0] = 0;
    for (p = r->cookies; *p; p = *q ? q + 2 : q) {     /* keep the others */
        const char *e = strchr(p, '=');
        q = strstr(p, "; ");
        if (!q)
            q = p + strlen(p);
        if (e && (size_t)(e - p) == name_len && !memcmp(p, v, name_len))
            continue;
        m = snprintf(next + len, sizeof next - len, "%s%.*s", len ? "; " : "", (int)(q - p), p);
        if (m < 0 || (size_t)m >= sizeof next - len)
            return;
        len += (size_t)m;
    }
    m = snprintf(next + len, sizeof next - len, "%s%.*s", len ? "; " : "", (int)n, v);
    if (m < 0 || (size_t)m >= sizeof next - len)
        return;
    memcpy(r->cookies, next, len + (size_t)m + 1);
}

static int parse_header(http_resp *r, char *l)
{
    char *colon = strchr(l, ':'), *v;
    if (!colon || colon == l)
        return fail(r, "bad HTTP header");
    *colon = 0;
    v = header_value(colon + 1);
    if (eq_nocase(l, "content-length")) {
        int64_t n = 0;
        const char *p = v;
        if (!*p)
            return fail(r, "bad Content-Length");
        for (; *p; p++) {
            if (*p < '0' || *p > '9' || n > ((int64_t)1 << 40))
                return fail(r, "bad Content-Length");
            n = n * 10 + (*p - '0');
        }
        if (r->content_length >= 0 && r->content_length != n)
            return fail(r, "two different Content-Lengths");
        r->content_length = n;
    } else if (eq_nocase(l, "transfer-encoding")) {
        /* we never ask for compression, so the only coding we accept is chunked */
        if (eq_nocase(v, "chunked"))
            r->chunked = 1;
        else if (!eq_nocase(v, "identity"))
            return fail(r, "unsupported Transfer-Encoding");
    } else if (eq_nocase(l, "location")) {
        size_t n = strlen(v);
        if (n < sizeof r->location)
            memcpy(r->location, v, n + 1);
    } else if (eq_nocase(l, "www-authenticate")) {
        size_t n = strlen(v);
        if (n < sizeof r->challenge && (!r->challenge[0] || v[0] == 'D' || v[0] == 'd'))
            memcpy(r->challenge, v, n + 1);
    } else if (eq_nocase(l, "set-cookie")) {
        add_cookie(r, v);
    }
    return HTTP_MORE;
}

static int end_of_headers(http_resp *r)
{
    if (r->status < 200) {          /* 1xx: the real reply follows */
        int head_only = r->head_only;
        size_t max = r->max, hb = r->header_bytes;
        http_resp_free(r);
        http_resp_init(r, max, head_only);
        r->header_bytes = hb;
        return HTTP_MORE;
    }
    if (r->head_only || r->status == 204 || r->status == 304)
        return finish(r);
    if (r->chunked) {
        r->state = S_CHUNK_SIZE;
        return HTTP_MORE;
    }
    if (r->content_length >= 0) {
        if ((uint64_t)r->content_length > r->max)
            return fail(r, "reply too big");
        if (r->content_length == 0)
            return finish(r);
        r->left = (uint64_t)r->content_length;
        r->state = S_BODY_LEN;
        return HTTP_MORE;
    }
    r->state = S_BODY_EOF;
    return HTTP_MORE;
}

static int parse_chunk_size(http_resp *r, const char *l)
{
    uint64_t n = 0;
    int digits = 0;
    for (; *l; l++, digits++) {
        int c = lower((unsigned char)*l), d;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        else
            break;
        if (n > ((uint64_t)1 << 40))
            return fail(r, "bad chunk size");
        n = n * 16 + (uint64_t)d;
    }
    l = skip_ows(l);
    if (!digits || (*l && *l != ';'))
        return fail(r, "bad chunk size");
    if (n == 0) {
        r->state = S_TRAILERS;
        return HTTP_MORE;
    }
    if (n > r->max - r->len)
        return fail(r, "reply too big");
    r->left = n;
    r->state = S_CHUNK_DATA;
    return HTTP_MORE;
}

/* A whole line is in r->line (CR stripped). */
static int line_done(http_resp *r)
{
    char *l = r->line;
    int long_line = r->line_long;
    r->linelen = 0;
    r->line_long = 0;
    switch (r->state) {
    case S_STATUS:
        if (long_line)
            return fail(r, "bad HTTP status line");
        return parse_status(r, l);
    case S_HEADERS:
        if (long_line)
            return HTTP_MORE;       /* a long header we don't care about */
        if (!*l)
            return end_of_headers(r);
        return parse_header(r, l);
    case S_CHUNK_SIZE:
        if (long_line)
            return fail(r, "bad chunk size");
        return parse_chunk_size(r, l);
    case S_CHUNK_END:
        if (long_line || *l)
            return fail(r, "bad chunk end");
        r->state = S_CHUNK_SIZE;
        return HTTP_MORE;
    case S_TRAILERS:
        if (!long_line && !*l)
            return finish(r);
        return HTTP_MORE;
    }
    return fail(r, "internal error");
}

int http_resp_feed(http_resp *r, const uint8_t *p, size_t n, size_t *used)
{
    size_t i = 0;
    int ret = r->state == S_DONE ? HTTP_DONE : r->state == S_ERR ? HTTP_ERR : HTTP_MORE;
    while (i < n && ret == HTTP_MORE) {
        switch (r->state) {
        case S_BODY_LEN:
        case S_CHUNK_DATA:
        case S_BODY_EOF: {
            size_t k = n - i;
            if (r->state != S_BODY_EOF && k > r->left)
                k = (size_t)r->left;
            if (!body_room(r, k)) {
                ret = fail(r, r->len + k > r->max ? "reply too big" : "out of memory");
                break;
            }
            memcpy(r->body + r->len, p + i, k);
            r->len += k;
            i += k;
            if (r->state == S_BODY_EOF)
                break;
            r->left -= k;
            if (r->left == 0) {
                if (r->state == S_BODY_LEN)
                    ret = finish(r);
                else
                    r->state = S_CHUNK_END;
            }
            break;
        }
        default: {          /* line-based states */
            uint8_t c = p[i++];
            if (r->state != S_CHUNK_SIZE && r->state != S_CHUNK_END &&
                ++r->header_bytes > HTTP_HEADERS_MAX) {
                ret = fail(r, "HTTP headers too big");
                break;
            }
            if (c == '\n') {
                if (r->linelen && r->line[r->linelen - 1] == '\r')
                    r->linelen--;
                r->line[r->linelen] = 0;
                ret = line_done(r);
            } else if (c == 0) {
                ret = fail(r, "NUL in HTTP header");
            } else if (r->linelen < sizeof r->line - 1) {
                r->line[r->linelen++] = (char)c;
            } else {
                r->line_long = 1;
            }
            break;
        }
        }
    }
    if (used)
        *used = i;
    return ret;
}

int http_resp_eof(http_resp *r)
{
    if (r->state == S_DONE)
        return HTTP_DONE;
    if (r->state == S_BODY_EOF)
        return finish(r);
    if (r->state == S_ERR)
        return HTTP_ERR;
    return fail(r, "connection closed before the reply was complete");
}
