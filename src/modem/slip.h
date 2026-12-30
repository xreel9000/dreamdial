/* SPDX-License-Identifier: MPL-2.0 */
/* Data mode (V.90 and V.34) across a dropout of the line device, without a retrain.
 *
 * The Apple modem now and then stalls: some 9 ms of exact zeros, and then both directions go on with a
 * piece missing. Measured by replaying real calls (2026-12-29): 320 samples lost on the receive side and
 * 321 extra on the transmit side in one call, 1074 / 1065 in another. The signal itself is fine again at
 * once, only the counting is off: our receiver sits at the wrong symbol phase, carrier phase and place in the
 * V.34 superframe, and the client's at the wrong place in the 6-symbol data frame. Until now both
 * stayed lost, and the client retrained some 6 s later.
 *
 * The echo's new delay gives the sum of the two slips (ec.h, re-lock). The receive one is found by trying:
 * the receiver as it was before the dropout runs on with D samples added, over the audio recorded since, and
 * the right D (0 .. one superframe) is the only one that decodes cleanly at once:
 *   1. D modulo n1 samples: symbol phase right again, carrier phase too (to a quarter turn, which V.34's
 *      differential coding does not mind),
 *   2. of those within n2 samples: mapping frame right (no bad frames),
 *   3. of those within a superframe (2240 samples): bit inversions where they are expected.
 * n1 and n2 follow from the symbol rate and carrier: 35 and 140 at 3200 baud / 1829 Hz.
 * Then that receiver catches up with the line and takes over; no byte is lost for V.42 beyond the gap. The
 * transmit slip is the rest. V.90: sending is delayed by 0-5 samples so the client's data frames line up again.
 * V.34: our transmitter skips what the line device added, so the client's symbol clock, carrier and superframe fit.
 * The work is spread, SLIP_WORK samples of trial per line sample. */
#ifndef SV_SLIP_H
#define SV_SLIP_H
#include "modem/ec.h"
#include "modem/phase3.h"
#include "modem/v34rx.h"
#include "modem/v42.h"

#define SLIP_REC   40000        /* 5 s recorded, then it is too late */
#define SLIP_WORK  64           /* 1 s of trials; more would stall a slow PC's audio */
#define SLIP_ZEROS 40           /* a dropout, as EC_RL_ZEROS */
#define SLIP_MAX_ZEROS 400      /* longer ones (2047 zeros seen) do not come back this way */
#define SLIP_TOP   4
#define SLIP_SUPER 2240         /* superframe, 280 ms at every symbol rate */

typedef struct { double err, e2; int d, bad; } slip_cand;   /* score, slicer error, samples added, bad frames */

typedef struct {
    int    st;                  /* 0 idle, 1 zeros under way, 2 echo being measured, 3-5 the steps above, 6 catching up */
    int    zeros;               /* length of the gap */
    p3rx   rx0, rx;             /* before the gap / on trial */
    v34rx  up0, up;
    long   n_rev0, n_s0;
    double tx[EC_HIST + SLIP_REC], hp[SLIP_REC], y[SLIP_REC];     /* sent; received, high-passed; the same without echo */
    int    n, ny;               /* recorded; y ready up to here */
    long   clear0;
    double w[EC_TAPS]; int d0, echo;        /* echo filter and its shift */
    /* the trial under way */
    int    d, pos, end;                    /* pos counts gap + d + recorded samples */
    double e2, ve0; long ne, vn0, bad0;     /* sums over the scored part; ve0, vn0, bad0: where it began */
    slip_cand top[SLIP_TOP]; int ntop;
    int    n1, n2;
    v42    *lapm;               /* catching up: gets the bits */
    long   fed;
    /* result */
    long   fixes, tries;
    int    rx_slip, tx_extra;   /* of the last fix: samples lost in receiving; added in sending (0-2239, mod 2240) */
} slip_t;

/* the data receiver to look after (p4d's or v34p's) */
typedef struct {
    p3rx  *rx;
    v34rx *up;
    v42   *lapm;
    long  *up_fed;              /* bits of up given to lapm */
    int   *mute;                /* 1 = the owner gives lapm none: slip.c does */
} slip_rx;

/* one line sample in data mode, after ec_process and the owner's run function: raw = the line sample, tx = what we sent
 * before the line device. Returns 1 when the receiver was put right just now. */
int  slip_run(slip_t *s, const slip_rx *d, const echo_c *e, double raw);
int  slip_busy(const slip_t *s);         /* a dropout is being worked on */
/* n1 and n2 for a symbol rate and carrier; 0 = none */
int  slip_periods(double S, double fc, int *n1, int *n2);
void slip_tx(slip_t *s, double tx);      /* the sample sent with it, afterwards */
void slip_reset(slip_t *s);              /* not in data mode (the owner clears its mute flag) */

#endif
