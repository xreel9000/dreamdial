/* SPDX-License-Identifier: MPL-2.0 */
/* hdlc.c - async HDLC framing for PPP (RFC 1662). */
#include "hdlc.h"

#include <string.h>

#define FLAG 0x7E
#define ESC 0x7D

static uint16_t fcs_table[256];
static int fcs_ready;

static void fcs_init_table(void)
{
    unsigned b, i;
    for (b = 0; b < 256; b++) {
        uint16_t v = (uint16_t)b;
        for (i = 0; i < 8; i++)
            v = (v & 1) ? (uint16_t)((v >> 1) ^ 0x8408) : (uint16_t)(v >> 1);
        fcs_table[b] = v;
    }
    fcs_ready = 1;
}

uint16_t hdlc_fcs16(uint16_t fcs, const uint8_t *p, size_t n)
{
    size_t i;
    if (!fcs_ready)
        fcs_init_table();
    for (i = 0; i < n; i++)
        fcs = (uint16_t)((fcs >> 8) ^ fcs_table[(fcs ^ p[i]) & 0xFF]);
    return fcs;
}

void hdlc_rx_init(hdlc_rx_t *rx)
{
    memset(rx, 0, sizeof *rx);
    if (!fcs_ready)
        fcs_init_table();
}

static void end_frame(hdlc_rx_t *rx, hdlc_frame_fn on_frame, void *ctx)
{
    if (rx->overflow) {
        rx->too_long++;
    } else if (rx->escape) {
        rx->aborted++;                       /* 7D 7E: sender aborted the frame */
    } else if (rx->len >= 4) {               /* at least protocol(1-2) + FCS(2) */
        if (hdlc_fcs16(HDLC_FCS_INIT, rx->buf, rx->len) == HDLC_FCS_GOOD) {
            rx->frames++;
            on_frame(ctx, rx->buf, rx->len - 2);
        } else {
            rx->bad_fcs++;
        }
    } else if (rx->len > 0) {
        rx->bad_fcs++;                       /* runt */
    }
    rx->len = 0;
    rx->escape = 0;
    rx->overflow = 0;
}

void hdlc_rx_feed(hdlc_rx_t *rx, const uint8_t *p, size_t n, hdlc_frame_fn on_frame, void *ctx)
{
    size_t i;
    for (i = 0; i < n; i++) {
        uint8_t c = p[i];
        if (c == FLAG) {
            end_frame(rx, on_frame, ctx);
            continue;
        }
        if (c == ESC) {
            rx->escape = 1;
            continue;
        }
        if (rx->escape) {
            c ^= 0x20;
            rx->escape = 0;
        }
        if (rx->len < sizeof rx->buf)
            rx->buf[rx->len++] = c;
        else
            rx->overflow = 1;
    }
}

static int must_escape(uint8_t c, uint32_t accm)
{
    if (c == FLAG || c == ESC)
        return 1;
    return c < 0x20 && ((accm >> c) & 1u);
}

size_t hdlc_encode(const uint8_t *payload, size_t n, uint32_t accm, uint8_t *out, size_t cap)
{
    size_t o = 0, i;
    uint16_t fcs;
    uint8_t tail[2];

    if (cap < 2)
        return 0;
    out[o++] = FLAG;
    for (i = 0; i < n; i++) {
        uint8_t c = payload[i];
        if (must_escape(c, accm)) {
            if (cap - o < 2)
                return 0;
            out[o++] = ESC;
            out[o++] = (uint8_t)(c ^ 0x20);
        } else {
            if (cap - o < 1)
                return 0;
            out[o++] = c;
        }
    }
    fcs = (uint16_t)~hdlc_fcs16(HDLC_FCS_INIT, payload, n);
    tail[0] = (uint8_t)fcs;
    tail[1] = (uint8_t)(fcs >> 8);
    for (i = 0; i < 2; i++) {
        uint8_t c = tail[i];
        if (must_escape(c, accm)) {
            if (cap - o < 2)
                return 0;
            out[o++] = ESC;
            out[o++] = (uint8_t)(c ^ 0x20);
        } else {
            if (cap - o < 1)
                return 0;
            out[o++] = c;
        }
    }
    if (cap - o < 1)
        return 0;
    out[o++] = FLAG;
    return o;
}
