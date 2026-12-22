/* SPDX-License-Identifier: MPL-2.0 */
/* dcnow.h - Dreamcast Now (https://dreamcast.online/now): while a Dreamcast
 * is online, tell the site so, and which game it plays (from the last name
 * it looked up). Same protocol as DreamPi's dcnow.py and dreamdial_engine.py:
 *
 *   POST https://dcnow-2016.appspot.com/api/update/<id>/
 *   body "dns_query=<sha256 hex of the name>" (or empty), form-urlencoded,
 *   every 15 s, counted from the end of the previous update.
 *
 * <id> = sha256 hex of this PC's MAC as "AA:BB:CC:DD:EE:FF", so the PC keeps
 * one profile on the site; or an ID given by the user (their Raspberry Pi
 * DreamPi's, say).
 *
 * Runs inside the call's event loop (link_config_t task hooks): never blocks,
 * a slow or dead server never stalls the call. Needs https_init() first. */
#ifndef DPC_DCNOW_H
#define DPC_DCNOW_H

#include <stddef.h>

#include "../platform/plat.h"

#define DCNOW_ID_LEN 64
#define DCNOW_API "https://dcnow-2016.appspot.com/api/update/"
#define DCNOW_USER_AGENT "Mozilla/4.0 (compatible; MSIE 5.5; Windows NT), Dreamcast Now"

/* sha256 of s as 64 lowercase hex digits + NUL. -1 on a crypto error. */
int dcnow_sha256_hex(const char *s, char out[DCNOW_ID_LEN + 1]);
/* This PC's own ID (from plat_mac). -1 if it has no network adapter. */
int dcnow_default_id(char out[DCNOW_ID_LEN + 1]);
/* 1 if s is 64 hex digits (either case). */
int dcnow_valid_id(const char *s);

typedef struct {
    const char *id;             /* 64 hex digits (copied, lowercased) */
    const char *api;            /* NULL = DCNOW_API; the ID and "/" are appended */
    unsigned interval_ms;       /* 0 = 15000 */
    void *ctx;
    void (*status)(void *ctx, const char *key, const char *value);   /* "dcnow" online/offline */
    void (*on_reply)(void *ctx, int http_status, const char *body);  /* tests; may be NULL */
} dcnow_config;

typedef struct dcnow dcnow;

dcnow *dcnow_new(const dcnow_config *cfg);     /* NULL = bad ID or out of memory */
void dcnow_free(dcnow *d);

void dcnow_online(dcnow *d);       /* the Dreamcast is online: first update now */
void dcnow_offline(dcnow *d);      /* call over: stop (aborts an update in flight) */
void dcnow_saw_query(dcnow *d, const char *name);   /* the Dreamcast looked up name */

/* Event loop, like https_poll_fill / https_poll_done. */
size_t dcnow_poll_fill(dcnow *d, plat_pollent *e, size_t max, int *timeout_ms);
void dcnow_poll_done(dcnow *d, const plat_pollent *e, size_t n);

/* The body of the next update (for tests): "" or "dns_query=<hex>". Marks a
 * shared name as sent, like a real update does. */
const char *dcnow_next_body(dcnow *d);

#endif
