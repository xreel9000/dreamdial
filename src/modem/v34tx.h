/* SPDX-License-Identifier: MPL-2.0 */
/* V.34 primary-channel data transmitter (V.34 clauses 7-9), for SoftV90 as a V.34 answer modem
 * (33.6k clients). The receiving modem picks the encoder options in its MP (11.4): trellis code
 * (16-, 32- or 64-state), precoding coefficients h(1..3), the non-linear encoder (Θ = 0.3125) and
 * minimum or expanded constellation shaping; all are supported here. No auxiliary channel.
 *
 * Per mapping frame (8 2D symbols): b or b - 1 data bits (Table 8 switching pattern) are scrambled
 * (GPA for the answer modem, GPC for the call modem), parsed (9.3), the K shell bits mapped to 8 ring
 * indices (9.4), then per 4D symbol: differential encoder (9.5), mapper (9.6.1), precoder (9.6.2,
 * exact fixed-point: x in units of 2^-7, h in 2^-14) and trellis encoder (9.6.3: convolutional code
 * of Figures 10-12, modulo encoder C0, superframe bit inversions V0 of Table 12), then the optional
 * non-linear encoder (9.7).
 *
 * The 4D symbol index m counts from the first symbol of B1 (the same convention as v34rx: half frames
 * 0 and 1 are B1, the superframe starts after it). Output symbols are in grid units (odd integers
 * before precoding); divide by v34tx.g to get the unit-power scale of the training signals. */
#ifndef SV_V34TX_H
#define SV_V34TX_H
#include <stdint.h>
#include "modem/qam.h"
#include "modem/v34rx.h"

typedef int (*v34tx_bit_src)(void *ctx);     /* next unscrambled data bit (0/1) */

typedef struct {
    /* parameters */
    int     R, Sidx, J, P, N, b, r, K, M, q, L, swp, w;
    int     trellis;             /* 16, 32 or 64 */
    int     expanded;            /* expanded shaping (larger M, 9.2) */
    int32_t h[3][2];             /* precoding coefficients, Q14 (re, im) */
    double  theta;               /* non-linear encoder: 0 or 0.3125 */
    double  e_avg, g;            /* average energy of the constellation (grid units), sqrt */
    v34_shell sh;
    int     ninv, inv[16];
    /* state */
    v34_scr scr;
    long    i;                   /* mapping frames sent */
    long    m;                   /* 4D symbols sent */
    int     zprev;               /* differential encoder */
    int     cs;                  /* convolutional encoder state (bit k = delay element k + 1) */
    int32_t xh[3][2];            /* x(n-1), x(n-2), x(n-3), units of 2^-7 */
    int32_t pc[2], cc[2];        /* p(n), c(n) for the next 2D symbol, units of 2^-7 */
} v34tx;

/* rate 2400..33 600 bit/s, Sidx 0..5; trellis 16/32/64; h = 6 Q14 values (h1 re, h1 im, h2 re, ...)
 * or NULL; nonlin: Θ = 0.3125; answer: scrambler GPA (else GPC). Returns 0 if invalid. */
int  v34tx_init(v34tx *t, int rate, int Sidx, int trellis, int expanded, const int *h, int nonlin, int answer);
int  v34tx_frame_bits(const v34tx *t);      /* data bits the next mapping frame takes (b or b - 1) */
/* one mapping frame: takes v34tx_frame_bits() bits from src, writes 8 symbols (grid units) */
void v34tx_frame(v34tx *t, v34tx_bit_src src, void *ctx, cplx out[8]);

/* mean output power of a freshly initialised transmitter relative to g^2 (random data): 1 without the
 * precoder and non-linear encoder; 9.7 alone adds ~0.7 dB, which 10.1.3 says to take back */
double v34tx_power(const v34tx *t);

/* the convolutional encoders alone (for tests): next state of `trellis` from state s and input
 * bits y = Y4 Y3 Y2 Y1 (bit 3 = Y4); Y0 = v34_conv_y0(trellis, s) */
int  v34_conv_next(int trellis, int s, int y);
int  v34_conv_y0(int trellis, int s);

#endif
