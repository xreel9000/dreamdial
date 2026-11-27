/* Phase 2 start-up, first part: INFO0 exchange and Tone A/B ranging (round-trip delay).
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
 * 11.2.2.x.1 (repeat INFO0 with ack bit 28) and the 2000 ms reversal timeouts.
 * Stops (status P2_RANGED) where line probing L1/L2 would begin. Not yet: L1/L2, INFO1.
 *
 * Time base: one sample counter for rx and tx ("line terminals" = this object's I/O). */
#ifndef SV_PHASE2_H
#define SV_PHASE2_H
#include <stdint.h>
#include "modem/info.h"
#include "modem/tones.h"

enum { P2_CALL = 0, P2_ANSWER = 1 };
enum { P2_RUNNING = 0, P2_RANGED = 1, P2_FAILED = 2 };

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
#define P2_FAIL_TMO   80000  /* 10 s overall guard */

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
} phase2;

/* info0: our INFO0 capabilities (ack bit is managed internally). For role CALL with v90, d0 gives
 * the INFO0d extra fields (may be NULL for defaults). amp: nominal transmit amplitude (int16 units). */
void phase2_init(phase2 *p, int role, int v90, const info0_t *info0, const info0d_t *d0, double amp);
void phase2_run(phase2 *p, const double *rx, double *tx, int n);

#endif
