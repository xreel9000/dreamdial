/* SPDX-License-Identifier: MPL-2.0 */
/* http.h - the HTTP/1.1 text side of the HTTPS client (https.c):
 * URL parsing, request building, and an incremental response reader.
 * No sockets and no TLS here, so tests and the fuzzer can drive it
 * directly.
 *
 * Everything a server sends is untrusted: the reader caps the header size,
 * the body size and every number it parses, and never needs the whole
 * response in memory before it can make progress. */
#ifndef DPC_HTTP_H
#define DPC_HTTP_H

#include <stddef.h>
#include <stdint.h>

#define HTTP_HOST_MAX 253
#define HTTP_PATH_MAX 1024

typedef struct {
    int tls;                    /* 1 = https */
    char host[HTTP_HOST_MAX + 1];
    uint16_t port;
    char path[HTTP_PATH_MAX + 1];   /* "/..." including any ?query */
} http_url;

/* "http[s]://host[:port][/path][?query][#frag]" (fragment dropped).
 * Host = letters, digits, '.', '-' only (DNS names and IPv4 literals; no
 * user:pass@, no IPv6). Path = printable ASCII without spaces.
 * 0 = ok, -1 = refused. */
int http_parse_url(const char *url, http_url *u);

/* Request head (+ nothing else; the body is sent after it).
 * ctype NULL = no Content-Type/Content-Length (GET). Every string is checked
 * for CR/LF/control characters so nothing can inject a header.
 * Returns the length written, or 0 if it didn't fit or a value was refused. */
size_t http_build_request(char *out, size_t cap, const char *method, const http_url *u,
                          const char *user_agent, const char *ctype, size_t body_len);
/* Same, plus extra header lines: hdrs = name, value, name, value, ..., NULL
 * (NULL = none). Names must be tokens (letters, digits, -) and not one of the
 * headers we write ourselves; values are checked like the rest. */
size_t http_build_request_h(char *out, size_t cap, const char *method, const http_url *u,
                            const char *user_agent, const char *ctype, size_t body_len,
                            const char *const *hdrs);
/* Are these extra headers acceptable (see above)? 1 = yes. */
int http_headers_ok(const char *const *hdrs);

/* ---- response reader ---- */
#define HTTP_MORE 0
#define HTTP_DONE 1
#define HTTP_ERR (-1)

#define HTTP_LINE_MAX 1024          /* longer header lines are skipped, not stored */
#define HTTP_HEADERS_MAX (64 * 1024)
#define HTTP_LOCATION_MAX 1024
#define HTTP_COOKIES_MAX 1024       /* "a=1; b=2" from the reply's Set-Cookie headers */
#define HTTP_CHALLENGE_MAX 512

typedef struct {
    int state;
    int status;                 /* e.g. 200; 0 until the status line is in */
    int head_only;              /* reply to HEAD: no body whatever the headers say */
    int chunked;
    int64_t content_length;     /* -1 = not given */
    uint64_t left;              /* bytes left in the body or the current chunk */
    size_t header_bytes;
    char line[HTTP_LINE_MAX];
    size_t linelen;
    int line_long;              /* current line overflowed: ignore it */
    char location[HTTP_LOCATION_MAX];
    char challenge[HTTP_CHALLENGE_MAX];     /* WWW-Authenticate, "" if none (a Digest one wins) */
    /* name=value of every Set-Cookie (attributes dropped; a later one with the
     * same name replaces it), ready for a Cookie header. Ones that don't fit
     * or look odd are skipped. */
    char cookies[HTTP_COOKIES_MAX];
    uint8_t *body;              /* malloc'd, always NUL-terminated once DONE */
    size_t len, cap, max;
    const char *error;          /* why HTTP_ERR, for the log */
} http_resp;

/* max_body = the most body bytes accepted (bigger replies fail). */
void http_resp_init(http_resp *r, size_t max_body, int head_only);
/* Feed bytes as they arrive. *used gets how many were consumed (less than n
 * only when DONE comes early; the rest is junk after the reply). */
int http_resp_feed(http_resp *r, const uint8_t *p, size_t n, size_t *used);
/* The server closed the connection: DONE if that ends a complete reply
 * (or a body with no length), else ERR. */
int http_resp_eof(http_resp *r);
void http_resp_free(http_resp *r);

#endif
