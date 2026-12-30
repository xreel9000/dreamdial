/* SPDX-License-Identifier: MPL-2.0 */
/* Flat C API for ctypes / the test harness. Handles are opaque pointers. */
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "modem/v8.h"

void *sv_ansam_tx_new(double amp) { v8_ansam_tx *t = malloc(sizeof *t); if (!t) return NULL; v8_ansam_tx_init(t, amp); return t; }
void  sv_ansam_tx_run(void *h, double *out, int n) { v8_ansam_tx_run(h, out, n); }

void *sv_ans_rx_new(void) { v8_ans_rx *r = malloc(sizeof *r); if (!r) return NULL; v8_ans_rx_init(r); return r; }
void  sv_ans_rx_run(void *h, const double *in, int n) { v8_ans_rx_run(h, in, n); }
int   sv_ans_rx_detected(void *h) { return ((v8_ans_rx *)h)->detected; }

void  sv_free(void *h) { free(h); }

/* ---- V.21 test endpoints ---- */
#include "modem/v21.h"

typedef struct { v21_tx tx; const uint8_t *bits; int n, pos; } sv_v21_tx;
static int v21_src(void *c) { sv_v21_tx *t = c; return t->pos < t->n ? t->bits[t->pos++] : 1; }
void *sv_v21_tx_new(int high, double amp, const uint8_t *bits, int n)
{
    sv_v21_tx *t = calloc(1, sizeof *t); if (!t) return NULL;
    t->bits = bits; t->n = n;
    v21_tx_init(&t->tx, high, amp, v21_src, t);
    v21_tx_start(&t->tx);
    return t;
}
void sv_v21_tx_run(void *h, double *out, int n)
{
    sv_v21_tx *t = h;
    for (int i = 0; i < n; i++) out[i] = v21_tx_sample(&t->tx);
}
int sv_v21_tx_pos(void *h) { return ((sv_v21_tx *)h)->pos; }

typedef struct { v21_rx rx; uint8_t bits[1 << 16]; int n; int carrier_events; } sv_v21_rx;
static void v21_sink(void *c, int b) { sv_v21_rx *r = c; if (r->n < (int)sizeof r->bits) r->bits[r->n++] = (uint8_t)b; }
static void v21_ccb(void *c, int on) { sv_v21_rx *r = c; if (on) r->carrier_events++; }
void *sv_v21_rx_new(int high, double min_amp)
{
    sv_v21_rx *r = calloc(1, sizeof *r); if (!r) return NULL;
    v21_rx_init(&r->rx, high, min_amp, v21_sink, v21_ccb, r);
    return r;
}
void sv_v21_rx_run(void *h, const double *in, int n)
{
    sv_v21_rx *r = h;
    for (int i = 0; i < n; i++) v21_rx_push(&r->rx, in[i]);
}
int sv_v21_rx_bits(void *h, uint8_t *out, int max)
{
    sv_v21_rx *r = h; int n = r->n < max ? r->n : max;
    for (int i = 0; i < n; i++) out[i] = r->bits[i];
    return r->n;
}
int sv_v21_rx_carrier_events(void *h) { return ((sv_v21_rx *)h)->carrier_events; }

/* ---- V.8 procedures ---- */
static void menu_from_params(v8_menu *m, const int *p)
{
    memset(m, 0, sizeof *m);
    m->callf = p[0]; m->modn = (unsigned)p[1]; m->has_prot = p[2]; m->lapm = p[3];
    m->has_pcm = p[4]; m->pcm_analog = p[5]; m->pcm_digital = p[6]; m->pcm_v91 = p[7];
    m->has_access = p[8]; m->acc_call_cell = p[9]; m->acc_ans_cell = p[10]; m->acc_digital = p[11];
}
static void menu_to_params(const v8_menu *m, int *p)
{
    p[0] = m->callf; p[1] = (int)m->modn; p[2] = m->has_prot; p[3] = m->lapm;
    p[4] = m->has_pcm; p[5] = m->pcm_analog; p[6] = m->pcm_digital; p[7] = m->pcm_v91;
    p[8] = m->has_access; p[9] = m->acc_call_cell; p[10] = m->acc_ans_cell; p[11] = m->acc_digital;
    p[12] = m->modn_octets;
}
int sv_v8_menu_encode(const int *p, uint8_t *oct)
{
    v8_menu m; menu_from_params(&m, p);
    return v8_menu_to_octets(&m, oct);
}
void sv_v8_menu_decode(const uint8_t *oct, int n, int *p)
{
    v8_menu m; v8_menu_from_octets(&m, oct, n); menu_to_params(&m, p);
}
int sv_v8_bits(const uint8_t *oct, int n, uint8_t *bits) { return v8_bits_from_octets(bits, oct, n); }

void *sv_v8a_new(const int *caps, double ansam_amp, double fsk_amp)
{
    v8_answer *a = malloc(sizeof *a); if (!a) return NULL; v8_menu m; menu_from_params(&m, caps);
    v8_answer_init(a, &m, ansam_amp, fsk_amp);
    return a;
}
void sv_v8a_run(void *h, const double *rx, double *tx, int n) { v8_answer_run(h, rx, tx, n); }
int  sv_v8a_status(void *h) { return ((v8_answer *)h)->status; }
int  sv_v8a_sel(void *h, int *item) { v8_answer *a = h; *item = a->sel_item; return a->sel_pcm; }
void sv_v8a_peer(void *h, int *p) { menu_to_params(&((v8_answer *)h)->peer, p); }
void sv_v8a_sent(void *h, int *p) { menu_to_params(&((v8_answer *)h)->sent, p); }

void *sv_v8c_new(const int *menu, long te, double fsk_amp)
{
    v8_call *c = malloc(sizeof *c); if (!c) return NULL; v8_menu m; menu_from_params(&m, menu);
    v8_call_init(c, &m, te, fsk_amp);
    return c;
}
void sv_v8c_run(void *h, const double *rx, double *tx, int n) { v8_call_run(h, rx, tx, n); }
int  sv_v8c_status(void *h) { return ((v8_call *)h)->status; }
int  sv_v8c_sel(void *h, int *item) { v8_call *c = h; *item = c->sel_item; return c->sel_pcm; }
void sv_v8c_peer(void *h, int *p) { menu_to_params(&((v8_call *)h)->peer, p); }

/* ---- INFO / tones ---- */
#include "modem/info.h"
#include "modem/tones.h"

int sv_info0_pack(const int *p, uint8_t *bits)
{
    info0_t v = {p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11], p[12], p[13]};
    return info0_pack(&v, bits);
}
void sv_info0_unpack(const uint8_t *bits, int *p)
{
    info0_t v; info0_unpack(&v, bits);
    int q[14] = {v.sr2743, v.sr2800, v.sr3429, v.lo3000, v.hi3000, v.lo3200, v.hi3200, v.allow3429,
                 v.pwr_reduce_ok, v.max_sr_diff, v.cme, v.c1664, v.clock_src, v.ack};
    memcpy(p, q, sizeof q);
}
/* info1c: p = [min, add, md, freq, (hi,pre,rate) x6] ; info1a: p = [min, add, md, freq, hi, pre, rate, a2c, c2a] */
int sv_info1c_pack(const int *p, uint8_t *bits)
{
    info1c_t v; memset(&v, 0, sizeof v);
    v.min_pwr_red = p[0]; v.add_pwr_red = p[1]; v.md_len = p[2]; v.freq_offset = p[3];
    for (int i = 0; i < 6; i++) { v.r[i].hi_carrier = p[4 + 3 * i]; v.r[i].preemph = p[5 + 3 * i]; v.r[i].max_rate = p[6 + 3 * i]; }
    return info1c_pack(&v, bits);
}
void sv_info1c_unpack(const uint8_t *bits, int *p)
{
    info1c_t v; info1c_unpack(&v, bits);
    p[0] = v.min_pwr_red; p[1] = v.add_pwr_red; p[2] = v.md_len; p[3] = v.freq_offset;
    for (int i = 0; i < 6; i++) { p[4 + 3 * i] = v.r[i].hi_carrier; p[5 + 3 * i] = v.r[i].preemph; p[6 + 3 * i] = v.r[i].max_rate; }
}
int sv_info1a_pack(const int *p, uint8_t *bits)
{
    info1a_t v; memset(&v, 0, sizeof v);
    v.min_pwr_red = p[0]; v.add_pwr_red = p[1]; v.md_len = p[2]; v.freq_offset = p[3];
    v.r.hi_carrier = p[4]; v.r.preemph = p[5]; v.r.max_rate = p[6]; v.sr_a2c = p[7]; v.sr_c2a = p[8];
    return info1a_pack(&v, bits);
}
void sv_info1a_unpack(const uint8_t *bits, int *p)
{
    info1a_t v; info1a_unpack(&v, bits);
    p[0] = v.min_pwr_red; p[1] = v.add_pwr_red; p[2] = v.md_len; p[3] = v.freq_offset;
    p[4] = v.r.hi_carrier; p[5] = v.r.preemph; p[6] = v.r.max_rate; p[7] = v.sr_a2c; p[8] = v.sr_c2a;
}
/* V.90 INFO1a (Table 10): p = [md_len, uinfo, sr_a2c, freq_offset (, mode on unpack)] */
int sv_info1av_pack(const int *p, uint8_t *bits)
{
    info1av_t v = { p[0], p[1], p[2], p[3] };
    return info1av_pack(&v, bits);
}
void sv_info1av_unpack(const uint8_t *bits, int *p)
{
    info1av_t v; info1av_unpack(&v, bits);
    p[0] = v.md_len; p[1] = v.uinfo; p[2] = v.sr_a2c; p[3] = v.freq_offset; p[4] = info1a_mode(bits);
}
int sv_info_check(const uint8_t *bits, int n) { return info_check(bits, n); }

typedef struct { info_tx tx; const uint8_t *bits; int n, pos, repeat; } sv_info_tx;
static int info_src(void *c)
{
    sv_info_tx *t = c;
    if (t->pos >= t->n * t->repeat) return -1;
    return t->bits[t->pos++ % t->n];
}
void *sv_info_tx_new(double fc, double amp, double guard, const uint8_t *bits, int n, int repeat)
{
    sv_info_tx *t = calloc(1, sizeof *t); if (!t) return NULL;
    t->bits = bits; t->n = n; t->repeat = repeat;
    info_tx_init(&t->tx, fc, amp, guard, info_src, t);
    return t;
}
void sv_info_tx_run(void *h, double *out, int n)
{
    sv_info_tx *t = h;
    for (int i = 0; i < n; i++) out[i] = info_tx_sample(&t->tx);
}
int sv_info_tx_done(void *h) { return info_tx_done(&((sv_info_tx *)h)->tx); }

void *sv_info_rx_new(double fc, double min_amp) { info_rx *r = malloc(sizeof *r); if (!r) return NULL; info_rx_init(r, fc, min_amp); return r; }
void sv_info_rx_run(void *h, const double *in, int n) { for (int i = 0; i < n; i++) info_rx_push(h, in[i]); }
int  sv_info_rx_frames(void *h) { return ((info_rx *)h)->frames; }
int  sv_info_rx_frame(void *h, uint8_t *bits) { info_rx *r = h; memcpy(bits, r->frame, (size_t)r->frame_n); return r->frame_n; }

void *sv_tone_tx_new(double f, double amp, double gf, double gamp)
{
    tone_tx *t = malloc(sizeof *t); if (!t) return NULL; tone_tx_init(t, f, amp, gf, gamp); tone_tx_set(t, 1); return t;
}
/* reversals: sample indices (ascending) at which to flip the phase */
void sv_tone_tx_run(void *h, double *out, int n, const long *rev, int nrev, long base)
{
    tone_tx *t = h;
    int k = 0;
    for (int i = 0; i < n; i++) {
        while (k < nrev && rev[k] < base + i) k++; /* already in the past */
        while (k < nrev && rev[k] == base + i) { tone_tx_reverse(t); k++; }
        out[i] = tone_tx_sample(t);
    }
}
void *sv_tone_rx_new(double f, double min_amp) { tone_rx *r = malloc(sizeof *r); if (!r) return NULL; tone_rx_init(r, f, min_amp); return r; }
void sv_tone_rx_run(void *h, const double *in, int n) { for (int i = 0; i < n; i++) tone_rx_push(h, in[i]); }
int  sv_tone_rx_present(void *h) { return ((tone_rx *)h)->present; }
/* Tone A retrain detector (tests / analysis): runs n samples, stores the sample offsets where it became
 * present (up to max), returns how many; frac/amp of the last block in last[2] */
void *sv_tonea_new(double min_amp) { tonea_det *d = malloc(sizeof *d); if (!d) return NULL; tonea_init(d, min_amp); return d; }
int sv_tonea_run(void *h, const double *in, int n, long *on_at, int max, double *last)
{
    tonea_det *d = h; int k = 0;
    for (int i = 0; i < n; i++) {
        int was = d->present;
        tonea_push(d, in[i]);
        if (d->present && !was) { if (k < max) on_at[k] = i; k++; }
    }
    if (last) { last[0] = d->frac; last[1] = d->amp; }
    return k;
}
int  sv_tone_rx_revs(void *h, long *out, int max)
{
    tone_rx *r = h; int n = r->nrev < TONE_NREV ? r->nrev : TONE_NREV;
    for (int i = 0; i < n && i < max; i++) out[i] = r->rev_at[i];
    return r->nrev;
}

/* ---- INFO0d (V.90) ---- p = info0 params[14] + [tx_pwr, max_pwr, pwr_at_codec, alaw, up3429] */
static void info0_from_params(info0_t *v, const int *p)
{
    info0_t t = {p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11], p[12], p[13]};
    *v = t;
}
int sv_info0d_pack(const int *p, uint8_t *bits)
{
    info0d_t d; info0_from_params(&d.base, p);
    d.tx_pwr = p[14]; d.max_pwr = p[15]; d.pwr_at_codec = p[16]; d.alaw = p[17]; d.up3429 = p[18];
    return info0d_pack(&d, bits);
}
void sv_info0d_unpack(const uint8_t *bits, int *p)
{
    info0d_t d; info0d_unpack(&d, bits);
    sv_info0_unpack(bits, p);
    p[14] = d.tx_pwr; p[15] = d.max_pwr; p[16] = d.pwr_at_codec; p[17] = d.alaw; p[18] = d.up3429;
}

/* ---- Phase 2 ranging ---- */
#include "modem/phase2.h"
#include "modem/phase3.h"
#include "modem/phase4.h"
#include "modem/v42bis.h"
#include "modem/ec.h"
#include "modem/slip.h"
#include "modem/v34tx.h"
#include "modem/qam.h"
#include "modem/v34p.h"
#include "modem/probe.h"
static void d0_from_params(info0d_t *d, const int *p)
{
    memset(d, 0, sizeof *d);
    if (p) { d->tx_pwr = p[0]; d->max_pwr = p[1]; d->pwr_at_codec = p[2]; d->alaw = p[3]; d->up3429 = p[4]; }
}
void *sv_p2_new(int role, int v90, const int *info0p, const int *d0p, double amp)
{
    phase2 *p = malloc(sizeof *p); if (!p) return NULL; info0_t i0; info0d_t d0;
    info0_from_params(&i0, info0p); d0_from_params(&d0, d0p);
    phase2_init(p, role, v90, &i0, &d0, amp);
    return p;
}
void sv_p2_run(void *h, const double *rx, double *tx, int n) { phase2_run(h, rx, tx, n); }
/* out: [status, rtd, sent_frames, peer_frames, recoveries, my_rev_at, state, peer1_frames,
 *       info1_tries, probe ok, probe frames] ; returns peer frame length */
int sv_p2_info(void *h, long *out, uint8_t *peer_bits)
{
    phase2 *p = h;
    out[0] = p->status; out[1] = p->rtd; out[2] = p->sent_frames; out[3] = p->peer_frames;
    out[4] = p->recoveries; out[5] = p->my_rev_at; out[6] = p->state;
    out[7] = p->peer1_frames; out[8] = p->info1_tries; out[9] = p->probe.ok; out[10] = p->probe.nframes;
    memcpy(peer_bits, p->peer_bits, INFO_MAX_BITS);
    return p->peer_n;
}

/* which: 0 = peer INFO0, 1 = INFO1 we sent, 2 = INFO1 received. Returns the frame length. */
int sv_p2_bits(void *h, int which, uint8_t *bits)
{
    phase2 *p = h;
    const uint8_t *src = which == 0 ? p->peer_bits : which == 1 ? p->info1_bits : p->peer1_bits;
    int n = which == 0 ? p->peer_n : which == 1 ? p->info1_n : p->peer1_n;
    memcpy(bits, src, INFO_MAX_BITS);
    return n;
}
/* the phase 2 object's L1/L2 receiver (for sv_probe_analyse / sv_probe_rx_state) */
void *sv_p2_probe_rx(void *h) { return &((phase2 *)h)->prx; }
void sv_p2_set_uinfo(void *h, int u) { ((phase2 *)h)->uinfo = u; }
void sv_p2_retrain(void *h) { phase2_retrain(h); }

/* ---- Session: V.8 then phase 2, sample-exact hand-off (75 ms gap comes from V.8) ----
 * server = V.8 answerer. Phase 2 role: V.90 negotiated -> server is the digital modem (call role,
 * INFO0d), client the analogue modem (answer role). V.34 -> roles follow the V.8 call direction. */
typedef struct {
    int server, stage; /* 0 = V.8, 1 = phase 2, 2 = V.8 failed, 3 = phase 3 (digital side), 4 = V.90
                        * phase 4 / data, 5 = V.34 phases 3-4 / data (v34p) */
    v8_answer a; v8_call c;
    phase2 p2; info0_t i0; info0d_t d0; double amp;
    long n, p2_start, p3_start;
    p3d p3;
    double p3_S, p3_fc; int p3_uinfo;
    p4d p4; long p4_start; int up_max, up_meas, cidx_rev, rd_ucode, v42, v42_monitor, trn1d_len, trn2d_len, rtrn2d_len;
    int info1_cap[6];                   /* INFO1d projected-rate caps (experiment), copied into p2 */
    int v34_auto;                       /* V.34 data mode: renegotiate to the data-mode SNR (v34p.auto_up) */
    int client_v34;                     /* V.90 analogue side: choose V.34 in INFO1a (9.2.2.1.9) */
    int info1_pwr_red;                  /* INFO1d minimum power reduction for the client (experiment) */
    int info1_add_pwr_red;              /* INFO1d bits 15:17: extra reduction we tolerate (experiment) */
    int info1_carrier[6];               /* INFO1d carrier per symbol rate: 0 auto, 1 low, 2 high (experiment) */
    uint32_t jd_rates;          /* downstream rates enabled in Jd (0 = all) */
    int down_max;               /* the same limit in bit/s, for a V.34 transmitter (0 = none) */
    int up_trellis;            /* the trellis code asked of the client: 0 = 16, 1 = 32, 2 = 64 states */
    int jd_lookahead;           /* spectral shaping look-ahead offered in Jd (0 = 1, V.90 5.4.5.5) */
    echo_c ec; int use_ec;
    int ec_track;           /* follow slow echo changes in data mode (ec.h) */
    slip_t *slip;           /* with ec_track: V.90 data mode across a dropout of the line device (slip.h) */
    double txd[8]; int txd_n;            /* its transmit part: our signal goes out txd_n (0-5) samples later */
    const double *ec_ref;   /* replay: recorded tx used as the echo reference (NULL = own output) */
    /* retrains (V.90 9.5.1): back to phase 2 on the same call instead of giving up */
    tonea_det ta;                       /* the client's Tone A during phases 3 / 4 */
    int max_retrains;                   /* in a row without reaching data mode (0 = never retrain) */
    int retrains, rt_run, rt_cause, rt_err;
    volatile int retrain_request;       /* set from another thread: initiate one (9.5.1.1) */
    int marks, marks_run, in_marks;     /* V.34 INFOMARKS recoveries (11.3.2): total / since data / now */
    v42 *lapm_kept;                     /* the V.42 link of the last data mode, carried over the retrain */
    long p4_first;                      /* absolute sample of the first phase 4 (V.42 clock base) */
    v34p v34;                           /* stage 5 */
    long v34_start, v34_first;          /* this / the first stage 5 start (V.42 clock base) */
} sv_sess;

#define SESS_MAX_RETRAINS 4
#define SESS_MAX_MARKS 2                /* INFOMARKS recoveries in a row before a full retrain */

/* V.34 phase 3 lost before the peer's answer (11.3.2): INFO1 again instead of a full retrain. Answer: no
 * S -> S-bar after our J (err 1); call: no J (err 2). */
static int can_marks(const sv_sess *s)
{
    const v34p *v = &s->v34;
    return s->marks_run < SESS_MAX_MARKS && s->max_retrains > 0 && !v->up_on && !s->p2.v90 &&
           ((v->role == V34P_ANSWER && v->err == 1) || (v->role == V34P_CALL && v->err == 2));
}
#define SESS_TONEA_AMP 200.0

/* V.90: as the digital modem (phase 2 call role). V.34: either role (11.5: the call modem with Tone B,
 * the answer modem with Tone A). */
static int can_retrain(const sv_sess *s)
{
    return s->max_retrains > 0 && s->rt_run < s->max_retrains &&
           (s->p2.v90 ? s->p2.role == P2_CALL : 1) && s->p2.peer_frames > 0;
}

/* the peer's retrain tone in phases 3 / 4 and data mode: Tone A from a V.90 analogue modem or a V.34
 * answer modem, Tone B from a V.34 call modem */
static void retrain_det_init(sv_sess *s)
{
    tone_det_init(&s->ta, SESS_TONEA_AMP, s->p2.role == P2_ANSWER ? 1200.0 : 2400.0);
}

/* cause 1: the peer's Tone A / B (V.90 9.5.1.2, V.34 11.5.x.2); 2: ours (9.5.1.1, 11.5.x.1) after a
 * failure err (or a request, err 0) */
static void start_retrain(sv_sess *s, int cause, int err)
{
    const v42 *keep = s->stage == 4 && s->p4.ec ? &s->p4.lapm : s->stage == 5 && s->v34.ec ? &s->v34.lapm : NULL;
    if (keep) {                         /* keep the error-corrected link: PPP rides through the retrain */
        if (!s->lapm_kept) s->lapm_kept = malloc(sizeof *s->lapm_kept);
        if (s->lapm_kept) { *s->lapm_kept = *keep; s->lapm_kept->rc = 0; }   /* N400 counts afresh: the silence was the line's */
    }
    phase2_retrain(&s->p2);
    ec_init(&s->ec);                    /* the echo path may have changed (plug, extension phone); Jd retrains it */
    tonea_init(&s->ta, SESS_TONEA_AMP);
    s->retrains++; s->rt_run++;
    s->rt_cause = cause; s->rt_err = err;
    s->stage = 1;
    s->p2_start = s->n + 1;
}

/* echo canceller training window: we send Jd and the analogue modem is silent until its S */
/* data mode: the echo canceller, with tracking and re-lock */
static double line_ec(sv_sess *s, double x, p3rx *r, int data)
{
    s->ec.trk.on = s->ec.relock_on = s->ec_track && data;
    r->rawzero = x == 0.0;                  /* before the echo canceller: dropout detection (p3rx gate) */
    return s->use_ec ? ec_process(&s->ec, x, 0) : x;
}

/* V.90: samples to wait so that the client's 6-symbol data frames fit again */
static int pad6(const slip_t *p) { return ((-(p->echo + p->rx_slip)) % 6 + 6) % 6; }

static double tx_delay(sv_sess *s, double y)
{
    s->txd[s->n & 7] = y;
    return s->txd[(s->n - s->txd_n) & 7];
}

static int ec_train_now(const p3d *p) { return p->state == P3D_JD && p->rx.n_s == p->s_base; }

/* After phase 2 as the V.90 digital modem with INFO1a mode 6: phase 3 at the upstream symbol rate the
 * analogue modem chose, on the carrier our INFO1d gave for that rate. */
static int start_phase3(sv_sess *s)
{
    phase2 *p = &s->p2;
    if (!(p->role == P2_CALL && p->v90 && p->status == P2_DONE && p->peer1_n == INFO1A_BITS)) return 0;
    if (info1a_mode(p->peer1_bits) != INFO1A_V90_CODE) return 0;
    info1av_t a; info1av_unpack(&a, p->peer1_bits);
    info1c_t d; info1c_unpack(&d, p->info1_bits);
    int sr = a.sr_a2c >= 3 && a.sr_a2c <= 5 ? a.sr_a2c : 4;
    s->p3_S = probe_sym_rate[sr];
    s->p3_fc = probe_carrier[sr][d.r[sr].hi_carrier ? PROBE_HI : PROBE_LO];
    s->p3_uinfo = a.uinfo;
    s->up_meas = d.r[sr].max_rate;     /* our L1/L2 measurement for the chosen symbol rate (x 2400) */
    p3rx_free_logs(&s->p3.rx);          /* a retrain re-initialises: don't lose the old logs */
    p3d_init(&s->p3, s->p3_S, s->p3_fc, a.uinfo, p->rtd, s->amp);
    /* the peer's symbol clock as measured on L1/L2 (Lenovo +30 ppm, both calls): resample at its rate
     * from phase 3 on. Untracked, 30 ppm drifts ~2 T/2 between TRN and MP and the receive SNR that
     * picks the upstream rate read 30 dB instead of 40; the data-mode loop then trims the rest. */
    if (p->probe.ppm > -200 && p->probe.ppm < 200) s->p3.rx.fe.step *= 1.0 - p->probe.ppm * 1e-6;
    if (s->jd_rates) { s->p3.jd.rates = s->jd_rates; jd_pack(&s->p3.jd, s->p3.jd_bits); }
    if (s->jd_lookahead) { s->p3.jd.lookahead = s->jd_lookahead; jd_pack(&s->p3.jd, s->p3.jd_bits); }
    if (s->trn1d_len >= P3D_TRN1D_LEN && s->trn1d_len <= 32000) s->p3.trn1d_len = s->trn1d_len / 6 * 6;
    return 1;
}
/* After a V.34 phase 2 (either role): phases 3 and 4 at the symbol rates / carriers of INFO1a, the
 * carriers per direction from the INFO1 of the receiving side (INFO1c for answer -> call).
 * Also after a V.90 phase 2 whose INFO1a asks for V.34 (bits 37:39 = 0-5): V.90 9.2.1.1.8 / 9.2.2.1.9,
 * the digital modem (phase 2 call role) goes on as the V.34 call modem (11.3.1.1), the analogue modem
 * as the answer modem (11.3.1.2). INFO1d has the INFO1c layout, so the same lookups apply. Known limit:
 * INFO1d projects for the V.90 upstream receiver, so the client may choose 3429 baud upstream where our
 * V.34 linear-equaliser receiver is slow on a narrow line (sim pstn_good: 4800 up, 26400 down). */
static int start_v34(sv_sess *s)
{
    phase2 *p = &s->p2;
    if (p->status != P2_DONE) return 0;
    int ans = p->role == P2_ANSWER;
    const uint8_t *ab = ans ? p->info1_bits : p->peer1_bits, *cb = ans ? p->peer1_bits : p->info1_bits;
    if ((ans ? p->info1_n : p->peer1_n) != INFO1A_BITS || info1a_mode(ab) > 5) return 0;
    info1a_t a; info1a_unpack(&a, ab);
    info1c_t c; info1c_unpack(&c, cb);
    int sa = a.sr_a2c, sc = a.sr_c2a;
    if (sa < 0 || sa > 5 || sc < 0 || sc > 5) return 0;
    double fa = probe_carrier[sa][c.r[sa].hi_carrier ? PROBE_HI : PROBE_LO];
    double fc = probe_carrier[sc][a.r.hi_carrier ? PROBE_HI : PROBE_LO];
    /* the receiving side's minimum power reduction for our transmitter (INFO1c / INFO1a bits 12:14, dB;
     * the Lenovo asked for 5 dB on our line, 2026-11-30 call 135109) */
    int red = ans ? c.min_pwr_red : a.min_pwr_red;
    double amp = s->amp * pow(10.0, -(red < 0 ? 0 : red > 7 ? 7 : red) / 20.0);
    v34p_free_logs(&s->v34);
    if (ans) v34p_init(&s->v34, V34P_ANSWER, sa, fa, sc, fc, amp, p->rtd);
    else v34p_init(&s->v34, V34P_CALL, sc, fc, sa, fa, amp, p->rtd);
    /* the pre-emphasis the receiving side asked of our transmitter, and the MD the peer announced */
    v34p_set_line(&s->v34, ans ? c.r[sa].preemph : a.r.preemph, ans ? c.md_len : a.md_len);
    /* projected rates of phase 2 (each side's L1/L2 measurement of what it receives) */
    s->v34.max_tx = ans ? c.r[sa].max_rate : a.r.max_rate;
    s->v34.trellis = s->up_trellis;
    s->v34.max_rx = ans ? a.r.max_rate : c.r[sa].max_rate;
    if (s->up_max >= 2 && (s->v34.max_rx <= 0 || s->v34.max_rx > s->up_max)) s->v34.max_rx = s->up_max;
    if (s->down_max > 0 && (s->v34.max_tx <= 0 || s->v34.max_tx > s->down_max / 2400)) s->v34.max_tx = s->down_max < 4800 ? 2 : s->down_max / 2400;
    info0_t peer; info0_unpack(&peer, p->peer_bits);
    /* the INFO0 we really sent: INFO0d when the call started as V.90 (its bits 12-28 are INFO0's) */
    int my1664 = p->v90 && p->role == P2_CALL ? s->d0.base.c1664 : s->i0.c1664;
    s->v34.c1664 = my1664 && peer.c1664;
    if (s->v42) v34p_enable_v42(&s->v34, s->v42 >= 2);
    s->v34.auto_up = s->v34_auto;
    return 1;
}

void *sv_sess_new(int server, const int *menu, const int *info0p, const int *d0p, double amp, long te)
{
    sv_sess *s = calloc(1, sizeof *s); if (!s) return NULL; v8_menu m; menu_from_params(&m, menu);
    s->server = server; s->amp = amp;
    info0_from_params(&s->i0, info0p); d0_from_params(&s->d0, d0p);
    if (server) v8_answer_init(&s->a, &m, 6000.0, 4000.0);
    else v8_call_init(&s->c, &m, te, 4000.0);
    s->p2_start = -1;
    s->p4_first = -1;
    s->v34_first = -1;
    s->max_retrains = SESS_MAX_RETRAINS;
    tonea_init(&s->ta, SESS_TONEA_AMP);
    s->up_max = 14;                     /* manual ceiling only; the probe measurement caps it per call */
    s->v34_auto = 1;
    ec_init(&s->ec); s->use_ec = 1;
    return s;
}
void sv_sess_run(void *h, const double *rx, double *tx, int n)
{
    sv_sess *s = h;
    for (int i = 0; i < n; i++, s->n++) {
        double x = rx[i];
        if (s->stage == 0) {
            int st, pcm, item;
            if (s->server) { v8_answer_run(&s->a, &x, tx + i, 1); st = s->a.status; pcm = s->a.sel_pcm; item = s->a.sel_item; }
            else { v8_call_run(&s->c, &x, tx + i, 1); st = s->c.status; pcm = s->c.sel_pcm; item = s->c.sel_item; }
            if (st == V8_FAILED || (st == V8_DONE && !pcm && item != V8_ITEM_V34_FD)) s->stage = 2;
            else if (st == V8_DONE) {
                int role = pcm ? (s->server ? P2_CALL : P2_ANSWER) : (s->server ? P2_ANSWER : P2_CALL);
                phase2_init(&s->p2, role, pcm, &s->i0, &s->d0, s->amp);
                memcpy(s->p2.info1_cap, s->info1_cap, sizeof s->info1_cap);
                s->p2.info1_pwr_red = s->info1_pwr_red;
                s->p2.info1_add_pwr_red = s->info1_add_pwr_red;
                memcpy(s->p2.info1_carrier, s->info1_carrier, sizeof s->info1_carrier);
                s->p2.v34_info1a = s->client_v34;
                s->stage = 1;
                s->p2_start = s->n + 1;
            }
        } else if (s->stage == 1) {
            if (s->retrain_request) s->retrain_request = 0;      /* already training */
            phase2_run(&s->p2, &x, tx + i, 1);
            if (s->in_marks && s->p2.status != P2_RANGED) {
                s->in_marks = 0;
                if (s->p2.status == P2_FAILED && can_retrain(s)) {   /* Tone B / A: the peer retrains */
                    start_retrain(s, s->p2.marks_toneb ? 1 : 2, -4);
                    goto next;
                }
            }
            if (s->p2.status == P2_DONE && start_phase3(s)) { s->stage = 3; s->p3_start = s->n + 1; tonea_init(&s->ta, SESS_TONEA_AMP); }
            else if (s->p2.status == P2_DONE && start_v34(s)) {
                s->stage = 5; s->v34_start = s->n + 1; ec_init(&s->ec);
                if (s->v34_first < 0) s->v34_first = s->v34_start;
                if (s->lapm_kept && s->v34.ec) {   /* after a retrain: the same V.42 link, its clock running on */
                    s->v34.lapm = *s->lapm_kept;
                    s->v34.v42_n0 = s->v34_start - s->v34_first;
                }
                retrain_det_init(s);
            }
            else if (s->p2.status == P2_DONE &&
                     !(s->p2.role == P2_ANSWER && s->p2.v90 && info1a_mode(s->p2.info1_bits) == INFO1A_V90_CODE)) {
                /* an INFO1a neither path can use (mode 7, a symbol rate out of range): fail like phase 2
                 * instead of waiting here for ever - retrain, or end as "phase 2 failed". (Our own V.90
                 * analogue side after a mode-6 INFO1a stays here: its phase 3 is not implemented.) */
                s->p2.status = P2_FAILED;
                if (can_retrain(s)) start_retrain(s, 2, -5);
            }
            else if (s->p2.status == P2_FAILED && can_retrain(s)) start_retrain(s, 2, -2);
        } else if (s->stage == 3) {
            double rc = s->use_ec ? ec_process(&s->ec, x, ec_train_now(&s->p3)) : x;
            p3d_run(&s->p3, &rc, tx + i, 1);
            tonea_push(&s->ta, rc);
            if (s->retrain_request) { s->retrain_request = 0; if (can_retrain(s)) { start_retrain(s, 2, 0); goto next; } }
            if (s->ta.present && can_retrain(s)) { start_retrain(s, 1, 0); goto next; }
            if (s->p3.state == P3D_FAILED && can_retrain(s)) { start_retrain(s, 2, -3); goto next; }
            if (s->p3.state == P3D_DONE) {
                /* phase 4 starts on the next symbol: frame alignment from Sd is kept */
                /* upstream offer = what we measured the line can carry at the client's symbol rate,
                 * not a fixed number (a better client/line gets more; p4d also caps by symbol rate) */
                int upm = s->up_meas >= 2 && s->up_meas < s->up_max ? s->up_meas : s->up_max;
                p4d_init(&s->p4, &s->p3.rx, s->p3_uinfo, s->p3.scale, s->p2.rtd, upm);
                s->p4.up_trellis = s->up_trellis;
                s->p4.cidx_rev = s->cidx_rev;
                s->p4.rd_ucode = s->rd_ucode;
                s->p4.rtrn2d_len = s->rtrn2d_len;
                if (s->trn2d_len >= 2040 && s->trn2d_len <= 15996) s->p4.trn2d_len = s->trn2d_len / 6 * 6;
                s->p4_start = s->n + 1;
                if (s->p4_first < 0) s->p4_first = s->p4_start;
                if (s->lapm_kept) {             /* after a retrain: the same V.42 link, its clock running on */
                    s->p4.ec = 1; s->p4.up_fed = 0;
                    s->p4.lapm = *s->lapm_kept;
                    s->p4.v42_n0 = s->p4_start - s->p4_first;
                } else if (s->v42) { p4d_enable_v42(&s->p4, s->v42 >= 2); s->p4.lapm.monitor = s->v42_monitor; }
                s->stage = 4;
            }
        } else if (s->stage == 4) {
            double rc = line_ec(s, x, &s->p3.rx, s->p4.state == P4D_DATA);
            p4d_run(&s->p4, &rc, tx + i, 1);
            if (s->slip && s->use_ec) {
                if (s->p4.state != P4D_DATA || s->p4.reneg_pending) { s->p4.up_mute = 0; slip_reset(s->slip); }
                else {
                    slip_rx sr = { s->p4.rx, &s->p4.up, s->p4.ec ? &s->p4.lapm : NULL, &s->p4.up_fed, &s->p4.up_mute };
                    if (slip_run(s->slip, &sr, &s->ec, x))
                        { s->txd_n = (s->txd_n + pad6(s->slip)) % 6; s->p4.rev_base = s->p4.rx->n_rev; }
                }
            }
            tonea_push(&s->ta, rc);
            if (s->p4.state == P4D_DATA) s->rt_run = 0;
            if (s->retrain_request) { s->retrain_request = 0; if (can_retrain(s)) start_retrain(s, 2, 0); }
            else if (s->ta.present && can_retrain(s)) start_retrain(s, 1, 0);
            else if (s->p4.state == P4D_FAILED && s->p4.err != 4 && can_retrain(s)) start_retrain(s, 2, s->p4.err);
        } else if (s->stage == 5) {
            double rc = s->v34.ec_train && s->use_ec ? ec_process(&s->ec, x, 1)
                        : line_ec(s, x, &s->v34.rx, v34p_data(&s->v34) && !s->v34.reneg);
            v34p_run(&s->v34, &rc, tx + i, 1);
            if (s->slip && s->use_ec) {
                if (!v34p_data(&s->v34) || s->v34.reneg || s->v34.reneg_go || s->v34.acq_on) { s->v34.up_mute = 0; slip_reset(s->slip); }
                else {
                    slip_rx sr = { &s->v34.rx, &s->v34.up, s->v34.ec ? &s->v34.lapm : NULL, &s->v34.up_fed, &s->v34.up_mute };
                    if (slip_run(s->slip, &sr, &s->ec, x)) { v34p_skip_tx(&s->v34, s->slip->tx_extra); s->v34.s_base_d = s->v34.rx.n_s; }
                    if (slip_busy(s->slip) || s->slip->zeros) {     /* what it reads now says nothing about the line */
                        s->v34.auto_min = 1e9; s->v34.auto_win = 0; s->v34.auto_bad = s->v34.up.nerr_frames;
                    }
                }
            }
            tonea_push(&s->ta, rc);
            if (v34p_data(&s->v34) && !s->v34.reneg) s->rt_run = s->marks_run = 0;
            /* 11.5 / 11.6.2: the peer's retrain tone, our request, or a failure other than a cleardown */
            if (s->retrain_request) { s->retrain_request = 0; if (can_retrain(s)) start_retrain(s, 2, 0); }
            else if (s->ta.present && can_retrain(s)) start_retrain(s, 1, 0);
            else if (v34p_failed(&s->v34) && can_marks(s)) {
                phase2_infomarks(&s->p2);
                s->marks++; s->marks_run++; s->in_marks = 1;
                s->stage = 1;
                s->p2_start = s->n + 1;
            }
            else if (v34p_failed(&s->v34) && s->v34.err != 7 && can_retrain(s)) start_retrain(s, 2, -100 - s->v34.err);
        } else {
            tx[i] = 0.0;
        }
    next:
        if (s->stage != 4) s->txd_n = 0;
        if (s->stage < 4 && s->slip) slip_reset(s->slip);
        if (s->txd_n) tx[i] = tx_delay(s, tx[i]);
        else s->txd[s->n & 7] = tx[i];
        if (s->slip) slip_tx(s->slip, s->ec_ref ? s->ec_ref[i] : tx[i]);
        ec_tx(&s->ec, s->ec_ref ? s->ec_ref[i] : tx[i]);
    }
}
/* Replay of a recorded call: like sv_sess_run, but the echo canceller's reference is the recorded
 * transmit signal ref[] (what really went to the line), not our own output (which may differ by a
 * few samples when the code changed since the recording). */
void sv_sess_run_ref(void *h, const double *rx, double *tx, const double *ref, int n)
{
    sv_sess *s = h;
    s->ec_ref = ref;
    sv_sess_run(h, rx, tx, n);
    s->ec_ref = NULL;
}
/* out: [stage, p2 role, p2 v90, p2 status, rtd, p2_start, recoveries, retrains, retrain cause, retrain err,
 *       INFOMARKS recoveries] */
void sv_sess_info(void *h, long *out)
{
    sv_sess *s = h;
    out[0] = s->stage; out[1] = s->p2.role; out[2] = s->p2.v90; out[3] = s->p2.status;
    out[4] = s->p2.rtd; out[5] = s->p2_start; out[6] = s->p2.recoveries;
    out[7] = s->retrains; out[8] = s->rt_cause; out[9] = s->rt_err; out[10] = s->marks;
}
/* retrains in a row without reaching data mode before giving up (0 = never retrain; default 4) */
void sv_sess_set_max_retrains(void *h, int n) { ((sv_sess *)h)->max_retrains = n < 0 ? 0 : n; }
/* initiate a retrain from our side (safe while another thread runs the session); 0 = not possible now */
int sv_sess_retrain(void *h) { sv_sess *s = h; if (s->stage < 3 || s->stage > 5 || !can_retrain(s)) return 0; s->retrain_request = 1; return 1; }
void sv_sess_free(void *h)
{
    sv_sess *s = h;
    if (!s) return;
    p3rx_free_logs(&s->p3.rx);
    v34p_free_logs(&s->v34);
    free(s->lapm_kept);
    free(s->slip);
    free(s);
}

void *sv_sess_p2(void *h) { return &((sv_sess *)h)->p2; }
void *sv_sess_p3(void *h) { return &((sv_sess *)h)->p3; }
/* [S, fc, uinfo, p3_start] */
void sv_sess_p3cfg(void *h, double *out)
{
    sv_sess *s = h;
    out[0] = s->p3_S; out[1] = s->p3_fc; out[2] = s->p3_uinfo; out[3] = (double)s->p3_start;
}

/* V.8 answerer debug view of a session: [state, status, frames seen, identical, last_n, sel_pcm,
 * sel_item, v21 carrier] + up to 16 octets of the last received sequence. */
int sv_sess_v8dbg(void *h, long *out, uint8_t *oct)
{
    sv_sess *s = h; v8_answer *a = &s->a;
    out[0] = a->state; out[1] = a->status; out[2] = a->seq.total; out[3] = a->seq.identical;
    out[4] = a->seq.last_n; out[5] = a->sel_pcm; out[6] = a->sel_item; out[7] = a->rx.carrier;
    int n = a->seq.last_n < 16 ? a->seq.last_n : 16;
    memcpy(oct, a->seq.last, n);
    return n;
}

/* How V.8 went, answer side (softcall's log). o = [result, ms of caller signal heard during ANSam,
 * clean CMs seen, identical in a row, V.90 picked, item picked]; peer / sent = the CM and our JM as
 * 13 menu values (all 0 before a JM was built); oct = the last CM's octets (room for 32), returns how
 * many. result: 0 running, 1 done, 2 no usable CM, 3 no CJ after our JM, 4 nothing in common. */
int sv_sess_v8_result(void *h, long *o, int *peer, int *sent, uint8_t *oct)
{
    sv_sess *s = h; const v8_answer *a = &s->a;
    o[0] = s->stage != 0 && s->stage != 2 ? 1 : s->stage == 0 ? 0 : !a->nbits ? 2 : a->exchanged ? 4 : 3;
    o[1] = a->heard * 1000 / 8000; o[2] = a->seq.total; o[3] = a->seq.identical;
    o[4] = a->sel_pcm; o[5] = a->sel_item;
    menu_to_params(&a->peer, peer);
    menu_to_params(&a->sent, sent);
    memcpy(oct, a->seq.last, (size_t)a->seq.last_n);
    return a->seq.last_n;
}

/* ---- Line probing L1/L2 ---- */
#include "modem/probe.h"
void *sv_probe_tx_new(double amp) { probe_tx *t = malloc(sizeof *t); if (!t) return NULL; probe_tx_init(t, amp); return t; }
/* l1: per-sample flag (NULL = all L2) */
void sv_probe_tx_run(void *h, double *out, int n, const uint8_t *l1)
{
    for (int i = 0; i < n; i++) out[i] = probe_tx_sample(h, l1 ? l1[i] : 0);
}
void *sv_probe_rx_new(double min_pow) { probe_rx *r = malloc(sizeof *r); if (!r) return NULL; probe_rx_init(r, min_pow); return r; }
void sv_probe_rx_run(void *h, const double *in, int n) { for (int i = 0; i < n; i++) probe_rx_push(h, in[i]); }
/* out: [state, l1_at, l2_at, end_at, n1, n2] */
void sv_probe_rx_state(void *h, long *out)
{
    probe_rx *r = h;
    out[0] = r->state; out[1] = r->l1_at; out[2] = r->l2_at; out[3] = r->end_at; out[4] = r->n1; out[5] = r->n2;
}
/* d (doubles): [level_dbfs, freq_off, ppm, gain x21, snr x21, snr_eq x12 (rate-major, lo/hi)]
 * i (ints): [ok, nframes, from_l1, rate x12, preemph x12] */
void sv_probe_analyse(void *h, double gap_db, double *d, int *iv)
{
    probe_result res; probe_analyse(h, gap_db, &res);
    d[0] = res.level_dbfs; d[1] = res.freq_off; d[2] = res.ppm;
    for (int t = 0; t < PROBE_NT; t++) { d[3 + t] = res.gain_db[t]; d[3 + PROBE_NT + t] = res.snr_db[t]; }
    for (int i = 0; i < 6; i++)
        for (int c = 0; c < 2; c++) {
            d[3 + 2 * PROBE_NT + 2 * i + c] = res.snr_eq[i][c];
            iv[3 + 2 * i + c] = res.rate[i][c];
            iv[15 + 2 * i + c] = res.preemph[i][c];
        }
    iv[0] = res.ok; iv[1] = res.nframes; iv[2] = res.from_l1;
}
/* INFO1d/INFO1c bits from the receiver's measurement and the peer's INFO0a params[14] */
int sv_probe_info1(void *h, double gap_db, const int *peer_info0, uint8_t *bits)
{
    probe_result res; probe_analyse(h, gap_db, &res);
    info0_t peer; info0_from_params(&peer, peer_info0);
    info1c_t v; memset(&v, 0, sizeof v);
    probe_fill_info1(&res, &peer, &v);
    return info1c_pack(&v, bits);
}

/* ---- Phase 3 (V.90 9.3): digital-modem receiver, analogue-modem transmitter, DIL descriptor ---- */
#include "modem/phase3.h"
/* DIL as ints: [n, lsp, ltp, h x8, ref x8, ucode x255] + sp/tp bytes (128 each) */
static void dil_to_ints(const dil_t *d, int *p, uint8_t *sp, uint8_t *tp)
{
    p[0] = d->n; p[1] = d->lsp; p[2] = d->ltp;
    for (int i = 0; i < 8; i++) { p[3 + i] = d->h[i]; p[11 + i] = d->ref[i]; }
    for (int i = 0; i < DIL_MAX_N; i++) p[19 + i] = d->ucode[i];
    memcpy(sp, d->sp, 128); memcpy(tp, d->tp, 128);
}
static void dil_from_ints(dil_t *d, const int *p, const uint8_t *sp, const uint8_t *tp)
{
    memset(d, 0, sizeof *d);
    d->n = p[0]; d->lsp = p[1]; d->ltp = p[2];
    for (int i = 0; i < 8; i++) { d->h[i] = p[3 + i]; d->ref[i] = p[11 + i]; }
    for (int i = 0; i < DIL_MAX_N; i++) d->ucode[i] = p[19 + i];
    memcpy(d->sp, sp, 128); memcpy(d->tp, tp, 128);
}
int sv_dil_pack(const int *p, const uint8_t *sp, const uint8_t *tp, uint8_t *bits)
{
    dil_t d; dil_from_ints(&d, p, sp, tp); return dil_pack(&d, bits);
}
int sv_dil_parse(const uint8_t *bits, int avail, int *p, uint8_t *sp, uint8_t *tp)
{
    dil_t d; int r = dil_parse(bits, avail, &d);
    if (r > 0) dil_to_ints(&d, p, sp, tp);
    return r;
}
void *sv_p3rx_new(double S, double fc, double min_pow) { p3rx *r = malloc(sizeof *r); if (!r) return NULL; p3rx_init(r, S, fc, min_pow); return r; }
void sv_p3rx_run(void *h, const double *in, int n) { for (int i = 0; i < n; i++) p3rx_push(h, in[i]); }
/* out: [state, s_at, rev_at, st, trn0, m, ja_at, dil_count, nh] ; d: [pp_snr, snr] */
void sv_p3rx_info(void *h, long *out, double *d)
{
    p3rx *r = h;
    out[0] = r->state; out[1] = r->s_at; out[2] = r->rev_at; out[3] = r->st; out[4] = r->trn0;
    out[5] = r->m; out[6] = r->ja_at; out[7] = r->dil_count; out[8] = r->nh;
    d[0] = r->pp_snr; d[1] = p3rx_snr(r);
}
void sv_p3rx_dil(void *h, int *p, uint8_t *sp, uint8_t *tp) { dil_to_ints(&((p3rx *)h)->dil, p, sp, tp); }
void *sv_p3a_new(double S, double fc, double amp, int ntrn, const int *p, const uint8_t *sp, const uint8_t *tp)
{
    dil_t d; dil_from_ints(&d, p, sp, tp);
    p3a_tx *t = malloc(sizeof *t); if (!t) return NULL; p3a_tx_init(t, S, fc, amp, ntrn, &d); return t;
}
void sv_p3a_run(void *h, double *out, int n) { for (int i = 0; i < n; i++) out[i] = p3a_tx_sample(h); }
int sv_ucode_linear(int u) { return ucode_linear(u); }
/* jd: [rates, cp16, reneg16, lookahead] */
int sv_jd_pack(const int *p, uint8_t *bits) { jd_t v = { (uint32_t)p[0], p[1], p[2], p[3] }; return jd_pack(&v, bits); }
int sv_jd_parse(const uint8_t *bits, int avail, int *p)
{
    jd_t v; int r = jd_parse(bits, avail, &v);
    if (r > 0) { p[0] = (int)v.rates; p[1] = v.cp16; p[2] = v.reneg16; p[3] = v.lookahead; }
    return r;
}
void *sv_p3d_new(double S, double fc, int uinfo, long rtd, double amp) { p3d *d = malloc(sizeof *d); if (!d) return NULL; p3d_init(d, S, fc, uinfo, rtd, amp); return d; }
void sv_p3d_run(void *h, const double *rx, double *tx, int n) { p3d_run(h, rx, tx, n); }
/* out: [state, n_s, n_rev, jd_sent, dil_reps, dil_syms, rx state, dil_count, trn1d_at] ; d: scale */
void sv_p3d_info(void *h, long *out, double *d)
{
    p3d *p = h;
    out[0] = p->state; out[1] = p->rx.n_s; out[2] = p->rx.n_rev; out[3] = p->jd_sent; out[4] = p->dil_reps;
    out[5] = p->dil_syms; out[6] = p->rx.state; out[7] = p->rx.dil_count; out[8] = p->trn1d_at;
    d[0] = p->scale;
}
void *sv_p3d_rx(void *h) { return &((p3d *)h)->rx; }
void sv_p3a_cmd(void *h, int kind, int nsym, int flush) { p3a_cmd(h, kind, nsym, flush); }
/* raw decoded (descrambled) bit stream of a p3rx: returns nbits, *base = absolute index of bits[0] */
int sv_p3rx_bits(void *h, uint8_t *out, int max, long *base)
{
    p3rx *r = h; int n = r->nbits < max ? r->nbits : max;
    memcpy(out, r->bits + r->nbits - n, n); *base = r->bits_base + r->nbits - n; return n;
}

/* ================= phase 4 ================= */
void *sv_sess_p4(void *h) { return &((sv_sess *)h)->p4; }
long sv_sess_p4_start(void *h) { return ((sv_sess *)h)->p4_start; }
void sv_sess_set_up_max(void *h, int drn) { ((sv_sess *)h)->up_max = drn; }
/* the same during a call, from the thread that runs the session: holds from the next renegotiation or
 * retrain on (sv_sess_reneg / sv_sess_retrain) */
void sv_sess_limit_up(void *h, int drn)
{
    sv_sess *s = h;
    s->up_max = drn < 2 ? 2 : drn > 14 ? 14 : drn;
    if (s->stage == 4) s->p4.up_max = s->up_meas >= 2 && s->up_meas < s->up_max ? s->up_meas : s->up_max;
    else if (s->stage == 5) s->v34.max_rx = s->up_max;
}
/* states: 16, 32 or 64; before the call */
void sv_sess_set_up_trellis(void *h, int states) { ((sv_sess *)h)->up_trellis = states == 64 ? 2 : states == 32 ? 1 : 0; }
void sv_sess_set_jd_lookahead(void *h, int ld) { ((sv_sess *)h)->jd_lookahead = ld < 0 || ld > 3 ? 0 : ld; }
void sv_sess_set_v34_auto(void *h, int on) { ((sv_sess *)h)->v34_auto = on; }
/* client (V.90 analogue modem): answer INFO1d with a V.34 INFO1a, i.e. fall back to V.34 (9.2.2.1.9) */
void sv_sess_set_client_v34(void *h, int on) { ((sv_sess *)h)->client_v34 = on; ((sv_sess *)h)->p2.v34_info1a = on; }
/* experiment: ask the client to transmit dB quieter (INFO1d minimum power reduction, 0-7) */
void sv_sess_set_info1_pwr_red(void *h, int db) { sv_sess *s = h; s->info1_pwr_red = s->p2.info1_pwr_red = db; }
void sv_sess_set_info1_add_pwr_red(void *h, int db) { sv_sess *s = h; s->info1_add_pwr_red = s->p2.info1_add_pwr_red = db; }
/* experiment: cap the INFO1d projected rate for symbol rate sidx (0..5) at drn x 2400 (0 = no cap) */
void sv_sess_set_info1_cap(void *h, int sidx, int drn)
{
    sv_sess *s = h;
    if (sidx >= 0 && sidx < 6) s->info1_cap[sidx] = s->p2.info1_cap[sidx] = drn;   /* phase2_init (after V.8) clears p2 */
}

/* experiment: INFO1d carrier for symbol rate sidx (0..4): 0 = the probe picks, 1 = low, 2 = high */
void sv_sess_set_info1_carrier(void *h, int sidx, int which)
{
    sv_sess *s = h;
    if (sidx >= 0 && sidx < 6) s->info1_carrier[sidx] = s->p2.info1_carrier[sidx] = which;
}

/* cp ints: [is_cp, drn, silence, sr, ack, alaw, rates, ld, rms, a1, a2, b1, b2, cidx0..5, codec_diff,
 * nconst] (21); masks: 12 x 128 */
static void cp_to_ints(const cp_t *c, int *p, uint8_t *masks)
{
    int v[21] = { c->is_cp, c->drn, c->silence, c->sr, c->ack, c->alaw, c->rates, c->ld, c->rms,
                  c->a1, c->a2, c->b1, c->b2, c->cidx[0], c->cidx[1], c->cidx[2], c->cidx[3],
                  c->cidx[4], c->cidx[5], c->codec_diff, c->nconst };
    memcpy(p, v, sizeof v);
    if (masks) memcpy(masks, c->mask, sizeof c->mask);
}
static void cp_from_ints(cp_t *c, const int *p, const uint8_t *masks)
{
    memset(c, 0, sizeof *c);
    c->is_cp = p[0]; c->drn = p[1]; c->silence = p[2]; c->sr = p[3]; c->ack = p[4]; c->alaw = p[5];
    c->rates = p[6]; c->ld = p[7]; c->rms = p[8]; c->a1 = p[9]; c->a2 = p[10]; c->b1 = p[11]; c->b2 = p[12];
    for (int i = 0; i < 6; i++) c->cidx[i] = p[13 + i];
    c->codec_diff = p[19]; c->nconst = p[20];
    memcpy(c->mask, masks, sizeof c->mask);
}
int sv_cp_pack(const int *p, const uint8_t *masks, uint8_t *bits) { cp_t c; cp_from_ints(&c, p, masks); return cp_pack(&c, bits); }
int sv_cp_parse(const uint8_t *bits, int avail, int *p, uint8_t *masks)
{
    cp_t c; int r = cp_parse(bits, avail, &c);
    if (r > 0) cp_to_ints(&c, p, masks);
    return r;
}
/* mp ints: [type, drn, trellis, nonlin, shaping, ack, rates, h0..h5] (13) */
int sv_mp_pack(const int *p, uint8_t *bits, int D)
{
    mp_t m = { p[0], p[1], p[2], p[3], p[4], p[5], p[6], { p[7], p[8], p[9], p[10], p[11], p[12] } };
    return mp_pack(&m, bits, D);
}
int sv_mp_parse(const uint8_t *bits, int avail, int *p)
{
    mp_t m; int r = mp_parse(bits, avail, &m);
    if (r > 0) { int v[13] = { m.type, m.drn, m.trellis, m.nonlin, m.shaping, m.ack, m.rates,
                               m.h[0], m.h[1], m.h[2], m.h[3], m.h[4], m.h[5] }; memcpy(p, v, sizeof v); }
    return r;
}
/* PCM encoder: masks = 6 x 128 */
void *sv_pe_new(int K, int Sr, int ld, const uint8_t *masks, int a1, int a2, int b1, int b2)
{
    const uint8_t *m[6];
    for (int i = 0; i < 6; i++) m[i] = masks + 128 * i;
    pcm_enc *e = malloc(sizeof *e); if (!e) return NULL;
    if (!pcm_enc_init(e, K, Sr, ld, m, a1, a2, b1, b2)) { free(e); return NULL; }
    return e;
}
void sv_pe_reset(void *h) { pcm_enc_reset(h); }
/* push nframes x D bits, pop whatever is ready into ucode/sign (6 per frame); returns frames popped */
int sv_pe_run(void *h, const uint8_t *bits, int nframes, int *ucode, int *sign, int flush)
{
    pcm_enc *e = h; int D = pcm_enc_D(e), out = 0;
    for (int f = 0; f < nframes; f++) {
        pcm_enc_push(e, bits + f * D);
        while (pcm_enc_pop(e, ucode + 6 * out, sign + 6 * out, 0)) out++;
    }
    if (flush) while (pcm_enc_pop(e, ucode + 6 * out, sign + 6 * out, 1)) out++;
    return out;
}

/* phase 3 followed by phase 4 (the Session's stages 3-4 without V.8 / phase 2), for simulation */
typedef struct { p3d p3; p4d p4; int stage, up_max; long p4_start, n; echo_c ec; int use_ec, v42; } sv_p34;
void *sv_p34_new(double S, double fc, int uinfo, long rtd, double amp, int up_max)
{
    sv_p34 *x = calloc(1, sizeof *x); if (!x) return NULL;
    p3d_init(&x->p3, S, fc, uinfo, rtd, amp);
    x->up_max = up_max; x->p4_start = -1;
    ec_init(&x->ec); x->use_ec = 1;
    return x;
}
void sv_p34_free(void *h) { sv_p34 *x = h; if (x) p3rx_free_logs(&x->p3.rx); free(h); }
void sv_p34_run(void *h, const double *rx, double *tx, int n)
{
    sv_p34 *x = h;
    for (int i = 0; i < n; i++, x->n++) {
        double rc = x->use_ec ? ec_process(&x->ec, rx[i], x->stage == 0 && ec_train_now(&x->p3)) : rx[i];
        if (x->stage == 0) {
            p3d_run(&x->p3, &rc, tx + i, 1);
            if (x->p3.state == P3D_DONE) {
                p4d_init(&x->p4, &x->p3.rx, x->p3.uinfo, x->p3.scale, x->p3.rtd, x->up_max);
                x->stage = 1; x->p4_start = x->n + 1;
                if (x->v42) p4d_enable_v42(&x->p4, x->v42 >= 2);
            } else if (x->p3.state == P3D_FAILED) x->stage = 2;
        } else if (x->stage == 1) p4d_run(&x->p4, &rc, tx + i, 1);
        else tx[i] = 0.0;
        ec_tx(&x->ec, tx[i]);
    }
}
void *sv_p34_p3(void *h) { return &((sv_p34 *)h)->p3; }
void *sv_p34_p4(void *h) { return &((sv_p34 *)h)->p4; }
long sv_p34_p4_start(void *h) { return ((sv_p34 *)h)->p4_start; }

/* out: [state, cpt_ok, cp_ok, mp_sent, mpp_sent, err, cpt_at, cp_at, cpp_at, e_at, mp_at, ed_at,
 *       b1d_at, data_at, n, k, renegs, rdbar_at, rephase x10] (19) */
void sv_p4d_info(void *h, long *out)
{
    p4d *d = h;
    long v[19] = { d->state, d->cpt_ok, d->cp_ok, d->mp_sent, d->mpp_sent, d->err, d->cpt_at, d->cp_at,
                   d->cpp_at, d->e_at, d->mp_at, d->ed_at, d->b1d_at, d->data_at, d->n, d->k,
                   d->renegs, d->rdbar_at, (long)(d->rephase_deg * 10) };
    memcpy(out, v, sizeof v);
}
/* which: 0 = CPt, 1 = latest CP; returns 1 if present */
int sv_p4d_cp(void *h, int which, int *p, uint8_t *masks)
{
    p4d *d = h;
    if (which == 0 ? !d->cpt_ok : !d->cp_ok) return 0;
    cp_to_ints(which == 0 ? &d->cpt : &d->cp, p, masks);
    return 1;
}
/* What the V.90 client asked of us at the start of the call, one readable line per part (softcall's detailed
 * log; the test disc's clean / noisy starts). After phase 3: 0 INFO1a and ranging, 1 INFO1d as we sent it,
 * 2 the DIL descriptor (Ja), 3 its Ucodes in hex, 4 our phase 3 timing. After phase 4: 5 CPt, 6 CP. Returns 0
 * when that part does not exist. */
static uint32_t req_sum(uint32_t h, const uint8_t *b, int n)       /* FNV-1a: "same as the last call?" */
{
    for (int i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}
static int req_cp(const cp_t *c, char *buf, size_t cap)
{
    size_t o = (size_t)snprintf(buf, cap, "drn %d, Sr %d, ld %d, rms %d, filter %d %d %d %d, intervals %d%d%d%d%d%d, points",
                                c->drn, c->sr, c->ld, c->rms, c->a1, c->a2, c->b1, c->b2, c->cidx[0], c->cidx[1],
                                c->cidx[2], c->cidx[3], c->cidx[4], c->cidx[5]);
    for (int k = 0; k < c->nconst && k < CP_MAX_CONST && o < cap; k++) {
        int m = 0, top = 0;
        for (int u = 0; u < 128; u++) if (c->mask[k][u]) { m++; top = u; }
        o += (size_t)snprintf(buf + o, cap - o, " %d (top %d, sum %08x)", m, top, (unsigned)req_sum(2166136261u, c->mask[k], 128));
    }
    return 1;
}
int sv_sess_requests(void *h, int part, char *buf, size_t cap)
{
    const sv_sess *s = h; const phase2 *p = &s->p2; const p3d *d = &s->p3; const dil_t *q = &d->rx.dil;
    if (!cap) return 0;
    buf[0] = 0;
    if (part == 0 && p->peer1_frames > 0 && p->peer1_n == INFO1A_BITS && info1a_mode(p->peer1_bits) == INFO1A_V90_CODE) {
        info1av_t a; info1av_unpack(&a, p->peer1_bits);
        snprintf(buf, cap, "INFO1a: UINFO %d, upload rate %d, MD %d, frequency offset %d; round trip %ld samples, "
                 "%d phase 2 recoveries", a.uinfo, a.sr_a2c, a.md_len, a.freq_offset, p->rtd, p->recoveries);
        return 1;
    }
    if (part == 1 && p->info1_n == INFO1C_BITS) {
        info1c_t c; info1c_unpack(&c, p->info1_bits);
        size_t o = (size_t)snprintf(buf, cap, "our INFO1d: power reduction %d + %d, MD %d, offset %d, carrier/pre-emphasis/rate",
                                    c.min_pwr_red, c.add_pwr_red, c.md_len, c.freq_offset);
        for (int i = 0; i < 6 && o < cap; i++)
            o += (size_t)snprintf(buf + o, cap - o, " %d/%d/%d", c.r[i].hi_carrier, c.r[i].preemph, c.r[i].max_rate);
        return 1;
    }
    if (part == 2 && d->rx.dil_count > 0) {
        uint32_t sg = req_sum(req_sum(2166136261u, q->sp, q->lsp), q->tp, q->ltp);
        snprintf(buf, cap, "Ja: %d DIL segments, Lsp %d, Ltp %d, patterns %08x, H %d %d %d %d %d %d %d %d, REF %d %d %d %d "
                 "%d %d %d %d", q->n, q->lsp, q->ltp, (unsigned)sg, q->h[0], q->h[1], q->h[2], q->h[3], q->h[4], q->h[5],
                 q->h[6], q->h[7], q->ref[0], q->ref[1], q->ref[2], q->ref[3], q->ref[4], q->ref[5], q->ref[6], q->ref[7]);
        return 1;
    }
    if (part == 3 && d->rx.dil_count > 0) {
        size_t o = (size_t)snprintf(buf, cap, "Ja Ucodes: ");
        for (int i = 0; i < q->n && i < DIL_MAX_N && o < cap; i++)
            o += (size_t)snprintf(buf + o, cap - o, "%02x", (unsigned)q->ucode[i]);
        return 1;
    }
    if (part == 4) {
        snprintf(buf, cap, "phase 3: TRN1d from %ld (phase 3 at %ld, call sample mod 6 = %ld), %d Jd, %ld DIL symbols, "
                 "%d times through, scale %.4f", d->trn1d_at, s->p3_start, (s->p3_start + d->trn1d_at) % 6, d->jd_sent,
                 d->dil_syms, d->dil_reps, d->scale);
        return 1;
    }
    if (part == 5 && s->p4.cpt_ok) return req_cp(&s->p4.cpt, buf, cap);
    if (part == 6 && s->p4.cp_ok) return req_cp(&s->p4.cp, buf, cap);
    return 0;
}
/* encoder parameters in use: [K, S, Sr, ld, M0..M5] */
void sv_p4d_enc(void *h, int *out)
{
    pcm_enc *e = &((p4d *)h)->enc;
    out[0] = e->K; out[1] = e->S; out[2] = e->Sr; out[3] = e->ld;
    for (int i = 0; i < 6; i++) out[4 + i] = e->M[i];
}
void *sv_p4d_rx(void *h) { return ((p4d *)h)->rx; }
void sv_p3a_set_bits(void *h, int slot, const uint8_t *bits, int n) { p3a_set_bits(h, slot, bits, n); }
double sv_p3rx_mse_all(void *h) { return ((p3rx *)h)->mse_all; }
/* echo canceller: [d0, trained samples, ERLE dB] ; set use */
void sv_sess_ec(void *h, double *out) { echo_c *e = &((sv_sess *)h)->ec; out[0] = e->d0; out[1] = e->trained; out[2] = ec_erle_db(e); }
void sv_sess_use_ec(void *h, int on) { ((sv_sess *)h)->use_ec = on; }
/* follow slow echo changes in data mode (default off) */
void sv_sess_set_ec_track(void *h, int on)
{
    ((sv_sess *)h)->ec_track = on != 0;
    if (on && !((sv_sess *)h)->slip) ((sv_sess *)h)->slip = calloc(1, sizeof(slip_t));
}
/* dropouts in data mode: [seen, put right, samples lost in receiving, samples the device added in sending (last one, mod 2240)] */
void sv_sess_slip_info(void *h, long *o)
{
    slip_t *p = ((sv_sess *)h)->slip;
    o[0] = p ? p->tries : 0; o[1] = p ? p->fixes : 0; o[2] = p ? p->rx_slip : 0; o[3] = p ? p->tx_extra : 0;
}
/* [size of the correction / size of the filter, blocks used, blocks thrown away, updates, resets] */
void sv_sess_ec_track_info(void *h, double *out)
{
    const echo_c *e = &((sv_sess *)h)->ec;
    double c = 0.0, w = 0.0;
    for (int i = 0; i < EC_TRK; i++) c += e->trk.c[i] * e->trk.c[i];
    for (int i = 0; i < EC_TAPS; i++) w += e->w[i] * e->w[i];
    out[0] = w > 0 ? sqrt(c / w) : 0.0; out[1] = e->trk.blocks; out[2] = e->trk.dropped;
    out[3] = e->trk.solves; out[4] = e->trk.resets;
}
/* diagnostics: the echo canceller's taps (EC_TAPS) and tap-0 delay; returns EC_TAPS */
int sv_sess_ec_taps(void *h, double *w, int *d0) { echo_c *e = &((sv_sess *)h)->ec; memcpy(w, e->w, sizeof e->w); *d0 = e->d0; return EC_TAPS; }
void sv_p34_ec(void *h, double *out) { echo_c *e = &((sv_p34 *)h)->ec; out[0] = e->d0; out[1] = e->trained; out[2] = ec_erle_db(e); }
/* diagnostics: decided 4-point symbols z for symbol indices [m0, m0 + n) (ring of 65536) */
void sv_p3rx_z(void *h, long m0, int n, uint8_t *out) { p3rx *r = h; for (int i = 0; i < n; i++) out[i] = r->zr[(m0 + i) & 0xFFFF]; }
long sv_p3rx_m(void *h) { return ((p3rx *)h)->m; }
void sv_p34_set_ec(void *h, int on) { ((sv_p34 *)h)->use_ec = on; }
void sv_sess_set_cidx_rev(void *h, int on) { ((sv_sess *)h)->cidx_rev = on; }
/* cap the downstream rate offered in Jd: rates 28000 + i * 8000/6 <= max_bps */
void sv_sess_set_down_max(void *h, int max_bps)
{
    uint32_t m = 0;
    for (int i = 0; i < JD_NRATES; i++) if (28000 + i * 8000 / 6 <= max_bps) m |= 1u << i;
    ((sv_sess *)h)->jd_rates = max_bps > 0 ? (m ? m : 1u) : 0;
    ((sv_sess *)h)->down_max = max_bps > 0 ? max_bps : 0;
}
/* data mode: queue bytes to send (phase 4 DATA); returns accepted. info: [queued, sent] */
int sv_sess_write(void *h, const uint8_t *buf, int n)
{
    sv_sess *s = h;
    return s->stage == 4 ? p4d_write(&s->p4, buf, n) : s->stage == 5 && v34p_data(&s->v34) ? v34p_write(&s->v34, buf, n) : 0;
}
/* data mode: bytes received (V.90 phase 4 or V.34) */
int sv_sess_read(void *h, uint8_t *buf, int max)
{
    sv_sess *s = h;
    return s->stage == 4 ? p4d_read(&s->p4, buf, max) : s->stage == 5 ? v34p_read(&s->v34, buf, max) : 0;
}
void sv_sess_txq(void *h, long *out)
{
    sv_sess *s = h;
    if (s->stage == 5) { v34p *v = &s->v34; out[0] = v34p_queued(v); out[1] = v->ec ? v->lapm.bytes_out : v->bytes_sent; return; }
    p4d *d = &s->p4; out[0] = p4d_queued(d); out[1] = d->ec ? d->lapm.bytes_out : d->bytes_sent;
}
void *sv_sess_v34(void *h) { return &((sv_sess *)h)->v34; }
long sv_sess_v34_start(void *h) { return ((sv_sess *)h)->v34_start; }
/* V.42 in data mode (set before phase 4): 1 = V.42, 2 = V.42 + V.42bis; info: see v42_info (phase -1 = off) */
void sv_sess_set_v42(void *h, int on) { ((sv_sess *)h)->v42 = on; }
/* experiment: TRN1d length in symbols (2040 .. 32000; 0 = 2040) */
void sv_sess_set_trn1d(void *h, int len) { ((sv_sess *)h)->trn1d_len = len; }
/* experiment: TRN2d length at start-up in symbols (2040 .. 15996; 0 = 4080) */
void sv_sess_set_trn2d(void *h, int len) { ((sv_sess *)h)->trn2d_len = len; }
/* renegotiation TRN2d symbols (multiple of 6, <= 2 s = 15996; 0 = default) - applies from phase 4 on */
void sv_sess_set_rtrn2d(void *h, int len) { sv_sess *s = h; s->rtrn2d_len = len >= 0 && len <= 15996 ? len / 6 * 6 : 0; s->p4.rtrn2d_len = s->rtrn2d_len; }
/* ask for a rate renegotiation from our side (safe while another thread runs the session) */
int sv_sess_reneg(void *h)
{
    sv_sess *s = h;
    if (s->stage == 5) return v34p_reneg(&s->v34);
    if (s->stage != 4 || s->p4.state != P4D_DATA) return 0;
    s->p4.reneg_request = 1;
    return 1;
}
/* V.34 data mode (stage 5): clear the call down from our side (11.7; safe while another thread runs the
 * session); 1 if started. The V.90 server cannot initiate one yet. */
int sv_sess_cleardown(void *h)
{
    sv_sess *s = h;
    if (s->stage == 5) return v34p_cleardown(&s->v34);
    /* V.90 9.7: a renegotiation from our side whose MP carries data rate 0; the client answers with a CP
     * of rate 0 (p4 err 4) or drops its carrier. Without it the Lenovo logged RETRAIN FAILURE at every
     * hang-up (it saw the carrier vanish and tried once to retrain). */
    if (s->stage == 4 && s->p4.state == P4D_DATA && !s->p4.clearing) {
        s->p4.clearing = 1;
        s->p4.reneg_request = 1;
        return 1;
    }
    return 0;
}
/* replays: V.42 takes the client's I frames without checking acknowledgements (see v42.monitor) */
void sv_sess_set_v42_monitor(void *h, int on) { ((sv_sess *)h)->v42_monitor = on; }
void sv_sess_v42_info(void *h, long *out)
{
    sv_sess *s = h;
    if (s->stage == 4 && s->p4.ec) v42_info(&s->p4.lapm, out);
    else if (s->stage == 5 && s->v34.ec) v42_info(&s->v34.lapm, out);
    else out[0] = -1;
}

/* ---- standalone V.42 entity (tests: two of them back to back, or against spandsp) ---- */
void *sv_v42_new(int originator) { v42 *v = malloc(sizeof *v); if (v) v42_init(v, originator); return v; }
void sv_v42_free(void *h) { free(h); }
void sv_v42_set_time(void *h, double t) { v42_set_time(h, t); }
void sv_v42_tx_bits(void *h, uint8_t *out, int n) { for (int i = 0; i < n; i++) out[i] = (uint8_t)v42_tx_bit(h); }
void sv_v42_rx_bits(void *h, const uint8_t *in, int n) { for (int i = 0; i < n; i++) v42_rx_bit(h, in[i] & 1); }
int sv_v42_write(void *h, const uint8_t *buf, int n) { return v42_write(h, buf, n); }
int sv_v42_read(void *h, uint8_t *buf, int max) { return v42_read(h, buf, max); }
long sv_v42_queued(void *h) { return v42_queued(h); }
void sv_v42_disconnect(void *h) { v42_disconnect(h); }
void sv_v42_set_comp(void *h, int want, int max_n2, int max_n7) { v42_set_comp(h, want, max_n2, max_n7); }

/* ---- standalone V.42bis codec (tests) ---- */
void *sv_v42bis_enc_new(int n2, int n7, int force) { v42bis_enc *e = malloc(sizeof *e); if (e) { v42bis_enc_init(e, n2, n7); e->force = force; } return e; }
int sv_v42bis_encode(void *h, const uint8_t *in, int n, uint8_t *out, int max) { return v42bis_encode(h, in, n, out, max); }
int sv_v42bis_flush(void *h, uint8_t *out, int max) { return v42bis_flush(h, out, max); }
void *sv_v42bis_dec_new(int n2, int n7) { v42bis_dec *d = malloc(sizeof *d); if (d) v42bis_dec_init(d, n2, n7); return d; }
int sv_v42bis_decode(void *h, const uint8_t *in, int n, uint8_t *out, int max) { return v42bis_decode(h, in, n, out, max); }
/* encoder: [mode compressed, c2, ecm, etm, flushes]; decoder: [mode compressed, c2, error] */
void sv_v42bis_enc_info(void *h, long *o) { v42bis_enc *e = h; o[0] = e->compressed; o[1] = e->c2; o[2] = e->ecm; o[3] = e->etm; o[4] = e->flushes; }
void sv_v42bis_dec_info(void *h, long *o) { v42bis_dec *d = h; o[0] = d->compressed; o[1] = d->c2; o[2] = d->error; }
void sv_v42_info(void *h, long *out) { v42_info(h, out); }
void sv_v42_config(void *h, double t400, double t401, int n400, int want_n401, int want_k)
{
    v42 *v = h;
    if (t400 > 0) v->t400 = t400;
    if (t401 > 0) v->t401 = t401;
    if (n400 > 0) v->n400 = n400;
    if (want_n401 > 0) v->want_n401 = want_n401;
    if (want_k > 0) v->want_k = want_k;
}
void sv_p34_set_v42(void *h, int on) { ((sv_p34 *)h)->v42 = on; }
/* tests: bits straight into the V.42 receiver (stands in for the upstream decoder) */
void sv_p34_v42_inject(void *h, const uint8_t *bits, int n) { sv_p34 *x = h; for (int i = 0; i < n; i++) v42_rx_bit(&x->p4.lapm, bits[i] & 1); }
void sv_p34_v42_info(void *h, long *out) { sv_p34 *x = h; if (x->stage == 1 && x->p4.ec) v42_info(&x->p4.lapm, out); else out[0] = -1; }
int sv_p34_write(void *h, const uint8_t *buf, int n) { sv_p34 *x = h; return x->stage == 1 ? p4d_write(&x->p4, buf, n) : 0; }
void sv_sess_set_rd_ucode(void *h, int u) { ((sv_sess *)h)->rd_ucode = u; }

/* ---- data-mode symbol log of a p3rx (offline decoding / diagnostics) ---- */
void sv_p3rx_ylog_enable(void *h, long cap)
{
    p3rx *r = h;
    free(r->ylog);
    r->ylog = cap > 0 ? calloc((size_t)cap, sizeof(cplx)) : NULL;
    r->ylog_cap = cap; r->ylog_n = 0;
}
/* copies up to max logged symbols as re/im pairs; out2: [n logged, m0, ones20_m, ones20_odd] */
long sv_p3rx_ylog(void *h, double *reim, long max, long *out)
{
    p3rx *r = h;
    long n = r->ylog_n < max ? r->ylog_n : max;
    for (long i = 0; i < n; i++) { reim[2 * i] = creal(r->ylog[i]); reim[2 * i + 1] = cimag(r->ylog[i]); }
    out[0] = r->ylog_n; out[1] = r->ylog_m0; out[2] = r->ones20_m; out[3] = r->ones20_odd;
    return n;
}

/* per-symbol data-mode loop trace (P3_DT doubles per symbol, layout in phase3.c symbol()) */
void sv_p3rx_dt_enable(void *h, long cap, int withx)
{
    p3rx *r = h;
    free(r->dt);
    r->dt = cap > 0 ? calloc((size_t)cap * P3_DT, sizeof(double)) : NULL;
    free(r->dtx);
    r->dtx = cap > 0 && withx ? calloc((size_t)cap * P3_EQ_TAPS, sizeof(cplx)) : NULL;
    r->dt_cap = cap; r->dt_n = 0;
}
long sv_p3rx_dt(void *h, double *out, long max)
{
    p3rx *r = h;
    long n = r->dt_n < max ? r->dt_n : max;
    memcpy(out, r->dt, (size_t)n * P3_DT * sizeof(double));
    return n;
}
/* the logged input vectors as re/im, P3_EQ_TAPS per symbol (first eq.n used); returns eq.n */
int sv_p3rx_dtx(void *h, double *reim, long max)
{
    p3rx *r = h;
    long n = r->dt_n < max ? r->dt_n : max;
    if (r->dtx) memcpy(reim, r->dtx, (size_t)n * P3_EQ_TAPS * sizeof(cplx));
    return r->eq.n;
}
int sv_p3rx_eq_maxtaps(void) { return P3_EQ_TAPS; }
/* data-mode timing loop: [whole-tap shifts, collapse freezes, symbols still frozen] */
void sv_p3rx_tguard(void *h, long *out) { p3rx *r = h; out[0] = r->t_shifts; out[1] = r->t_freezes; out[2] = r->t_hold; }

double sv_v34rx_delay(void *h);
/* ---- upstream V.34 data receiver (p4d) ----
 * out: [on, rate, snr dB, 2D symbols, bits, chars, framing (deleted stop bits), bad frames, b, K, M, L,
 *       starts, gain, timing shifts, receive SNR at MP, drn that SNR supports, mean Viterbi decision delay ms] (18) */
void sv_p4d_up_info(void *h, double *out)
{
    p4d *d = h; v34rx *v = &d->up;
    double o[18] = { d->up_on, d->up_rate, d->up_on ? v34rx_snr(v) : 0, v->n, v->nout, v->nch, v->ch_framing,
                     v->nerr_frames, v->b, v->K, v->M, v->L, d->up_starts, v->g, d->rx->t_shifts,
                     d->up_snr_db, d->up_snr_cap, d->up_on ? 2000.0 * sv_v34rx_delay(v) / v->S : 0 };
    memcpy(out, o, sizeof o);
}
int sv_p4d_read(void *h, uint8_t *buf, int max) { return p4d_read(h, buf, max); }
/* newest decoded upstream bits: returns count, *base = absolute index of out[0] */
long sv_p4d_up_bits(void *h, uint8_t *out, long max, long *base)
{
    v34rx *v = &((p4d *)h)->up;
    long n = v->nout < max ? v->nout : max;
    if (n > V34RX_OUT) n = V34RX_OUT;
    for (long i = 0; i < n; i++) out[i] = v->out[(v->nout - n + i) & (V34RX_OUT - 1)];
    *base = v->nout - n;
    return n;
}
/* newest received upstream points (grid units, re/im pairs): returns count, *base = symbol index of the first */
static long up_syms(v34rx *v, double *reim, long max, long *base);
long sv_p4d_up_syms(void *h, double *reim, long max, long *base) { return up_syms(&((p4d *)h)->up, reim, max, base); }
/* the same on a v34p's data receiver (sv_sess_v34 / sv_v34p_core) */
long sv_v34p_up_syms(void *h, double *reim, long max, long *base) { return up_syms(&((v34p *)h)->up, reim, max, base); }
static long up_syms(v34rx *v, double *reim, long max, long *base)
{
    long n = v->n < max ? v->n : max;
    if (n > V34RX_ZLOG) n = V34RX_ZLOG;
    for (long i = 0; i < n; i++) {
        long k = (v->n - n + i) & (V34RX_ZLOG - 1);
        reim[2 * i] = v->zlog[k][0]; reim[2 * i + 1] = v->zlog[k][1];
    }
    *base = v->n - n;
    return n;
}
/* standalone receiver for tests: feed 2D points in grid units divided by g */
void *sv_v34rx_new(int rate, int sidx) { v34rx *v = calloc(1, sizeof *v); if (!v) return NULL; if (!v34rx_init(v, rate, sidx)) { free(v); return NULL; } return v; }
void sv_v34rx_set_trellis(void *h, int states) { v34rx_set_trellis(h, states); }
void sv_v34rx_run(void *h, const double *reim, int n, double *ref)
{
    for (int i = 0; i < n; i++) {
        cplx r, y = reim[2 * i] + I * reim[2 * i + 1];
        v34rx_sym(h, y, &r);
        if (ref) { ref[2 * i] = creal(r); ref[2 * i + 1] = cimag(r); }
    }
}
/* mean Viterbi decision delay in 4D symbols (early decisions where the survivors merge) */
double sv_v34rx_delay(void *h) { v34rx *v = h; return v->dly_n ? (double)v->dly_sum / v->dly_n : 0; }
double sv_p4d_up_delay(void *h) { return sv_v34rx_delay(&((p4d *)h)->up); }
double sv_v34p_up_delay(void *h) { return sv_v34rx_delay(&((v34p *)h)->up); }
long sv_v34rx_bits(void *h, uint8_t *out, long max) { v34rx *v = h; long n = v->nout < max ? v->nout : max; for (long i = 0; i < n; i++) out[i] = v->out[i & (V34RX_OUT - 1)]; return n; }
/* params: [R, J, P, N, b, r, K, M, q, L, swp, g x1000, e_avg x1000] */
void sv_v34rx_params(void *h, long *o)
{
    v34rx *v = h;
    long p[13] = { v->R, v->J, v->P, v->N, v->b, v->r, v->K, v->M, v->q, v->L, v->swp, (long)(v->g * 1000), (long)(v->e_avg * 1000) };
    memcpy(o, p, sizeof p);
}
/* ---- V.34 data transmitter ---- */
void *sv_v34tx_new(int rate, int sidx, int trellis, int expanded, const int *h, int nonlin, int answer)
{
    v34tx *t = calloc(1, sizeof *t); if (!t) return NULL;
    if (!v34tx_init(t, rate, sidx, trellis, expanded, h, nonlin, answer)) { free(t); return NULL; }
    return t;
}
typedef struct { const uint8_t *b; long n, pos; } bitsrc_t;
static int bitsrc_get(void *c) { bitsrc_t *s = c; return s->pos < s->n ? s->b[s->pos++] : 1; }
/* encode nframes mapping frames from bits (1s once they run out); out = 16 doubles per frame (re, im
 * of 8 symbols, grid units). Returns the number of bits taken. */
long sv_v34tx_frames(void *h, const uint8_t *bits, long nbits, int nframes, double *out)
{
    bitsrc_t s = { bits, nbits, 0 };
    for (int f = 0; f < nframes; f++) {
        cplx o[8];
        v34tx_frame(h, bitsrc_get, &s, o);
        for (int k = 0; k < 8; k++) { out[16 * f + 2 * k] = creal(o[k]); out[16 * f + 2 * k + 1] = cimag(o[k]); }
    }
    return s.pos;
}
/* params: [R, J, P, N, b, r, K, M, q, L, swp, w, trellis, g x1000, e_avg x1000] */
void sv_v34tx_params(void *h, long *o)
{
    v34tx *t = h;
    long p[15] = { t->R, t->J, t->P, t->N, t->b, t->r, t->K, t->M, t->q, t->L, t->swp, t->w, t->trellis,
                   (long)(t->g * 1000), (long)(t->e_avg * 1000) };
    memcpy(o, p, sizeof p);
}
int sv_v34_conv_next(int trellis, int s, int y) { return v34_conv_next(trellis, s, y); }
int sv_v34_conv_y0(int trellis, int s) { return v34_conv_y0(trellis, s); }
int sv_v34_shell_map(long long R0, int M, int *ring) { return v34_shell_map(R0, M, ring); }
long long sv_v34_shell_unmap(const int *ring, int M) { return v34_shell_unmap(ring, M); }
int sv_v34_quarter_label(int x, int y) { return v34_quarter_label(x, y); }
int sv_v34_subset(int x, int y) { return v34_subset(x, y); }
/* equaliser energy centroid of a p3rx in T/2 taps (0 = newest input), and total tap energy */
void sv_p3rx_eq_centroid(void *h, double *out)
{
    p3rx *r = h; double s = 0, sk = 0;
    for (int i = 0; i < r->eq.n; i++) { double e = creal(r->eq.w[i] * conj(r->eq.w[i])); s += e; sk += e * i; }
    out[0] = s > 0 ? sk / s : 0; out[1] = s;
}
/* equaliser taps of a p3rx as re,im pairs; returns the tap count */
double p3rx_shift_check(const p3rx *r, int dir);
double sv_p3rx_shift_check(void *h, int dir) { return p3rx_shift_check(h, dir); }
int sv_p3rx_eq_taps(void *h, double *reim, int max)
{
    p3rx *r = h; int n = r->eq.n < max ? r->eq.n : max;
    for (int i = 0; i < n; i++) { reim[2 * i] = creal(r->eq.w[i]); reim[2 * i + 1] = cimag(r->eq.w[i]); }
    return r->eq.n;
}
void sv_p4d_set_up_mu(void *h, double mu) { ((p4d *)h)->up_mu = mu; }
void sv_p4d_set_up_leak(void *h, double leak) { ((p4d *)h)->up_leak = leak; }
void sv_p4d_set_up_guard(void *h, int on) { ((p4d *)h)->up_guard = on; }
/* burst guard on/off mid-call (diagnostics) and its counters: [events, rollbacks, giveups, active] */
void sv_p3rx_set_guard(void *h, int on) { ((p3rx *)h)->bg_on = on; }
void sv_p3rx_guard_info(void *h, long *out) { p3rx *r = h; out[0] = r->bg_events; out[1] = r->bg_rollbacks; out[2] = r->bg_giveups; out[3] = r->bg_active; }
int sv_sess_up_ceiling(void *h) { return p4d_up_ceiling(&((sv_sess *)h)->p4); }
void sv_p4d_set_up_snr_floor(void *h, double db) { ((p4d *)h)->up_snr_floor = db; }
void sv_p4d_set_up_timing(void *h, double kp, double ki) { ((p4d *)h)->up_tkp = kp; ((p4d *)h)->up_tki = ki; }
/* fractional timing state: [total phase moved (T/2), clock correction (ppm of the T/2 rate)] */
void sv_p3rx_timing(void *h, double *out) { p3rx *r = h; out[0] = r->t_adj; out[1] = -r->t_fr / 16.0 / 2.0 * 1e6; }
void sv_p4d_set_up_pll(void *h, double a, double b) { ((p4d *)h)->up_pll_a = a; ((p4d *)h)->up_pll_b = b; }
/* data-mode carrier loop state of a p3rx: [phase rad, frequency rad/symbol] */
void sv_p3rx_pll(void *h, double *out) { p3rx *r = h; out[0] = r->d_ph; out[1] = r->d_fr; }
/* diagnostics: change the data-mode NLMS step / tap leakage / carrier loop gains mid-call (replay tests;
 * mu > 0, leak/pll >= 0; a negative value leaves that field as it is) */
void sv_p3rx_set_data_loops(void *h, double mu, double leak, double pll_a, double pll_b)
{
    p3rx *r = h;
    if (mu > 0) r->data_mu = mu;
    if (leak >= 0) r->data_leak = leak;
    if (pll_a >= 0) r->pll_a = pll_a;
    if (pll_b >= 0) r->pll_b = pll_b;
}
void sv_p3rx_xlog_enable(void *h, long cap)
{
    p3rx *r = h; free(r->xlog);
    r->xlog = cap > 0 ? calloc((size_t)cap, sizeof(cplx)) : NULL; r->xlog_cap = cap; r->xlog_n = 0;
}
/* out: [n, h0 (T/2 index of xlog[0]), st (T/2 index of symbol 0)] */
long sv_p3rx_xlog(void *h, double *reim, long max, long *out)
{
    p3rx *r = h; long n = r->xlog_n < max ? r->xlog_n : max;
    for (long i = 0; i < n; i++) { reim[2 * i] = creal(r->xlog[i]); reim[2 * i + 1] = cimag(r->xlog[i]); }
    out[0] = r->xlog_n; out[1] = r->xlog_h0; out[2] = r->st;
    return n;
}
/* sum of the equaliser taps (re, im) */
void sv_p3rx_eq_sum(void *h, double *out) { p3rx *r = h; cplx s = 0; for (int i = 0; i < r->eq.n; i++) s += r->eq.w[i]; out[0] = creal(s); out[1] = cimag(s); }
/* upstream drn (rate / 2400) a receive SNR supports at a symbol rate (phase 4 MP offer) */
int sv_p4d_snr_rate(double snr_db, double sym_rate) { return p4d_snr_rate(snr_db, sym_rate); }

/* ---- V.34 phases 3-4 / data (v34p), both roles; with its own echo canceller for simulation ---- */
typedef struct { v34p v; echo_c ec; int use_ec; } sv_v34p;
void *sv_v34p_new(int role, int sidx_tx, double fc_tx, int sidx_rx, double fc_rx, double amp, long rtd)
{
    sv_v34p *x = calloc(1, sizeof *x);
    if (!x) return NULL;
    v34p_init(&x->v, role, sidx_tx, fc_tx, sidx_rx, fc_rx, amp, rtd);
    ec_init(&x->ec); x->use_ec = 1;
    return x;
}
void sv_v34p_free(void *h) { sv_v34p *x = h; if (x) v34p_free_logs(&x->v); free(h); }
void sv_v34p_want16(void *h, int on) { ((sv_v34p *)h)->v.want16 = on; }
void sv_v34p_slog_enable(void *h, long cap)
{
    v34p *p = &((sv_v34p *)h)->v;
    free(p->slog); free(p->slog_st);
    p->slog = cap > 0 ? calloc((size_t)cap, sizeof(cplx)) : NULL;
    p->slog_st = cap > 0 ? calloc((size_t)cap, 1) : NULL;
    p->slog_cap = cap; p->slog_n = 0;
}
long sv_v34p_slog(void *h, double *reim, uint8_t *st, long max)
{
    v34p *p = &((sv_v34p *)h)->v;
    long n = p->slog_n < max ? p->slog_n : max;
    for (long i = 0; i < n; i++) { reim[2 * i] = creal(p->slog[i]); reim[2 * i + 1] = cimag(p->slog[i]); st[i] = p->slog_st[i]; }
    return n;
}
void *sv_v34p_core(void *h) { return &((sv_v34p *)h)->v; }
void *sv_v34p_rx(void *h) { return &((v34p *)h)->rx; }   /* its p3rx (sv_p3rx_ylog_* on it) */
void sv_v34p_set_ec(void *h, int on) { ((sv_v34p *)h)->use_ec = on; }
void sv_v34p_run(void *h, const double *rx, double *tx, int n)
{
    sv_v34p *x = h;
    for (int i = 0; i < n; i++) {
        double rc = x->use_ec ? ec_process(&x->ec, rx[i], x->v.ec_train) : rx[i];
        v34p_run(&x->v, &rc, tx + i, 1);
        ec_tx(&x->ec, tx[i]);
    }
}
/* on a v34p (sv_v34p_core / sv_sess_v34): out (32): [tstate, err, n, peer_j, jp, peer_mp, peer_mpp,
 * peer_e, mp_sent, mpp_sent, rate_tx, rate_rx, up_on, p4_at, e_at, b1_at, data_at, c16, rx state,
 * snr_rx x100, rx snr now x100, up nout, up nch, up framing, up bad frames, peer trellis, peer nonlin,
 * peer shaping, peer type, mp c2a, mp a2c, peer c2a << 8 | peer a2c, sidx tx, sidx rx, fc tx x10,
 * fc rx x10, rtd, ec trained (owner's, -1 here), sbar_wait, rx n_s, renegs, reneg (1 ours, 2 peer's),
 * snr_data x100, auto_up, auto_done, clear, rx dropouts, data-start fitted scale x10000] (48) */
void sv_v34p_info(void *h, long *o)
{
    v34p *p = h;
    long v[48] = { p->tstate, p->err, p->n, p->peer_j, p->jp, p->peer_mp, p->peer_mpp, p->peer_e,
                   p->mp_sent, p->mpp_sent, p->rate_tx, p->rate_rx, p->up_on, p->p4_at, p->e_at, p->b1_at,
                   p->data_at, p->c16, p->rx.state, (long)(p->snr_rx * 100), (long)(p3rx_snr(&p->rx) * 100),
                   p->up.nout, p->up.nch, p->up.ch_framing, p->up.nerr_frames, p->peer.trellis, p->peer.nonlin,
                   p->peer.shaping, p->peer.type, p->mp.c2a, p->mp.a2c, p->peer.c2a << 8 | p->peer.a2c,
                   p->sidx_tx, p->sidx_rx, lround(p->tx.fc * 10), lround(p->rx.fc * 10), p->rtd, -1, p->sbar_wait, p->rx.n_s,
                   p->renegs, p->reneg, (long)(p->snr_data * 100), p->auto_up, p->auto_done, p->clear, p->rx.dropouts,
                   lround(p->acq_scale * 10000) };
    memcpy(o, v, sizeof v);
}
int sv_v34p_reneg(void *h) { return v34p_reneg(h); }
void sv_v34p_set_line(void *h, int preemph_tx, int md_len) { v34p_set_line(h, preemph_tx, md_len); }
/* tests: MD symbols we send, symmetric-rates-only MP (sym_only 1; 2 = zero rates in phase 4), and MP options [type, trellis, nonlin, shaping,
 * h x6] our MP asks for (NULL = ours as usual) */
void sv_v34p_test_peer(void *h, int md_syms, int sym_only, const int *mp)
{
    v34p *p = h;
    p->md_tx = md_syms; p->test_sym = sym_only == 1; p->test_clear4 = sym_only == 2; p->test_mp_on = mp != NULL;
    if (!mp) return;
    p->test_mp.type = mp[0]; p->test_mp.trellis = mp[1]; p->test_mp.nonlin = mp[2]; p->test_mp.shaping = mp[3];
    memcpy(p->test_mp.h, mp + 4, sizeof p->test_mp.h);
}
/* what our data transmitter was set to: [trellis, expanded, non-linear, h x6, pre-emphasis index] */
void sv_v34p_tx_opts(void *h, long *o)
{
    v34p *p = h;
    o[0] = p->dtx.trellis; o[1] = p->dtx.expanded; o[2] = p->dtx.theta > 0;
    for (int k = 0; k < 6; k++) o[3 + k] = p->dtx.h[k / 2][k % 2];
    o[9] = p->tx.pre_idx;
}
void sv_v34p_force_rx(void *h, int k) { ((v34p *)h)->force_rx = k; }
void sv_v34p_test_dgain(void *h, double g) { ((v34p *)h)->test_dgain = g; }
int sv_v34p_cleardown(void *h) { return v34p_cleardown(h); }
void sv_v34p_auto_up(void *h, int on, int max) { v34p *p = h; p->auto_up = on; if (max >= 0) p->auto_max = max; }
void sv_v34p_limits(void *h, int max_tx, int max_rx, int c1664) { v34p *p = h; p->max_tx = max_tx; p->max_rx = max_rx; p->c1664 = c1664; }
void sv_v34p_set_trn(void *h, int trn3, int trn4) { v34p *p = h; if (trn3 >= 512) p->trn3_len = trn3; if (trn4 >= 512) p->trn4_len = trn4; }
void sv_v34p_enable_v42(void *h, int comp) { v34p_enable_v42(h, comp); }
int sv_v34p_write(void *h, const uint8_t *buf, int n) { return v34p_write(h, buf, n); }
int sv_v34p_read(void *h, uint8_t *buf, int max) { return v34p_read(h, buf, max); }
/* decoded upstream bits (descrambled data-mode bit stream), newest n */
long sv_v34p_bits(void *h, uint8_t *out, long max)
{
    v34rx *v = &((v34p *)h)->up;
    long n = v->nout < max ? v->nout : max;
    if (n > V34RX_OUT) n = V34RX_OUT;
    for (long i = 0; i < n; i++) out[i] = v->out[(v->nout - n + i) & (V34RX_OUT - 1)];
    return n;
}
int sv_v34mp_pack(const int *f, uint8_t *bits)
{
    v34mp_t m = { f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], { f[10], f[11], f[12], f[13], f[14], f[15] } };
    return v34mp_pack(&m, bits);
}
int sv_v34mp_parse(const uint8_t *bits, int avail, int *f)
{
    v34mp_t m;
    int r = v34mp_parse(bits, avail, &m);
    if (r > 0) {
        int v[16] = { m.type, m.c2a, m.a2c, m.aux, m.trellis, m.nonlin, m.shaping, m.ack, m.rates, m.asym,
                      m.h[0], m.h[1], m.h[2], m.h[3], m.h[4], m.h[5] };
        memcpy(f, v, sizeof v);
    }
    return r;
}

/* tests: n_out samples of the modulator (roll-off 0.25) over the given symbols, with pre-emphasis idx */
typedef struct { const double *s; int n, pos; } sv_symsrc;
static int sv_sym_next(void *c, cplx *y)
{
    sv_symsrc *q = c;
    *y = q->pos < q->n ? q->s[2 * q->pos] + I * q->s[2 * q->pos + 1] : 0.0;
    q->pos++;
    return 1;
}
void sv_qam_mod(double S, double fc, int idx, const double *reim, int nsym, double *out, int n_out)
{
    qam_tx t;
    sv_symsrc q = { reim, nsym, 0 };
    qam_tx_init(&t, S, fc, 0.25, 4000.0, sv_sym_next, &q);
    qam_tx_set_preemph(&t, idx);
    for (int i = 0; i < n_out; i++) out[i] = qam_tx_sample(&t);
}
double sv_preemph_db(int idx, double u) { return v34_preemph_db(idx, u); }
/* tests: V.42 state of a v34p (sv_v34p_core) */
void sv_v34p_v42_info(void *h, long *out) { v34p *p = h; if (p->ec) v42_info(&p->lapm, out); else out[0] = -1; }
