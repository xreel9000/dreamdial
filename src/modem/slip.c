/* SPDX-License-Identifier: MPL-2.0 */
/* see slip.h */
#include "modem/slip.h"
#include <math.h>
#include <string.h>

#define SCORE_GAP  400          /* after the gap: the receiver is frozen for 320 samples (p3rx gate) */

void slip_reset(slip_t *s) { s->st = 0; s->zeros = 0; s->lapm = NULL; }

int slip_busy(const slip_t *s) { return s->st >= 2; }

static int whole(double x) { return fabs(x - floor(x + 0.5)) < 1e-6; }

int slip_periods(double S, double fc, int *n1, int *n2)
{
    static const double rate[6] = { 2400, 19200 / 7.0, 2800, 3000, 3200, 24000 / 7.0 };
    static const double car[10] = { 1600, 1800, 11520 / 7.0, 12800 / 7.0, 1680, 5600 / 3.0, 2000, 1920, 96000 / 49.0, 0 };
    int a = 0, b = 0;
    for (int i = 0; i < 6; i++) if (fabs(S - rate[i]) < 1.0) { S = rate[i]; a = 1; }       /* exact values: */
    for (int i = 0; i < 9; i++) if (fabs(fc - car[i]) < 1.0) { fc = car[i]; b = 1; }       /* given rounded */
    if (!a || !b) return 0;
    for (a = 1; a <= 400; a++)
        if (whole(S * a / 8000.0) && whole(4.0 * fc * a / 8000.0)) break;
    if (a > 400) return 0;
    for (b = a; b < SLIP_SUPER; b += a)
        if (whole(S * b / 64000.0)) break;                  /* 8 symbols = a mapping frame */
    *n1 = a; *n2 = b;
    return 1;
}

static int score_hook(void *ctx, long m, cplx y, cplx *ref)
{
    slip_t *s = ctx;
    (void)m;
    int r = v34rx_sym(&s->up, y, ref);
    if (r && s->pos > s->zeros + s->d + SCORE_GAP) {
        cplx e = *ref - y;
        s->e2 += creal(e * conj(e));
        if (!s->ne++) { s->ve0 = s->up.ve_sum; s->vn0 = s->up.dec_m; s->bad0 = s->up.nerr_frames; }
    }
    if (s->lapm)
        for (; s->fed < s->up.nout; s->fed++) v42_rx_bit(s->lapm, s->up.out[s->fed & (V34RX_OUT - 1)]);
    return r;
}

static void trial(slip_t *s, int d, int len)
{
    s->rx = s->rx0; s->up = s->up0;
    s->rx.data_hook = score_hook; s->rx.data_ctx = s;
    s->rx.ylog = NULL; s->rx.xlog = NULL; s->rx.dt = NULL; s->rx.dtx = NULL;
    s->d = d; s->pos = 0; s->end = s->zeros + d + len;
    s->e2 = 0; s->ne = 0; s->bad0 = s->up.nerr_frames;
}

/* one sample into the receiver on trial; 0 = it needs audio that is not there yet */
static int feed(slip_t *s)
{
    int k = s->pos - s->zeros - s->d;
    if (k >= s->ny) return 0;
    s->rx.rawzero = k < 0;
    s->pos++;
    p3rx_push(&s->rx, k < 0 ? 0.0 : s->y[k]);
    return 1;
}

/* the slicer's error finds the symbol and carrier phase (step 3); after that all candidates have the same, and
 * the place in the frames shows in the ring indices (bad frames) and, for the superframe, in the bit
 * inversions: the Viterbi decoder's own error is lowest where they are expected right */
static int better(const slip_cand *a, const slip_cand *b)
{
    if (a->bad / 2 != b->bad / 2) return a->bad < b->bad;
    return a->err < b->err;
}

static void keep(slip_t *s)
{
    long vn = s->up.dec_m - s->vn0;
    slip_cand c = { s->ne && vn > 0 ? (s->st == 3 ? s->e2 / s->ne : (s->up.ve_sum - s->ve0) / vn) : 1e9, s->ne ? s->e2 / s->ne : 1e9, s->d,
                    s->st == 3 ? 0 : (int)(s->up.nerr_frames - s->bad0) };
    int i = s->ntop;
    if (i == SLIP_TOP) { if (!better(&c, &s->top[--i])) return; }
    else s->ntop++;
    for (; i > 0 && better(&c, &s->top[i - 1]); i--) s->top[i] = s->top[i - 1];
    s->top[i] = c;
}

static void clear_top(slip_t *s) { memset(s->top, 0, sizeof s->top); s->ntop = 0; }

int slip_run(slip_t *s, const slip_rx *d, const echo_c *e, double raw)
{
    if (s->st == 0) {
        if (raw != 0.0) { s->zeros = 0; return 0; }
        if (++s->zeros == 4) {          /* single zeros are ordinary; four are rare */
            s->rx0 = *d->rx; s->up0 = *d->up;
            s->n_rev0 = d->rx->n_rev; s->n_s0 = d->rx->n_s;
            s->clear0 = e->rl_clear;
            s->st = 1;
        }
        return 0;
    }
    if (s->st == 1) {
        if (raw == 0.0) { s->zeros++; return 0; }
        if (s->zeros < SLIP_ZEROS || s->zeros > SLIP_MAX_ZEROS || !d->lapm ||
            !slip_periods(d->rx->S, d->rx->fc, &s->n1, &s->n2)) { slip_reset(s); return 0; }
        s->zeros -= 4;                  /* those are in rx0 already */
        for (int i = 0; i < EC_HIST; i++) s->tx[i] = e->tx[(e->n + i) & (EC_HIST - 1)];
        s->n = s->ny = 0;
        s->tries++;
        s->st = 2;
    }
    /* the client asks for something itself, or time is up */
    if (d->rx->n_rev != s->n_rev0 || d->rx->n_s != s->n_s0 || s->n >= SLIP_REC) { *d->mute = 0; slip_reset(s); return 0; }
    s->hp[s->n++] = e->hy[0];
    if (s->st == 2) {
        if (!e->rl_n && s->n > 400 && e->rl_clear == s->clear0) { slip_reset(s); return 0; }    /* no echo to go by */
        if (e->rl_clear == s->clear0) return 0;
        memcpy(s->w, e->w, sizeof s->w);
        for (int i = 0; i < EC_TRK && e->trk.first >= 0; i++) s->w[e->trk.first + i] += e->trk.c[i];
        s->d0 = e->d0;
        s->echo = e->rl_shift;
        clear_top(s);
        trial(s, 0, SCORE_GAP + 800);
        s->st = 3;
    }
    for (int i = 0; i < 24 && s->ny < s->n; i++, s->ny++) {
        double y = s->hp[s->ny];
        const double *t = s->tx + EC_HIST + s->ny - s->d0;
        for (int j = 0; j < EC_TAPS; j++) y -= s->w[j] * t[-j];
        s->y[s->ny] = y;
    }
    for (int i = 0; i < SLIP_WORK; i++) {
        if (s->st < 6 && s->pos >= s->end) {
            keep(s);
            if (s->st == 3) {
                if (s->d + 1 < s->n1) { trial(s, s->d + 1, SCORE_GAP + 800); continue; }
                int r = s->top[0].d;
                clear_top(s);
                trial(s, r, SCORE_GAP + 1200);
                s->st = 4;
            } else if (s->st == 4) {
                if (s->d + s->n1 < s->n2) { trial(s, s->d + s->n1, SCORE_GAP + 1200); continue; }
                int r = s->top[0].d;
                clear_top(s);
                trial(s, r, SCORE_GAP + 3000);
                s->st = 5;
            } else {
                if (s->d + s->n2 < SLIP_SUPER) { trial(s, s->d + s->n2, SCORE_GAP + 3000); continue; }
                /* as good as before the gap (within 3 dB), no bad frame, and clearly better than the rest */
                if (s->top[0].bad || (s->ntop > 1 && !s->top[1].bad && s->top[0].err > 0.9 * s->top[1].err) || s->top[0].e2 > 2.0 * s->rx0.mse) { slip_reset(s); return 0; }
                trial(s, s->top[0].d, 0);
                s->fed = s->up.nout;
                s->lapm = d->lapm;
                *d->mute = 1;
                s->st = 6;
            }
            continue;
        }
        if (!feed(s)) break;
    }
    if (s->st == 6 && s->pos - s->zeros - s->d == s->n) {      /* caught up: take over */
        p3rx *r = d->rx;
        s->rx.data_hook = r->data_hook; s->rx.data_ctx = r->data_ctx;
        s->rx.ylog = r->ylog; s->rx.xlog = r->xlog; s->rx.dt = r->dt; s->rx.dtx = r->dtx;
        s->rx.dt_n = r->dt_n; s->rx.ylog_n = r->ylog_n; s->rx.xlog_n = r->xlog_n;
        *r = s->rx;
        *d->up = s->up;
        *d->up_fed = s->fed;
        *d->mute = 0;
        s->rx_slip = s->d;
        /* echo delay = playing out + coming back: it moved by (extra in sending) - (lost in receiving) */
        s->tx_extra = ((s->echo + s->d) % SLIP_SUPER + SLIP_SUPER) % SLIP_SUPER;
        s->fixes++;
        slip_reset(s);
        return 1;
    }
    return 0;
}

void slip_tx(slip_t *s, double tx) { if (s->st >= 2 && s->n > 0) s->tx[EC_HIST + s->n - 1] = tx; }
