/* SPDX-License-Identifier: MPL-2.0 */
/* hdlc.h - PPP in HDLC-like framing over an async byte line (RFC 1662). */
#ifndef DPC_HDLC_H
#define DPC_HDLC_H

#include <stddef.h>
#include <stdint.h>

/* Largest frame we accept, before unescaping: MRU 1500 + address/control +
 * protocol + FCS, with room to spare for peers that overshoot a little. */
#define HDLC_MAX_FRAME 1600

uint16_t hdlc_fcs16(uint16_t fcs, const uint8_t *p, size_t n);
#define HDLC_FCS_INIT 0xFFFFu
#define HDLC_FCS_GOOD 0xF0B8u

typedef struct {
    uint8_t buf[HDLC_MAX_FRAME];
    size_t len;
    int escape;
    int overflow;
    /* counters for the log */
    unsigned long frames, bad_fcs, too_long, aborted;
} hdlc_rx_t;

void hdlc_rx_init(hdlc_rx_t *rx);

/* Feed line bytes. For each good frame (FCS checked and stripped, still with
 * any address/control and protocol bytes) calls on_frame. */
typedef void (*hdlc_frame_fn)(void *ctx, const uint8_t *frame, size_t n);
void hdlc_rx_feed(hdlc_rx_t *rx, const uint8_t *p, size_t n, hdlc_frame_fn on_frame, void *ctx);

/* Encode one frame (payload = address/control + protocol + info, without FCS)
 * into out. accm = bit i set means byte i (0x00..0x1F) must be escaped.
 * Returns the encoded length, or 0 if out is too small.
 * Worst case output: 2 * (n + 2) + 2 bytes. */
size_t hdlc_encode(const uint8_t *payload, size_t n, uint32_t accm, uint8_t *out, size_t cap);
#define HDLC_ENCODED_MAX(n) (2 * ((n) + 2) + 2)

#endif
