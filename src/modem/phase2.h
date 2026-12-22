/* SPDX-License-Identifier: MPL-2.0 */
/* Phase 2 start-up: INFO0 exchange, Tone A/B ranging (round-trip delay), line probing L1/L2 in both
 * directions and the INFO1 exchange.
 *
 * Roles follow V.34 11.2 naming:
 *   P2_CALL   = V.34 call modem, and also the V.90 DIGITAL modem (V.90 9.2.1): sends INFO0c / INFO0d
 *               on the 1200 Hz carrier and Tone B. Note: in V.90 the server takes this role even
 *               though it answered the call.
 *   P2_ANSWER = V.34 answer modem, and also the V.90 ANALOGUE modem (V.90 9.2.2): sends INFO0a on
 *               2400 Hz + 1800 Hz guard tone, and Tone A.
 * `v90` selects INFO0d (62 bits) instead of INFO0c (49 bits) for the call role; INFO0a is the same
 * 49-bit frame in both Recommendations.
 *
 * Implemented: 11.2.1.1.1-4 / 11.2.1.2.1-5 (and V.90 9.2.x.1.1-4) incl. the INFO0 recovery of
 * 11.2.2.x.1 (repeat INFO0 with ack bit 28) and the 2000 ms reversal timeouts; then V.90 9.2.1.1.5-8
 * (digital) / 9.2.2.1.5-9 (analogue), same flow as V.34 11.2.1.1.5-8 / 11.2.1.2.5-9: receive L1/L2,
 * Tone B / Tone A handshake, send L1/L2, INFO1d (or INFO1c) -> INFO1a.
 * Status: P2_RUNNING -> P2_RANGED (RTD known, probing under way) -> P2_DONE (INFO1a exchanged).
 * Recovery after ranging is minimal: timeouts resend INFO1 or fail; the session then retrains
 * (phase2_retrain, V.90 9.5.1: silence, Tone B, ranging again from 9.2.1.1.3; INFO0 is not repeated).
 *
 * Time base: one sample counter for rx and tx ("line terminals" = this object's I/O). */
#ifndef SV_PHASE2_H
#define SV_PHASE2_H
#include <stdint.h>
#include "modem/info.h"
#include "modem/tones.h"
#include "modem/probe.h"

enum { P2_CALL = 0, P2_ANSWER = 1 };
enum { P2_RUNNING = 0, P2_RANGED = 1, P2_FAILED = 2, P2_DONE = 3 };

#define P2_TURN       320    /* 40 ms reversal turnaround */
#define P2_TAIL       80     /* 10 ms of tone after a reversal */
#define P2_MIN_A      400    /* Tone A >= 50 ms before its first reversal */
#define P2_REV_TMO    16000  /* 2000 ms */
#define P2_GUARD_AFTER_INFO 240  /* ignore reversals within 30 ms after an INFO frame (DPSK tail) */
#define P2_STEADY     320    /* tone counts as "detected" after 40 ms without reversals */
#define P2_VERIFY     280    /* 35 ms: no further flip may follow a reversal (INFO fill = 1111) */
#define P2_VERIFY_L1  64     /* 8 ms: the answer side's 2nd reversal is followed by only 10 ms of
                                 * Tone A, then L1 (11.2.1.2.5; seen with a Dreamcast) */
#define P2_CHECK_FROM 100    /* start of the DPSK check after a candidate reversal */
#define P2_PRE_REV    320    /* a reversal counts only after >= 40 ms of steady tone */
#define P2_STEADY_NOINFO 480 /* 60 ms: tone detected while INFO0 not yet received (recovery) */
#define P2_FAIL_TMO   120000 /* 15 s overall guard */
#define P2_PRE_REV_SHORT 120 /* Tone A after probing lasts only 50 ms before its reversal */
#define P2_SD_N       160    /* sliding DFT for tone presence: orthogonal to the L1/L2 comb */
#define P2_SD_AMP     300.0  /* tone amplitude threshold (int16 units) */
#define P2_SD_HOLD    160    /* tone counts as present after 20 ms above threshold */
#define P2_MARKS_TMO  32000  /* INFOMARKS recovery: give up (-> retrain) after 4 s + 2 RTD */
#define P2_L2_FRAMES  16     /* receive 320 ms of L2 (<= 500 ms allowed), then answer */
#define P2_PROBE_TMO  8000   /* 1 s without L1 after ranging: go on without a measurement */
#define P2_TONEA_PRE  400    /* analogue: Tone A 50 ms before its reversal (9.2.2.1.6) */
#define P2_INFO1_TRIES 3
#define P2_RT_SIL     560    /* 9.5.1: 70 ms of silence before Tone B in a retrain */
#define P2_RT_STUCK   24000  /* retrain: 3 s of Tone B without the Tone A reversal -> fall back (see phase2.c) */
#define P2_UINFO_DEFAULT 100 /* analogue role (simulation): Ucode for the 2-point train */

/* presence of one tone via a 160-sample sliding DFT */
typedef struct {
    double w, cr[P2_SD_N], ci[P2_SD_N], sr, si;
    int    pos, run;
    long   n, since;          /* since: n when it became present (-1 absent) */
    long   on_from, on_to;    /* latest presence run, kept after it ends (a reversal inside the
                               * window dips the bin, so detection must not need it "now") */
} p2_sd;

typedef struct {
    int     role, v90, status, state;
    long    n;                 /* sample counter */
    long    t_state;           /* n at state entry */
    double  amp;

    /* what we send */
    uint8_t my_bits[INFO_MAX_BITS];
    int     my_n;              /* frame length */
    int     sent_frames;
    int     burst_frames;      /* frames in the current INFO burst */
    int     repeat_info;       /* recovery: keep sending INFO0 */
    info_tx itx;
    int     itx_active, itx_pos;
    tone_tx tone;
    long    tone_on_at;        /* n when the current tone burst started */
    long    rev_tx_at;         /* scheduled tx reversal (-1 none) */
    long    stop_at;           /* tone off at this n (-1 none) */

    /* what we hear */
    info_rx irx;
    tone_rx trx;
    int     peer_frames;       /* INFO0 frames received */
    int     peer_ack;          /* bit 28 of the latest peer INFO0 */
    long    peer_frame_at;     /* n of the latest frame */
    uint8_t peer_bits[INFO_MAX_BITS];
    int     peer_n;
    int     seen_frames;       /* irx.frames already processed */
    int     seen_revs;         /* trx.nrev already processed */
    long    present_since;     /* n when the received tone became present (-1 absent) */
    int     absent_run;        /* consecutive samples without the tone */
    long    prev_rv;           /* time of the previous received reversal */
    long    pend_rv;           /* reversal awaiting confirmation (-1 none) */
    int     pend_bad;          /* DPSK-like samples seen since pend_rv */
    long    unst_start, unst_end, unst_prev_end; /* DPSK-like (unsteady) episodes */

    /* ranging */
    long    my_rev_at;         /* n of our measuring reversal at the line */
    long    first_rev_rx;      /* call: first Tone A reversal (timeout reference) */
    long    rtd;               /* round-trip delay estimate, samples (-1 unknown) */
    int     recoveries;        /* times a recovery path was taken (diagnostic) */

    /* line probing and INFO1 */
    p2_sd   sd;                /* peer tone (Tone A at the call side, Tone B at the answer side) */
    probe_rx prx;
    probe_tx ptx;
    int     ptx_on;
    long    l1_from;           /* n where our L1 starts */
    long    probe_rx_from;     /* n where probe reception started */
    probe_result probe;        /* our measurement of the peer's L1/L2 */
    int     info1_cap[6];      /* INFO1d: cap on the projected rate per symbol rate (x 2400, 0 = none) */
    int     info1_pwr_red;     /* INFO1d: minimum power reduction asked of the client's transmitter (dB, 0-7) */
    int     info1_add_pwr_red; /* INFO1d bits 15:17: extra power reduction we tolerate from the client (dB, 0-7);
                                * V.90 Table 10 Note 2: lets the analogue modem lower its power for a faster downstream */
    int     info1_carrier[6];  /* INFO1d experiment: 0 = probe picks the carrier, 1 = low, 2 = high (if the client has it) */
    int     info1_mode;        /* currently sending an INFO1 frame (no INFO0 repack) */
    int     info1_tries;
    uint8_t info1_bits[INFO_MAX_BITS];  /* INFO1 we sent last */
    int     info1_n;
    uint8_t peer1_bits[INFO_MAX_BITS];  /* INFO1 received (c/d at the answer side, a at the call side) */
    int     peer1_n, peer1_frames;
    int     uinfo;             /* answer role, V.90: UINFO to request */
    int     v34_info1a;        /* answer role, V.90: 1 = choose V.34 in INFO1a (bits 37:39 = 0-5, 9.2.2.1.9);
                                * 2 = test only, bits 37:39 = 7 (invalid) */
    int     retrains;          /* phase2_retrain calls (diagnostic) */
    int     rt_mode;           /* in a retrain: no reversal yet (fallbacks armed) */
    int     rt_fallbacks;      /* times a retrain fell back (INFO0d / Tone B restart) */
    /* V.34 INFOMARKS recovery (11.3.2.2.1 answer / 11.3.2.1.1 call): phase 3 lost, INFO1 again */
    int     marks_mode;        /* answer: sending INFOMARKSa (DPSK ones) */
    int     marks;             /* phase2_infomarks calls (diagnostic) */
    long    marks_from;        /* n of the last phase2_infomarks (0 before) */
    int     marks_toneb;       /* answer: the call modem answered INFOMARKSa with Tone B (retrain) */
    p2_sd   m1, m2;            /* call: INFOMARKSa = DPSK ones = 2100 + 2700 Hz, no 2400 */
} phase2;

/* info0: our INFO0 capabilities (ack bit is managed internally). For role CALL with v90, d0 gives
 * the INFO0d extra fields (may be NULL for defaults). amp: nominal transmit amplitude (int16 units). */
void phase2_init(phase2 *p, int role, int v90, const info0_t *info0, const info0d_t *d0, double amp);
void phase2_run(phase2 *p, const double *rx, double *tx, int n);
/* Retrain (V.90 9.5.1.1 / 9.5.1.2, call / digital role): 70 ms of silence, then Tone B, wait for
 * Tone A and its reversal, and continue from 9.2.1.1.3 (ranging, L1/L2, INFO1). The peer's INFO0, our
 * INFO0 and the INFO1d settings of the first training are kept; the sample counter starts again. */
void phase2_retrain(phase2 *p);
/* V.34 phase 3 recovery after a V.34 phase 2 that ended P2_DONE. Answer role (11.3.2.2.1): 70 ms of
 * silence, then INFOMARKSa until the call modem's INFO1c (-> INFO1a again, P2_DONE) or Tone B / a
 * timeout (P2_FAILED; marks_toneb tells which). Call role (11.3.2.1.1): silent, wait for INFOMARKSa,
 * then INFO1c again and wait for INFO1a (P2_DONE) - Tone A or a timeout give P2_FAILED. */
void phase2_infomarks(phase2 *p);

#endif
