/* SPDX-License-Identifier: MPL-2.0 */
/* V.34 line probing signals L1/L2 (V.34 10.1.2.4, used unchanged by V.90 8.2.4): generator and
 * receiver/analyser.
 *
 * L1/L2 = 21 cosines on a 150 Hz grid (150..3750 Hz, 900/1200/1800/2400 omitted) with the Table 17
 * phases. The comb repeats every 53.33 samples, so 160 samples (20 ms) hold exactly 3 periods: a
 * 160-point DFT puts every tone on its own bin (bins 3, 6, ..., 75 at 50 Hz spacing) for ANY frame
 * alignment. The receiver therefore just cuts the input into 160-sample frames.
 *
 * Analysis (implementer's choice in V.34; ours):
 *   - per-tone mean phasor over the L2 frames after removing a common phase drift model
 *     dF(f) = c0 + c1 * f  (carrier offset + sample clock offset; the latter shows up live as a
 *     ~5 ppm drift between the Apple modem and a Dreamcast);
 *   - noise = residual variance per tone, SNR per tone in a 50 Hz bin;
 *   - per symbol rate / carrier: MMSE-DFE equivalent SNR (geometric mean of 1 + SNR density over
 *     the Nyquist band), projected data rate from a gap approximation, pre-emphasis index that
 *     flattens the received spectrum (Figures 1/2 of V.34).
 *   - frequency offset at 1050 Hz from the drift model (INFO1c/INFO1d bits 79:88). */
#ifndef SV_PROBE_H
#define SV_PROBE_H
#include "modem/info.h"

#define PROBE_NT   21
#define PROBE_N    160          /* frame = 3 periods of the 150 Hz comb */
#define PROBE_MAXF 48           /* L2 frames kept (960 ms) */
#define PROBE_MAXF1 12          /* L1 frames kept (240 ms) */
#define PROBE_L1_SAMPLES 1280   /* L1 lasts 160 ms */

extern const int    probe_freq[PROBE_NT];
extern const int    probe_ph180[PROBE_NT];   /* 1 = initial phase 180 degrees */

/* ---------- generator ---------- */
typedef struct {
    double tab[PROBE_N];   /* one frame of L2 (nominal power) */
    int    pos;
} probe_tx;
/* amp: amplitude of a single tone at nominal power (same convention as tone_tx), i.e. L2 power is
 * amp^2/2 and L1 is 6 dB above that. */
void   probe_tx_init(probe_tx *t, double amp);
double probe_tx_sample(probe_tx *t, int l1);

/* ---------- receiver ---------- */
enum { PR_IDLE = 0, PR_L1, PR_GAP, PR_L2, PR_END };

typedef struct {
    double min_pow;            /* minimum frame power (mean square, int16^2) to count */
    double buf[PROBE_N];
    int    pos;
    long   n;                  /* samples pushed */
    int    state, run;
    long   l1_at, l2_at, end_at;   /* sample index of the first frame of L1 / L2 / first non-L2 frame */
    double l1_pow, l2_pow;
    int    n1, n2;             /* L1 / L2 frames stored */
    double re1[PROBE_MAXF1][PROBE_NT], im1[PROBE_MAXF1][PROBE_NT];
    double re2[PROBE_MAXF][PROBE_NT], im2[PROBE_MAXF][PROBE_NT];
    /* raw frames (DC removed) for the second analysis pass at offset-corrected frequencies */
    double x1[PROBE_MAXF1][PROBE_N], x2[PROBE_MAXF][PROBE_N];
    /* last frame (diagnostics) */
    double last_pow, last_purity;
} probe_rx;
void probe_rx_init(probe_rx *r, double min_pow);
/* returns 1 when a frame completed (state may have changed) */
int  probe_rx_push(probe_rx *r, double x);

/* ---------- analysis ---------- */
enum { PROBE_LO = 0, PROBE_HI = 1 };
extern const double probe_sym_rate[6];        /* 2400 2743 2800 3000 3200 3429 */
extern const double probe_carrier[6][2];      /* Table 2/V.34 */
extern const int    probe_max_rate[6];        /* max data rate / 2400 per symbol rate */

typedef struct {
    int    ok, nframes, from_l1;
    double level_dbfs;           /* received probing power, dBFS (sine full scale = 0) */
    double gain_db[PROBE_NT];    /* tone level relative to the 1050..2100 Hz average */
    double snr_db[PROBE_NT];     /* per tone, noise in a 50 Hz bin */
    double freq_off;             /* Hz at 1050 Hz, received - nominal */
    double ppm;                  /* drift slope c1 in parts per million */
    double snr_eq[6][2];         /* dB, equalised SNR over the Nyquist band */
    int    rate[6][2];           /* projected max data rate / 2400 (0 = unusable) */
    double snr_le[6][2];         /* dB, the same for a linear equaliser (harmonic mean, no precoding) */
    int    rate_le[6][2];        /* projected rate with that SNR: what v34p's receiver gets (V.34) */
    int    preemph[6][2];        /* 0..10 */
} probe_result;

/* gap_db: SNR gap to capacity incl. margin used for the rate projection (PROBE_GAP_DB default). */
#define PROBE_GAP_DB 8.0
void probe_analyse(const probe_rx *r, double gap_db, probe_result *out);

/* Fill the probing fields of an INFO1c / INFO1d (bits 25:88) from a result and the peer's INFO0a
 * capabilities. Power reduction and MD length are left as they are in *v. */
void probe_fill_info1(const probe_result *res, const info0_t *peer, info1c_t *v);
/* the same from the linear-equaliser projection (rate_le): V.34, where our receiver asks for no precoding */
void probe_fill_info1_le(const probe_result *res, const info0_t *peer, info1c_t *v);

/* Transmit spectrum of pre-emphasis index idx at frequency f for symbol rate s, dB (Figures 1/2). */
double probe_preemph_db(int idx, double f, double s);

#endif
