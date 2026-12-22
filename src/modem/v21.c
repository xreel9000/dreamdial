/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/v21.h"
#include <math.h>
#include <string.h>

void v21_tx_init(v21_tx *t, int high, double amp, v21_bit_src src, void *ctx)
{
    t->f1 = high ? 1650.0 : 980.0;
    t->f0 = high ? 1850.0 : 1180.0;
    t->amp = amp;
    t->spb = SV_FS / V21_BAUD;
    t->acc = 0.0;
    t->on = 0;
    t->cur = 1;
    t->src = src;
    t->ctx = ctx;
    dsp_nco_init(&t->nco, t->f1, SV_FS);
}

static void tx_load_bit(v21_tx *t)
{
    t->cur = t->src(t->ctx) ? 1 : 0;
    dsp_nco_set_freq(&t->nco, t->cur ? t->f1 : t->f0, SV_FS);
}

void v21_tx_start(v21_tx *t)
{
    t->on = 1;
    t->acc = 0.0;
    tx_load_bit(t);
}

void v21_tx_stop(v21_tx *t) { t->on = 0; }

double v21_tx_sample(v21_tx *t)
{
    if (!t->on)
        return 0.0;
    double y = t->amp * dsp_nco_sin(&t->nco);
    t->acc += 1.0;
    if (t->acc >= t->spb) {
        t->acc -= t->spb;
        tx_load_bit(t);
    }
    return y;
}

void v21_rx_init(v21_rx *r, int high, double min_amp, v21_bit_sink sink,
                 v21_carrier_cb ccb, void *ctx)
{
    memset(r, 0, sizeof *r);
    r->f1 = high ? 1650.0 : 980.0;
    r->f0 = high ? 1850.0 : 1180.0;
    r->spb = SV_FS / V21_BAUD;
    double e = min_amp * V21_W / 2.0;
    r->thr_on = e * e;
    r->sink = sink;
    r->ccb = ccb;
    r->ctx = ctx;
}

static void carrier_set(v21_rx *r, int on)
{
    if (r->carrier == on)
        return;
    r->carrier = on;
    if (on) {
        r->clk = 0.0;
        r->prev_sign = 0;
        r->fast = 6;
    }
    if (r->ccb)
        r->ccb(r->ctx, on);
}

void v21_rx_push(v21_rx *r, double x)
{
    /* sliding single-bin DFT at both tones; stored products make removal exact */
    double c1 = cos(SV_TWO_PI * r->ph1), s1 = -sin(SV_TWO_PI * r->ph1);
    double c0 = cos(SV_TWO_PI * r->ph0), s0 = -sin(SV_TWO_PI * r->ph0);
    r->ph1 += r->f1 / SV_FS; r->ph1 -= floor(r->ph1);
    r->ph0 += r->f0 / SV_FS; r->ph0 -= floor(r->ph0);

    int k = r->idx;
    r->s1r += x * c1 - r->r1[k]; r->r1[k] = x * c1;
    r->s1i += x * s1 - r->i1[k]; r->i1[k] = x * s1;
    r->s0r += x * c0 - r->r0[k]; r->r0[k] = x * c0;
    r->s0i += x * s0 - r->i0[k]; r->i0[k] = x * s0;
    r->sqsum += x * x - r->sq[k]; r->sq[k] = x * x;
    r->idx = (k + 1) % V21_W;

    double p1 = r->s1r * r->s1r + r->s1i * r->s1i;
    double p0 = r->s0r * r->s0r + r->s0i * r->s0i;
    double e = p1 + p0;
    double d = p1 - p0;

    /* carrier detect with hysteresis */
    /* spectral purity: the two FSK bins must hold a fair share of the window energy; this
     * rejects other-band signals that merely leak into the bins */
    int pure = r->sqsum > 1e-9 && 2.0 * e / (V21_W * r->sqsum) > 0.25;
    if (e > r->thr_on && pure) { r->above++; r->below = 0; }
    else if (e < r->thr_on * 0.25) { r->below++; r->above = 0; }
    else { r->above = 0; }
    if (!r->carrier && r->above >= V21_W)
        carrier_set(r, 1);
    else if (r->carrier && r->below >= 2 * V21_W)
        carrier_set(r, 0);
    if (!r->carrier)
        return;

    /* bit clock: decide when the clock wraps; align wrap to (zero crossing of d) + half a bit,
     * i.e. when the window lies entirely inside one bit */
    int sign = d > 0 ? 1 : -1;
    if (r->prev_sign && sign != r->prev_sign) {
        double err = r->clk - r->spb / 2.0;
        if (err > r->spb / 2.0) err -= r->spb;
        if (err < -r->spb / 2.0) err += r->spb;
        r->clk -= (r->fast > 0 ? 0.6 : 0.12) * err;
        if (r->fast > 0) r->fast--;
    }
    r->prev_sign = sign;
    r->clk += 1.0;
    if (r->clk >= r->spb) {
        r->clk -= r->spb;
        if (r->clk < 0.0) r->clk = 0.0;
        if (r->sink)
            r->sink(r->ctx, sign > 0);
    }
}
