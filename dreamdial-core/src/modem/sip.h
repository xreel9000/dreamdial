/* SPDX-License-Identifier: MPL-2.0 */
/* sip.h - the phone adapter (ATA) as the line: a minimal SIP server and one
 * RTP G.711 µ-law stream, a port of src/hw/sipline.py.
 *
 * Standard parts only, so any SIP ATA works: SIP over UDP (RFC 3261, the
 * subset one call needs: REGISTER, OPTIONS, INVITE / re-INVITE, ACK, CANCEL,
 * BYE, plus our own BYE), SDP offer/answer with PCMU (payload 0) only, RTP
 * (RFC 3550). µ-law bytes in and out, no audio processing.
 *
 * Single-threaded and non-blocking: the call's thread puts the two sockets in
 * its poll (sip_poll_fill / sip_poll_done) and reads / writes audio between.
 * The ATA's 8 kHz clock is the master: rtp_read hands out what it sent (lost
 * packets are filled with silence so the timeline stays locked), rtp_write
 * sends whole 20 ms packets.
 *
 * Everything that arrives is untrusted: parsed through bounded copies, every
 * field length-checked; sip_input / rtp_input are fuzzed. */
#ifndef DPC_SIP_H
#define DPC_SIP_H

#include <stddef.h>
#include <stdint.h>

#include "../platform/plat.h"

#define SIP_PCMU 0
#define SIP_CN 13
#define SIP_SILENCE 0xFF            /* µ-law code for 0 */
#define SIP_MAX_MSG 4096            /* bigger SIP messages are dropped */
#define RTP_RING 32000              /* 4 s of received audio */
#define RTP_SPP 160                 /* samples per packet sent (20 ms) */

typedef struct {
    plat_sock sock;
    plat_sock ctl;                  /* RTCP: the adapter's own reports about our audio, port + 1 */
    uint32_t remote_ip;             /* where we send (the SDP offer's media address) */
    uint16_t remote_port;
    /* received audio, waiting for rtp_read */
    uint8_t rx[RTP_RING];
    size_t rx_head, rx_len;
    uint8_t tx[RTP_SPP];
    size_t tx_len;
    uint16_t seq;
    uint32_t ts, ssrc;
    int first_tx;
    /* receive statistics */
    int have_last;
    uint16_t last_seq;
    uint32_t last_ts, last_ssrc;
    size_t last_plen;               /* the timeline: the next packet should start at last_ts + last_plen */
    double transit, jitter, max_jitter;   /* RFC 3550 interarrival jitter, samples */
    uint64_t last_arrival_ms, first_arrival_ms;
    unsigned long pkts, lost, late, bad, cn, other_pt, odd_size, overflow, tx_pkts, tx_err;
    unsigned long gaps;             /* arrival gaps over 40 ms */
    unsigned gap_max_ms;
    unsigned long appended, dropped;   /* samples queued / flushed */
    unsigned long concealed;        /* samples of silence put in for missing audio (gaps up to 200 ms) */
    unsigned long skipped;          /* samples missing beyond that (the timeline jumped) */
    unsigned long discarded;        /* samples in late / duplicate packets, dropped */
    unsigned long ts_jumps;         /* timestamp gaps or overlaps between packets that follow each other */
    unsigned long reports;          /* RTCP reports about our audio */
    long peer_lost;                 /* our packets that never reached the adapter, as it counts them */
    unsigned long restarts;         /* a new stream (SSRC changed, or the timestamp jumped over 2 s) */
} rtp_t;

/* Feed one received UDP packet (now = plat_now_ms()). */
void rtp_input(rtp_t *r, const uint8_t *pkt, size_t n, uint64_t now_ms);
void rtcp_input(rtp_t *r, const uint8_t *pkt, size_t n);   /* logs when the adapter misses packets */
size_t rtp_backlog(const rtp_t *r);
/* n µ-law bytes if that many are waiting (returns n), else 0 and nothing taken */
size_t rtp_read(rtp_t *r, uint8_t *out, size_t n);
size_t rtp_flush(rtp_t *r);         /* drop what is waiting; returns how many */
void rtp_write(rtp_t *r, const uint8_t *data, size_t n);
/* one-line summary for the call log */
void rtp_report(const rtp_t *r, char *out, size_t outlen);

typedef enum {
    SIP_IDLE,                       /* no call */
    SIP_ANSWERED,                   /* 200 OK sent, waiting for the ACK (audio already flows) */
    SIP_UP,                         /* ACK came */
} sip_state_t;

typedef struct {
    plat_sock sock;
    uint16_t port, rtp_port;
    uint32_t me_ip;                 /* 0 = this PC's address towards the ATA */
    unsigned sdp_ver;

    sip_state_t state;
    rtp_t rtp;
    char call_id[256];
    char tag[16];
    char number[64];                /* the number the Dreamcast dialled */
    uint32_t ata_ip;                /* where the INVITE came from */
    uint16_t ata_port;
    char invite[SIP_MAX_MSG + 1];   /* the INVITE, kept for CANCEL's 487 and our BYE */
    size_t invite_len;
    unsigned cseq;
    /* 200 OK retransmission until the ACK (RFC 3261 13.3.1.4) */
    char ok[SIP_MAX_MSG + 1];
    size_t ok_len;
    uint64_t ok_t0, ok_due;
    unsigned ok_iv;

    /* events for the owner, cleared by it */
    int ev_call;                    /* a call was answered (number, rtp ready) */
    int ev_end;                     /* the call ended: ended_why */
    char ended_why[64];             /* "caller hung up", "caller cancelled", "no ACK from the ATA", "we hung up" */
} sip_t;

/* Listen on port (SIP) and use rtp_port for media. 0 = ok, -1 = a port is busy. */
int sip_open(sip_t *s, uint16_t port, uint16_t rtp_port, uint32_t me_ip);
void sip_close(sip_t *s);           /* hangs up a call first */

/* Poll helpers: adds the SIP and (during a call) RTP sockets; lowers
 * *timeout_ms for the 200 OK retransmit timer. */
size_t sip_poll_fill(sip_t *s, plat_pollent *e, size_t max, int *timeout_ms);
void sip_poll_done(sip_t *s, const plat_pollent *e, size_t n, uint64_t now_ms);

/* One SIP message from ip:port (what sip_poll_done does per packet). */
void sip_input(sip_t *s, const uint8_t *msg, size_t n, uint32_t ip, uint16_t port, uint64_t now_ms);
void sip_tick(sip_t *s, uint64_t now_ms);   /* timers */
/* Send BYE to the ATA and end the call (the phone hears the line go dead). */
void sip_hang_up(sip_t *s, const char *why);

/* parsing helpers (exported for the tests) */
/* first audio stream of an SDP body: 0 = found; *has_pcmu = PCMU offered */
int sip_parse_sdp(const char *body, uint32_t *ip, uint16_t *port, int *has_pcmu);
int sip_parse_ipv4(const char *s, size_t n, uint32_t *ip);

#endif
