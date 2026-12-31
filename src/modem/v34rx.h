/* SPDX-License-Identifier: MPL-2.0 */
/* V.34 primary-channel data receiver (V.34 clauses 8-9) for the upstream direction of V.90: decodes
 * what the analogue modem sends after E (B1, then data), as configured by our MP: trellis 16-state (or 32, 64),
 * no precoding (MP type 0, so c(n) = p(n) = 0 and y = u = x), Θ = 0 (no non-linear encoder), minimum
 * constellation shaping, no auxiliary channel (V.90 6.1).
 *
 * Input: the equaliser output y of each 2D symbol (scaled so that the 4-point training points have
 * unit magnitude, the p3rx convention); the 2D index n counts from the first symbol of B1 (mapping
 * frame i = 0 starts there, 8.2). Output: descrambled primary channel bits, and V.14 async characters
 * extracted from them.
 *
 * Steps per 2D symbol: scale to the odd-integer grid of Figure 5 (the data constellation has the same
 * average power as the training signals), tentative nearest-point decision (returned to the equaliser
 * for decision-directed adaptation). Per 4D symbol: one Viterbi step over the 16-state code
 * (Figure 10: Y0 = s4; s1' = Y0, s2' = s1^Y2^Y0, s3' = s2^Y2, s4' = s3^Y1, with [Y4..Y1] from the
 * subset labels of Figure 9 / Table 13), with U0 = Y0 ^ V0 setting the rotation parity of the second
 * point. The rotation class of a point equals the two low bits of its subset label, so
 * U0 = s(2m) ^ s(2m+1) (bit 0). Decisions leave the Viterbi V34RX_TB 4D symbols later and are
 * demapped: Z = rotation of the first point, I1 / U0 from the second, differential decoding of
 * (I2, I3), labels -> (Q bits, ring index), shell demapping (9.4 inverted), parser (9.3), GPA
 * descrambler (V.90 6.5).
 *
 * Verified on the real Dreamcast (recordings/10, 28 800 bit/s at 3200 baud): B1 descrambles to all
 * ones; bit inversions V0 follow Table 12 at pattern position (half frame + P_OFFSET) where half frames
 * 0 and 1 are B1 (the superframe starts after B1, 9.4.2.5). */
#ifndef SV_V34RX_H
#define SV_V34RX_H
#include <stdint.h>
#include "modem/qam.h"

#define V34RX_TB 24              /* Viterbi traceback depth, 4D symbols (16 states; 32: 32, 64: 48) */
#define V34RX_TBM 48             /* ... the largest */
#define V34RX_NS 64              /* most states */
#define V34RX_OUT 65536          /* output bit ring (power of two) */
#define V34RX_CH 4096            /* async character ring (power of two) */
#define V34RX_ZLOG 8192          /* diagnostic ring of received points, grid units (power of two) */

#define V34_SH_MAX (8 * 17 + 2)
typedef struct { int M; int64_t g4[V34_SH_MAX], g8[V34_SH_MAX], z8[V34_SH_MAX + 1]; int n4, n8; } v34_shell;

typedef struct {
    /* parameters */
    int     R, Sidx, J, P, N, b, r, K, M, q, L, swp;
    double  S;
    double  g;                   /* equaliser units -> grid units */
    double  e_avg;               /* average constellation energy (grid units) */
    v34_shell sh;
    int     ninv, inv[16];       /* bit inversion pattern (Table 12) */
    /* 2D symbol bookkeeping */
    long    n;                   /* 2D symbols received since B1 start */
    cplx    z0;                  /* first point of the current 4D symbol (grid units) */
    double  mse;                 /* tentative decision error (grid units^2, smoothed) */
    double  mse_v;               /* error against the Viterbi decisions (grid units^2, smoothed) */
    double  ve_sum;              /* the same, summed since the start (slip.c takes differences) */
    /* Viterbi */
    int     ns, tb;              /* states of the code (16, 32, 64), traceback depth */
    double  pm[V34RX_NS];
    long    m;                   /* 4D symbols processed */
    uint8_t prev[V34RX_TBM + 1][V34RX_NS];
    int16_t pt[V34RX_TBM + 1][V34RX_NS][4];   /* x0, y0, x1, y1 of the survivor branch */
    long    dec_m;               /* 4D symbols handed to the demapper */
    long    dly_sum, dly_n;      /* decision delay (4D symbols) summed over decisions, for the log */
    /* demapper */
    int     zprev;
    int     fp[8][2];            /* points of the current mapping frame */
    v34_scr dscr;
    uint8_t out[V34RX_OUT];
    long    nout;                /* bits produced (ring index = nout & mask) */
    long    nerr_frames;         /* frames whose ring indices were out of range */
    /* V.14 async characters */
    int     ch_state, ch_bits, ch_val;
    uint8_t ch[V34RX_CH];
    long    nch;
    long    ch_framing;          /* characters without a stop bit (deleted stop bits, V.14) */
    float   zlog[V34RX_ZLOG][2]; /* newest received points (grid units), index n & mask */
} v34rx;

/* rate in bit/s (2400 .. 33 600), Sidx 0..5 (2400 2743 2800 3000 3200 3429). Returns 0 if invalid. */
int  v34rx_init(v34rx *v, int rate, int Sidx);
/* after v34rx_init: the code our MP asked for, 16 (default), 32 or 64 states (v34tx.h) */
void v34rx_set_trellis(v34rx *v, int states);
/* one 2D equaliser output (p3rx units); returns 1 with *ref = tentative decision in the same units */
int  v34rx_sym(v34rx *v, cplx y, cplx *ref);
double v34rx_snr(const v34rx *v);         /* SNR (dB) against the Viterbi decisions */

/* table helpers, exposed for tests */
int  v34_quarter_label(int x, int y);     /* label of a quarter-superconstellation point, -1 if none */
void v34_quarter_point(int label, int *x, int *y);
int  v34_subset(int x, int y);            /* Figure 9 subset label (0..7) of an odd-integer point */
int  v34_shell_map(int64_t R0, int M, int *ring);       /* 8 ring indices; 0 if R0 too large */
int64_t v34_shell_unmap(const int *ring, int M);
void v34_shell_init(v34_shell *s, int M);                         /* tables for M rings (M <= 18) */
int  v34_shell_map_tab(const v34_shell *s, int64_t R0, int *ring);
int  v34_t13(int s0, int s1);             /* Table 13: subset labels -> Y4 Y3 Y2 Y1 */

#endif
