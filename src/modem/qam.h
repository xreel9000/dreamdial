/* SPDX-License-Identifier: MPL-2.0 */
/* V.34-style QAM building blocks at the V.34 symbol rates (2400..3429 baud) on an 8 kHz line.
 *
 *  qam_tx   passband modulator: root-raised-cosine pulse evaluated at the exact symbol instants,
 *           so any symbol rate works without a rational resampler. Used to simulate the analogue
 *           modem's upstream signals in tests.
 *  qam_fe   receive front end: mixer to complex baseband, low-pass FIR, windowed-sinc interpolator
 *           to 2 samples per symbol (T/2), for a fractionally spaced equaliser.
 *  qam_eq   T/2-spaced complex equaliser: least-squares solve on a known block (training) and
 *           normalised LMS tracking. y = sum w[i] x[i], x[0] = newest sample.
 *  v34_scr  V.34 clause 7 self-synchronising scrambler (GPC 1+x^-18+x^-23, GPA 1+x^-5+x^-23).
 *
 * 4-point constellation (V.34 TRN / J): point 0 of the quarter-superconstellation is (1,1);
 * index Z means that point rotated CLOCKWISE by Z*90 degrees (unit magnitude here). */
#ifndef SV_QAM_H
#define SV_QAM_H
#include <complex.h>
#include <stdint.h>

typedef double complex cplx;

extern const double v34_sym_rate[6];          /* 2400 2743 2800 3000 3200 3429 */
cplx qam4_point(int z);                        /* e^{j pi/4} * (-j)^z */
int  qam4_decide(cplx y);                      /* nearest Z */

/* ---------- scrambler ---------- */
typedef struct { uint32_t sr; int tap; } v34_scr;   /* tap = 5 (GPA, answer/analogue) or 18 (GPC) */
void v34_scr_init(v34_scr *s, int answer);
int  v34_scramble(v34_scr *s, int bit);
int  v34_descramble(v34_scr *s, int bit);

/* ---------- modulator ---------- */
#define QAM_SPAN 8      /* pulse half-length in symbols */
#define QAM_PRE  12     /* pre-emphasis FIR: half-length in samples */
typedef int (*qam_sym_src)(void *ctx, cplx *sym);   /* 1 = symbol delivered, 0 = no more */
typedef struct {
    double fs, S, fc, beta, amp;
    cplx   hist[2 * QAM_SPAN + 2];   /* symbols k0 .. k0+n-1 */
    long   k0;                       /* index of hist[0] */
    int    nh;
    long   n;                        /* output sample counter */
    long   k_next;                   /* next symbol index to fetch */
    int    ended;
    long   end_k;                    /* first symbol index that does not exist */
    qam_sym_src src;
    void  *ctx;
    int    pre_idx;                  /* V.34 5.4 pre-emphasis filter index, 0 = off */
    double pre[QAM_PRE + 1];         /* linear-phase FIR, centre tap first */
    double dl[2 * QAM_PRE + 1];
    int    di;
} qam_tx;
void   qam_tx_init(qam_tx *t, double S, double fc, double beta, double amp, qam_sym_src src, void *ctx);
double qam_tx_sample(qam_tx *t);
int    qam_tx_done(const qam_tx *t);
/* V.34 pre-emphasis (5.4, Figures 1 / 2, Tables 3 / 4): transmit template of index idx (1..10) in dB at
 * u = f / S, and the matching filter on the modulator output (average power unchanged; adds QAM_PRE
 * samples of delay). Any other index leaves the output untouched. */
double v34_preemph_db(int idx, double u);
void   qam_tx_set_preemph(qam_tx *t, int idx);

/* ---------- receive front end ---------- */
#define QAM_LPF 49
#define QAM_INTERP 8    /* interpolator half-width (input samples) */
#define QAM_FE_RING 64
typedef struct {
    double fs, S, fc, step;      /* step: input samples per output (T/2) sample */
    double lpf[QAM_LPF];
    cplx   mix[QAM_LPF];         /* ring of mixed samples */
    cplx   bb[QAM_FE_RING];      /* ring of low-passed baseband */
    int    mi, bi;
    long   n;                    /* input samples pushed */
    double t_next;               /* input-sample time of the next output */
} qam_fe;
void qam_fe_init(qam_fe *f, double S, double fc);
/* push one line sample; returns the number of T/2 outputs written to out (0..2) */
int  qam_fe_push(qam_fe *f, double x, cplx *out);

/* ---------- equaliser ---------- */
#define QAM_EQ_MAX 81
typedef struct {
    int    n;                    /* taps */
    cplx   w[QAM_EQ_MAX];
    double mu;
} qam_eq;
void qam_eq_init(qam_eq *e, int ntaps, double mu);
cplx qam_eq_out(const qam_eq *e, const cplx *x);          /* x[0..n-1], x[0] newest */
void qam_eq_update(qam_eq *e, const cplx *x, cplx err);    /* NLMS, err = d - y */
/* Least squares over K training vectors X[k] (each n long, newest first) and targets d[k].
 * Returns the residual SNR in dB. */
double qam_eq_train_ls(qam_eq *e, const cplx *const *X, const cplx *d, int K);

#endif
