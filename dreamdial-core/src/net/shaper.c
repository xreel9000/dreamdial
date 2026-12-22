/* SPDX-License-Identifier: MPL-2.0 */
/* shaper.c - see shaper.h. */
#include "shaper.h"

#include <string.h>

#define NONE (-1)

unsigned shaper_rate_for(unsigned line_rate, double fraction)
{
    return shaper_rate_upto(line_rate, fraction, 33600);
}

unsigned shaper_rate_upto(unsigned line_rate, double fraction, unsigned max_line)
{
    double r;
    if (!(fraction > 0))
        return 0;
    if (fraction > 1)
        fraction = 1;
    if (line_rate < 1200 || line_rate > max_line)
        line_rate = SHAPER_FALLBACK_RATE;
    r = line_rate * fraction;
    return r < 1200 ? 1200 : (unsigned)r;
}

unsigned shaper_flow_of(const uint8_t *ip, size_t n)
{
    uint32_t h = 2166136261u;
    size_t i, ihl, end;
    if (n < 20)
        return 0;
    /* protocol, source and destination address */
    h = (h ^ ip[9]) * 16777619u;
    for (i = 12; i < 20; i++)
        h = (h ^ ip[i]) * 16777619u;
    ihl = (size_t)(ip[0] & 15) * 4;
    end = ihl + 4;
    if ((ip[9] == 6 || ip[9] == 17) && ihl >= 20 && n >= end && !(ip[6] & 0x1F) && !ip[7])
        for (i = ihl; i < end; i++)     /* ports (first fragment only) */
            h = (h ^ ip[i]) * 16777619u;
    h ^= h >> 15;
    return h % SHAPER_FLOWS;
}

void shaper_init(shaper_t *s, unsigned rate_bps, void *ctx,
                 void (*send)(void *ctx, void *pkt), void (*drop)(void *ctx, void *pkt))
{
    int i;
    memset(s, 0, sizeof *s);
    s->rate_bps = rate_bps;
    s->ctx = ctx;
    s->send = send;
    s->drop = drop;
    for (i = 0; i < SHAPER_PKTS; i++)
        s->pkts[i].next = (int16_t)(i + 1 < SHAPER_PKTS ? i + 1 : NONE);
    s->free_head = 0;
    for (i = 0; i < SHAPER_FLOWS; i++) {
        s->flows[i].head = s->flows[i].tail = s->flows[i].next = NONE;
        s->flows[i].list = 0;
    }
    s->new_head = s->new_tail = s->old_head = s->old_tail = NONE;
}

/* ---------------------------------------------------------- flow lists */

static void list_append(shaper_t *s, int which, int f)
{
    int16_t *head = which == 1 ? &s->new_head : &s->old_head;
    int16_t *tail = which == 1 ? &s->new_tail : &s->old_tail;
    s->flows[f].next = NONE;
    s->flows[f].list = (int8_t)which;
    if (*tail == NONE)
        *head = (int16_t)f;
    else
        s->flows[*tail].next = (int16_t)f;
    *tail = (int16_t)f;
}

/* removes the head flow of a list */
static void list_pop(shaper_t *s, int which)
{
    int16_t *head = which == 1 ? &s->new_head : &s->old_head;
    int16_t *tail = which == 1 ? &s->new_tail : &s->old_tail;
    int f = *head;
    *head = s->flows[f].next;
    if (*head == NONE)
        *tail = NONE;
    s->flows[f].next = NONE;
    s->flows[f].list = 0;
}

/* ------------------------------------------------------------- packets */

static int flow_take(shaper_t *s, int f, void **pkt, uint32_t *len)
{
    shaper_flow_t *fl = &s->flows[f];
    int i = fl->head;
    if (i == NONE)
        return 0;
    fl->head = s->pkts[i].next;
    if (fl->head == NONE)
        fl->tail = NONE;
    *pkt = s->pkts[i].pkt;
    *len = s->pkts[i].len;
    fl->bytes -= *len;
    s->bytes -= *len;
    s->npkts--;
    s->pkts[i].pkt = NULL;
    s->pkts[i].next = s->free_head;
    s->free_head = (int16_t)i;
    return 1;
}

/* the fattest flow loses its oldest packet */
static void drop_one(shaper_t *s)
{
    int f, fat = NONE;
    void *pkt;
    uint32_t len;
    for (f = 0; f < SHAPER_FLOWS; f++)
        if (s->flows[f].head != NONE && (fat == NONE || s->flows[f].bytes > s->flows[fat].bytes))
            fat = f;
    if (fat != NONE && flow_take(s, fat, &pkt, &len)) {
        s->dropped++;
        s->drop(s->ctx, pkt);
    }
    /* an emptied flow stays on its list; dequeue skips it */
}

/* DRR with new-flow priority (RFC 8290 without CoDel). */
static int dequeue(shaper_t *s, void **pkt, uint32_t *len)
{
    for (;;) {
        int which, f;
        shaper_flow_t *fl;
        if (s->new_head != NONE)
            which = 1;
        else if (s->old_head != NONE)
            which = 2;
        else
            return 0;
        f = which == 1 ? s->new_head : s->old_head;
        fl = &s->flows[f];
        if (fl->deficit <= 0) {
            fl->deficit += SHAPER_QUANTUM;
            list_pop(s, which);
            list_append(s, 2, f);
            continue;
        }
        if (fl->head == NONE) {
            list_pop(s, which);
            /* an emptied new flow goes to the old list once, so a flow
             * can't stay "new" forever by sending one packet at a time */
            if (which == 1 && s->old_head != NONE)
                list_append(s, 2, f);
            continue;
        }
        flow_take(s, f, pkt, len);
        fl->deficit -= (int32_t)*len;
        return 1;
    }
}

int shaper_pump(shaper_t *s, uint64_t now_ms, int can_send)
{
    uint64_t now_us = now_ms * 1000;
    while (s->npkts) {
        void *pkt;
        uint32_t len;
        uint64_t start;
        if (s->busy_until_us > now_us + SHAPER_SLACK_US) {
            uint64_t wait = (s->busy_until_us - now_us - SHAPER_SLACK_US + 999) / 1000;
            return wait > 1000 ? 1000 : (int)wait;
        }
        if (!can_send)
            return 10;
        if (!dequeue(s, &pkt, &len))
            break;
        start = s->busy_until_us > now_us ? s->busy_until_us : now_us;
        s->busy_until_us = start + ((uint64_t)len + SHAPER_OVERHEAD) * 8 * 1000000 / s->rate_bps;
        s->sent++;
        s->send(s->ctx, pkt);
    }
    return -1;
}

void shaper_push(shaper_t *s, void *pkt, size_t len, const uint8_t *ip, size_t iplen)
{
    int f, i;
    shaper_flow_t *fl;
    if (!s->rate_bps) {
        s->sent++;
        s->send(s->ctx, pkt);
        return;
    }
    if (len > 0xFFFF)
        len = 0xFFFF;
    while (s->npkts && (s->free_head == NONE || s->bytes + len > SHAPER_MAX_BYTES))
        drop_one(s);
    f = (int)shaper_flow_of(ip, iplen);
    fl = &s->flows[f];
    i = s->free_head;
    s->free_head = s->pkts[i].next;
    s->pkts[i].pkt = pkt;
    s->pkts[i].len = (uint32_t)len;
    s->pkts[i].next = NONE;
    if (fl->tail == NONE)
        fl->head = (int16_t)i;
    else
        s->pkts[fl->tail].next = (int16_t)i;
    fl->tail = (int16_t)i;
    fl->bytes += (uint32_t)len;
    s->bytes += len;
    s->npkts++;
    if (!fl->list) {
        fl->deficit = SHAPER_QUANTUM;
        list_append(s, 1, f);
    }
}

void shaper_clear(shaper_t *s)
{
    int f;
    void *pkt;
    uint32_t len;
    for (f = 0; f < SHAPER_FLOWS; f++)
        while (flow_take(s, f, &pkt, &len))
            s->drop(s->ctx, pkt);
}
