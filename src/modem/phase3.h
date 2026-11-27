/* V.90 phase 3 (9.3), first part: the analogue modem's upstream training as seen by the digital
 * modem, and the DIL descriptor it requests in Ja.
 *
 *  p3rx    digital-modem receiver (9.3.1.1-3): detect S and the S -> S-bar transition, align and
 *          least-squares train a T/2 equaliser on PP, find TRN (scrambled ones, GPA scrambler,
 *          4-point) and track it with NLMS, then decision-directed through Ja (V.34 10.1.3.3
 *          modulation: scrambled + differentially encoded), decode the DIL descriptor (V.90 Table 12)
 *          and check its CRC.
 *  p3a_tx  analogue-modem transmitter for simulation (9.3.2.1-4): silence, S, S-bar, PP, TRN, Ja.
 *
 * Verified against the real Dreamcast (recordings/7): PP trains to ~42 dB at 3200 baud, Ja carries
 * N = 119 DIL segments, REF = UINFO = 93, CRC as found by search: the INFO CRC (V.34 10.1.2.3.2)
 * over the descriptor bits after the 17-bit sync with the start bits removed. */
#ifndef SV_PHASE3_H
#define SV_PHASE3_H
#include "modem/qam.h"

/* ---------- DIL descriptor (Table 12/V.90) ---------- */
#define DIL_MAX_N 255
#define DIL_MAX_BITS 2700
typedef struct {
    int     n;                 /* number of DIL segments (0..255) */
    int     lsp, ltp;          /* 1..128 */
    uint8_t sp[128], tp[128];  /* sign pattern / training pattern bits */
    int     h[8], ref[8];      /* 7-bit fields */
    int     ucode[DIL_MAX_N];  /* training Ucode per segment */
} dil_t;
int dil_pack(const dil_t *d, uint8_t *bits);           /* returns length (even) */
/* Parse a descriptor starting at bits[0] (the 17 ones). Returns its length if valid, 0 if more bits
 * are needed, -1 if it is not a valid descriptor (format or CRC). */
int dil_parse(const uint8_t *bits, int avail, dil_t *d);

/* ---------- digital-modem receiver ---------- */
enum { P3RX_SEARCH = 0, P3RX_S, P3RX_SBAR, P3RX_PP, P3RX_TRN, P3RX_JA, P3RX_DONE };

#define P3_EQ_HALF 20                     /* taps each side, T/2 spaced */
#define P3_EQ_TAPS (2 * P3_EQ_HALF + 1)
#define P3_RING 4096                      /* T/2 samples kept */
#define P3_TRN_KNOWN 512                  /* TRN symbols used as a known reference */
#define P3_BITS 6144

typedef struct {
    double  S, fc;
    qam_fe  fe;
    qam_eq  eq;
    cplx    ring[P3_RING];
    long    nh;                           /* T/2 samples produced */
    int     state;
    double  min_pow;
    /* S / S-bar detection on T/2 samples */
    cplx    acc_long, acc_short;          /* running sums: 32 and 8 samples */
    double  pow_long;
    int     s_run, rev_run;
    cplx    s_ref;
    long    s_at, rev_at;                 /* T/2 index of S start / S-bar start */
    /* alignment */
    long    st;                           /* T/2 index of PP symbol 0 */
    long    trn0;                         /* symbol index (rel. to st) of TRN symbol 0 */
    long    m;                            /* next symbol to equalise */
    double  pp_snr, mse;                  /* LS SNR on PP (dB), running MSE (linear) */
    int     zprev;
    v34_scr ref_scr;                      /* TRN reference generator */
    v34_scr dscr;                         /* Ja descrambler */
    uint8_t bits[P3_BITS];
    int     nbits;
    long    bits_base;                    /* absolute index of bits[0] */
    long    cand[16];
    int     ncand;
    dil_t   dil;
    long    ja_at;                        /* symbol index where the valid descriptor started */
    int     dil_count;                    /* valid descriptors decoded */
} p3rx;
void p3rx_init(p3rx *r, double S, double fc, double min_pow);
void p3rx_push(p3rx *r, double x);
double p3rx_snr(const p3rx *r);           /* running decision SNR, dB */

/* ---------- analogue-modem transmitter (simulation) ---------- */
typedef struct {
    qam_tx  tx;
    dil_t   dil;
    uint8_t dbits[DIL_MAX_BITS];
    int     dn, dpos;
    long    k;                            /* symbol counter */
    int     ntrn, z;
    long    silence;                      /* samples of initial silence left */
    v34_scr scr;
    int     stop;                         /* stop after the current Ja descriptor */
} p3a_tx;
void   p3a_tx_init(p3a_tx *t, double S, double fc, double amp, int ntrn, const dil_t *dil);
double p3a_tx_sample(p3a_tx *t);

#endif
