/* SPDX-License-Identifier: MPL-2.0 */
/* V.90 phase 4 (9.4, Figure 7), digital-modem side, and the data-mode PCM encoder (5.4).
 *
 *  cp_t / cp_pack / cp_parse   CP sequences from the analogue modem (Table 14): rate, spectral
 *                              shaping (Sr, ld, filter), up to 6 constellations as 128-bit Ucode masks.
 *  mp_t / mp_pack / mp_parse   MP sequences to the analogue modem (Table 16), padded to whole data frames.
 *  pcm_enc                     the 5.4 encoder: bit parser, modulus encoder, mapper, sign assignment
 *                              with differential coding (Sr = 0) or the 2-state trellis spectral shaper
 *                              with look-ahead (Sr = 1..3), one 6-symbol data frame at a time.
 *  p4d                         phase 4 state machine: Ri until CPt, Ri-bar, TRN2d, MP / MP' until CP' or
 *                              E, Ed, B1d, then data mode (scrambled ones until a data source exists).
 *                              The receiver is the phase 3 p3rx, which keeps decoding the upstream
 *                              4-point bit stream and parses CP sequences and E out of it.
 *
 * Verified against the real Dreamcast (recordings/8): its CPt decodes with the same CRC convention as
 * Jd / the DIL descriptor (INFO CRC over the payload groups without start bits), drn 9 (22 667 bit/s,
 * D = 17), Sr = 1, ld = 1, a1 = 1.0 (DC null), one constellation {58, 83, 95, 102}. It pads CP to 290
 * bits (1 fill bit), not the 292 of Table 14.
 *
 * Sign shaper conventions (5.4.5), chosen so that the analogue modem can decode without knowing the
 * shaper's choices: t_j(k) = p'_j(k) XOR t_{j-1}(k) uses the UNMODIFIED initial bits of the previous
 * shaping frame; trellis A: 0->0, B: 0->1, C: 1->0, D: 1->1 (state 0 allows A/B, state 1 allows C/D).
 * Then e_j XOR e_{j-1} = o_j XOR o_{j-2} (e/o = even/odd inversion flags), which is exactly what the
 * receiver sees in position 0 (p'(0) = 0) and needs to correct the first odd bit of each frame. */
#ifndef SV_PHASE4_H
#define SV_PHASE4_H
#include "modem/phase3.h"
#include "modem/v34rx.h"
#include "modem/v42.h"

/* ---------- CP (Table 14/V.90) ---------- */
#define CP_MAX_CONST 6
#define CP_MAX_BITS (292 + 2 * 136 * (CP_MAX_CONST - 1) + 136)
typedef struct {
    int     is_cp;            /* bit 19: 0 = CPt, 1 = CP */
    int     drn;              /* 20:24 */
    int     silence;          /* 30 */
    int     sr;               /* 31:32 */
    int     ack;              /* 33 */
    int     alaw;             /* 35 */
    int     rates;            /* 36:48, bit 0 = 4800 ... bit 12 = 33600 */
    int     ld;               /* 49:50 */
    int     rms;              /* 52:67, Q3.13 */
    int     a1, a2, b1, b2;   /* raw signed Q1.6 (-128..127) */
    int     cidx[6];          /* constellation index per data frame interval */
    int     codec_diff;       /* 128 */
    int     nconst;           /* constellations sent (max index + 1) */
    uint8_t mask[2 * CP_MAX_CONST][128];   /* [c][u]; codec constellations at [nconst + c] */
} cp_t;
int cp_pack(const cp_t *c, uint8_t *bits);              /* returns length (292 + delta) */
/* returns the length up to and including the CRC (289 + delta) if valid, 0 = need more, -1 invalid */
int cp_parse(const uint8_t *bits, int avail, cp_t *c);
int cp_bits_per_frame(const cp_t *c);                   /* D: drn + 8 (CPt) or drn + 20 (CP) */

/* ---------- MP (Table 16/V.90) ---------- */
typedef struct {
    int type;                 /* 18: 0 = no precoder coefficients, 1 = with */
    int drn;                  /* 24:27: max upstream rate / 2400 */
    int trellis;              /* 29:30 */
    int nonlin;               /* 31 */
    int shaping;              /* 32 */
    int ack;                  /* 33 */
    int rates;                /* 36:48 */
    int h[6];                 /* type 1: h1 re, h1 im, h2 re, h2 im, h3 re, h3 im (raw 16 bit) */
} mp_t;
#define MP_MAX_BITS 240
/* pads with zeros to a multiple of D bits (D <= 0: no padding beyond the fill bit) */
int mp_pack(const mp_t *m, uint8_t *bits, int D);
int mp_parse(const uint8_t *bits, int avail, mp_t *m);  /* CRC end + 1 if valid, 0 more, -1 bad */

/* ---------- PCM encoder (5.4) ---------- */
#define PE_MAX_SF 16                     /* shaping frames buffered */
typedef struct {
    int     K, S, Sr, ld, L;             /* L = shaping frame length 6 / Sr */
    int     M[6];
    int     C[6][128];                   /* label -> Ucode, label 0 = largest */
    double  a1, a2, b1, b2;
    double  xs;                          /* metric input scale */
    /* differential coding state */
    int     sgn5;                        /* Sr = 0: last sign of the previous frame */
    int     podd;                        /* last odd p' */
    int     tprev[6];                    /* initial bits of the previous shaping frame */
    /* shaper */
    int     q;                           /* trellis state */
    double  fx, fy, fv;                  /* filter memory x[n-1], y[n-1], v[n-1] */
    int     nsf, ndec;                   /* shaping frames queued / decided (from the head) */
    double  mag[PE_MAX_SF][6];
    int     ucode[PE_MAX_SF][6], t[PE_MAX_SF][6];
} pcm_enc;
/* const_ucodes[i] = Ucode mask (128 entries) of the constellation for interval i.
 * Returns 0 if 2^K > prod(M_i) or the parameters are out of range. */
int  pcm_enc_init(pcm_enc *e, int K, int Sr, int ld, const uint8_t *const masks[6],
                  int a1, int a2, int b1, int b2);
void pcm_enc_reset(pcm_enc *e);          /* differential encoder + shaper memory to zero */
int  pcm_enc_D(const pcm_enc *e);
/* push one frame of D = K + S (already scrambled) bits */
void pcm_enc_push(pcm_enc *e, const uint8_t *d);
/* pop one data frame (6 Ucodes + signs, 1 = positive) once its signs are decided; flush = decide
 * with the look-ahead available. Returns 1 if a frame was produced. */
int  pcm_enc_pop(pcm_enc *e, int *ucode, int *sign, int flush);

/* ---------- digital-modem phase 4 + rate renegotiation (9.4.1, 9.6.1.2) ---------- */
enum { P4D_RI = 0, P4D_RIBAR, P4D_TRN2D, P4D_MP, P4D_ED, P4D_B1D, P4D_DATA, P4D_FAILED,
       P4D_RD, P4D_RDBAR, P4D_SIL, P4D_RT, P4D_RTBAR };
#define P4D_RI_MIN 192
#define P4D_TRN2D_LEN 4080           /* >= 2040T, multiple of 6 */
#define P4D_RTRN2D_LEN 2040          /* renegotiation: optional, <= 2000 ms */
#define P4D_TIMEOUT (15 * 8000)      /* 9.4.1: no B1 within 15 s (+ 5 RTD) -> retrain */
#define P4D_RENEG_TIMEOUT 40000      /* 9.6.1: no E within 5000 ms (+ 2 RTD) of Rd-bar -> retrain */

#define P4D_OUTQ 8
#define P4D_TXQ 8192
typedef struct {
    p3rx   *rx;
    int     state;                   /* what is on the line now */
    long    n, k, t_state;           /* samples since phase 4 start; k = symbols in this state */
    int     uinfo;
    double  scale;
    long    rtd;
    mp_t    mp;
    int     up_max;                  /* our max upstream drn (rate / 2400) */
    double  up_snr_db;               /* p3rx SNR when the current MP sequence started */
    int     up_snr_cap;              /* drn that SNR supports (p4d_snr_rate), 0 = not measured */
    double  up_snr_floor;            /* > 0: the next MP measurement reads at least this (one renegotiation;
                                      * cleared when data mode resumes). Set by the owner when it renegotiates
                                      * because the upstream receiver collapsed: the measurement during that
                                      * renegotiation comes from the upset receiver (2026-12-06 204952: data
                                      * SNR 34.4 before, MP read ~14 dB -> 7200 bit/s, 34.5 dB after). */
    cp_t    cpt, cp;                 /* first CPt, latest CP */
    int     cpt_ok, cp_ok;           /* cp_ok counts CP / CP' received */
    pcm_enc enc;
    v34_scr scr;
    int     frame[6], fsign[6], fpos;    /* frame being transmitted */
    int     pat_u[6];                /* fixed-pattern states: Ucode per data frame interval */
    int     ucode_out, sign_out;     /* last symbol (Ucode -1 = silence) */
    /* encoder bit source (runs look-ahead frames ahead of the line) */
    int     src_kind, gen_tag, frames_left, after_ed, ed_done;
    uint8_t mp_bits[MP_MAX_BITS];
    int     mp_len, mp_pos, mp_sent, mpp_sent;
    int     etag[PE_MAX_SF], netag;          /* tags of frames inside the encoder */
    int     qu[P4D_OUTQ][6], qs[P4D_OUTQ][6], qtag[P4D_OUTQ], nq;   /* frames ready to send */
    long    cpt_at, cp_at, cpp_at, e_at, mp_at, ed_at, b1d_at, data_at;   /* sample indices */
    /* rate renegotiation */
    int     renegs, reneg_pending, cp_base, rev_base, cps_ack, cp_clear;
    int     rtrn2d_len;                  /* renegotiation TRN2d symbols (0 = P4D_RTRN2D_LEN) */
    volatile int reneg_request;          /* set from another thread: start a renegotiation (9.6.1.1) */
    int     clearing;                    /* 9.7 cleardown from our side: the renegotiation's MP has data rate 0 */
    long    rdbar_at;
    double  rephase_deg;
    int     cidx_rev;                /* experiment: CP constellation index fields in reverse interval order */
    int     rd_ucode;                /* experiment: > 0 = send Rd / Rt with this Ucode instead of the largest code */
    int     trn2d_len;               /* TRN2d symbols at start-up (>= 2040, MP within 2000 ms: <= 15996) */
    /* data mode source: V.14-style async characters (start 0, 8 data bits LSB first, stop 1), idle = ones */
    uint8_t txq[P4D_TXQ];
    long    txq_head, txq_tail;      /* bytes written / consumed */
    int     ch_bits, ch_pos;         /* character being sent: 10-bit frame, next bit index (10 = none) */
    long    bytes_sent;
    int     err;                     /* FAILED: 1 bad CPt, 2 timeout, 3 bad CP, 4 cleardown, 5 reneg timeout */
    /* upstream data receiver (V.34 data mode after E) */
    v34rx   up;
    int     up_on, up_rate;          /* receiver running; upstream rate in bit/s */
    int     up_trellis;              /* code asked for in MP: 0 = 16, 1 = 32, 2 = 64 states */
    long    up_m0;                   /* p3rx symbol index of the first B1 symbol */
    long    up_read;                 /* async characters consumed by p4d_read */
    long    up_starts;               /* times the receiver was (re)started */
    double  up_mu;                   /* equaliser NLMS step in data mode (0 = default) */
    double  up_leak;                 /* equaliser tap leakage in data mode (< 0 = default) */
    int     up_guard;                /* burst guard on the upstream equaliser (p3rx.bg_on; < 0 = default = on) */
    double  up_tkp, up_tki;          /* fractional timing loop gains (< 0 = default, kp 0 = T/2 shifts only) */
    double  up_pll_a, up_pll_b;      /* data-mode carrier loop gains (< 0 = default) */
    /* V.42 error correction between the bit streams and p4d_read / p4d_write (0 = plain V.14 async) */
    int     ec;
    long    v42_n0;                  /* V.42 clock = (n + v42_n0) / 8000 s: stays monotonic across retrains */
    long    up_fed;                  /* upstream bits handed to the V.42 receiver */
    int     up_mute;                 /* none for now: slip.c is handing over the right ones */
    v42     lapm;
} p4d;
int  p4d_up_ceiling(const p4d *d);   /* upstream drn the settings and the symbol rate allow, whatever the SNR */
void p4d_init(p4d *d, p3rx *rx, int uinfo, double scale, long rtd, int up_max);
void p4d_run(p4d *d, const double *rx, double *tx, int n);
/* upstream rate after CP / MP: the highest rate enabled in both masks up to the MP maximum (9.4.2.4) */
int  p4d_up_rate(const p4d *d);
int  p4d_snr_rate(double snr_db, double sym_rate);   /* upstream drn a receive SNR supports */
/* read async characters decoded from the upstream data; returns the number copied */
int  p4d_read(p4d *d, uint8_t *buf, int max);
/* queue bytes for data mode; returns the number accepted */
int  p4d_write(p4d *d, const uint8_t *buf, int n);
/* switch data mode to V.42 (answerer: detection phase, LAPM, async fallback); call before data mode */
void p4d_enable_v42(p4d *d, int comp);   /* comp: also offer / accept V.42bis */
long p4d_queued(const p4d *d);      /* user bytes waiting to be sent */

#endif
