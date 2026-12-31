/* SPDX-License-Identifier: MPL-2.0 */
/* V.8 call setup. ANSam constants verified against ITU-T V.8 (11/2000) 7.2: 2100 Hz, 15 Hz AM with
 * envelope 0.8-1.2 of average (depth 0.2), phase reversal every 450 ms. */
#ifndef SV_V8_H
#define SV_V8_H
#include "dsp/dsp.h"

/* ANSam: 2100 Hz carrier, 15 Hz amplitude modulation (depth 0.2), 180 degree phase reversal
 * every 450 ms. */
typedef struct {
    dsp_nco car, mod;
    double amp;
    double sign;
    long   n, next_reversal;
} v8_ansam_tx;
void v8_ansam_tx_init(v8_ansam_tx *t, double amp);
void v8_ansam_tx_run(v8_ansam_tx *t, double *out, int n);

/* ANS/ANSam detector: Goertzel at 2100 Hz over 10 ms blocks; needs `need` consecutive hits. */
typedef struct {
    dsp_goertzel g;
    int hits, need, detected;
} v8_ans_rx;
void v8_ans_rx_init(v8_ans_rx *r);
void v8_ans_rx_run(v8_ans_rx *r, const double *in, int n);



/* ---------------- V.8 message coding (V.8 sections 5-6) ---------------- */
#include <stdint.h>
#include "modem/v21.h"

#define V8_MAX_OCT 32
#define V8_CALLF_DATA 6 /* option bits b5..b7 = 0,1,1 (b5 is the LSB of this field) */

/* modn bit i = V.8 Table 4 "item" i:
 * 0 PCM category present, 1 V.34 FD, 2 V.34 HD, 3 V.32bis, 4 V.22bis, 5 V.17, 6 V.29,
 * 7 V.27ter, 8 V.26ter, 9 V.26bis, 10 V.23 FD, 11 V.23 HD, 12 V.21 */
#define V8_ITEM_V34_FD 1
#define V8_ITEM_V34_HD 2

typedef struct {
    int      callf;        /* 3 option bits of the call-function octet */
    unsigned modn;
    int      modn_octets;  /* number of modulation octets (decode: seen; encode: minimum) */
    int      has_prot, lapm;
    int      has_pcm, pcm_analog, pcm_digital, pcm_v91;
    int      has_access, acc_call_cell, acc_ans_cell, acc_digital;
} v8_menu;

int  v8_menu_to_octets(const v8_menu *m, uint8_t *o);
void v8_menu_from_octets(v8_menu *m, const uint8_t *o, int n);
/* Bit sequence for one CM/JM repetition: 10 ones + sync 0000001111 + framed octets. */
int  v8_bits_from_octets(uint8_t *bits, const uint8_t *o, int n);
/* Answer-side JM from our capabilities and the received CM (V.8 7.4, 8.2.3). */
void v8_build_jm(const v8_menu *caps, const v8_menu *cm, v8_menu *jm);
/* Selected mode from a JM: *pcm = V.90/V.92 negotiated, *item = lowest common item or -1. */
void v8_select(const v8_menu *jm, int *pcm, int *item);

/* ---------------- bit stream -> sequences ---------------- */
typedef struct {
    uint32_t sr;
    int      state, fcount;
    uint8_t  frame[10];
    uint8_t  oct[V8_MAX_OCT];
    int      n;
    uint8_t  last[V8_MAX_OCT];
    int      last_n, identical, cj, total;
} v8_seq_rx;
void v8_seq_rx_init(v8_seq_rx *s);
void v8_seq_rx_bit(v8_seq_rx *s, int bit);
void v8_seq_rx_carrier_lost(v8_seq_rx *s);

/* ---------------- procedures ---------------- */
enum { V8_RUNNING = 0, V8_DONE = 1, V8_FAILED = 2 };

typedef struct {
    int         state, status;
    long        t;               /* samples in current state */
    v8_menu     caps, peer, sent;
    int         sel_pcm, sel_item;
    double      ansam_amp;
    v8_ansam_tx ansam;
    v21_tx      tx;
    v21_rx      rx;
    v8_seq_rx   seq;
    uint8_t     bits[10 + 10 + 8 * V8_MAX_OCT + 10 * V8_MAX_OCT];
    int         nbits, pos;
    int         exchanged;       /* CM, JM and CJ all went through */
    long        heard;           /* samples with the caller's V.21 carrier on during ANSam */
    int         cm_lost;         /* caller's V.21 carrier dropped while we send JM */
} v8_answer;
void v8_answer_init(v8_answer *a, const v8_menu *caps, double ansam_amp, double fsk_amp);
void v8_answer_run(v8_answer *a, const double *rx, double *tx, int n);

typedef struct {
    int         state, status;
    long        t, te;
    v8_menu     menu, peer;
    int         sel_pcm, sel_item;
    v8_ans_rx   ans;
    v21_tx      tx;
    v21_rx      rx;
    v8_seq_rx   seq;
    uint8_t     bits[10 + 10 + 8 * V8_MAX_OCT + 10 * V8_MAX_OCT];
    int         nbits, pos, finishing, cj_left, stop_in;
} v8_call;
/* te_samples: silence after ANSam before CM (V.8: >= 0.5 s, >= 1 s for echo canceller disabling) */
void v8_call_init(v8_call *c, const v8_menu *menu, long te_samples, double fsk_amp);
void v8_call_run(v8_call *c, const double *rx, double *tx, int n);

#endif
