/* SPDX-License-Identifier: MPL-2.0 */
/* V.21 300 bit/s FSK (ITU-T V.21 section 3, checked against reference/specs/V.21-198811.txt).
 * Channel 1 ("low", V.8 call DCE / CM): 1 = 980 Hz, 0 = 1180 Hz.
 * Channel 2 ("high", V.8 answer DCE / JM): 1 = 1650 Hz, 0 = 1850 Hz.
 * Bits are pulled from / pushed to callbacks so higher layers stay sample-driven. */
#ifndef SV_V21_H
#define SV_V21_H
#include "dsp/dsp.h"

#define V21_BAUD 300.0
#define V21_W 27 /* receiver integration window, ~1 bit */

typedef int  (*v21_bit_src)(void *ctx);
typedef void (*v21_bit_sink)(void *ctx, int bit);
typedef void (*v21_carrier_cb)(void *ctx, int on);

typedef struct {
    dsp_nco nco;
    double f1, f0, amp, spb, acc;
    int on, cur;
    v21_bit_src src;
    void *ctx;
} v21_tx;

void   v21_tx_init(v21_tx *t, int high_band, double amp, v21_bit_src src, void *ctx);
void   v21_tx_start(v21_tx *t);
void   v21_tx_stop(v21_tx *t);
double v21_tx_sample(v21_tx *t);

typedef struct {
    double f1, f0, spb;
    double ph1, ph0;
    double r1[V21_W], i1[V21_W], r0[V21_W], i0[V21_W];
    double s1r, s1i, s0r, s0i;
    double sq[V21_W], sqsum;
    int idx;
    double thr_on;
    int carrier, above, below;
    double clk;
    int prev_sign, fast;
    v21_bit_sink sink;
    v21_carrier_cb ccb;
    void *ctx;
} v21_rx;

/* min_amp: minimum tone amplitude (int16 units) to declare carrier. */
void v21_rx_init(v21_rx *r, int high_band, double min_amp, v21_bit_sink sink,
                 v21_carrier_cb ccb, void *ctx);
void v21_rx_push(v21_rx *r, double x);

#endif
