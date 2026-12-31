/* SPDX-License-Identifier: MPL-2.0 */
/* V.34 duplex start-up phases 3 and 4 (V.34 11.3.1 / 11.4.1) and data mode, both roles.
 *
 * The answer role is SoftV90 talking to a 33.6k client (V.8 picked V.34, phase 2 ran as the V.34 answer
 * modem). The call role exists to simulate such a client against it; both are the same state machine.
 *
 *  Phase 3, answer (11.3.1.2): 70 ms silence, S 128T, S-bar 16T, PP, TRN (4-point), J until the call
 *    modem's S -> S-bar, silence; receive its PP / TRN (equaliser), then its J.
 *  Phase 3, call (11.3.1.1): silent; receive S / S-bar / PP / TRN / J, then send S, S-bar, PP, TRN, J
 *    until the answer modem's (phase 4) S followed by S-bar.
 *  Phase 4 (11.4.1): answer S 128T, S-bar 16T, TRN; call J', TRN. TRN in the constellation the other
 *    side's J asked for (4 or 16 points), then MP until the peer's MP arrives, MP' until the peer's MP'
 *    (or E), one E (20 ones), B1 (one data frame of scrambled ones in the data-mode modulation), data.
 *
 * Our J always asks for the 4-point constellation (the p3rx slicer is 4-point), and our MP asks the peer
 * for what v34rx decodes: 16-state trellis, no precoding (type 0), Θ = 0, minimum shaping. The peer's
 * MP sets our transmitter (v34tx: any trellis, precoder, non-linear encoder, expanded shaping).
 *
 * Receiver: p3rx (PP alignment, 4-point slicer, descrambled bit stream) with the scrambler of the peer
 * (GPC for a call modem), then v34rx on the equaliser output after E. The echo canceller is the
 * owner's: it may train while v34p.ec_train is set (we send, the peer is silent). */
#ifndef SV_V34P_H
#define SV_V34P_H
#include <stdint.h>
#include "modem/phase3.h"
#include "modem/v34rx.h"
#include "modem/v34tx.h"
#include "modem/v42.h"

enum { V34P_CALL = 0, V34P_ANSWER = 1 };

/* what is on our transmitter */
enum { V34T_SIL = 0, V34T_S, V34T_SBAR, V34T_PP, V34T_TRN, V34T_J, V34T_WAIT,
       V34T_S4, V34T_SBAR4, V34T_JP, V34T_TRN4, V34T_MP, V34T_E, V34T_B1, V34T_DATA, V34T_FAILED };

/* ---------- MP sequences (Tables 20 / 21) ---------- */
typedef struct {
    int type;          /* 18: 0 = no precoding coefficients, 1 = with */
    int c2a, a2c;      /* 20:23, 24:27: maximum rates / 2400 */
    int aux;           /* 28 */
    int trellis;       /* 29:30: 0 = 16, 1 = 32, 2 = 64 states (for the remote transmitter) */
    int nonlin;        /* 31 */
    int shaping;       /* 32: expanded */
    int ack;           /* 33 */
    int rates;         /* 35:48: bit 0 = 2400 ... bit 13 = 33 600 */
    int asym;          /* 50 */
    int h[6];          /* type 1: h1 re, h1 im, h2 re, h2 im, h3 re, h3 im (signed 16 bit, Q14) */
} v34mp_t;
#define V34MP_MAX_BITS 188
int v34mp_pack(const v34mp_t *m, uint8_t *bits);                 /* 88 (type 0) or 188 (type 1) */
int v34mp_parse(const uint8_t *bits, int avail, v34mp_t *m);     /* length if valid, 0 more, -1 bad */

#define V34P_TRN3      2048     /* phase 3 TRN symbols (>= 512; also trains the owner's echo canceller) */
#define V34P_TRN4_MIN  512
#define V34P_J_WAIT    400      /* samples after the peer's J before we go on (<= 500 ms) */
#define V34P_DQ        8192
/* 11.3.2.2.1: no S -> S-bar 600 ms + RTD after our J started -> INFOMARKSa (the session's phase 2 then
 * sends it). The Lenovo answers in 92 ms when it heard our phase 3; when it did not (~1 call in 3,
 * 2026-11-30: it sits silent in its state 40 whatever we send), waiting longer gains nothing. */
#define V34P_SBAR_TMO  4800
/* 11.3.2.1.1: the call modem waits 2800 ms + 2 RTD from the end of INFO1c for J, then for INFOMARKSa or
 * Tone A. Counted from our phase 3 start (~200 ms after INFO1c). */
#define V34P_JWAIT_CALL 20800
#define V34P_SNR_OFFSET 8.5     /* dB: receive SNR -> rate (see mp_build) */
/* 11.6.2: no E within 2500 ms + 2 (initiating) / 3 (responding) round trips after our S -> S-bar: retrain.
 * v34p fails with err 8 and the session retrains (11.5). Counted from the start of the renegotiation. */
#define V34P_RENEG_TMO 24000
/* auto up-shift: data mode this long before measuring (live Lenovo 2026-11-30: data-mode SNR climbed
 * 34 -> 44 dB over the first ~4 s as the decision-directed equaliser converged) */
#define V34P_AUTO_SETTLE 32000
#define V34P_AUTO_AGAIN (600L * 8000)   /* 10 min */
#define V34P_AUTO_WIN  20       /* ... then the lowest of this many 100 ms SNR readings decides */
/* data receiver start: hold this many symbols, fit scale / rotation to the lattice, then decode them
 * (live Lenovo 33 600 at 3429 baud arrived 3 % larger and 1 deg rotated against our power model; at
 * q = 5 the outer points have only +-1 grid unit of margin, so every decision was wrong from the start
 * and the equaliser followed them into garbage; 26 400 / 31 200 fitted at exactly 1.00) */
#define V34P_ACQ       96
#define V34P_LOW_SNR   24.0     /* dB: below this receive SNR at MP, a small data-mode equaliser step (up_start) */

typedef struct {
    int     role;
    double  amp;
    int     sidx_tx, sidx_rx;
    long    rtd;
    long    md_wait;            /* samples: the peer's MD (set by v34p_set_line) */
    long    n;                  /* samples since start */
    int     err;                /* FAILED: 1 no S -> S-bar, 2 no J, 3 no S / S-bar (call), 4 phase 4 timeout,
                                 * 5 bad rates, 6 no data receiver, 7 cleared down (11.7, not an error),
                                 * 8 renegotiation timeout (11.6.2: no E) */
    int     ec_train;           /* the owner's echo canceller may train on this sample */

    /* ---- transmitter ---- */
    qam_tx  tx;
    int     tstate;
    long    tk;                 /* symbols sent in tstate */
    long    tsym;               /* symbols sent */
    long    nsil;               /* initial silence, symbols */
    v34_scr scr;
    int     z;                  /* differential encoder */
    int     c16;                /* our phase 4 TRN / MP / E in 16 points (the peer's J) */
    int     trn3_len, trn4_len;
    int     go;                 /* the receiver says: leave WAIT (J received + V34P_J_WAIT) */
    long    go_at;
    int     jstop;              /* call: S then S-bar received, end J at the pattern boundary */
    int     sbar_seen;          /* answer: the call modem's S -> S-bar seen, J -> silence */
    uint8_t bits[V34MP_MAX_BITS];
    int     nbits, bpos;        /* pattern being sent (J, J', MP, E) */
    v34mp_t mp;                 /* ours */
    int     mp_sent, mpp_sent;
    long    trn4_from;          /* tsym at our phase 4 TRN start */
    v34tx   dtx;
    cplx    dsym[8];
    int     dpos;
    long    dframes;            /* mapping frames sent since B1 */
    double  dscale;             /* 1 / (g sqrt(v34tx_power)): data symbols to unit average power */
    int     rate_tx, rate_rx;

    /* ---- receiver ---- */
    p3rx    rx;
    int     rx_on;
    uint64_t sh;                /* last decoded bits (newest = bit 0) */
    long    nbit;               /* bits decoded */
    int     jrep;               /* J periods in a row */
    int     peer_j;             /* 0 none, 4 or 16: the peer's J (constellation for our phase 4) */
    long    j_at;               /* sample when the peer's J was recognised */
    int     jp;                 /* the call modem's J' seen */
    long    rx_trn_m;           /* p3rx symbol where the peer's phase 4 TRN starts (-1 unknown) */
    int     s_base, rev_base;
    long    j_from;             /* sample: our J started (answer timeout) / ended */
    long    sbar_wait;          /* answer: samples from our J to the call modem's S -> S-bar (diagnostic) */
    v34mp_t peer;
    int     peer_mp, peer_mpp;  /* MP / MP' received */
    int     ones;               /* run of ones after the peer's MP (E) */
    int     peer_e;
    long    e_m;                /* p3rx symbol carrying the last bit of the peer's E */
    v34rx   up;
    int     up_on;
    long    up_m0;
    long    p4_at, e_at, data_at, b1_at;   /* samples */

    /* ---- limits for our MP (owner, before phase 4; x 2400) ---- */
    int     trellis;            /* code asked for in MP: 0 = 16, 1 = 32, 2 = 64 states */
    int     max_rx, max_tx;     /* 0 = by symbol rate only */
    int     c1664;              /* rates above 12 * 2400 allowed (INFO0 bit 25 of both) */
    double  snr_rx;             /* receive SNR when our MP was built */

    /* ---- rate renegotiation (11.6) / cleardown (11.7), from data mode ---- */
    int     reneg;              /* 0 none, 1 we initiated, 2 the peer did (its S seen first) */
    int     reneg_go;           /* tx: leave data for S at the next mapping frame */
    int     reneg_rx;           /* rx: left data mode on the peer's S, waiting for its S-bar / TRN / MP / E */
    int     renegs;             /* completed renegotiations (both directions in data mode again) */
    int     s_base_d;           /* rx.n_s when the data receiver started (a new S = the peer renegotiates) */
    int     rev_base_d;
    double  snr_data;           /* data-mode receive SNR when the renegotiation began (our MP uses it) */
    double  mse_avg;            /* data mode: decision MSE smoothed over ~0.5 s (0 = no reading yet) */
    long    mse_next;
    int     snr_set;            /* snr_data already chosen for this renegotiation (auto up-shift) */
    int     clear_req;          /* we initiate a cleardown (MP with zero rates) */
    int     clear;              /* a cleardown is under way (either side asked for zero rates) */
    int     clear_end;          /* MP' sent after the condition to end it was met */
    long    reneg_at;           /* sample: the renegotiation began (0 = none; timeout 11.6.2) */
    /* automatic rate fix: once in data mode, if the data-mode SNR supports a higher receive rate than
     * the phase 4 estimate gave - or a lower one while frames arrive bad - renegotiate (at most
     * auto_max times per call) */
    int     auto_up, auto_max, auto_done;
    long    auto_at;            /* when the last one began: V34P_AUTO_AGAIN later it no longer counts */
    double  auto_min;           /* lowest SNR seen in the current window */
    long    auto_next, auto_win;
    long    auto_bad;           /* the data receiver's bad frames at the start of the window */

    /* ---- tests / diagnostics ---- */
    double  test_dgain;         /* > 0: data-mode symbols scaled by this (a peer with another power model) */
    int     force_rx;           /* > 0: our MP asks for exactly this receive rate (x 2400; replays) */
    int     want16;             /* our J asks for the 16-point phase 4 (the receiver cannot decode it: tests) */
    int     md_tx;              /* we send MD for this many symbols in phase 3 (simulated client) */
    int     test_sym;           /* our MP says no asymmetric rates (bit 50 = 0) */
    int     test_clear4;        /* our phase 4 MP asks for zero rates (a caller giving up there) */
    v34mp_t test_mp;            /* type / trellis / nonlin / shaping / h our MP asks for when test_mp_on
                                 * (we cannot decode them: checks the peer's transmitter follows) */
    int     test_mp_on;
    cplx   *slog;               /* optional log of transmitted symbols (unit scale) and the tstate of each */
    uint8_t *slog_st;
    long    slog_n, slog_cap;

    /* ---- data ---- */
    int     ec;                 /* V.42 between the bit streams and read / write */
    v42     lapm;
    long    up_fed, up_read;
    int     up_mute;            /* no bits to V.42 for now: slip.c is handing over the right ones */
    long    v42_n0;             /* samples to add to n for V.42's clock (a link carried over a retrain) */
    cplx    acq[V34P_ACQ];      /* first data symbols, held for the scale / rotation fit */
    int     acq_n, acq_on;
    double  acq_scale, acq_rot, acq_mse;   /* last fit: scale applied to g, rotation (deg), lattice MSE */
    uint8_t txq[V34P_DQ];
    long    txq_head, txq_tail;
    int     ch_bits, ch_pos;
    long    bytes_sent;
} v34p;

/* S / fc per direction from INFO1a / INFO1c (the owner works them out). rtd in samples. */
void v34p_init(v34p *p, int role, int sidx_tx, double fc_tx, int sidx_rx, double fc_rx, double amp, long rtd);
/* frees the optional logs (slog and its receiver's p3rx logs); call before re-initialising or freeing */
void v34p_free_logs(v34p *p);
/* what phase 2 settled about the line, before the first v34p_run: the pre-emphasis index the peer asked
 * of our transmitter (INFO1c / INFO1a bits 26:29) and the length of its MD (35 ms units) */
void v34p_set_line(v34p *p, int preemph_tx, int peer_md_len);
/* rx: line sample after the echo canceller; tx: our sample */
void v34p_run(v34p *p, const double *rx, double *tx, int n);
void v34p_enable_v42(v34p *p, int comp);
int  v34p_write(v34p *p, const uint8_t *buf, int n);
int  v34p_read(v34p *p, uint8_t *buf, int max);
long v34p_queued(const v34p *p);
int  v34p_failed(const v34p *p);
void v34p_skip_tx(v34p *p, int n);   /* data mode: n samples of our signal never go out (slip.h) */
int  v34p_data(const v34p *p);       /* both directions in data mode */
/* data mode only: start a rate renegotiation (11.6.1.1) / a cleardown (11.7.1); 1 if started */
int  v34p_reneg(v34p *p);
int  v34p_cleardown(v34p *p);

#endif
