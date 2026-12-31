/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/v8.h"

#define ANSAM_FREQ 2100.0
#define ANSAM_MOD_FREQ 15.0
#define ANSAM_MOD_DEPTH 0.2
#define ANSAM_REVERSAL_SAMPLES 3600 /* 450 ms at 8 kHz */

void v8_ansam_tx_init(v8_ansam_tx *t, double amp)
{
    dsp_nco_init(&t->car, ANSAM_FREQ, SV_FS);
    dsp_nco_init(&t->mod, ANSAM_MOD_FREQ, SV_FS);
    t->amp = amp;
    t->sign = 1.0;
    t->n = 0;
    t->next_reversal = ANSAM_REVERSAL_SAMPLES;
}

void v8_ansam_tx_run(v8_ansam_tx *t, double *out, int n)
{
    for (int i = 0; i < n; i++) {
        if (t->n == t->next_reversal) {
            t->sign = -t->sign;
            t->next_reversal += ANSAM_REVERSAL_SAMPLES;
        }
        double env = 1.0 + ANSAM_MOD_DEPTH * dsp_nco_sin(&t->mod);
        out[i] = t->amp * t->sign * env * dsp_nco_sin(&t->car);
        t->n++;
    }
}

#define ANS_BLOCK 80
#define ANS_MIN_RMS 30.0
#define ANS_MIN_FRAC 0.5

void v8_ans_rx_init(v8_ans_rx *r)
{
    dsp_goertzel_init(&r->g, ANSAM_FREQ, SV_FS, ANS_BLOCK);
    r->hits = r->detected = 0;
    r->need = 3;
}

void v8_ans_rx_run(v8_ans_rx *r, const double *in, int n)
{
    for (int i = 0; i < n; i++) {
        double frac, rms;
        if (!dsp_goertzel_push(&r->g, in[i], &frac, &rms))
            continue;
        if (frac > ANS_MIN_FRAC && rms > ANS_MIN_RMS) {
            if (++r->hits >= r->need)
                r->detected = 1;
        } else {
            r->hits = 0;
        }
    }
}

/* ======================= V.8 message coding ======================= */
#include <string.h>

enum { TAG_CALLF = 1, TAG_MODN = 5, TAG_PCM = 7, TAG_PROT = 10, TAG_ACCESS = 13, TAG_NS = 15 };

static uint8_t cat_octet(int tag, int opt) { return (uint8_t)((tag & 0xF) | ((opt & 7) << 5)); }
static uint8_t ext_octet(int lo3, int hi2) { return (uint8_t)(0x10 | (lo3 & 7) | ((hi2 & 3) << 6)); }

int v8_menu_to_octets(const v8_menu *m, uint8_t *o)
{
    int n = 0;
    unsigned items = m->modn & ~1u;
    int need = (items & 0x1F00u) ? 3 : (items & 0xF8u) ? 2 : 1;
    int nmod = m->modn_octets > need ? m->modn_octets : need;
    if (nmod > 3) nmod = 3;

    o[n++] = cat_octet(TAG_CALLF, m->callf);
    o[n++] = cat_octet(TAG_MODN, (m->has_pcm ? 1 : 0) | (((items >> 1) & 1) << 1) | (((items >> 2) & 1) << 2));
    if (nmod >= 2) o[n++] = ext_octet((items >> 3) & 7, (items >> 6) & 3);
    if (nmod >= 3) o[n++] = ext_octet((items >> 8) & 7, (items >> 11) & 3);
    if (m->has_prot && m->lapm) o[n++] = cat_octet(TAG_PROT, 1);
    if (m->has_pcm)
        o[n++] = cat_octet(TAG_PCM, (m->pcm_analog ? 1 : 0) | (m->pcm_digital ? 2 : 0) | (m->pcm_v91 ? 4 : 0));
    if (m->has_access)
        o[n++] = cat_octet(TAG_ACCESS, (m->acc_call_cell ? 1 : 0) | (m->acc_ans_cell ? 2 : 0) | (m->acc_digital ? 4 : 0));
    return n;
}

void v8_menu_from_octets(v8_menu *m, const uint8_t *o, int n)
{
    int cat = -1, ext = 0;
    memset(m, 0, sizeof *m);
    m->callf = -1;
    for (int i = 0; i < n; i++) {
        int opt = (o[i] >> 5) & 7;
        if (!(o[i] & 0x10)) { /* category octet */
            cat = o[i] & 0xF;
            ext = 0;
            switch (cat) {
            case TAG_CALLF: m->callf = opt; break;
            case TAG_MODN: m->modn |= (unsigned)opt; m->modn_octets = 1; break;
            case TAG_PROT: m->has_prot = 1; m->lapm = (opt == 1); break;
            case TAG_PCM:
                m->has_pcm = 1;
                m->pcm_analog = opt & 1; m->pcm_digital = (opt >> 1) & 1; m->pcm_v91 = (opt >> 2) & 1;
                break;
            case TAG_ACCESS:
                m->has_access = 1;
                m->acc_call_cell = opt & 1; m->acc_ans_cell = (opt >> 1) & 1; m->acc_digital = (opt >> 2) & 1;
                break;
            default: break; /* NS, T.66, reserved: ignored (V.8 clause 10) */
            }
        } else if (cat == TAG_MODN) { /* extension octet */
            int lo = o[i] & 7, hi = (o[i] >> 6) & 3;
            ext++;
            if (ext == 1) { m->modn |= (unsigned)lo << 3 | (unsigned)hi << 6; m->modn_octets = 2; }
            else if (ext == 2) { m->modn |= (unsigned)lo << 8 | (unsigned)hi << 11; m->modn_octets = 3; }
        }
    }
}

int v8_bits_from_octets(uint8_t *bits, const uint8_t *o, int n)
{
    static const uint8_t sync[10] = {0, 0, 0, 0, 0, 0, 1, 1, 1, 1}; /* V.8 Table 1, CM/JM */
    int k = 0;
    for (int i = 0; i < 10; i++) bits[k++] = 1;
    for (int i = 0; i < 10; i++) bits[k++] = sync[i];
    for (int i = 0; i < n; i++) {
        bits[k++] = 0;
        for (int b = 0; b < 8; b++) bits[k++] = (o[i] >> b) & 1;
        bits[k++] = 1;
    }
    return k;
}

void v8_build_jm(const v8_menu *caps, const v8_menu *cm, v8_menu *jm)
{
    memset(jm, 0, sizeof *jm);
    int callf_ok = cm->callf == caps->callf;
    jm->callf = callf_ok ? cm->callf : caps->callf;
    jm->modn_octets = cm->modn_octets ? cm->modn_octets : 1;
    unsigned common = callf_ok ? (caps->modn & cm->modn & ~1u) : 0;
    jm->modn = common;

    if (callf_ok && caps->has_pcm && cm->has_pcm && cm->pcm_analog && caps->pcm_digital &&
        (common & (1u << V8_ITEM_V34_FD | 1u << V8_ITEM_V34_HD))) {
        jm->has_pcm = 1;
        jm->pcm_digital = caps->pcm_digital;
        jm->pcm_analog = caps->pcm_analog;
        jm->has_access = 1; /* required with the PCM category (V.8 6.3) */
    }
    if (caps->has_access || cm->has_access) jm->has_access = 1;
    if (jm->has_access) {
        jm->acc_call_cell = cm->has_access ? cm->acc_call_cell : 0; /* echo b5 (V.8 7.4) */
        jm->acc_ans_cell = caps->acc_ans_cell;
        jm->acc_digital = caps->acc_digital;
    }
    if (callf_ok && caps->has_prot && caps->lapm && cm->has_prot && cm->lapm) {
        jm->has_prot = 1;
        jm->lapm = 1;
    }
}

void v8_select(const v8_menu *jm, int *pcm, int *item)
{
    *pcm = jm->has_pcm && (jm->pcm_analog || jm->pcm_digital);
    *item = -1;
    for (int i = 1; i <= 12; i++)
        if (jm->modn & (1u << i)) { *item = i; break; }
}

/* ======================= sequence parser ======================= */
enum { SQ_HUNT = 0, SQ_OCT = 1 };
/* sync: ten ONEs then 0000001111 */

void v8_seq_rx_init(v8_seq_rx *s) { memset(s, 0, sizeof *s); }

static void seq_end(v8_seq_rx *s, int clean)
{
    if (clean && s->n > 0 && !s->cj) {
        if (s->n == s->last_n && memcmp(s->oct, s->last, (size_t)s->n) == 0) {
            s->identical++;
        } else {
            memcpy(s->last, s->oct, (size_t)s->n);
            s->last_n = s->n;
            s->identical = 1;
        }
        s->total++;
    } else if (!clean) {
        s->identical = 0;
    }
    s->state = SQ_HUNT;
    s->fcount = 0;
}

void v8_seq_rx_bit(v8_seq_rx *s, int b)
{
    s->sr = ((s->sr << 1) | (uint32_t)(b & 1)) & 0xFFFFFu;
    if (s->state == SQ_HUNT) {
        /* "0000001111" preceded by >= 9 of 10 ONEs: a real caller's bit clock can stretch the
         * zero run by one bit (seen with a Dreamcast), eating one of the preamble ONEs */
        if ((s->sr & 0x3FFu) == 0x00Fu && __builtin_popcount((s->sr >> 10) & 0x3FFu) >= 9) {
            s->state = SQ_OCT;
            s->fcount = 0;
            s->n = 0;
        }
        return;
    }
    if (s->fcount == 0 && b == 1) { /* start bit missing: next preamble began */
        seq_end(s, 1);
        return;
    }
    s->frame[s->fcount++] = (uint8_t)b;
    if (s->fcount < 10)
        return;
    s->fcount = 0;
    if (s->frame[9] != 1) { /* bad stop bit */
        seq_end(s, 0);
        return;
    }
    uint8_t oct = 0;
    for (int i = 0; i < 8; i++) oct |= (uint8_t)(s->frame[1 + i] << i);
    if (s->n < V8_MAX_OCT) s->oct[s->n++] = oct;
    if (s->n >= 3 && !s->oct[s->n - 1] && !s->oct[s->n - 2] && !s->oct[s->n - 3])
        s->cj = 1; /* CJ: three all-ZERO octets */
}

void v8_seq_rx_carrier_lost(v8_seq_rx *s)
{
    s->state = SQ_HUNT;
    s->fcount = 0;
}

/* ======================= answer DCE (V.8 8.2) ======================= */
enum { A_SILENCE, A_ANSAM, A_JM, A_FINAL, A_DONE, A_FAIL };
#define T_SILENCE_ANS 1600  /* >= 0.2 s */
#define T_ANSAM_MAX   44000 /* 5 +/- 1 s */
#define T_SIGNAL_GAP  600   /* 75 ms */
#define T_JM_MAX      80000

static int  a_src(void *c) { v8_answer *a = c; int b = a->bits[a->pos]; a->pos = (a->pos + 1) % a->nbits; return b; }
static void a_bit(void *c, int b) { v8_seq_rx_bit(&((v8_answer *)c)->seq, b); }
static void a_car(void *c, int on)
{
    v8_answer *a = c;
    if (!on) { v8_seq_rx_carrier_lost(&a->seq); a->cm_lost = 1; }
}

void v8_answer_init(v8_answer *a, const v8_menu *caps, double ansam_amp, double fsk_amp)
{
    memset(a, 0, sizeof *a);
    a->caps = *caps;
    a->ansam_amp = ansam_amp;
    a->sel_item = -1;
    v8_seq_rx_init(&a->seq);
    v21_tx_init(&a->tx, 1, fsk_amp, a_src, a);
    v21_rx_init(&a->rx, 0, 200.0, a_bit, a_car, a);
}

void v8_answer_run(v8_answer *a, const double *rx, double *tx, int n)
{
    for (int i = 0; i < n; i++) {
        double y = 0.0;
        v21_rx_push(&a->rx, rx[i]);
        switch (a->state) {
        case A_SILENCE:
            if (++a->t >= T_SILENCE_ANS) {
                a->state = A_ANSAM; a->t = 0;
                v8_ansam_tx_init(&a->ansam, a->ansam_amp);
            }
            break;
        case A_ANSAM:
            v8_ansam_tx_run(&a->ansam, &y, 1);
            a->t++;
            a->heard += a->rx.carrier;
            if (a->seq.identical >= 2 && !a->seq.cj) {
                uint8_t o[V8_MAX_OCT];
                v8_menu_from_octets(&a->peer, a->seq.last, a->seq.last_n);
                v8_build_jm(&a->caps, &a->peer, &a->sent);
                int no = v8_menu_to_octets(&a->sent, o);
                a->nbits = v8_bits_from_octets(a->bits, o, no);
                a->pos = 0;
                a->seq.cj = 0;
                a->cm_lost = 0;
                a->state = A_JM; a->t = 0;
                v21_tx_start(&a->tx);
                y = 0.0;
            } else if (a->t > T_ANSAM_MAX) {
                a->state = A_FAIL; a->status = V8_FAILED;
            }
            break;
        case A_JM:
            y = v21_tx_sample(&a->tx);
            /* CJ, or the caller's CM carrier ending (it follows CJ; covers a CJ we failed to
             * frame) once JM has run long enough to be heard (two JM sequences) */
            if (a->seq.cj || (a->cm_lost && a->t > 2 * a->nbits * (long)(SV_FS / 300))) {
                v21_tx_stop(&a->tx);
                a->state = A_FINAL; a->t = 0; y = 0.0;
            } else if (++a->t > T_JM_MAX) {
                a->state = A_FAIL; a->status = V8_FAILED;
            }
            break;
        case A_FINAL:
            if (++a->t >= T_SIGNAL_GAP) {
                a->exchanged = 1;
                v8_select(&a->sent, &a->sel_pcm, &a->sel_item);
                a->status = (a->sel_pcm || a->sel_item >= 0) ? V8_DONE : V8_FAILED;
                a->state = A_DONE;
            }
            break;
        default:
            break;
        }
        tx[i] = y;
    }
}

/* ======================= call DCE (V.8 8.1) ======================= */
enum { C_SILENCE, C_WAIT, C_TE, C_CM, C_FINAL, C_DONE, C_FAIL };
#define T_SILENCE_CALL 8000 /* 1 s */
#define T_WAIT_ANSAM   80000
#define T_CM_MAX       80000

static int c_src(void *c)
{
    v8_call *k = c;
    if (k->stop_in) { /* last CJ bit finished */
        v21_tx_stop(&k->tx);
        k->state = C_FINAL; k->t = 0;
        return 1;
    }
    if (k->cj_left > 0) {
        int idx = 30 - k->cj_left--;
        if (k->cj_left == 0) k->stop_in = 1;
        return (idx % 10) == 9;
    }
    if (k->finishing && k->pos >= 30 && ((k->pos - 20) % 10) == 0) {
        k->cj_left = 30;
        return c_src(c);
    }
    int b = k->bits[k->pos];
    k->pos = (k->pos + 1) % k->nbits;
    return b;
}
static void c_bit(void *c, int b) { v8_seq_rx_bit(&((v8_call *)c)->seq, b); }
static void c_car(void *c, int on) { if (!on) v8_seq_rx_carrier_lost(&((v8_call *)c)->seq); }

void v8_call_init(v8_call *c, const v8_menu *menu, long te_samples, double fsk_amp)
{
    memset(c, 0, sizeof *c);
    c->menu = *menu;
    c->te = te_samples;
    c->sel_item = -1;
    v8_ans_rx_init(&c->ans);
    v8_seq_rx_init(&c->seq);
    v21_tx_init(&c->tx, 0, fsk_amp, c_src, c);
    v21_rx_init(&c->rx, 1, 200.0, c_bit, c_car, c);
}

void v8_call_run(v8_call *c, const double *rx, double *tx, int n)
{
    for (int i = 0; i < n; i++) {
        double y = 0.0;
        v8_ans_rx_run(&c->ans, &rx[i], 1);
        v21_rx_push(&c->rx, rx[i]);
        switch (c->state) {
        case C_SILENCE:
            if (++c->t >= T_SILENCE_CALL) { c->state = C_WAIT; c->t = 0; }
            break;
        case C_WAIT:
            if (c->ans.detected) { c->state = C_TE; c->t = 0; }
            else if (++c->t > T_WAIT_ANSAM) { c->state = C_FAIL; c->status = V8_FAILED; }
            break;
        case C_TE:
            if (++c->t >= c->te) {
                uint8_t o[V8_MAX_OCT];
                int no = v8_menu_to_octets(&c->menu, o);
                c->nbits = v8_bits_from_octets(c->bits, o, no);
                c->pos = 0;
                c->state = C_CM; c->t = 0;
                v21_tx_start(&c->tx);
            }
            break;
        case C_CM:
            y = v21_tx_sample(&c->tx);
            if (c->seq.identical >= 2 && !c->seq.cj)
                c->finishing = 1;
            if (c->state == C_CM && ++c->t > T_CM_MAX) { c->state = C_FAIL; c->status = V8_FAILED; }
            break;
        case C_FINAL:
            if (c->t == 0) {
                v8_menu_from_octets(&c->peer, c->seq.last, c->seq.last_n);
            }
            if (++c->t >= T_SIGNAL_GAP) {
                v8_select(&c->peer, &c->sel_pcm, &c->sel_item);
                c->status = (c->sel_pcm || c->sel_item >= 0) ? V8_DONE : V8_FAILED;
                c->state = C_DONE;
            }
            break;
        default:
            break;
        }
        tx[i] = y;
    }
}
