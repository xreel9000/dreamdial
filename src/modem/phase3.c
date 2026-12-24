/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/phase3.h"
#include <stdio.h>
#include "modem/info.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846

/* PP(i), V.34 10.1.3.6 */
static cplx pp_sym(int i)
{
    int k = i / 4, n = i % 4;
    double a = (k % 3 == 1) ? PI * (k * n + 4) / 6.0 : PI * k * n / 6.0;
    return cos(a) + I * sin(a);
}

/* ================= DIL descriptor ================= */
static void put(uint8_t *b, int *n, int v, int len)
{
    for (int i = 0; i < len; i++) b[(*n)++] = (uint8_t)((v >> i) & 1);
}

int dil_pack(const dil_t *d, uint8_t *bits)
{
    uint8_t pl[DIL_MAX_BITS];
    int np = 0;
    put(pl, &np, d->n, 8); put(pl, &np, 0, 8);
    put(pl, &np, d->lsp - 1, 7); put(pl, &np, 0, 1); put(pl, &np, d->ltp - 1, 7); put(pl, &np, 0, 1);
    for (int i = 0; i < d->lsp; i++) pl[np++] = d->sp[i] & 1;
    while (np % 16) pl[np++] = 0;
    for (int i = 0; i < d->ltp; i++) pl[np++] = d->tp[i] & 1;
    while (np % 16) pl[np++] = 0;
    for (int i = 0; i < 8; i++) { put(pl, &np, d->h[i], 7); put(pl, &np, 0, 1); }
    for (int i = 0; i < 8; i++) { put(pl, &np, d->ref[i], 7); put(pl, &np, 0, 1); }
    for (int i = 0; i < d->n; i++) { put(pl, &np, d->ucode[i], 7); put(pl, &np, 0, 1); }
    while (np % 16) pl[np++] = 0;
    put(pl, &np, info_crc(pl, 0, np - 1), 16);
    int n = 0;
    for (int i = 0; i < 17; i++) bits[n++] = 1;
    for (int g = 0; g < np / 16; g++) {
        bits[n++] = 0;
        memcpy(bits + n, pl + 16 * g, 16);
        n += 16;
    }
    bits[n++] = 0;                 /* fill */
    if (n & 1) bits[n++] = 0;      /* even length */
    return n;
}

static int get(const uint8_t *b, int at, int len)
{
    int v = 0;
    for (int i = 0; i < len; i++) v |= b[at + i] << i;
    return v;
}

int dil_parse(const uint8_t *bits, int avail, dil_t *d)
{
    if (avail < 17 + 2 * 17) return 0;
    for (int i = 0; i < 17; i++) if (!bits[i]) return -1;
    if (bits[17] || bits[34]) return -1;
    int n = get(bits, 18, 8), lsp = get(bits, 35, 7) + 1, ltp = get(bits, 43, 7) + 1;
    int groups = 2 + (lsp + 15) / 16 + (ltp + 15) / 16 + 4 + 4 + (n + 1) / 2 + 1;
    int len = 17 + 17 * groups + 1;
    if (len & 1) len++;
    if (avail < len) return 0;
    uint8_t pl[DIL_MAX_BITS];
    for (int g = 0; g < groups; g++) {
        if (bits[17 + 17 * g]) return -1;                       /* start bit */
        memcpy(pl + 16 * g, bits + 18 + 17 * g, 16);
    }
    int np = 16 * (groups - 1);
    if (info_crc(pl, 0, np - 1) != (uint16_t)get(pl, np, 16)) return -1;
    memset(d, 0, sizeof *d);
    d->n = n; d->lsp = lsp; d->ltp = ltp;
    int p = 32;
    for (int i = 0; i < lsp; i++) d->sp[i] = pl[p + i];
    p += 16 * ((lsp + 15) / 16);
    for (int i = 0; i < ltp; i++) d->tp[i] = pl[p + i];
    p += 16 * ((ltp + 15) / 16);
    for (int i = 0; i < 8; i++) d->h[i] = get(pl, p + 8 * i, 7);
    p += 64;
    for (int i = 0; i < 8; i++) d->ref[i] = get(pl, p + 8 * i, 7);
    p += 64;
    for (int i = 0; i < n; i++) d->ucode[i] = get(pl, p + 8 * i, 7);
    return len;
}

/* ================= digital-modem receiver ================= */
#define LONG_W 32
#define SHORT_W 8

void p3rx_free_logs(p3rx *r)
{
    free(r->ylog); r->ylog = NULL; r->ylog_n = r->ylog_cap = 0;
    free(r->dt); r->dt = NULL;
    free(r->dtx); r->dtx = NULL; r->dt_n = r->dt_cap = 0;
    free(r->xlog); r->xlog = NULL; r->xlog_n = r->xlog_cap = 0;
}

void p3rx_init(p3rx *r, double S, double fc, double min_pow)
{
    memset(r, 0, sizeof *r);
    r->S = S; r->fc = fc; r->min_pow = min_pow;
    qam_fe_init(&r->fe, S, fc);
    qam_eq_init(&r->eq, P3_EQ_TAPS, 0.25);
    r->s_at = r->rev_at = r->st = r->trn0 = r->ja_at = -1;
    r->tc0 = -1.0;
    r->mse = 1.0;
    p3rx_bg_reset(r);
    v34_scr_init(&r->dscr, 1);
}

void p3rx_set_gpc(p3rx *r) { r->gpc = 1; v34_scr_init(&r->dscr, 0); }

static cplx ring_at(const p3rx *r, long j) { return r->ring[((j % P3_RING) + P3_RING) % P3_RING]; }

/* equaliser input for symbol m (relative to st), newest first */
static void vec(const p3rx *r, long st, long m, cplx *x)
{
    long c = st + 2 * m;
    for (int i = 0; i < P3_EQ_TAPS; i++) x[i] = ring_at(r, c + P3_EQ_HALF - i);
}

static void push_bit(p3rx *r, int b)
{
    if (r->nbits >= P3_BITS) {                 /* keep the newest 3000 bits */
        int drop = r->nbits - 3000;
        memmove(r->bits, r->bits + drop, 3000);
        r->nbits = 3000;
        r->bits_base += drop;
        int k = 0;
        for (int i = 0; i < r->ncand; i++) if (r->cand[i] >= r->bits_base) r->cand[k++] = r->cand[i];
        r->ncand = k;
    }
    r->bits[r->nbits++] = (uint8_t)b;
    if (r->bit_hook) r->bit_hook(r->ext_ctx, b);
    r->ones_run = b ? r->ones_run + 1 : 0;
    if (r->ones_run == 20) { r->ones20_m = r->m; r->ones20_odd = ((r->bits_base + r->nbits - 1) & 1) == 0; }
    long a = r->bits_base + r->nbits - 1;
    /* sync: 17 ones then the 0 start bit */
    if (b == 0 && r->nbits >= 18) {
        int ok = 1;
        for (int i = 2; i <= 18 && ok; i++) ok = r->bits[r->nbits - i] == 1;
        if (ok && r->ncand < 16) r->cand[r->ncand++] = a - 17;
    }
    int k = 0;
    for (int i = 0; i < r->ncand; i++) {
        long off = r->cand[i] - r->bits_base;
        dil_t d;
        int res;
        if (r->ext_parse && (r->dil_count > 0 || r->v34)) {
            res = r->ext_parse(r->ext_ctx, r->bits + off, r->nbits - (int)off, r->cand[i]);
            if (res != 0) continue;                    /* consumed or invalid */
            r->cand[k++] = r->cand[i];
            continue;
        }
        if (r->v34) continue;
        res = dil_parse(r->bits + off, r->nbits - (int)off, &d);
        if (res > 0) {
            if (r->dil_count == 0) { r->dil = d; r->ja_at = r->m; }
            r->dil_count++;
            if (r->state < P3RX_DONE) r->state = P3RX_DONE;
        } else if (res == 0) {
            r->cand[k++] = r->cand[i];
        }
    }
    r->ncand = k;
}

/* LS-train the equaliser on PP at offset st (T/2 steps); returns the training SNR */
static double pp_try(const p3rx *r, long st, qam_eq *e)
{
    static cplx X[288][P3_EQ_TAPS];
    const cplx *Xp[288];
    cplx d[288];
    int K = 0;
    for (int m = 4; m < 284; m++, K++) {
        vec(r, st, m, X[K]);
        Xp[K] = X[K];
        d[K] = pp_sym(m);
    }
    qam_eq_init(e, P3_EQ_TAPS, r->eq.mu);
    return qam_eq_train_ls(e, Xp, d, K);
}

/* PP alignment: the offset within st0 +- 12 (T/2) where the LS-trained equaliser fits PP best. The SNR
 * is smooth in the offset (fractionally spaced equaliser), so: every 3rd offset, then the neighbours of
 * the best (11 LS solves instead of 25). The exhaustive search took ~15 ms at the start of phase 3, the
 * 11 solves in one go 6.6 ms: the only DSP stall of a call longer than ~1 ms, and the playback cushion
 * has to cover it. So the solves are spread out, one every P3_ALIGN_GAP T/2 samples (~28 ms in all;
 * PP + TRN last far longer and the ring keeps P3_RING T/2 samples); same candidates, same result. */
#define P3_ALIGN_GAP 16
static void align_start(p3rx *r, long st0)
{
    r->al_st0 = st0; r->al_k = 0;
    r->al_best = -1e9; r->al_bst = st0; r->al_beq = r->eq;
}

/* one LS solve; returns 1 when the alignment is done (r->st, r->eq, r->pp_snr set) */
static int align_step(p3rx *r)
{
    int k = r->al_k++;
    if (k < 11) {
        if (k == 9) r->al_c = r->al_bst;                /* best of the coarse pass */
        long st = k < 9 ? r->al_st0 - 12 + 3 * k : r->al_c + (k == 9 ? -1 : 1);
        qam_eq e;
        double snr;
        if (st >= r->al_st0 - 12 && st <= r->al_st0 + 12 && (snr = pp_try(r, st, &e)) > r->al_best) {
            r->al_best = snr; r->al_beq = e; r->al_bst = st;
        }
        return 0;
    }
    r->st = r->al_bst;
    r->eq = r->al_beq;
    r->pp_snr = r->al_best;
    double pw = 0;
    for (int m = 0; m < 2 * 288; m++) { cplx v = ring_at(r, r->st + m); pw += creal(v * conj(v)); }
    r->pp_pow = pw / (2 * 288);
    return 1;
}

static void find_trn(p3rx *r)
{
    cplx x[P3_EQ_TAPS];
    double best = -1;
    for (long t = 288; t <= 292; t++) {
        v34_scr s;
        v34_scr_init(&s, !r->gpc);
        cplx acc = 0.0;
        for (int i = 0; i < 64; i++) {
            int b1 = v34_scramble(&s, 1), b2 = v34_scramble(&s, 1);
            vec(r, r->st, t + i, x);
            acc += qam_eq_out(&r->eq, x) * conj(qam4_point(b1 + 2 * b2));
        }
        if (cabs(acc) > best) { best = cabs(acc); r->trn0 = t; }
    }
    v34_scr_init(&r->ref_scr, !r->gpc);
    r->m = 288;
}

/* group delay of the equaliser at the band centre (DC of the baseband signal), in T/2 taps:
 * -d arg W(w)/dw at w = 0 with W(w) = sum w_i e^{-j w i}.  The |w|^2 centroid is NOT usable here:
 * NLMS noise in the outer taps pulls it the opposite way to the main tap (rec 17: centroid fell
 * while the main tap walked 21 -> 30 and the shifts pushed it off the edge). */
static double eq_delay(const qam_eq *e)
{
    cplx w0 = 0.0, wi = 0.0;
    for (int i = 0; i < e->n; i++) { w0 += e->w[i]; wi += i * e->w[i]; }
    double p = creal(w0 * conj(w0));
    return p > 0 ? creal(wi * conj(w0)) / p : 0.0;
}

/* keep the equaliser centred on the peer's drifting symbol clock (see p3rx.tc0) */
static void track_timing(p3rx *r)
{
    int n = r->eq.n;
    double c = eq_delay(&r->eq);
    if (r->tc0 < 0) { r->tc0 = c; return; }
    if (c > r->tc0 + 0.6) {               /* energy moved to older inputs: window one T/2 earlier */
        for (int i = 0; i < n - 1; i++) r->eq.w[i] = r->eq.w[i + 1];
        r->eq.w[n - 1] = 0;
        r->st--; r->t_shifts--;
    } else if (c < r->tc0 - 0.6) {        /* energy moved to newer inputs: window one T/2 later */
        for (int i = n - 1; i > 0; i--) r->eq.w[i] = r->eq.w[i - 1];
        r->eq.w[0] = 0;
        r->st++; r->t_shifts++;
    }
}

/* fractional timing: error = group delay drift (T/2 taps); positive = signal energy moved to older
 * inputs = sample earlier (same direction as st--). Moves fe.t_next by (kp e + integral) T/2. */
static void track_timing_frac(p3rx *r)
{
    double c = eq_delay(&r->eq);
    if (r->tc0 < 0) { r->tc0 = c; r->t_ref = r->mse; r->t_hold = 0; r->t_jump_m = -1; r->t_m0 = r->m; return; }
    /* collapse guard (see p3rx.t_ref); called every 16 symbols. The first second of data mode only
     * learns the baseline (the MSE carried over from training is not the data-mode level). */
    if (r->m - r->t_m0 < (long)r->S) {
        r->t_ref += (r->mse - r->t_ref) * (16.0 / (0.2 * r->S));
    } else if (r->mse > P3_TG_COLLAPSE * r->t_ref) {
        if (r->t_hold == 0) r->t_freezes++;
        r->t_hold = (long)(P3_TG_HOLD_S * r->S);
        r->t_ref += (r->mse - r->t_ref) * (16.0 / (20.0 * r->S));   /* a lasting new level becomes the baseline in ~10 s */
    } else {
        if (r->t_hold > 0) r->t_hold = r->t_hold > 16 ? r->t_hold - 16 : 0;
        else r->t_ref += (r->mse - r->t_ref) * (16.0 / r->S);      /* ~1 s baseline */
    }
    double e = c - r->tc0, dt;
    if (r->t_hold > 0) {
        dt = r->t_fr;                                      /* frozen: keep the clock rate only */
    } else {
        if (e > 1.5 || e < -1.5) {                         /* fallback: lost the loop, jump (rate limited) */
            if (r->t_jump_m < 0 || r->m - r->t_jump_m >= (long)(P3_TG_JUMP_S * r->S)) {
                long sh = r->t_shifts;
                track_timing(r);
                if (r->t_shifts != sh) r->t_jump_m = r->m;
                return;
            }
            dt = r->t_fr;                                  /* too soon: clock rate only */
        } else {
            r->t_fr += r->t_ki * e;
            dt = r->t_kp * e + r->t_fr;                    /* T/2 samples, + = sample earlier */
        }
    }
    r->fe.t_next -= dt * r->fe.step;
    r->t_adj -= dt;
}

/* burst guard (see p3rx.bg_*): returns 1 while the equaliser must not adapt. e2 = |error|^2. */
static int burst_guard(p3rx *r, long m, double e2)
{
    if (r->bg_m0 < 0) { r->bg_m0 = m; r->bg_base = r->bg_fast = e2; }
    r->bg_fast += (e2 - r->bg_fast) / P3_BG_FAST;
    if (!r->bg_active) {
        if (m - r->bg_m0 < (long)r->S) {                       /* first second: learn the baseline */
            r->bg_base += (e2 - r->bg_base) / (0.2 * r->S);
            return 0;
        }
        if (r->bg_fast > P3_BG_ON * r->bg_base) {
            r->bg_active = 1; r->bg_len = r->bg_hold = 0; r->bg_events++;
            int best = -1;                                     /* newest snapshot old enough */
            for (int i = 0; i < 4; i++)
                if (r->bg_snap_m[i] >= 0 && m - r->bg_snap_m[i] >= P3_BG_BACK
                    && (best < 0 || r->bg_snap_m[i] > r->bg_snap_m[best])) best = i;
            if (best >= 0) {
                memcpy(r->eq.w, r->bg_snap[best], sizeof(cplx) * (size_t)r->eq.n);
                r->bg_rollbacks++;
            }
            return 1;
        }
        r->bg_base += (e2 - r->bg_base) / (1.0 * r->S);         /* ~1 s baseline, only outside bursts */
        if (m % P3_BG_SNAP == 0) {
            memcpy(r->bg_snap[r->bg_si], r->eq.w, sizeof(cplx) * (size_t)r->eq.n);
            r->bg_snap_m[r->bg_si] = m; r->bg_si = (r->bg_si + 1) & 3;
        }
        return 0;
    }
    r->bg_len++;
    if (r->bg_fast < P3_BG_OFF * r->bg_base) { if (++r->bg_hold >= P3_BG_HOLD) r->bg_active = 0; }
    else r->bg_hold = 0;
    if (r->bg_len > (long)(P3_BG_MAX_S * r->S)) {             /* not a burst: a new level, adapt again */
        r->bg_active = 0; r->bg_giveups++; r->bg_base = r->bg_fast;
    }
    return r->bg_active;
}

/* restart the burst guard (new data mode: after E or a renegotiation); keeps bg_on and the counters */
void p3rx_bg_reset(p3rx *r)
{
    r->bg_active = 0; r->bg_si = 0; r->bg_m0 = -1; r->bg_fast = r->bg_base = 0.0;
    for (int i = 0; i < 4; i++) r->bg_snap_m[i] = -1;
}

static void symbol(p3rx *r)
{
    cplx x[P3_EQ_TAPS];
    vec(r, r->st, r->m, x);
    cplx y = qam_eq_out(&r->eq, x);
    /* with the 4-point carrier loop on, the loop's rotation is part of the output everywhere (slicer,
     * p3rx_rephase), so the hand-over to data mode and back needs no phase bookkeeping */
    cplx q_rot = r->qpll_a > 0 ? cexp(-I * r->d_ph) : 1.0;
    r->yr[r->yri++ & 63] = y * q_rot;
    long m = r->m;
    if (r->ylog && r->ylog_n < r->ylog_cap) {
        if (r->ylog_n == 0) r->ylog_m0 = m;
        r->ylog[r->ylog_n++] = y;
    }
    if (r->hold && r->data_hook) {
        /* data mode: second-order decision-directed carrier loop after the equaliser (the NLMS alone
         * lags behind a frequency offset), then NLMS on the error rotated back */
        cplx rot = cexp(-I * r->d_ph);
        cplx yr = y * rot, d;
        int gated = r->gate > 0;
        double ph0 = r->d_ph;
        int acc = r->data_hook(r->data_ctx, m, yr, &d);
        if (r->dt && r->dt_n < r->dt_cap) {
            /* m, yr, d, phase error, carrier phase/freq (before this update), |e|^2, group delay drift,
             * resampling phase moved, peak tap, |peak|, input power, flags (1 accepted, 2 gated) */
            if (r->dtx) memcpy(r->dtx + (size_t)r->dt_n * P3_EQ_TAPS, x, sizeof(cplx) * (size_t)r->eq.n);
            double *o = r->dt + P3_DT * r->dt_n++;
            int pk = 0;
            for (int i = 1; i < r->eq.n; i++) if (cabs(r->eq.w[i]) > cabs(r->eq.w[pk])) pk = i;
            cplx ee = d - yr;
            o[0] = (double)m; o[1] = creal(yr); o[2] = cimag(yr); o[3] = creal(d); o[4] = cimag(d);
            o[5] = acc ? cimag(yr * conj(d)) / (creal(d * conj(d)) + 1e-12) : 0;
            o[6] = ph0; o[7] = r->d_fr; o[8] = acc ? creal(ee * conj(ee)) : -1;
            o[9] = r->tc0 >= 0 ? eq_delay(&r->eq) - r->tc0 : 0; o[10] = r->t_adj;
            o[11] = pk; o[12] = cabs(r->eq.w[pk]); o[13] = r->pow_long / LONG_W;
            o[14] = (acc ? 1 : 0) + (gated ? 2 : 0) + (r->bg_active ? 4 : 0);
        }
        if (acc && !gated) {
            double pe = cimag(yr * conj(d)) / (creal(d * conj(d)) + 1e-12);   /* phase error, rad */
            r->d_fr += r->pll_b * pe;
            r->d_ph += r->pll_a * pe + r->d_fr;
            cplx e = (d - yr) * conj(rot);
            if (r->bg_on && burst_guard(r, m, creal(e * conj(e)))) {
                r->mse += 0.01 * (creal(e * conj(e)) - r->mse);   /* timing loop's collapse guard sees it */
                goto adapted;
            }
            double mu = r->eq.mu;
            if (r->data_mu > 0) r->eq.mu = r->data_mu;
            qam_eq_update(&r->eq, x, e);
            r->eq.mu = mu;
            /* leakage: a T/2 equaliser's response outside the signal band is unconstrained, so
             * without it those taps random-walk up (rec 17: outer taps 30-68 % of the main tap after
             * 60 s, SNR 39 -> 28 dB and the carrier loop lost lock at ~145 s) */
            if (r->data_leak > 0) for (int i = 0; i < r->eq.n; i++) r->eq.w[i] *= 1.0 - r->data_leak;
            r->mse += 0.01 * (creal(e * conj(e)) - r->mse);
        }
    adapted:
        if (!gated) {
            if (r->t_kp > 0) { if (r->tc0 < 0 || (m & 15) == 0) track_timing_frac(r); }
            else if (r->tc0 < 0 || (m & 127) == 0) track_timing(r);
        }
        r->m++;
        return;
    }
    if (m >= r->trn0) {
        int z;
        if (m < r->trn0 + P3_TRN_KNOWN) {
            int b1 = v34_scramble(&r->ref_scr, 1), b2 = v34_scramble(&r->ref_scr, 1);
            z = b1 + 2 * b2;
        } else {
            z = qam4_decide(y * q_rot);
            if (r->state == P3RX_TRN) r->state = P3RX_JA;
        }
        cplx e = (qam4_point(z) - y * q_rot) * conj(q_rot);
        /* the peer goes silent for seconds (during Jd / DIL): adapting on noise would wreck the
         * equaliser, so freeze it while the input power is well below the PP level */
        double pw = r->pow_long / LONG_W;
        r->frozen = r->hold || pw < 0.25 * r->pp_pow;
        r->mse_all += 0.01 * (creal(e * conj(e)) - r->mse_all);
        if (!r->frozen) {
            if (r->qpll_a > 0) {                 /* decision-directed, as in data mode */
                cplx d = qam4_point(z), yq = y * q_rot;
                double pe = cimag(yq * conj(d)) / (creal(d * conj(d)) + 1e-12);
                r->d_fr += r->qpll_b * pe;
                r->d_ph += r->qpll_a * pe + r->d_fr;
            }
            qam_eq_update(&r->eq, x, e);
            if (m >= r->trn0 + 64) r->mse += 0.01 * (creal(e * conj(e)) - r->mse);
        }
        r->zr[m & 0xFFFF] = (uint8_t)z;
        if (m > r->trn0) {
            int in = (z - r->zprev + 4) & 3;
            push_bit(r, v34_descramble(&r->dscr, in & 1));
            push_bit(r, v34_descramble(&r->dscr, in >> 1));
        }
        r->zprev = z;
    }
    r->m++;
}

static void t2_sample(p3rx *r, cplx y)
{
    long j = r->nh;
    cplx old_l = j >= LONG_W ? ring_at(r, j - LONG_W) : 0.0;
    cplx old_s = j >= SHORT_W ? ring_at(r, j - SHORT_W) : 0.0;
    r->ring[j % P3_RING] = y;
    r->nh++;
    if (r->xlog && r->xlog_n < r->xlog_cap) { if (r->xlog_n == 0) r->xlog_h0 = j; r->xlog[r->xlog_n++] = y; }
    r->acc_long += y - old_l;
    r->acc_short += y - old_s;
    r->pow_long += creal(y * conj(y)) - creal(old_l * conj(old_l));
    double pw = r->pow_long / LONG_W;
    cplx dc = r->acc_long / LONG_W;

    /* continuous S / S-bar detector; the state machine below consumes its events. It keeps
     * running after Ja: the end of phase 3 is signalled with further S and S -> S-bar. */
    if (r->det == 0) {
        /* S: strong DC term (mean of p0 and p0*j) with a steady phase for 10 ms (rejects the 1800 Hz
         * guard tone of INFO1a, which sits only ~29 Hz from DC at the 1829 Hz carrier) */
        if (pw > r->min_pow && creal(dc * conj(dc)) > 0.25 * pw) {
            if (r->s_run == 16) r->s_ref = dc;
            if (r->s_run > 16 && creal(dc * conj(r->s_ref)) < cos(15.0 * PI / 180) * cabs(dc) * cabs(r->s_ref))
                r->s_run = 0;
            else if (++r->s_run >= 16 + 64) {
                r->det = 1;
                r->last_s_at = j - r->s_run - LONG_W;
                r->s_ref = dc;
                r->rev_run = 0;
                r->n_s++;
            }
        } else {
            r->s_run = 0;
        }
    } else {
        if (creal(r->acc_short * conj(r->s_ref)) < 0) {
            if (++r->rev_run >= 4) {
                /* the short window flips sign once half of it holds S-bar */
                r->last_rev_at = j - r->rev_run - SHORT_W / 2 + 1;
                r->n_rev++;
                r->det = 0;
                r->s_run = 0;
            }
        } else if (pw < 0.1 * r->min_pow) {
            r->det = 0;                          /* S just stopped without S-bar */
            r->s_run = 0;
        } else {
            r->rev_run = 0;
            r->s_ref = dc;
        }
    }

    switch (r->state) {
    case P3RX_SEARCH:
        if (r->n_s > 0) { r->state = P3RX_S; r->s_at = r->last_s_at; }
        break;
    case P3RX_S:
        if (r->n_rev > 0) { r->state = P3RX_SBAR; r->rev_at = r->last_rev_at; }
        break;
    case P3RX_SBAR: {
        if (r->md_t2 > 0) {                     /* V.34 11.3.1: MD, then S and S-bar again before PP */
            if (r->last_rev_at < r->rev_at + r->md_t2) break;
            r->rev_at = r->last_rev_at;
            r->md_t2 = 0;
        }
        long st0 = r->rev_at + 32;              /* S-bar lasts 16T */
        if (r->al_k == 0) {
            if (j >= st0 + 12 + 2 * 288 + P3_EQ_HALF) { align_start(r, st0); r->al_next = j; }
            else break;
        }
        if (j >= r->al_next) {
            if (align_step(r)) r->state = P3RX_PP;
            else r->al_next = j + P3_ALIGN_GAP;
        }
        break;
    }
    case P3RX_PP:
        if (j >= r->st + 2 * (292 + 64) + P3_EQ_HALF) {
            find_trn(r);
            r->state = P3RX_TRN;
        }
        break;
    default:
        break;
    }
    if (r->state >= P3RX_TRN)
        while (r->st + 2 * r->m + P3_EQ_HALF <= j) symbol(r);
}

#define P3_DROP_MIN   16      /* exact zeros in a row = a dropout (a live line never does that) */
#define P3_DROP_TAIL  320     /* freeze this long after the last zero (front end + equaliser span) */

void p3rx_push(p3rx *r, double x)
{
    if (r->data_hook) {
        if (r->rawzero) {
            if (++r->zrun == P3_DROP_MIN) r->dropouts++;
            if (r->zrun >= P3_DROP_MIN) r->gate = P3_DROP_TAIL;
        } else {
            r->zrun = 0;
            if (r->gate > 0) r->gate--;
        }
    }
    cplx out[4];
    int k = qam_fe_push(&r->fe, x, out);
    for (int i = 0; i < k; i++) t2_sample(r, out[i]);
}

double p3rx_snr(const p3rx *r) { return -10.0 * log10(r->mse + 1e-30); }

double p3rx_rephase(p3rx *r)
{
    cplx acc = 0.0;
    for (int i = 0; i < 64; i++) { cplx v = r->yr[i] * r->yr[i]; acc += v * v; }
    /* every 4-point symbol^4 = -|y|^4, so arg(-acc) / 4 is the rotation */
    double th = carg(-acc) / 4.0;
    cplx rot = cexp(-I * th);
    for (int i = 0; i < r->eq.n; i++) r->eq.w[i] *= rot;
    r->hold = 0;
    return th * 180.0 / PI;
}

/* ================= analogue-modem transmitter (simulation) ================= */
static int p3a_src(void *ctx, cplx *sym)
{
    p3a_tx *t = ctx;
    long k = t->k++;
    if (k < 128) { *sym = qam4_point(0) * ((k & 1) ? I : 1.0); return 1; }          /* S */
    k -= 128;
    if (k < 16) { *sym = -qam4_point(0) * ((k & 1) ? I : 1.0); return 1; }          /* S-bar */
    k -= 16;
    if (k < 288) { *sym = pp_sym((int)k); return 1; }                                /* PP */
    k -= 288;
    if (k == 0) v34_scr_init(&t->scr, 1);
    if (k < t->ntrn) {                                                               /* TRN */
        int b1 = v34_scramble(&t->scr, 1), b2 = v34_scramble(&t->scr, 1);
        t->z = b1 + 2 * b2;
        *sym = qam4_point(t->z);
        return 1;
    }
    if (t->ncmd || t->cmd_mode) {                                                    /* commands */
        t->cmd_mode = 1;
        while (t->ncmd && t->cmd_left[0] == 0) {
            memmove(t->cmd_kind, t->cmd_kind + 1, sizeof t->cmd_kind - sizeof t->cmd_kind[0]);
            memmove(t->cmd_left, t->cmd_left + 1, sizeof t->cmd_left - sizeof t->cmd_left[0]);
            t->ncmd--;
            t->seg_k = 0;
        }
        if (!t->ncmd) { *sym = 0.0; return 1; }                                      /* silence */
        int kind = t->cmd_kind[0];
        t->cmd_left[0]--;
        long j = t->seg_k++;
        if (kind == P3A_S) *sym = qam4_point(0) * ((j & 1) ? I : 1.0);
        else if (kind == P3A_SBAR) *sym = -qam4_point(0) * ((j & 1) ? I : 1.0);
        else if (kind >= P3A_BITS && kind < P3A_BITS + 4) {
            int sl = kind - P3A_BITS;
            if (j == 0) t->xpos = 0;
            int b1 = 1, b2 = 1;
            if (t->xn[sl]) { b1 = t->xbits[sl][t->xpos]; t->xpos = (t->xpos + 1) % t->xn[sl]; }
            if (t->xn[sl]) { b2 = t->xbits[sl][t->xpos]; t->xpos = (t->xpos + 1) % t->xn[sl]; }
            b1 = v34_scramble(&t->scr, b1); b2 = v34_scramble(&t->scr, b2);
            t->z = (t->z + b1 + 2 * b2) & 3;
            *sym = qam4_point(t->z);
        }
        else if (kind == P3A_SCR) {
            int b1 = v34_scramble(&t->scr, 1), b2 = v34_scramble(&t->scr, 1);
            *sym = qam4_point(b1 + 2 * b2);
        } else *sym = 0.0;
        return 1;
    }
    int b1 = v34_scramble(&t->scr, t->dbits[t->dpos]);                              /* Ja */
    t->dpos = (t->dpos + 1) % t->dn;
    int b2 = v34_scramble(&t->scr, t->dbits[t->dpos]);
    t->dpos = (t->dpos + 1) % t->dn;
    t->z = (t->z + b1 + 2 * b2) & 3;
    *sym = qam4_point(t->z);
    return 1;
}

void p3a_tx_init(p3a_tx *t, double S, double fc, double amp, int ntrn, const dil_t *dil)
{
    memset(t, 0, sizeof *t);
    t->dil = *dil;
    t->dn = dil_pack(dil, t->dbits);
    t->ntrn = ntrn;
    t->silence = 560;                   /* 70 ms (9.3.2.1) */
    qam_tx_init(&t->tx, S, fc, 0.25, amp, p3a_src, t);
}

double p3a_tx_sample(p3a_tx *t)
{
    if (t->silence > 0) { t->silence--; return 0.0; }
    return qam_tx_sample(&t->tx);
}

void p3a_set_bits(p3a_tx *t, int slot, const uint8_t *bits, int n)
{
    if (slot < 0 || slot > 3 || n < 0 || n > 1200) return;
    memcpy(t->xbits[slot], bits, n);
    t->xn[slot] = n;
}

void p3a_cmd(p3a_tx *t, int kind, int nsym, int flush)
{
    if (flush && t->ncmd) {
        /* cut the running segment at an even length (S must end on p0 rotated 90 degrees) */
        int done = t->seg_k;
        t->cmd_left[0] = done & 1;
        t->ncmd = 1;
    }
    if (t->ncmd < 8) {
        t->cmd_kind[t->ncmd] = kind;
        t->cmd_left[t->ncmd] = (kind == P3A_S) ? (nsym + 1) & ~1 : nsym;
        t->ncmd++;
    }
    t->cmd_mode = 1;
}

/* ================= PCM, Jd ================= */
int ucode_linear(int u)
{
    if (u < 0) u = 0;
    if (u > 127) u = 127;
    return ((((u & 15) << 3) + 132) << (u >> 4)) - 132;
}

/* 17 ones, then 17-bit groups (start bit 0 + 16 payload bits), CRC over the payload */
int jd_pack(const jd_t *v, uint8_t *bits)
{
    uint8_t pl[48];
    int np = 0;
    for (int i = 0; i < 16; i++) pl[np++] = (v->rates >> i) & 1;          /* bits 18:33 */
    for (int i = 16; i < JD_NRATES; i++) pl[np++] = (v->rates >> i) & 1;  /* 35:40 */
    for (int i = 0; i < 6; i++) pl[np++] = 0;                              /* 41:46 reserved */
    pl[np++] = (uint8_t)v->cp16;                                           /* 47 */
    pl[np++] = (uint8_t)v->reneg16;                                        /* 48 */
    pl[np++] = (uint8_t)(v->lookahead & 1);                                /* 49:50 */
    pl[np++] = (uint8_t)((v->lookahead >> 1) & 1);
    put(pl, &np, info_crc(pl, 0, 31), 16);
    int n = 0;
    for (int i = 0; i < 17; i++) bits[n++] = 1;
    for (int g = 0; g < 3; g++) { bits[n++] = 0; memcpy(bits + n, pl + 16 * g, 16); n += 16; }
    for (int i = 0; i < 4; i++) bits[n++] = 0;                            /* fill 68:71 */
    return n;
}

int jd_parse(const uint8_t *bits, int avail, jd_t *v)
{
    if (avail < JD_BITS - 4) return 0;
    for (int i = 0; i < 17; i++) if (!bits[i]) return -1;
    uint8_t pl[48];
    for (int g = 0; g < 3; g++) {
        if (bits[17 + 17 * g]) return -1;
        memcpy(pl + 16 * g, bits + 18 + 17 * g, 16);
    }
    if (info_crc(pl, 0, 31) != (uint16_t)get(pl, 32, 16)) return -1;
    memset(v, 0, sizeof *v);
    for (int i = 0; i < JD_NRATES; i++) v->rates |= (uint32_t)pl[i] << i;
    v->cp16 = pl[28]; v->reneg16 = pl[29]; v->lookahead = get(pl, 30, 2);
    return JD_BITS;
}

/* ================= digital-modem phase 3 ================= */
void p3d_init(p3d *d, double S, double fc, int uinfo, long rtd, double amp)
{
    memset(d, 0, sizeof *d);
    p3rx_init(&d->rx, S, fc, 1e4);
    /* 4-point carrier loop (same gains as data mode). Without it the NLMS has to rotate the taps after
     * the peer's carrier offset: through a SIP ATA the Lenovo runs +32.5 ppm against the line clock
     * (~21 deg/s), which held the phase 3 / 4 SNR at 26-31 dB on a 37 dB line (2026-12-05: the MP SNR
     * 28.2 -> 36.0 dB; Apple-modem recordings: Lenovo 34.8 -> 44.8, Dreamcast 43.4 -> 47.7; data mode
     * unchanged). */
    d->rx.qpll_a = 0.02;
    d->rx.qpll_b = 0.0002;
    d->uinfo = uinfo;
    d->rtd = rtd > 0 ? rtd : 0;
    d->scale = amp / P3_NOM_PEAK;
    d->jd.rates = (1u << JD_NRATES) - 1;    /* all of 28000..56000 enabled */
    d->jd.lookahead = 1;
    d->trn1d_len = P3D_TRN1D_LEN;
    jd_pack(&d->jd, d->jd_bits);
}

static void enter(p3d *d, int st) { d->state = st; d->t_state = d->n; d->k = 0; }

static double pcm(const p3d *d, int u, int positive)
{
    double v = ucode_linear(u) * d->scale;
    return positive ? v : -v;
}

/* scrambled + differentially encoded bit -> sign (8.4.2) */
static int diff_sign(p3d *d, int bit)
{
    d->sign ^= v34_scramble(&d->scr, bit);
    return d->sign;
}

static void dil_seg_start(p3d *d)
{
    const dil_t *l = &d->rx.dil;
    int u = l->ucode[d->seg];
    d->seg_len = (l->h[(u >> 4) & 7] + 1) * 6;
    d->seg_pos = 0;
}

static double dil_sample(p3d *d)
{
    const dil_t *l = &d->rx.dil;
    int u = l->ucode[d->seg], c = (u >> 4) & 7, j = d->seg_pos;
    int train = l->tp[j % l->ltp], pos = l->sp[j % l->lsp];
    return pcm(d, train ? u : l->ref[c], pos);
}

void p3d_run(p3d *d, const double *rx, double *tx, int n)
{
    for (int i = 0; i < n; i++, d->n++, d->k++) {
        p3rx_push(&d->rx, rx[i]);
        double y = 0.0;
        switch (d->state) {
        case P3D_RX:
            if (d->rx.dil_count > 0) enter(d, P3D_WAIT);
            else if (d->n - d->t_state >= P3D_RX_MAX + d->rtd) enter(d, P3D_FAILED);
            break;
        case P3D_WAIT:
            if (d->k >= P3D_JA_WAIT) enter(d, P3D_SD);
            break;
        default:
            break;
        }
        switch (d->state) {
        case P3D_SD: case P3D_SDBAR: {
            /* {+W, +0, +W, -W, -0, -W}, W = Ucode 16 + UINFO; S-bar-d inverted */
            static const int pat[6] = { 1, 0, 1, -1, 0, -1 };
            int p = pat[d->k % 6] * (d->state == P3D_SDBAR ? -1 : 1);
            y = p == 0 ? 0.0 : pcm(d, d->uinfo + 16, p > 0);
            if (d->state == P3D_SD && d->k == 383) enter(d, P3D_SDBAR), d->k = -1;
            else if (d->state == P3D_SDBAR && d->k == 47) {
                enter(d, P3D_TRN1D); d->k = -1;
                v34_scr_init(&d->scr, 0);          /* GPC, zero state */
                d->trn1d_at = d->n + 1;
                d->s_base = d->rx.n_s;
            }
            break;
        }
        case P3D_TRN1D:
            d->sign = v34_scramble(&d->scr, 1);      /* 8.4.5: signs = scrambled ones */
            y = pcm(d, d->uinfo, d->sign);
            if (d->k == d->trn1d_len - 1) {
                enter(d, P3D_JD); d->k = -1;
                d->jd_pos = 0;
                d->rev_base = d->rx.n_rev;
            }
            break;
        case P3D_JD:
            y = pcm(d, d->uinfo, diff_sign(d, d->jd_bits[d->jd_pos]));
            if (++d->jd_pos == JD_BITS) {
                d->jd_pos = 0;
                d->jd_sent++;
                /* 9.3.1.5: after S is detected, complete the current Jd, then Jd' */
                if (d->rx.n_s > d->s_base) { enter(d, P3D_JDP); d->k = -1; }
            }
            if (d->state == P3D_JD && d->n - d->trn1d_at > 40800 + d->rtd) enter(d, P3D_FAILED);
            break;
        case P3D_JDP:
            y = pcm(d, d->uinfo, diff_sign(d, 0));
            if (d->k == 11) {
                if (d->rx.dil.n == 0) enter(d, P3D_DONE);
                else { enter(d, P3D_DIL); d->k = -1; d->seg = 0; dil_seg_start(d); }
            }
            break;
        case P3D_DIL:
            y = dil_sample(d);
            d->dil_syms++;
            /* 9.3.1.6: the second S -> S-bar after Jd ends DIL, on a segment boundary */
            if (d->rx.n_rev >= d->rev_base + 2) d->stop = 1;
            if (++d->seg_pos == d->seg_len) {
                if (d->stop) { enter(d, P3D_DONE); break; }
                if (++d->seg == d->rx.dil.n) { d->seg = 0; d->dil_reps++; }
                dil_seg_start(d);
            }
            if (d->n - d->t_state > 48000 + d->rtd) enter(d, P3D_FAILED);  /* 9.3.2.10: <= 5 s */
            break;
        default:
            break;
        }
        tx[i] = y;
    }
}

/* diagnostic: relative change of the last symbol's equaliser output under a window+tap shift
 * (dir +1 = later window / taps up, -1 = earlier); should be ~0 apart from the dropped edge tap */
double p3rx_shift_check(const p3rx *r, int dir)
{
    cplx x[P3_EQ_TAPS], w2[QAM_EQ_MAX];
    long m = r->m - 1;
    int n = r->eq.n;
    vec(r, r->st, m, x);
    cplx y1 = qam_eq_out(&r->eq, x);
    for (int i = 0; i < n; i++) w2[i] = 0;
    if (dir > 0) for (int i = 1; i < n; i++) w2[i] = r->eq.w[i - 1];
    else         for (int i = 0; i < n - 1; i++) w2[i] = r->eq.w[i + 1];
    vec(r, r->st + dir, m, x);
    cplx y2 = 0; for (int i = 0; i < n; i++) y2 += w2[i] * x[i];
    return cabs(y2 - y1) / (cabs(y1) + 1e-12);
}
