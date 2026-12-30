/* SPDX-License-Identifier: MPL-2.0 */
/* V.42 error correction (LAPM) between the data pump's bit streams and the user's byte streams.
 *
 * Sits where the V.14 async framing used to be: v42_tx_bit() feeds the downstream encoder one bit at
 * a time, v42_rx_bit() takes the descrambled upstream bits; v42_write() / v42_read() are the user
 * (pppd) side and stay byte streams.
 *
 * Phases (V.42 clause 7):
 *   DETECT   answerer: send marks, look for the ODP (DC1 even / DC1 odd parity, async) in the upstream
 *            characters; on 4 alternating DC1s send the ADP ("E", "C") until flags arrive. No ODP and
 *            no LAPM frame within T400 of the first upstream bit, or PPP already -> ASYNC. An ODP or a
 *            XID / SABME that comes later still starts LAPM as long as we have sent no user data. Originator (used by the tests): send the ODP, wait for
 *            two ADPs.
 *   ESTAB    LAPM protocol establishment: XID exchange (parameter negotiation, 12.2), SABME / UA.
 *   DATA     error-corrected connection: I frames (modulo 128), RR / RNR / REJ, T401 recovery.
 *   ASYNC    fallback: plain V.14-style async characters both ways (what SoftV90 did before V.42).
 *   DOWN     released (DISC, N400 failures); user data is dropped.
 *
 * Supported: 16-bit FCS, REJ recovery, XID negotiation of N401 and k (each direction). Declined in
 * XID: SREJ, 32-bit FCS, TEST, V.42bis (for now). Timers run on the time given to v42_set_time(). */
#ifndef SV_V42_H
#define SV_V42_H
#include <stdint.h>
#include "modem/v42bis.h"

#define V42_MAX_N401 512         /* largest information field we accept / send */
#define V42_MAX_K    32          /* largest window we accept / use (retransmit store slots) */
#define V42_RING     65536       /* user byte rings (power of two) */
#define V42_MAX_N7   64          /* longest V.42bis string we accept (decode buffer: N401 x N7) */

enum { V42_DETECT, V42_ESTAB, V42_DATA, V42_ASYNC, V42_DOWN };

typedef struct {
    uint8_t b[V42_MAX_N401 + 8];
    int     len;
} v42_frame;

typedef struct {
    /* configuration */
    int     originator;          /* 1 = calling DCE (ODP sender, XID / SABME initiator) */
    int     monitor;             /* replays: take the peer's I frames without checking its N(R), which
                                  * acknowledges frames of the live call, not of the replay */
    double  t400, t401;          /* seconds */
    int     n400;
    int     want_n401, want_k;   /* originator: values requested in XID (both directions) */
    /* clock */
    double  now, t_start, t_hdlc;    /* t_hdlc: when HDLC started (detection result) */
    int     started;
    /* phase */
    int     phase, released_why;
    /* async characters in the bit streams (detection phase, ASYNC fallback) */
    int     ach_state, ach_bits, ach_val;
    int     odp_seen, odp_last;  /* answerer: alternating DC1s in a row; parity of the last one */
    int     odp_other;           /* answerer: other characters in a row after the ODP */
    uint64_t rxsh;               /* answerer: the last 64 upstream bits */
    int     odp_run;             /* bits in a row that repeat after 20: DC1s back to back, no marks between */
    int     ppp_seen;            /* the client's characters are PPP already (7E FF 7D 23 / 7E FF 03) */
    uint32_t chsh;               /* the last 4 characters */
    int     adp_seen, adp_prev;  /* originator: E/C characters in order */
    long    ach_total;
    uint8_t pre[4096];           /* upstream async characters received during DETECT (kept for ASYNC) */
    int     npre;
    /* transmit side of the bit stream */
    int     tx_mode;             /* 0 marks, 1 async pattern (ODP / ADP), 2 HDLC, 3 async user data */
    int     pat[64], npat, ppat; /* current async pattern, bits */
    int     pat_reps;            /* ODP / ADP repetitions sent */
    int     tx_ch, tx_chpos;     /* ASYNC: current 10-bit character */
    v42_frame txf;               /* HDLC frame being sent (incl. FCS) */
    int     tx_bit, tx_ones;     /* next bit index in txf, consecutive ones (stuffing) */
    int     tx_flag;             /* bits of the current flag still to send (0 = none) */
    int     in_frame;            /* sending txf */
    int     flags_sent;          /* flags since HDLC transmission started */
    /* HDLC receiver */
    int     rx_ones, rx_nbits, rx_flags_run, rx_too_long;
    uint8_t rx_buf[V42_MAX_N401 + 16];
    /* negotiated parameters (tx = frames we send, rx = frames we receive) */
    int     n401_tx, n401_rx, k_tx, k_rx;
    /* establishment */
    int     xid_done, xid_rc, sabme_rc;
    int     pend_xid_resp, pend_ua, pend_dm, pend_ua_f, pend_dm_f;
    int     pend_xid_cmd, pend_sabme, pend_disc;
    uint8_t xid_resp[64]; int xid_resp_len;
    /* LAPM state variables (modulo 128) */
    int     vs, va, vr, vh;      /* vh = next new N(S) (frames vs..vh-1 are being retransmitted) */
    v42_frame store[V42_MAX_K];  /* sent, unacknowledged I-frame information fields, slot N(S) % K */
    int     t401_on;
    double  t401_at;
    int     rc, timer_recovery, peer_busy, own_busy, rej_sent;
    int     pend_s, pend_s_pf, pend_s_cmd;    /* supervisory frame to send: 0 none, 1 RR, 5 RNR, 9 REJ */
    int     ack_pending;
    int     poll_out;            /* we sent a command with P = 1 and wait for F = 1 */
    /* user byte rings */
    uint8_t txr[V42_RING], rxr[V42_RING];
    long    txr_head, txr_tail, rxr_head, rxr_tail;
    /* V.42bis (negotiated in XID; tx = we encode, rx = we decode) */
    int     comp_want, comp_max_n2, comp_max_n7;
    int     comp_tx, comp_rx, comp_n2, comp_n7;
    v42bis_enc enc;
    v42bis_dec dec;
    uint8_t cbuf[V42_MAX_N401 + 640]; int cbuf_len;     /* encoded octets waiting for an I frame */
    uint8_t dbuf[V42_MAX_N401 * V42_MAX_N7 + 256];      /* decoded I-frame contents */
    long    coded_out, coded_in;
    /* statistics */
    long    bits_rx, bits_tx, frames_ok, frames_bad, frames_aborted, i_rx, i_tx, i_retx,
            rej_rx, rej_tx, rnr_rx, t401_exp, seq_err, bytes_in, bytes_out, bad_nr, frames_tx;
    uint8_t last_tx[16]; int last_tx_len;    /* start of the last frame sent (diagnostics) */
    double  t_last_tx;
} v42;

void v42_init(v42 *v, int originator);
/* offer / accept V.42bis (before the XID exchange); max_n2 / max_n7 bound P1 / P2 */
void v42_set_comp(v42 *v, int want, int max_n2, int max_n7);
void v42_set_time(v42 *v, double t);          /* seconds, monotonic; also runs the timers */
int  v42_tx_bit(v42 *v);
void v42_rx_bit(v42 *v, int bit);
int  v42_write(v42 *v, const uint8_t *buf, int n);   /* user -> line; returns accepted */
int  v42_read(v42 *v, uint8_t *buf, int max);        /* line -> user */
long v42_queued(const v42 *v);                       /* user bytes not yet sent */
void v42_disconnect(v42 *v);                         /* send DISC (orderly release) */
/* out: [phase, n401_tx, n401_rx, k_tx, k_rx, frames_ok, frames_bad, i_tx, i_rx, i_retx, rej_tx,
 *       rej_rx, t401_exp, seq_err, bytes_in, bytes_out, rnr_rx, bad_nr, aborted, released_why,
 *       odp (answerer: ODP recognised), adp_reps (ADP patterns sent), detect_ms, frames_tx,
 *       comp_tx, comp_rx, N2, N7, coded_out, coded_in, encoder compressed, encoder flushes] (32) */
void v42_info(const v42 *v, long *out);

#endif
