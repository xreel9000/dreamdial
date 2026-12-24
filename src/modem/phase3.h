/* SPDX-License-Identifier: MPL-2.0 */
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

#define P3_EQ_HALF 28                     /* taps each side, T/2 spaced (20 was too short: rec 21 shift dips) */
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
    long    s_at, rev_at;                 /* T/2 index of S start / S-bar start (first ones) */
    long    md_t2;                        /* V.34: the peer's MD length (T/2 samples) still to skip, 0 = none */
    int     det;                          /* continuous detector: 0 searching S, 1 in S */
    int     n_s, n_rev;                   /* S starts / S -> S-bar transitions seen so far */
    long    last_s_at, last_rev_at;
    /* alignment */
    long    st;                           /* T/2 index of PP symbol 0 */
    long    trn0;                         /* symbol index (rel. to st) of TRN symbol 0 */
    long    m;                            /* next symbol to equalise */
    double  pp_snr, mse;                  /* LS SNR on PP (dB), running MSE (linear) */
    double  pp_pow;                       /* mean T/2 input power during PP (adaptation freeze ref) */
    /* PP alignment in steps (one LS solve every P3_ALIGN_GAP T/2 samples, see align_step) */
    int     al_k;                         /* next candidate (0 = not started) */
    long    al_st0, al_bst, al_next, al_c;
    double  al_best;
    qam_eq  al_beq;
    int     frozen;                       /* 1 while the input is too weak to adapt on (peer silent) */
    double  qpll_a, qpll_b;               /* 4-point (phase 3 / 4) carrier loop gains, 0 = off (the NLMS
                                           * alone then has to rotate the taps after the peer's carrier) */
    double  mse_all;                      /* decision MSE updated even while frozen (diagnostics) */
    cplx    yr[64];                       /* recent equaliser outputs (phase re-acquisition) */
    uint8_t zr[1 << 16];                  /* diagnostics: decided Z (0..3) per symbol, ring by m */
    int     yri;
    int     hold;                         /* set by the owner: no adaptation (peer sends non-4-point data) */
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
    /* After the DIL descriptor: an external parser for the frames that follow (phase 4 CP). Same
     * return convention as dil_parse; called on every sync candidate (17 ones + 0). */
    int   (*ext_parse)(void *ctx, const uint8_t *bits, int avail, long at);
    void   *ext_ctx;
    /* V.34 (v34p): no DIL descriptor; ext_parse runs from the start, bit_hook sees every decoded bit
     * (J / J' / E detection), and gpc = the peer is a V.34 call modem (GPC scrambler, clause 7) */
    int     v34, gpc;
    void  (*bit_hook)(void *ctx, int bit);
    long    ones_run;                     /* current run of decoded ones (E = 20 ones) */
    long    ones20_m;                     /* symbol whose 2nd bit completed the latest run of 20 ones */
    int     ones20_odd;                   /* 1 if that run ended on the 1st bit of the symbol */
    /* Data mode (set by the owner once E has been seen): every equaliser output goes to data_hook
     * instead of the 4-point slicer. The hook returns 1 and fills *ref with its decision to let the
     * equaliser adapt on it (decision directed), 0 to leave the taps alone. x = equaliser input. */
    int   (*data_hook)(void *ctx, long m, cplx y, cplx *ref);
    void   *data_ctx;
    double  data_mu;                      /* NLMS step in data mode (0 = keep eq.mu) */
    double  data_leak;                    /* tap leakage per data-mode update (0 = none) */
    double  d_ph, d_fr;                   /* data-mode carrier loop: phase (rad), frequency (rad/symbol) */
    double  pll_a, pll_b;                 /* loop gains (set by the owner with the hook) */
    /* data-mode symbol timing: the peer's clock differs by a few ppm (Dreamcast ~6.6), i.e. ~2 symbols
     * per 100 s. The NLMS alone lets the taps lag behind until the upstream collapses (~110 s live), so
     * when the equaliser's group delay at the band centre has moved 0.6 T/2 tap from where data mode
     * started, the window (st) and the taps are both shifted one T/2 sample (output unchanged). */
    double  tc0;                          /* group delay (T/2 taps) at the first data-mode symbol, < 0 = unset */
    long    t_shifts;                     /* window shifts so far (+ later, - earlier) */
    /* fractional timing (t_kp > 0): instead of waiting for 0.6 tap and jumping, a 2nd-order loop on
     * the same group-delay error moves the front end's resampling phase (fe.t_next) a little every 16
     * symbols, so the taps stay put and there are no shift dips. Whole-tap shifts remain as a fallback
     * at 1.5 taps. Lenovo (+30 ppm): T/2 jumps every ~5 s, each a 2-3 s dip, one of them fatal. */
    double  t_kp, t_ki;                   /* loop gains per update (0 = whole-tap shifts only) */
    double  t_fr;                         /* clock correction, T/2 samples per update */
    double  t_adj;                        /* total resampling phase moved, T/2 samples (+ later) */
    /* collapse guard (2026-12-06, call 204952): a 4 s burst of in-band noise distorted the equaliser,
     * its group delay read as clock drift and the whole-tap fallback fired 10 times in 1.7 s (main tap
     * 38 -> 31); the receiver never recovered. While the decision MSE is well above its slow baseline the
     * loop only applies its clock-rate term (t_fr), no error updates and no jumps; it resumes
     * P3_TG_HOLD symbols after the MSE is back. Whole-tap jumps are also at least P3_TG_JUMP_GAP apart. */
    double  t_ref;                        /* slow baseline of mse (< 0 = unset) */
    long    t_hold;                       /* symbols left frozen */
    long    t_jump_m;                     /* symbol of the last whole-tap jump (-1 = none) */
    long    t_freezes;                    /* collapse episodes seen */
    long    t_m0;                         /* symbol where data-mode timing started */
    /* data mode only: the Apple modem now and then delivers ~9 ms of exact zeros. Adapting across that
     * hole wrecked the equaliser for good (live + offline 2026-11-29: SNR 40 -> 29.7 dB, every frame bad).
     * While gate > 0 (input samples) nothing adapts: equaliser, carrier loop, timing. */
    int     zrun, gate;
    int     rawzero;                      /* set by the owner per sample: the raw line sample was exactly 0 */
    long    dropouts;
    /* burst guard (data mode, 2026-12-12; calls 204952 / 180818): a ~0.1-0.2 s burst of extra error at
     * the equaliser input (no rotation, no gain change) made the decision-directed NLMS learn the burst;
     * the bent taps then also steered the timing loop and the receiver sat ~7 dB down until a
     * renegotiation. Freezing the NLMS across the burst (replay) rides through it. So: when the fast
     * error average jumps above P3_BG_ON x its slow baseline, roll the taps back to a snapshot from just
     * before and stop adapting them (the carrier loop keeps running) until the error is back under
     * P3_BG_OFF x baseline for P3_BG_HOLD symbols. A burst longer than P3_BG_MAX_S is taken as a real
     * change: adapt again and accept the new level. */
    int     bg_on, bg_active, bg_si;
    double  bg_fast, bg_base;
    long    bg_m0, bg_hold, bg_len, bg_events, bg_rollbacks, bg_giveups;
    cplx    bg_snap[4][P3_EQ_TAPS];
    long    bg_snap_m[4];
    /* optional log of data-mode equaliser outputs (diagnostics / offline decoding) */
    cplx   *ylog;
    long    ylog_n, ylog_cap, ylog_m0;
    /* optional per-symbol data-mode loop trace (diagnostics): P3_DT doubles per symbol, see symbol() */
    double *dt;
    long    dt_n, dt_cap;
    cplx   *dtx;                          /* with dt: the equaliser input vector (eq.n) of each traced symbol */
    cplx   *xlog;                         /* optional: T/2 equaliser input samples, from xlog_h0 on */
    long    xlog_n, xlog_cap, xlog_h0;
} p3rx;
#define P3_DT 15
#define P3_BG_ON     3.0        /* fast |e|^2 / baseline that starts a burst guard (~4.8 dB) */
#define P3_BG_OFF    1.6        /* ... and that ends it (with P3_BG_HOLD symbols in a row) */
#define P3_BG_FAST   16.0       /* fast error average, symbols */
#define P3_BG_HOLD   32
#define P3_BG_MAX_S  0.5        /* s: a longer "burst" is a real change */
#define P3_BG_SNAP   32         /* symbols between tap snapshots (4 kept) */
#define P3_BG_BACK   48         /* roll back to a snapshot at least this many symbols old */
#define P3_TG_COLLAPSE 2.5     /* mse / baseline that freezes the timing loop (~4 dB) */
#define P3_TG_HOLD_S   0.3     /* s of good MSE before the loop resumes */
#define P3_TG_JUMP_S   1.0     /* s between whole-tap jumps at least (30 ppm drifts a T/2 in ~5 s) */
void p3rx_init(p3rx *r, double S, double fc, double min_pow);
/* frees the optional diagnostic logs (ylog, dt, dtx, xlog); call before re-initialising or freeing */
void p3rx_free_logs(p3rx *r);
void p3rx_push(p3rx *r, double x);
/* the peer scrambles with GPC (a V.34 call modem): Ja / J / MP descrambler and TRN reference */
void p3rx_set_gpc(p3rx *r);
void p3rx_bg_reset(p3rx *r);
double p3rx_snr(const p3rx *r);           /* running decision SNR, dB */
/* After a long hold (data mode) the carrier phase has drifted: re-estimate it from the last 64 equaliser
 * outputs (4th power, the 90-degree ambiguity is harmless with differential coding), rotate the taps
 * and resume adaptation. Call when the peer's S -> S-bar arrives. Returns the correction in degrees. */
double p3rx_rephase(p3rx *r);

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
    /* after Ja: a queue of commands (see p3a_cmd); empty queue = silence */
    int     cmd_mode, ncmd;
    int     cmd_kind[8];
    long    cmd_left[8];
    long    seg_k;
    /* bit patterns for P3A_BITS + slot: sent scrambled + differentially encoded (V.34 10.1.3.3,
     * 4-point), restarting at bit 0 with every command (phase 4 CPt / CP / E in simulation) */
    uint8_t xbits[4][1200];
    int     xn[4], xpos;
} p3a_tx;
enum { P3A_SILENCE = 0, P3A_S, P3A_SBAR, P3A_SCR, P3A_BITS };   /* P3A_BITS + slot (0..3) */
void   p3a_set_bits(p3a_tx *t, int slot, const uint8_t *bits, int n);
/* Queue nsym symbols of a signal (S lengths are rounded up to even). The first command ends Ja.
 * flush: cut the running command short (at an even length) and drop queued ones. */
void   p3a_cmd(p3a_tx *t, int kind, int nsym, int flush);
void   p3a_tx_init(p3a_tx *t, double S, double fc, double amp, int ntrn, const dil_t *dil);
double p3a_tx_sample(p3a_tx *t);

/* ---------- PCM codewords (Table 1/V.90) ---------- */
int ucode_linear(int u);     /* mu-law linear value on the 16-bit scale: 0, 8, 16 ... 32124 */
/* Peak of a -9 dBm0 sine on that scale (0 dBm0 sine peak = 22656). INFO0d tx_pwr = 3 declares
 * phase 2 at -9 dBm0, so PCM is scaled by amp / P3_NOM_PEAK to keep tones and PCM consistent. */
#define P3_NOM_PEAK 8031.0

/* ---------- Jd (Table 13/V.90) ---------- */
#define JD_BITS 72
#define JD_NRATES 22         /* 28000 + i * 8000/6 bit/s, i = 0..21 (56000) */
typedef struct { uint32_t rates; int cp16, reneg16, lookahead; } jd_t;
int jd_pack(const jd_t *v, uint8_t *bits);              /* 72 */
int jd_parse(const uint8_t *bits, int avail, jd_t *v);  /* 72 ok, 0 need more, -1 invalid */

/* ---------- digital-modem phase 3: receiver + PCM transmitter (9.3.1) ---------- */
enum { P3D_RX = 0, P3D_WAIT, P3D_SD, P3D_SDBAR, P3D_TRN1D, P3D_JD, P3D_JDP, P3D_DIL, P3D_DONE, P3D_FAILED };
#define P3D_JA_WAIT 400      /* 50 ms after Ja is decoded (<= 500 ms allowed) */
#define P3D_RX_MAX 80000     /* 10 s for the client's S, S-bar, TRN and Ja (real calls: ~2 s); then fail,
                               so the session retrains or ends instead of waiting for ever on silence */
#define P3D_TRN1D_LEN 2040       /* >= 2040T, multiple of 6 (the minimum) */

typedef struct {
    p3rx    rx;
    int     state;
    long    n, t_state, k;   /* 8 kHz sample = PCM symbol counter; k = symbols in this state */
    int     uinfo;
    int     trn1d_len;               /* TRN1d symbols (>= 2040, <= 32000 = 4 s), multiple of 6 */
    double  scale;
    long    rtd;
    v34_scr scr;
    int     sign;            /* differential encoder: last transmitted sign (1 = positive) */
    jd_t    jd;
    uint8_t jd_bits[JD_BITS];
    int     jd_pos, jd_sent;
    long    trn1d_at;
    int     s_base, rev_base, stop;
    int     seg, seg_pos, seg_len, dil_reps;
    long    dil_syms;
} p3d;
void p3d_init(p3d *d, double S, double fc, int uinfo, long rtd, double amp);
void p3d_run(p3d *d, const double *rx, double *tx, int n);

#endif
