/* SPDX-License-Identifier: MPL-2.0 */
/* dcnow.c - see dcnow.h. */
#include "dcnow.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psa/crypto.h>

#include "../net/https.h"
#include "../app/log.h"

/* Names several games look up: report them once per call, as DreamPi does
 * (else every game using them would show as the one that looked up last). */
static const char *const SHARED[] = { "gameloft", "onsen0.overworks.isao.net" };
#define NSHARED (sizeof SHARED / sizeof SHARED[0])

struct dcnow {
    char id[DCNOW_ID_LEN + 1];
    char url[512];
    unsigned interval_ms;
    void *ctx;
    void (*status)(void *ctx, const char *key, const char *value);
    void (*on_reply)(void *ctx, int http_status, const char *body);

    int online;
    uint64_t next_at;           /* next update (when no request is running) */
    https_req *req;
    char latest[256];           /* last name looked up, "" = none yet */
    int shared_sent[NSHARED];
    char body[16 + DCNOW_ID_LEN];
    int failing;                /* updates failing in a row (log only the first) */
};

int dcnow_sha256_hex(const char *s, char out[DCNOW_ID_LEN + 1])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t h[32];
    size_t n = 0, i;
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)s, strlen(s), h, sizeof h, &n) != PSA_SUCCESS ||
        n != 32)
        return -1;
    for (i = 0; i < 32; i++) {
        out[2 * i] = hex[h[i] >> 4];
        out[2 * i + 1] = hex[h[i] & 15];
    }
    out[64] = 0;
    return 0;
}

int dcnow_default_id(char out[DCNOW_ID_LEN + 1])
{
    uint8_t m[6];
    char s[18];
    if (plat_mac(m) != 0)
        return -1;
    snprintf(s, sizeof s, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    return dcnow_sha256_hex(s, out);
}

int dcnow_valid_id(const char *s)
{
    size_t i;
    for (i = 0; i < DCNOW_ID_LEN; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return 0;
    }
    return s[DCNOW_ID_LEN] == 0;
}

dcnow *dcnow_new(const dcnow_config *cfg)
{
    dcnow *d;
    size_t i;
    const char *api = cfg->api ? cfg->api : DCNOW_API;
    if (!cfg->id || !dcnow_valid_id(cfg->id) || strlen(api) > 400)
        return NULL;
    if (!(d = calloc(1, sizeof *d)))
        return NULL;
    for (i = 0; i < DCNOW_ID_LEN; i++) {
        char c = cfg->id[i];
        d->id[i] = (c >= 'A' && c <= 'F') ? (char)(c - 'A' + 'a') : c;
    }
    snprintf(d->url, sizeof d->url, "%s%s/", api, d->id);
    d->interval_ms = cfg->interval_ms ? cfg->interval_ms : 15000;
    d->ctx = cfg->ctx;
    d->status = cfg->status;
    d->on_reply = cfg->on_reply;
    return d;
}

static void stop_request(dcnow *d)
{
    if (d->req) {
        https_free(d->req);
        d->req = NULL;
    }
}

void dcnow_free(dcnow *d)
{
    if (!d)
        return;
    stop_request(d);
    free(d);
}

static void set_status(dcnow *d, const char *v)
{
    if (d->status)
        d->status(d->ctx, "dcnow", v);
}

void dcnow_online(dcnow *d)
{
    if (d->online)
        return;
    d->online = 1;
    d->latest[0] = 0;
    memset(d->shared_sent, 0, sizeof d->shared_sent);
    d->failing = 0;
    d->next_at = plat_now_ms();
    /* only the 6 characters the site shows publicly anyway (Unnamed_xxxxxx):
     * the full ID is enough to change this profile's name on the site */
    dpc_log(LOG_INFO, "Dreamcast Now: online (id %.6s...)", d->id);
    set_status(d, "online");
}

void dcnow_offline(dcnow *d)
{
    if (!d->online)
        return;
    d->online = 0;
    stop_request(d);
    dpc_log(LOG_TECH, "Dreamcast Now: offline");
    set_status(d, "offline");
}

void dcnow_saw_query(dcnow *d, const char *name)
{
    if (strstr(name, "appspot") || strlen(name) >= sizeof d->latest)
        return;
    strcpy(d->latest, name);
}

const char *dcnow_next_body(dcnow *d)
{
    char hex[DCNOW_ID_LEN + 1];
    size_t i;
    d->body[0] = 0;
    if (!d->latest[0])
        return d->body;
    for (i = 0; i < NSHARED; i++)
        if (strstr(d->latest, SHARED[i]))
            break;
    if (i < NSHARED) {
        if (d->shared_sent[i])
            return d->body;
        d->shared_sent[i] = 1;
    }
    if (dcnow_sha256_hex(d->latest, hex) == 0) {
        snprintf(d->body, sizeof d->body, "dns_query=%s", hex);
        dpc_log(LOG_DEBUG, "Dreamcast Now: reporting %s", d->latest);
    }
    return d->body;
}

static void start_request(dcnow *d)
{
    https_opts o;
    memset(&o, 0, sizeof o);
    o.method = "POST";
    o.url = d->url;
    o.content_type = "application/x-www-form-urlencoded";
    o.body = dcnow_next_body(d);
    o.body_len = strlen(d->body);
    o.user_agent = DCNOW_USER_AGENT;
    o.max_body = 16 * 1024;
    o.timeout_ms = 15000;
    if (!(d->req = https_start(&o)))
        d->next_at = plat_now_ms() + d->interval_ms;    /* out of memory: try later */
}

/* failures in a row before the log (and GUI) say so */
#define DCNOW_SHOW_AFTER 2

static void finished(dcnow *d)
{
    int st = https_state(d->req), code = https_status(d->req);
    char why[200];
    if (st == HTTPS_DONE && code >= 200 && code < 300) {
        /* one slow answer now and then is normal for the site: only a run of failures was shown */
        if (d->failing >= DCNOW_SHOW_AFTER)
            dpc_log(LOG_INFO, "Dreamcast Now: updates working again");
        else if (d->failing)
            dpc_log(LOG_DEBUG, "Dreamcast Now: next update went through");
        d->failing = 0;
    } else {
        if (st == HTTPS_DONE)
            snprintf(why, sizeof why, "server said %d", code);
        else
            snprintf(why, sizeof why, "%s", https_error(d->req));
        d->failing++;
        if (d->failing == DCNOW_SHOW_AFTER)
            dpc_log(LOG_INFO, "Dreamcast Now updates failing (%d in a row): %s", d->failing, why);
        else
            dpc_log(LOG_DEBUG, "Dreamcast Now update failed: %s", why);
    }
    if (d->on_reply)
        d->on_reply(d->ctx, st == HTTPS_DONE ? code : -1, st == HTTPS_DONE ? https_body(d->req, NULL) : "");
    stop_request(d);
    d->next_at = plat_now_ms() + d->interval_ms;
}

size_t dcnow_poll_fill(dcnow *d, plat_pollent *e, size_t max, int *timeout_ms)
{
    uint64_t now;
    if (!d || !d->online)
        return 0;
    if (!d->req) {
        now = plat_now_ms();
        if (now < d->next_at) {
            uint64_t wait = d->next_at - now;
            if (wait < (uint64_t)*timeout_ms)
                *timeout_ms = (int)wait;
            return 0;
        }
        start_request(d);
        if (!d->req)
            return 0;
    }
    if (https_state(d->req) != HTTPS_BUSY) {
        *timeout_ms = 0;        /* failed at once (bad URL): finish next pass */
        return 0;
    }
    return https_poll_fill(d->req, e, max, timeout_ms);
}

void dcnow_poll_done(dcnow *d, const plat_pollent *e, size_t n)
{
    if (!d || !d->online || !d->req)
        return;
    if (https_state(d->req) == HTTPS_BUSY)
        https_poll_done(d->req, e, n);
    if (https_state(d->req) != HTTPS_BUSY)
        finished(d);
}
