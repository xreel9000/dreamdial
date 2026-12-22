/* SPDX-License-Identifier: MPL-2.0 */
/* V.34 INFO sequences (clause 10.1.2.3): bit layout, CRC, DPSK modulation at 600 bit/s.
 * Checked against reference/specs/V.34-199802.txt Tables 14-16, Figures 13-14.
 * UNVERIFIED against a real modem: CRC output convention (see info.c). */
#ifndef SV_INFO_H
#define SV_INFO_H
#include <stdint.h>
#include "dsp/dsp.h"

#define INFO0_BITS 49
#define INFO0D_BITS 62 /* V.90 Table 7 */
#define INFO1A_BITS 70
#define INFO1C_BITS 109
#define INFO_MAX_BITS 109

typedef struct {
    int sr2743, sr2800, sr3429;          /* bits 12-14 */
    int lo3000, hi3000, lo3200, hi3200;  /* 15-18 */
    int allow3429;                       /* 19 (0 = disallowed) */
    int pwr_reduce_ok;                   /* 20 */
    int max_sr_diff;                     /* 21-23 */
    int cme;                             /* 24 */
    int c1664;                           /* 25 */
    int clock_src;                       /* 26-27 */
    int ack;                             /* 28 */
} info0_t;

/* V.90 INFO0d (Table 7): INFO0 bits 12-28 (26-27 reserved, keep clock_src = 0) plus: */
typedef struct {
    info0_t base;
    int tx_pwr;        /* 29-32: phase 2 nominal power, 0 = -6 dBm0 ... 15 = -21 dBm0 */
    int max_pwr;       /* 33-37: max transmit power, 0 = -0.5 dBm0 ... 31 = -16 dBm0 */
    int pwr_at_codec;  /* 38 */
    int alaw;          /* 39: 0 = mu-law */
    int up3429;        /* 40: V.90 with upstream symbol rate 3429 */
} info0d_t;

typedef struct { int hi_carrier, preemph, max_rate; } info_rate_t; /* 1 + 4 + 4 bits */

typedef struct {
    int min_pwr_red, add_pwr_red, md_len;  /* 12-14, 15-17, 18-24 */
    info_rate_t r[6];  /* index 0: 2400 (bits 25-33), then 2743, 2800, 3000, 3200, 3429 */
    int freq_offset;   /* 79-88, 0.02 Hz units, -512 = ignore */
} info1c_t;

typedef struct {
    int min_pwr_red, add_pwr_red, md_len;
    info_rate_t r;     /* 25-33: call->answer carrier / pre-emphasis / projected max rate */
    int sr_a2c, sr_c2a; /* 34-36, 37-39: 0 = 2400 ... 5 = 3429 */
    int freq_offset;   /* 40-49 */
} info1a_t;

/* V.90 INFO1a when V.90 is selected (Table 10/V.90): same 70-bit frame, bits 37:39 = 6. */
typedef struct {
    int md_len;        /* 18-24 */
    int uinfo;         /* 25-31: Ucode for the 2-point train, > 66 */
    int sr_a2c;        /* 34-36: upstream symbol rate 3..5 (3000, 3200, 3429) */
    int freq_offset;   /* 40-49 */
} info1av_t;
#define INFO1A_V90_CODE 6
int  info1av_pack(const info1av_t *v, uint8_t *bits);
void info1av_unpack(info1av_t *v, const uint8_t *bits);
/* bits 37:39 of any INFO1a: 6 = V.90 layout (Table 10), 0..5 = V.34 layout */
int  info1a_mode(const uint8_t *bits);

int  info0_pack(const info0_t *v, uint8_t *bits);
int  info0d_pack(const info0d_t *v, uint8_t *bits);
void info0d_unpack(info0d_t *v, const uint8_t *bits);
int  info1c_pack(const info1c_t *v, uint8_t *bits);
int  info1a_pack(const info1a_t *v, uint8_t *bits);
void info0_unpack(info0_t *v, const uint8_t *bits);
void info1c_unpack(info1c_t *v, const uint8_t *bits);
void info1a_unpack(info1a_t *v, const uint8_t *bits);
/* Validate framing (fill, sync, CRC) of an n-bit candidate. Returns 1 if valid. */
int  info_check(const uint8_t *bits, int n);
uint16_t info_crc(const uint8_t *bits, int first, int last);

/* ---------- DPSK modulator / demodulator ---------- */
#define INFO_BAUD 600.0
#define INFO_BETA (2.0 / 3.0) /* RRC edges 100 / 500 Hz: fits the Figure 13 template */
#define INFO_SPAN 8           /* pulse half-length in symbols */

typedef int (*info_bit_src)(void *ctx); /* next bit, or -1 when finished */

typedef struct {
    double fc, amp, guard_amp, T, norm;
    double sre[2 * INFO_SPAN + 3], sim[2 * INFO_SPAN + 3];
    long   n, k_next;
    double cur_re, cur_im;
    dsp_nco car, guard;
    info_bit_src src;
    void  *ctx;
    int    finished;
    long   end_n;
    int    pre;           /* symbols before the first: the reference point (continues a tone) */
} info_tx;
/* fc: 2400 (answer) or 1200 (call). guard_amp: 1800 Hz guard tone (answer), 0 = none. */
void   info_tx_init(info_tx *t, double fc, double amp, double guard_amp, info_bit_src src, void *ctx);
double info_tx_sample(info_tx *t);
int    info_tx_done(const info_tx *t);
/* Start as the seamless continuation of a plain tone on the same carrier (Tone A -> INFO1a): carrier and
 * guard phase taken over, the pulse shaper's history filled with the steady carrier. Without it the
 * modulator started from an empty filter at an arbitrary phase: a ~10 ms hole after Tone A, a 90 deg
 * step, and weak first fill symbols. (Not why the Lenovo loses ~45 % of first INFO1a: that stayed the same
 * with this fix and with a 40 ms marks preamble, 2026-11-30; INFOMARKS recovery covers it.)
 * tone_phase / guard_phase: the tone's NCO phases (cycles) for the next sample; sign: its +-1 (reversals). */
void   info_tx_follow_tone(info_tx *t, double tone_phase, double sign, double guard_phase);

#define INFO_NCAND 16
#define INFO_MFLEN (2 * 107 + 1)
typedef struct {
    double fc, min_amp;
    double ph;
    double mre[INFO_MFLEN], mim[INFO_MFLEN];
    double tap[INFO_MFLEN];
    int    mpos;
    long   n;
    double next_t[INFO_NCAND], pre[INFO_NCAND], pim[INFO_NCAND];
    int    have_prev[INFO_NCAND];
    uint8_t bits[INFO_NCAND][INFO_MAX_BITS + 8];
    int    nbits[INFO_NCAND];
    /* last good frame */
    int    frames;
    int    frame_n;
    uint8_t frame[INFO_MAX_BITS];
    long   frame_at, last_at;
} info_rx;
void info_rx_init(info_rx *r, double fc, double min_amp);
void info_rx_push(info_rx *r, double x);

#endif
