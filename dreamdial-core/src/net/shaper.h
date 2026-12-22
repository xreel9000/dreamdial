/* SPDX-License-Identifier: MPL-2.0 */
/* shaper.h - download shaper for the line towards the Dreamcast.
 *
 * A hardware modem has its own send buffer, and the serial port is faster
 * than the phone line, so during a download a queue builds up inside the
 * modem where nothing can manage it, and a game packet waits behind seconds
 * of web page. The Python engine puts cake on the ppp interface for this; here
 * the packets go through this shaper instead, on their way from lwIP to the
 * PPP framer:
 *
 *  - pacing: packets go to the serial port no faster than rate_bps (set just
 *    under the line speed), so the modem's buffer stays nearly empty and the
 *    queue stays here, where it can be managed;
 *  - fair queueing (DRR, fq_codel style): each flow (protocol + addresses +
 *    ports) has its own queue, and a flow that just woke up (a game packet,
 *    a DNS answer, a TCP ACK) goes ahead of flows that always have data;
 *  - when the queue is full, the fattest flow loses its oldest packet.
 *
 * It knows nothing about lwIP: packets are opaque pointers handed back
 * through send() or drop(). Single-threaded, no allocation. */
#ifndef DPC_SHAPER_H
#define DPC_SHAPER_H

#include <stddef.h>
#include <stdint.h>

#define SHAPER_FLOWS      64
#define SHAPER_PKTS       256
#define SHAPER_MAX_BYTES  (48 * 1024)
#define SHAPER_QUANTUM    300     /* bytes per DRR round; small on slow links */
#define SHAPER_OVERHEAD   10      /* PPP + HDLC bytes per packet (cake's "overhead 10") */
#define SHAPER_SLACK_US   20000   /* may run this far ahead of the line clock */

/* Line speed the modem reports is at most V.34's 33600 (analog modem on our
 * side); used when the modem gave none. */
#define SHAPER_FALLBACK_RATE 28800

typedef struct {
    void *pkt;
    uint32_t len;
    int16_t next;
} shaper_pkt_t;

typedef struct {
    int16_t head, tail;         /* packet list */
    int16_t next;               /* in the new or old flow list */
    int8_t list;                /* 0 none, 1 new, 2 old */
    int32_t deficit;
    uint32_t bytes;
} shaper_flow_t;

typedef struct {
    unsigned rate_bps;          /* 0 = off: shaper_push sends at once */
    uint64_t busy_until_us;     /* when the line finishes what we gave it */
    shaper_pkt_t pkts[SHAPER_PKTS];
    int16_t free_head;
    shaper_flow_t flows[SHAPER_FLOWS];
    int16_t new_head, new_tail, old_head, old_tail;
    size_t bytes, npkts;
    unsigned long sent, dropped;
    void *ctx;
    void (*send)(void *ctx, void *pkt);
    void (*drop)(void *ctx, void *pkt);
} shaper_t;

void shaper_init(shaper_t *s, unsigned rate_bps, void *ctx,
                 void (*send)(void *ctx, void *pkt), void (*drop)(void *ctx, void *pkt));

/* Queue one IPv4 packet (ip = its first bytes, for the flow key); call
 * shaper_pump after. With the shaper off it is sent at once. */
void shaper_push(shaper_t *s, void *pkt, size_t len, const uint8_t *ip, size_t iplen);

/* Send what is due. can_send = 0 when the serial port is backed up (nothing
 * is released then). Returns ms until the next packet is due, -1 if the
 * queue is empty. */
int shaper_pump(shaper_t *s, uint64_t now_ms, int can_send);

/* Drop everything queued (end of call). */
void shaper_clear(shaper_t *s);

/* Flow slot for an IPv4 packet header (tests). */
unsigned shaper_flow_of(const uint8_t *ip, size_t n);

/* bit/s to shape to: fraction x the CONNECT line rate (0 = unknown ->
 * SHAPER_FALLBACK_RATE). 0 when fraction <= 0 (off). */
unsigned shaper_rate_for(unsigned line_rate, double fraction);
/* The same with a higher ceiling: the softmodem's V.90 downstream (up to
 * 56000) is a real line rate; a hardware modem answering can't send V.90,
 * so above 33600 its CONNECT number is the serial speed. */
unsigned shaper_rate_upto(unsigned line_rate, double fraction, unsigned max_line);

#endif
