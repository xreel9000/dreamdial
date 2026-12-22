/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/tones.h"
#include <math.h>
#include <string.h>

void tone_tx_init(tone_tx *t, double f, double amp, double gf, double gamp)
{
    memset(t, 0, sizeof *t);
    dsp_nco_init(&t->car, f, SV_FS);
    dsp_nco_init(&t->guard, gf, SV_FS);
    t->amp = amp; t->guard_amp = gamp; t->sign = 1.0;
}
void tone_tx_set(tone_tx *t, int on) { t->on = on; }
void tone_tx_reverse(tone_tx *t) { t->sign = -t->sign; }
double tone_tx_sample(tone_tx *t)
{
    double a = dsp_nco_sin(&t->car), g = dsp_nco_sin(&t->guard);
    if (!t->on) return 0.0;
    return t->sign * t->amp * a + (t->guard_amp > 0.0 ? t->guard_amp * g : 0.0);
}

void tone_rx_init(tone_rx *r, double f, double min_amp)
{
    memset(r, 0, sizeof *r);
    r->f = f;
    r->min_amp = min_amp;
    r->quiet_until = 0;
    r->last_rev = -1;
}

void tone_rx_push(tone_rx *r, double x)
{
    double ph = SV_TWO_PI * r->ph;
    r->ph += r->f / SV_FS; r->ph -= floor(r->ph);
    double zr = x * cos(ph), zi = -x * sin(ph);

    r->sfr += zr - r->fre[r->fi]; r->fre[r->fi] = zr;
    r->sfi += zi - r->fim[r->fi]; r->fim[r->fi] = zi;
    r->fi = (r->fi + 1) % TONE_L;
    r->srr += zr - r->rre[r->ri]; r->rre[r->ri] = zr;
    r->sri += zi - r->rim[r->ri]; r->rim[r->ri] = zi;
    r->ri = (r->ri + 1) % TONE_LR;

    double fr = r->sfr / TONE_L, fi = r->sfi / TONE_L;      /* fast phasor */
    double qr = r->srr / TONE_LR, qi = r->sri / TONE_LR;     /* slow reference, now */
    /* reference delayed by D samples */
    double dr = r->dre[r->di], di = r->dim[r->di];
    r->dre[r->di] = qr; r->dim[r->di] = qi;
    r->di = (r->di + 1) % TONE_D;

    double amp = 2.0 * sqrt(dr * dr + di * di); /* amplitude of the delayed reference */
    r->present = 2.0 * sqrt(qr * qr + qi * qi) > r->min_amp;
    r->n++;
    if (r->n < TONE_LR + TONE_D || amp < r->min_amp) {
        r->state = 0;
        return;
    }
    /* projection of the fast phasor on the (old) reference direction */
    double p = (fr * dr + fi * di) / (amp / 2.0); /* ~ +amp/2 steady, -amp/2 after reversal */
    double half = amp / 2.0;
    if (r->state == 0) {
        if (r->n > r->quiet_until && p < 0.0) {
            r->state = 1;
            r->cand_at = r->n;
        }
    } else {
        if (p > 0.3 * half) {                    /* was noise: back out */
            r->state = 0;
        } else if (r->n - r->cand_at >= TONE_L && p < -0.6 * half) {
            if (r->nrev < TONE_NREV) r->rev_at[r->nrev] = r->cand_at - TONE_L / 2;
            r->last_rev = r->cand_at - TONE_L / 2;
            r->nrev++;
            r->state = 0;
            r->quiet_until = r->n + TONE_LR + TONE_D + TONE_L;
        }
    }
}

void tonea_init(tonea_det *d, double min_amp) { tone_det_init(d, min_amp, 2400.0); }

void tone_det_init(tonea_det *d, double min_amp, double freq)
{
    memset(d, 0, sizeof *d);
    d->min_amp = min_amp;
    d->cyc = freq / 8000.0;
}

void tonea_push(tonea_det *d, double x)
{
    /* 2400 Hz = 3/10 (Tone B 1200 Hz = 3/20) and 1800 Hz = 9/40 of the sample rate: phase from the block
     * position (exact; c24 holds the tone being detected) */
    double p24 = SV_TWO_PI * d->cyc * d->k, p18 = SV_TWO_PI * 0.225 * d->k;
    d->c24r += x * cos(p24); d->c24i -= x * sin(p24);
    d->c18r += x * cos(p18); d->c18i -= x * sin(p18);
    d->e += x * x;
    if (++d->k < TONEA_N) return;
    double t24 = (d->c24r * d->c24r + d->c24i * d->c24i) * 2.0 / TONEA_N;
    double t18 = (d->c18r * d->c18r + d->c18i * d->c18i) * 2.0 / TONEA_N;
    d->amp = 2.0 * sqrt(d->c24r * d->c24r + d->c24i * d->c24i) / TONEA_N;
    d->frac = d->e > 0 ? (t24 + t18) / d->e : 0;
    int hit = d->amp > d->min_amp && d->frac >= TONEA_FRAC && t24 > t18;
    d->run = hit ? d->run + 1 : 0;
    d->present = d->run >= TONEA_BLOCKS;
    d->k = 0;
    d->c24r = d->c24i = d->c18r = d->c18i = d->e = 0;
}
