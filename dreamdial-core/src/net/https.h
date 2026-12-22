/* SPDX-License-Identifier: MPL-2.0 */
/* https.h - a small HTTP(S) client for the core: Dreamcast Now updates, the
 * server redirect list and the app's web feeds.
 *
 * TLS is mbedTLS 4.1 (third_party/mbedtls): TLS 1.2 + 1.3, certificates
 * checked against the OS's root store (or a file given with https_init) and
 * the host name, except for a device on the home network (see lan_device). Plain http:// works too (for signed
 * downloads on old Windows, and tests).
 *
 * Non-blocking, like the rest of the core: one request is a small state
 * machine (DNS over UDP -> TCP connect -> TLS -> request -> reply) driven
 * from the event loop with https_poll_fill / plat_poll / https_poll_done, so
 * a slow server never stalls a call. https_fetch() is the blocking wrapper
 * for start-up. Single-threaded: use it from one thread only. */
#ifndef DPC_HTTPS_H
#define DPC_HTTPS_H

#include <stddef.h>
#include <stdint.h>

#include "../platform/plat.h"

/* Load the trusted roots (ca_file NULL = the OS's) and set things up.
 * Returns how many root certificates were loaded (> 0), or -1 with a reason
 * in err. Call once, after plat_init(). Safe to call again (reloads). */
int https_init(const char *ca_file, char *err, size_t errlen);
void https_cleanup(void);

/* DNS servers for looking up host names: the OS's (plat_system_dns) unless
 * use_system is 0, then these as a fallback (the core passes its --dns
 * servers; tests pass a fake). port 0 = 53. */
void https_set_dns(const uint32_t *servers, size_t n, uint16_t port, int use_system);

typedef struct {
    const char *method;         /* NULL = "GET" (or "POST" if there's a body) */
    const char *url;
    const char *content_type;   /* for a body; NULL = none */
    const void *body;
    size_t body_len;
    const char *user_agent;     /* NULL = "dreamdial-core" */
    size_t max_body;            /* biggest reply body accepted; 0 = 256 KB */
    unsigned timeout_ms;        /* whole request incl. redirects; 0 = 15 s */
    int max_redirects;          /* followed for GET/HEAD only; 0 = none */
    /* 1 = a box on the home network (a phone adapter): its certificate is its
     * own, so there is nothing to check it against. Only for a URL with
     * a private IPv4 address (anything else fails); never redirected. */
    int lan_device;
    /* extra request headers: name, value, ..., NULL (http_headers_ok rules) */
    const char *const *headers;
    /* https_fetch only: the reply's cookies ("a=1; b=2", see http_resp) */
    char *cookies_out;
    size_t cookies_cap;
} https_opts;

#define HTTPS_BUSY 0
#define HTTPS_DONE 1            /* got a reply (any status: check https_status) */
#define HTTPS_FAILED (-1)       /* no reply: see https_error */

typedef struct https_req https_req;

/* Starts a request (copies everything in o). NULL only if out of memory;
 * a bad URL gives a request that is already FAILED. */
https_req *https_start(const https_opts *o);

/* Event loop: adds at most one entry to e, and lowers *timeout_ms to this
 * request's next deadline. Returns entries added. */
size_t https_poll_fill(https_req *r, plat_pollent *e, size_t max, int *timeout_ms);
/* Hand back the same entries after plat_poll (n may be 0 on a timeout). */
int https_poll_done(https_req *r, const plat_pollent *e, size_t n);

int https_state(const https_req *r);            /* HTTPS_BUSY / DONE / FAILED */
int https_status(const https_req *r);           /* HTTP status, 0 if none */
/* The reply body, NUL-terminated (also "" when empty). NULL unless DONE. */
const char *https_body(const https_req *r, size_t *len);
const char *https_error(const https_req *r);    /* "" unless FAILED */
const char *https_cookies(const https_req *r);  /* the last reply's Set-Cookies, "" if none */
void https_free(https_req *r);                  /* also aborts */

/* Blocking: run one request to the end. Returns the HTTP status (> 0) or -1
 * with err filled. On success *body (if not NULL) gets a malloc'd,
 * NUL-terminated copy of the body: free() it. */
int https_fetch(const https_opts *o, char **body, size_t *len, char *err, size_t errlen);

#endif
