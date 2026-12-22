/* SPDX-License-Identifier: MPL-2.0 */
/* test_shaper.c - the download shaper against a simulated line: pacing,
 * a game packet going ahead of a download, a full queue, shaper off. */
#include <stdio.h>
#include <string.h>

#include "../src/net/shaper.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef struct {
    int id;
    size_t len;
    uint8_t hdr[24];
} pkt_t;

static pkt_t pool[1024];
static int npool;
static uint64_t now;
static long sent_at[1024];
static int sent_order[1024], nsent, ndropped;
static unsigned long bytes_sent;
static int dropped_ids[1024];

static void on_send(void *ctx, void *p)
{
    pkt_t *k = p;
    (void)ctx;
    sent_at[k->id] = (long)now;
    sent_order[nsent++] = k->id;
    bytes_sent += k->len;
}

static void on_drop(void *ctx, void *p)
{
    (void)ctx;
    dropped_ids[ndropped++] = ((pkt_t *)p)->id;
}

/* an IPv4 header from src:sport to the Dreamcast's dport */
static pkt_t *mk(uint8_t proto, uint32_t src, uint16_t sport, uint16_t dport, size_t len)
{
    pkt_t *k = &pool[npool];
    memset(k, 0, sizeof *k);
    k->id = npool++;
    k->len = len;
    k->hdr[0] = 0x45;
    k->hdr[9] = proto;
    k->hdr[12] = (uint8_t)(src >> 24);
    k->hdr[13] = (uint8_t)(src >> 16);
    k->hdr[14] = (uint8_t)(src >> 8);
    k->hdr[15] = (uint8_t)src;
    k->hdr[16] = 10; k->hdr[17] = 250; k->hdr[18] = 250; k->hdr[19] = 2;
    k->hdr[20] = (uint8_t)(sport >> 8);
    k->hdr[21] = (uint8_t)sport;
    k->hdr[22] = (uint8_t)(dport >> 8);
    k->hdr[23] = (uint8_t)dport;
    sent_at[k->id] = -1;
    return k;
}

static void push(shaper_t *s, pkt_t *k)
{
    shaper_push(s, k, k->len, k->hdr, sizeof k->hdr);
    shaper_pump(s, now, 1);
}

static void reset(void)
{
    npool = nsent = ndropped = 0;
    bytes_sent = 0;
    now = 1000;
}

static void test_rate_for(void)
{
    CHECK(shaper_rate_for(31200, 0.85) == 26520);
    CHECK(shaper_rate_for(0, 0.85) == (unsigned)(SHAPER_FALLBACK_RATE * 0.85));
    CHECK(shaper_rate_for(115200, 0.85) == (unsigned)(SHAPER_FALLBACK_RATE * 0.85));   /* serial speed, not line */
    CHECK(shaper_rate_for(31200, 0) == 0);
    CHECK(shaper_rate_for(31200, -1) == 0);
    CHECK(shaper_rate_for(33600, 2) == 33600);
    CHECK(shaper_rate_for(45333, 0.85) == (unsigned)(SHAPER_FALLBACK_RATE * 0.85));   /* hardware: not a line rate */
    CHECK(shaper_rate_upto(45333, 0.85, 56000) == 38533);                            /* softmodem V.90 */
    CHECK(shaper_rate_upto(57600, 0.85, 56000) == (unsigned)(SHAPER_FALLBACK_RATE * 0.85));
    CHECK(shaper_rate_for(1200, 0.01) == 1200);
}

static void test_flow_key(void)
{
    pkt_t *a, *b, *c, *frag;
    reset();
    a = mk(6, 0x5DB8D822, 80, 1025, 100);
    b = mk(6, 0x5DB8D822, 80, 1025, 1500);
    c = mk(17, 0x5DB8D822, 80, 1025, 100);
    CHECK(shaper_flow_of(a->hdr, 24) == shaper_flow_of(b->hdr, 24));
    CHECK(shaper_flow_of(a->hdr, 24) != shaper_flow_of(c->hdr, 24));
    CHECK(shaper_flow_of(a->hdr, 10) == 0);          /* short header: slot 0, no read past the end */
    frag = mk(17, 0x5DB8D822, 9999, 9999, 100);
    frag->hdr[7] = 1;                                 /* not the first fragment: no ports */
    CHECK(shaper_flow_of(frag->hdr, 24) < SHAPER_FLOWS);
}

/* a big download, then a game packet: it waits for at most the packet on
 * the line, not for the whole download; and the line is never overrun */
static void test_game_packet_jumps_download(void)
{
    shaper_t s;
    unsigned rate = 26520;
    int i, game = -1;
    double pkt_ms = (1500.0 + SHAPER_OVERHEAD) * 8 * 1000 / rate;
    reset();
    shaper_init(&s, rate, NULL, on_send, on_drop);
    for (i = 0; i < 30; i++)
        push(&s, mk(6, 0x5DB8D822, 80, 1025, 1500));
    CHECK(nsent == 1);                                /* idle line: first one goes at once */
    for (; now < 1000 + 60000; now++) {
        if (now == 1000 + 2000)
            game = mk(17, 0x0A0B0C0D, 9500, 9500, 120)->id, push(&s, &pool[game]);
        shaper_pump(&s, now, 1);
        /* pacing: never more than one packet + slack ahead of the line */
        CHECK((double)bytes_sent * 8 * 1000 / rate <= (double)(now - 1000) + pkt_ms * 1.05 + SHAPER_SLACK_US / 1000.0
              + 30 * SHAPER_OVERHEAD * 8 * 1000.0 / rate);
    }
    CHECK(nsent == 31);
    CHECK(game >= 0 && sent_at[game] >= 0);
    CHECK(sent_at[game] - (1000 + 2000) <= (long)(pkt_ms + 2));
    /* and it went before most of the download */
    for (i = 0; i < nsent && sent_order[i] != game; i++)
        ;
    CHECK(i < 8);
    /* download took about 30 x the packet time: shaped, not burst out */
    CHECK(sent_at[29] - 1000 >= (long)(29 * pkt_ms * 0.95));
    CHECK(s.dropped == 0);
}

/* the serial port backed up: nothing is released until it drains */
static void test_backed_up_serial(void)
{
    shaper_t s;
    reset();
    shaper_init(&s, 26520, NULL, on_send, on_drop);
    shaper_push(&s, mk(6, 1, 80, 1025, 200), 200, pool[0].hdr, 24);
    CHECK(shaper_pump(&s, now, 0) == 10);
    CHECK(nsent == 0);
    CHECK(shaper_pump(&s, now, 1) == -1);
    CHECK(nsent == 1);
}

/* overflow: the fattest flow loses its oldest packets; the small flow keeps its own */
static void test_full_queue(void)
{
    shaper_t s;
    pkt_t *small;
    int i;
    reset();
    shaper_init(&s, 26520, NULL, on_send, on_drop);
    small = mk(17, 0x0A0B0C0D, 9500, 9500, 100);
    shaper_push(&s, small, small->len, small->hdr, 24);   /* no pump: line "busy" */
    for (i = 0; i < 400; i++) {
        pkt_t *k = mk(6, 0x5DB8D822, 80, 1025, 1500);
        shaper_push(&s, k, k->len, k->hdr, 24);
        CHECK(s.bytes <= SHAPER_MAX_BYTES);
        CHECK(s.npkts <= SHAPER_PKTS);
    }
    CHECK(ndropped > 0 && (unsigned long)ndropped == s.dropped);
    for (i = 0; i < ndropped; i++)
        CHECK(dropped_ids[i] != small->id);
    CHECK(dropped_ids[0] == 1);                       /* oldest of the big flow first */
    shaper_pump(&s, now, 1);
    CHECK(nsent == 1 && sent_order[0] == small->id);
    shaper_clear(&s);
    CHECK(s.npkts == 0 && s.bytes == 0);
    CHECK(nsent + ndropped == npool);
}

/* many tiny packets fill the slots before the bytes */
static void test_slot_limit(void)
{
    shaper_t s;
    int i;
    reset();
    shaper_init(&s, 26520, NULL, on_send, on_drop);
    for (i = 0; i < SHAPER_PKTS + 50; i++) {
        pkt_t *k = mk(17, 0x01020304, (uint16_t)(1000 + i % 7), 9000, 40);
        shaper_push(&s, k, k->len, k->hdr, 24);
    }
    CHECK(s.npkts == SHAPER_PKTS);
    CHECK(ndropped == 50);
    shaper_clear(&s);
    CHECK(nsent + ndropped == npool);
}

static void test_off(void)
{
    shaper_t s;
    reset();
    shaper_init(&s, 0, NULL, on_send, on_drop);
    shaper_push(&s, mk(6, 1, 80, 1025, 1500), 1500, pool[0].hdr, 24);
    CHECK(nsent == 1 && s.npkts == 0);
    CHECK(shaper_pump(&s, now, 1) == -1);
}

int main(void)
{
    test_rate_for();
    test_flow_key();
    test_game_packet_jumps_download();
    test_backed_up_serial();
    test_full_queue();
    test_slot_limit();
    test_off();
    printf("test_shaper: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
