/* SPDX-License-Identifier: MPL-2.0 */
#include "dsp/dsp.h"
#include <math.h>

void dsp_nco_init(dsp_nco *n, double f, double fs) { n->phase = 0.0; n->inc = f / fs; }
void dsp_nco_set_freq(dsp_nco *n, double f, double fs) { n->inc = f / fs; }

double dsp_nco_sin(dsp_nco *n)
{
    double y = sin(SV_TWO_PI * n->phase);
    n->phase += n->inc;
    n->phase -= floor(n->phase);
    return y;
}

void dsp_biquad_init(dsp_biquad *q, double b0, double b1, double b2, double a1, double a2)
{
    q->b0 = b0; q->b1 = b1; q->b2 = b2; q->a1 = a1; q->a2 = a2; q->z1 = q->z2 = 0.0;
}

double dsp_biquad_run(dsp_biquad *q, double x)
{
    double y = q->b0 * x + q->z1;
    q->z1 = q->b1 * x - q->a1 * y + q->z2;
    q->z2 = q->b2 * x - q->a2 * y;
    return y;
}

void dsp_goertzel_init(dsp_goertzel *g, double f, double fs, int block)
{
    g->coeff = 2.0 * cos(SV_TWO_PI * f / fs);
    g->s1 = g->s2 = g->energy = 0.0;
    g->n = block;
    g->count = 0;
}

int dsp_goertzel_push(dsp_goertzel *g, double x, double *frac, double *rms)
{
    double s = x + g->coeff * g->s1 - g->s2;
    g->s2 = g->s1;
    g->s1 = s;
    g->energy += x * x;
    if (++g->count < g->n)
        return 0;
    double p = g->s1 * g->s1 + g->s2 * g->s2 - g->coeff * g->s1 * g->s2;
    *frac = g->energy > 1e-9 ? 2.0 * p / ((double)g->n * g->energy) : 0.0;
    *rms = sqrt(g->energy / g->n);
    g->s1 = g->s2 = g->energy = 0.0;
    g->count = 0;
    return 1;
}

double dsp_rrc(double x, double beta)
{
    const double pi = SV_TWO_PI / 2.0;
    if (fabs(x) < 1e-9)
        return 1.0 - beta + 4.0 * beta / pi;
    double d = 4.0 * beta * x;
    if (fabs(fabs(d) - 1.0) < 1e-9)
        return beta / sqrt(2.0) * ((1.0 + 2.0 / pi) * sin(pi / (4.0 * beta)) +
                                   (1.0 - 2.0 / pi) * cos(pi / (4.0 * beta)));
    return (sin(pi * x * (1.0 - beta)) + d * cos(pi * x * (1.0 + beta))) /
           (pi * x * (1.0 - d * d));
}
