/* SPDX-License-Identifier: MPL-2.0 */
/* V.34 phase 2 tones A (2400 Hz + 1800 Hz guard) and B (1200 Hz) with 180 degree phase
 * reversals (V.34 10.1.2.1/2), and a phase-reversal detector with sample-accurate timing. */
#ifndef SV_TONES_H
#define SV_TONES_H
#include "dsp/dsp.h"

typedef struct {
    dsp_nco car, guard;
    double amp, guard_amp, sign;
    int on;
} tone_tx;
void   tone_tx_init(tone_tx *t, double freq, double amp, double guard_freq, double guard_amp);
void   tone_tx_set(tone_tx *t, int on);
void   tone_tx_reverse(tone_tx *t);
double tone_tx_sample(tone_tx *t);

#define TONE_L 20     /* fast window (samples) */
#define TONE_LR 64    /* reference window */
#define TONE_D 40     /* reference delay */
#define TONE_NREV 16
typedef struct {
    double f, ph, min_amp;
    double fre[TONE_L], fim[TONE_L], sfr, sfi;
    double rre[TONE_LR], rim[TONE_LR], srr, sri;
    double dre[TONE_D], dim[TONE_D];  /* delay line of reference outputs */
    int fi, ri, di;
    long n;
    int present;
    int state;           /* 0 normal, 1 candidate */
    long cand_at, quiet_until;
    int nrev;
    long rev_at[TONE_NREV];
    long last_rev;       /* estimated time of the latest reversal (-1 = none) */
} tone_rx;
void tone_rx_init(tone_rx *r, double freq, double min_amp);
void tone_rx_push(tone_rx *r, double x);

/* Tone A (2400 Hz, optionally with the 1800 Hz guard) during phases 3/4 and data mode, where the
 * analogue modem otherwise sends wideband QAM: a retrain request (V.90 9.5.1.2). Also Tone B (1200 Hz,
 * tone_det_init): a V.34 call modem's retrain request to the answer modem (V.34 11.5.2.2). Blocks of 160 samples
 * (20 ms, whole cycles of both tones); a block counts when the 2400 Hz bin is above min_amp and the two
 * tone bins hold >= TONEA_FRAC of the block's energy (QAM / PCM echo spread over the band hold a few
 * percent). present = TONEA_BLOCKS blocks in a row (60 ms; the spec asks for > 50 ms). */
#define TONEA_N 160
#define TONEA_FRAC 0.7
#define TONEA_BLOCKS 3
typedef struct {
    double c24r, c24i, c18r, c18i, e, min_amp;
    double cyc;          /* tone frequency / sample rate (0.3 = Tone A, 0.15 = Tone B; whole cycles in N) */
    int k, run, present;
    double frac, amp;    /* last block: tone energy fraction, 2400 Hz amplitude */
} tonea_det;
void tonea_init(tonea_det *d, double min_amp);
void tone_det_init(tonea_det *d, double min_amp, double freq);    /* 2400 or 1200 Hz */
void tonea_push(tonea_det *d, double x);

#endif
