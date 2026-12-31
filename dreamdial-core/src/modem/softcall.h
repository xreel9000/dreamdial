/* SPDX-License-Identifier: MPL-2.0 */
/* softcall.h - one softmodem call inside the core: the line (a backend:
 * the phone adapter's RTP stream or the Apple USB Modem), SoftV90
 * answering on its own DSP thread, and the data bytes handed to link.c
 * through a plat_sockpair. A port of src/hw/line.py (LineEngine +
 * SoftV90Link) and sipline.py's answer timing (the research tools in
 * ../src/hw).
 *
 * Threads: softcall_start() runs the DSP thread. It owns the line and the
 * session, and never waits on anything but the line's audio: its log lines
 * and status go through a queue that the owner empties with
 * softcall_drain() (from link_run's task hooks), so a slow log or GUI pipe
 * can't stall the audio (the adapter only buffers ~60 ms). */
#ifndef DPC_SOFTCALL_H
#define DPC_SOFTCALL_H

#include <stddef.h>
#include <stdint.h>

#include "../platform/plat.h"
#include "sip.h"

typedef struct {
    int v34_only;               /* don't offer V.90: V.34 both ways (up to 33600) */
    int down_max;               /* downstream cap, bit/s; 0 = up to 56000 */
    int up_max;                 /* upstream ceiling, x 2400 bit/s; 0 = 14 (33600) */
    double max_pwr;             /* INFO0d max transmit power, dBm0 (Dreamcast -4.5) */
    double gain;                /* SoftV90 output scale onto the line; 0 = 1.4 (Dreamcast) */
    int v42, v42bis;            /* V.42 error correction / + V.42bis compression */
    int no_auto_reneg;          /* don't renegotiate / retrain by ourselves when the line gets bad */
    int up_trellis;             /* test: ask the client for the 32- or 64-state trellis code (0 = 16) */
    int jd_lookahead;           /* test: spectral shaping look-ahead offered to the client, 2 or 3 (0 = 1) */
    int info1_add_pwr_red;      /* INFO1d bits 15:17: extra power reduction the client may apply (dB, 0-7) */
    unsigned force_at;          /* test: force_kind this many seconds after data mode first came up; 0 = off */
    int force_kind;             /* 1 = full retrain, 2 = rate renegotiation; once per call */
    unsigned reneg_trn2d_ms;    /* TRN2d in a rate renegotiation, ms (<= 2000); 0 = SoftV90's 255 ms */
    int step_down_retrain;      /* the client stepped the speed down: full retrain (new echo canceller) */
    int line_check_always;      /* test: keep asking the line for a hang-up (softline.calm) during a healthy call */
    unsigned drop_every;        /* test: fake a modem audio dropout every this many seconds of data mode; 0 = off */
    unsigned shift_ms;          /* test, with drop_every: nothing is lost, but the playback moves by 321 samples and
                                 * back again this many ms later (how long can the client stand it?) */
    unsigned drop_lost;         /* its lost samples (a multiple of 8); the playback gets one more than that */
    int echo_tracking;          /* the echo canceller follows slow changes of the line in data mode (test) */
    unsigned answer_delay_ms;   /* silence after the adapter answered; 0 = 2500 */
    unsigned max_secs;          /* call limit after answering; 0 = none */
    unsigned max_queue;         /* downstream bytes queued in SoftV90; 0 = 512 */
    const char *listen;         /* modem speaker: FIFO (Windows: named pipe) for the line audio (8 kHz mono s16); NULL = none */
    int listen_always;          /* keep it on for the whole call, not just the handshake */
    int listen_continues;       /* the line already writes to listen (the Apple modem's dial tone): no fade-in */
    unsigned ring_secs;         /* keep the last this many seconds of line audio for softcall_save; 0 = none */
    const char *full_wav;       /* with ring_secs: also write the whole call here while it runs (stereo like
                                 * softcall_save's -both.wav); must stay valid until softcall_finish. NULL = no */

    void *ctx;
    /* machine-readable status, called from softcall_drain (owner's thread):
     * "speed" ("44000 / 28800 bit/s", "? " for an upstream not up yet), "renegotiation", "retrain" */
    void (*status)(void *ctx, const char *key, const char *value);
} softcall_cfg;

/* The line, used by the DSP thread only. Samples are G.711 linear (+-32124). */
typedef struct {
    void *ctx;
    /* n samples of what the line brought: n, 0 = none within timeout_ms, -1 = the call ended */
    int (*read)(void *ctx, double *rx, int n, int timeout_ms);
    void (*write)(void *ctx, const double *tx, int n);
    const char *(*ended)(void *ctx);   /* why the far end ended the call, NULL while it is up */
    size_t (*drop_backlog)(void *ctx); /* drop queued audio (it would be delay); returns samples dropped; may be NULL */
    void (*hang_up)(void *ctx, const char *why);   /* we end the call */
    /* samples per read/write: 0 = 80 (10 ms, the adapter's RTP packets). The
     * Apple USB modem uses 8 (1 ms, one USB packet), as librtline did: less
     * delay on the line. Must divide 80. The 10 ms work (status, data, speaker,
     * recording) still runs every 80 samples. */
    int chunk;
    /* optional, from the DSP thread about once a second: buf holds a line for
     * the log (the line's own news: playback underruns, USB glitches) and the
     * return is its level (LOG_TECH or up: LOG_WARN for real trouble); call
     * again for the next; 0 = nothing more. Must not block. */
    int (*report)(void *ctx, char *buf, size_t cap);
    /* 1 = a short run of exact zeros is a fault of the modem (a live analog line
     * never gives one): with cfg.ring_secs, keep the audio around each */
    int zero_gaps;
    /* optional, DSP thread: 1 = data flows and the signal is good, so the line needn't be checked for a
     * hang-up; 0 = check it again (3 s after it went bad) */
    void (*calm)(void *ctx, int on);
} softline;

typedef struct softcall softcall;

/* data = our end of a plat_sockpair (link.c reads the other end through
 * plat_serial_from_sock(..., softcall_carrier, sc)). NULL if no thread. */
softcall *softcall_start(const softcall_cfg *cfg, const softline *line, plat_sock data);
int softcall_carrier(void *sc);            /* 1 in data mode, 0 before / after */
int softcall_done(softcall *sc);           /* the DSP thread has finished */
/* Why the call ended, once the carrier is gone ("" before): any thread */
const char *softcall_why(softcall *sc);
int softcall_answered(softcall *sc);
/* the Dreamcast's modem ended V.42 with DISC (a proper hang-up): any thread */
int softcall_peer_disc(softcall *sc);
/* data mode, but the line moves nothing (retrain / renegotiation): any thread */
int softcall_stopped(void *sc);       /* after softcall_done: the softmodem answered */
void softcall_stop(softcall *sc, const char *why);   /* end it (V.34: cleardown first) */
/* Owner's thread: pass queued log lines to dpc_log and status to cfg.status.
 * Returns how long the owner may sleep before the next call, ms. */
int softcall_drain(softcall *sc);
/* After softcall_done: write the ring (cfg.ring_secs) as PREFIX-rx.wav (the
 * line), PREFIX-tx.wav (SoftV90) and PREFIX-both.wav (stereo: left = line,
 * right = SoftV90), like line.py's save_ring. Each gap of a zero_gaps line
 * also gets PREFIX-hiccup-N-at-Ss-both.wav (10 s before it, 25 s after; the
 * first 8 of the call), however long the call was. Returns the seconds written,
 * 0 = nothing (no ring, or a file could not be written). */
double softcall_save(softcall *sc, const char *prefix);
/* Wait for the end (call softcall_stop first to force it), drain, free.
 * why gets the reason the call ended. */
void softcall_finish(softcall *sc, char *why, size_t whylen);

/* The phone adapter as the line: audio of the call sip has answered. */
void softline_ata(softline *out, sip_t *sip);

/* The modem speaker's sound for one 10 ms block (80 samples): both sides of
 * the line (rx + tx / 2), level-capped at ~ -22 dBFS, faded in over 30 ms
 * from the first block and out over this block when last. Used by the call
 * and by the Apple modem's dial tone (apple.c), so both sound the same. */
typedef struct { double gain; long n; } softcall_spk_level;   /* zero it to start */
void softcall_spk_mix(softcall_spk_level *l, const double *rx, const double *tx, int16_t *out, int last);

/* G.711 mu-law, the same quantiser as src/sim/mulaw.py */
double softcall_ulaw_decode(uint8_t c);
uint8_t softcall_ulaw_encode(double x);

#endif
