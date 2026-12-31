/* SPDX-License-Identifier: MPL-2.0 */
/* Line echo canceller for the digital modem: removes the echo of our own PCM transmission from the
 * received line signal, so the upstream QAM receiver can decode CP while we send TRN2d / MP / data.
 *
 * Measured on the real call (recordings/9): with the Apple USB modem the echo arrives with a bulk delay
 * equal to the USB round trip (607 samples, = the phase 2 RTD on this setup), ~14-20 dB under the
 * Dreamcast's signal in band; it is linear and stable, and a 96-tap filter trained on Jd removes
 * ~24 dB (CP decision SNR 15 -> 34 dB).
 *
 * Use: train = 1 while the peer is silent and we send something spectrally rich (Jd). The first
 * EC_XC_LEN training samples estimate the bulk delay by cross-correlation; the rest accumulate the tx
 * autocorrelation and the rx / tx cross-correlation, and the taps are the least-squares (Toeplitz)
 * solution, re-solved every EC_SOLVE_EVERY samples and when training ends. (NLMS does not work here:
 * mains hum and noise of the line interface are stronger than the echo, so its misadjustment swamps
 * it; the long-window least-squares average removes them.) Outside training the filter only subtracts,
 * unless tracking is on:
 *
 * Tracking (ec_track_t): the echo changes a little during a long call (2026-12-28, Apple modem: ~11 % of
 * the main tap in an hour, upstream SNR 39.2 -> 37.9 dB). In data mode the EC_TRK taps around the
 * strongest one get a small correction c, the least-squares fit of what the trained filter leaves
 * against our own signal, over minutes (EC_TRK_MEM). The peer's signal is ~16 dB above the echo, so c is
 * weighed against a prior of "no change" (EC_TRK_PRIOR): it stays ~0 until there is evidence. w itself
 * never changes, c is always fitted against w's residual (no feedback), loud blocks don't count, and
 * c is dropped when it makes the residual worse.
 *
 * Re-lock (relock_on): after a run of exact zeros (the Apple modem's dropouts) the line can come back a few
 * samples early or late: +-1 and +-9 measured on 5 real dropouts. The filter still fits, only its delay is
 * wrong, so the next EC_RL_LEN samples (up to 3 x that) are correlated with the predicted echo at every
 * shift within +-EC_RL_MAX and d0 moves to a clear winner. No clear winner: nothing changes. What the
 * dropout did to the peer's signal is another matter: slip.h. */
#ifndef SV_EC_H
#define SV_EC_H

#define EC_TAPS 128
#define EC_PRE 32                 /* taps before the correlation peak */
#define EC_MAX_DELAY 2048          /* the USB round trip of the Apple modem varies per call: 575 .. 1374 seen */
#define EC_XC_LEN 2000            /* training samples used for the delay estimate */
#define EC_HIST 4096              /* power of two, > EC_MAX_DELAY + EC_TAPS */
#define EC_SOLVE_EVERY 4000
#define EC_TRK 9                  /* tracked taps, centred on the strongest */
#define EC_TRK_BLOCK 800          /* 100 ms: accepted or thrown away as a whole */
#define EC_TRK_SOLVE 50           /* blocks between updates of c */
#define EC_TRK_MEM 2000.0         /* memory, blocks (200 s) */
#define EC_TRK_PRIOR 0.05         /* expected change of one tap / the strongest tap ... */
#define EC_TRK_RAMP 6000.0        /* ... after this many blocks (10 min), less before: the echo was only just measured */
#define EC_RL_MAX 64              /* largest shift looked for after a dropout, samples */
#define EC_RL_ZEROS 40            /* zeros in a row that make a dropout */
#define EC_RL_WAIT 400            /* let the high-pass and the line settle */
#define EC_RL_LEN 8000            /* samples correlated, at least */

typedef struct {
    int    on;                    /* owner: data mode, fit on this sample */
    int    first;                 /* index in w of c[0]; -1 = not placed yet */
    double c[EC_TRK];             /* added to w[first ..] */
    double r[EC_TRK], p[EC_TRK], nn;     /* tx autocorrelation, residual / tx cross-correlation, samples (faded) */
    double br[EC_TRK], bp[EC_TRK], be;   /* the same for the block under way; residual energy */
    double bg, bv;                /* energy c removed in this block, and its variance */
    int    bn;
    double lvl;                   /* usual residual energy of a block */
    double gain, var;             /* bg, bv, faded over EC_TRK_SOLVE * 6 blocks */
    int    loud;                  /* blocks thrown away in a row */
    long   blocks, dropped, solves, resets;
} ec_track_t;

typedef struct {
    double tx[EC_HIST];           /* our transmitted samples */
    long   n;                     /* samples processed */
    double w[EC_TAPS];
    int    d0;                    /* delay of tap 0; -1 = not estimated yet */
    double xc[EC_MAX_DELAY];
    long   xc_n, trained;         /* correlation samples / least-squares samples so far */
    double r[EC_TAPS], p[EC_TAPS];   /* tx autocorrelation, rx / tx cross-correlation */
    int    dirty, was_train;
    double erle_in, erle_out;     /* smoothed power before / after cancellation (training only) */
    ec_track_t trk;
    int    relock_on;             /* owner: look for a new delay after a dropout */
    int    zrun, rl_n;            /* zeros in a row; samples into a re-lock, 0 = none under way */
    double rl_z[256];             /* predicted echo, EC_RL_MAX samples early (ring) */
    double rl_c[2 * EC_RL_MAX + 1], rl_e, rl_p;   /* correlation per shift; energy of the prediction, of rx */
    long   relocks, rl_tries;     /* delay moved / dropouts measured */
    int    rl_shift;              /* the last move, samples */
    long   rl_clear;              /* times the delay was found, moved (rl_shift) or not (0) */
    double hb[3], ha[2], hx[2], hy[2];   /* rx high-pass (DC + mains hum of the line interface) */
} echo_c;

void   ec_init(echo_c *e);
/* rx = line sample, returns high-passed (300 Hz) rx minus the echo estimate. Call ec_tx() with the sample we transmit at
 * the same instant afterwards. train = adapt on this sample (peer silent). */
double ec_process(echo_c *e, double rx, int train);
void   ec_tx(echo_c *e, double tx);
double ec_erle_db(const echo_c *e);

#endif
