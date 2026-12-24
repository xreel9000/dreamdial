/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/qam.h"
#include "dsp/dsp.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>

#define PI 3.14159265358979323846
#define SQRT1_2 0.70710678118654752440

const double v34_sym_rate[6] = { 2400.0, 8000.0 * 12 / 35, 2800.0, 3000.0, 3200.0, 8000.0 * 3 / 7 };

cplx qam4_point(int z)
{
    static const cplx r[4] = { 1.0, -I, -1.0, I };    /* clockwise rotations */
    return (SQRT1_2 + SQRT1_2 * I) * r[z & 3];
}

int qam4_decide(cplx y)
{
    /* Z=0: +45deg, 1: -45, 2: -135, 3: +135 */
    double re = creal(y), im = cimag(y);
    if (re >= 0) return im >= 0 ? 0 : 1;
    return im < 0 ? 2 : 3;
}

/* ---------------- scrambler ---------------- */
void v34_scr_init(v34_scr *s, int answer) { s->sr = 0; s->tap = answer ? 5 : 18; }

int v34_scramble(v34_scr *s, int bit)
{
    int b = (bit ^ (int)(s->sr >> (s->tap - 1)) ^ (int)(s->sr >> 22)) & 1;
    s->sr = (s->sr << 1) | (uint32_t)b;
    return b;
}

int v34_descramble(v34_scr *s, int bit)
{
    int b = (bit ^ (int)(s->sr >> (s->tap - 1)) ^ (int)(s->sr >> 22)) & 1;
    s->sr = (s->sr << 1) | (uint32_t)(bit & 1);
    return b;
}

/* ---------------- modulator ---------------- */
#define HN (2 * QAM_SPAN + 2)

void qam_tx_init(qam_tx *t, double S, double fc, double beta, double amp, qam_sym_src src, void *ctx)
{
    memset(t, 0, sizeof *t);
    t->fs = SV_FS; t->S = S; t->fc = fc; t->beta = beta;
    t->amp = amp / dsp_rrc(0.0, beta);
    t->src = src; t->ctx = ctx;
    t->end_k = -1;
}

double v34_preemph_db(int idx, double u)
{
    if (idx < 1 || idx > 10) return 0.0;
    if (idx <= 5) return 2.0 * idx * u;                    /* Figure 1: alpha = 2 idx dB */
    double beta = 0.5 * (idx - 5), gamma = 2.0 * beta;     /* Figure 2: beta at 0.8, beta + gamma at 1.2; */
    if (u <= 0.4) return 0.0;                              /* 0.4 .. 0.8 is left open, ramp across it */
    if (u <= 0.8) return beta * (u - 0.4) / 0.4;
    return beta + gamma * (u - 0.8) / 0.4;
}

/* weighted least-squares fit of a symmetric FIR to the template, heavy inside fc +- 0.45 S, then scaled
 * so that the RRC spectrum keeps its power */
void qam_tx_set_preemph(qam_tx *t, int idx)
{
    t->pre_idx = 0;
    if (idx < 1 || idx > 10) return;
    double G[QAM_PRE + 1][QAM_PRE + 2] = {{0}};
    enum { N = 400 };
    for (int j = 0; j <= N; j++) {
        double f = 4000.0 * j / N, d = fabs(f - t->fc) / t->S;
        double fe = f < t->fc - 0.6 * t->S ? t->fc - 0.6 * t->S : f > t->fc + 0.6 * t->S ? t->fc + 0.6 * t->S : f;
        double A = pow(10.0, v34_preemph_db(idx, fe / t->S) / 20.0);
        double w = (d <= 0.56 ? 1.0 : 0.02) / (A * A);     /* relative (dB) error */
        double c[QAM_PRE + 1];
        for (int k = 0; k <= QAM_PRE; k++) c[k] = (k ? 2.0 : 1.0) * cos(SV_TWO_PI * f * k / t->fs);
        for (int a = 0; a <= QAM_PRE; a++) {
            for (int b = 0; b <= QAM_PRE; b++) G[a][b] += w * c[a] * c[b];
            G[a][QAM_PRE + 1] += w * c[a] * A;
        }
    }
    for (int i = 0; i <= QAM_PRE; i++) {                   /* Gauss (symmetric positive definite) */
        G[i][i] += 1e-9;
        for (int r = i + 1; r <= QAM_PRE; r++) {
            double m = G[r][i] / G[i][i];
            for (int c = i; c <= QAM_PRE + 1; c++) G[r][c] -= m * G[i][c];
        }
    }
    for (int i = QAM_PRE; i >= 0; i--) {
        double s = G[i][QAM_PRE + 1];
        for (int c = i + 1; c <= QAM_PRE; c++) s -= G[i][c] * t->pre[c];
        t->pre[i] = s / G[i][i];
    }
    double p0 = 0, p1 = 0;
    for (int j = 0; j <= N; j++) {
        double f = 4000.0 * j / N, d = fabs(f - t->fc) / t->S;
        double lo = 0.5 * (1.0 - t->beta), hi = 0.5 * (1.0 + t->beta);
        double P = d <= lo ? 1.0 : d >= hi ? 0.0 : 0.5 * (1.0 + cos(PI * (d - lo) / (hi - lo)));
        double A = t->pre[0];
        for (int k = 1; k <= QAM_PRE; k++) A += 2.0 * t->pre[k] * cos(SV_TWO_PI * f * k / t->fs);
        p0 += P; p1 += P * A * A;
    }
    for (int k = 0; k <= QAM_PRE; k++) t->pre[k] *= sqrt(p0 / p1);
    memset(t->dl, 0, sizeof t->dl);
    t->di = 0;
    t->pre_idx = idx;
}

double qam_tx_sample(qam_tx *t)
{
    /* symbol k sits at time k/S + SPAN/S, so the first pulse starts at t = 0 */
    double tk = (double)t->n * t->S / t->fs - QAM_SPAN;     /* time in symbols */
    long need = (long)floor(tk) + QAM_SPAN;
    while (!t->ended && t->k_next <= need) {
        cplx s;
        if (t->src(t->ctx, &s)) {
            t->hist[t->k_next % HN] = s;
            t->k_next++;
        } else {
            t->ended = 1;
            t->end_k = t->k_next;
        }
    }
    cplx acc = 0.0;
    long k_lo = (long)ceil(tk - QAM_SPAN), k_hi = (long)floor(tk + QAM_SPAN);
    if (k_lo < 0) k_lo = 0;
    if (k_hi >= t->k_next) k_hi = t->k_next - 1;
    for (long k = k_lo; k <= k_hi; k++) acc += t->hist[k % HN] * dsp_rrc(tk - (double)k, t->beta);
    double ph = SV_TWO_PI * t->fc * (double)t->n / t->fs;
    t->n++;
    double y = t->amp * (creal(acc) * cos(ph) - cimag(acc) * sin(ph));
    if (!t->pre_idx) return y;
    enum { L = 2 * QAM_PRE + 1 };
    t->dl[t->di] = y;
    int c = (t->di + L - QAM_PRE) % L;
    y = t->pre[0] * t->dl[c];
    for (int k = 1; k <= QAM_PRE; k++) y += t->pre[k] * (t->dl[(c + k) % L] + t->dl[(c + L - k) % L]);
    t->di = (t->di + 1) % L;
    return y;
}

int qam_tx_done(const qam_tx *t)
{
    return t->ended && (double)t->n * t->S / t->fs - QAM_SPAN > (double)t->end_k + QAM_SPAN;
}

/* ---------------- receive front end ---------------- */
void qam_fe_init(qam_fe *f, double S, double fc)
{
    memset(f, 0, sizeof *f);
    f->fs = SV_FS; f->S = S; f->fc = fc;
    f->step = f->fs / (2.0 * S);
    double cut = 0.65 * S;                     /* band edge S/2 * (1 + beta), beta up to ~0.3 */
    double sum = 0.0;
    for (int i = 0; i < QAM_LPF; i++) {
        double m = i - (QAM_LPF - 1) / 2.0;
        double h = m == 0 ? 2.0 * cut / f->fs : sin(SV_TWO_PI * cut * m / f->fs) / (PI * m);
        h *= 0.54 - 0.46 * cos(SV_TWO_PI * i / (QAM_LPF - 1));
        f->lpf[i] = h; sum += h;
    }
    for (int i = 0; i < QAM_LPF; i++) f->lpf[i] /= sum;
    f->t_next = QAM_INTERP;
}

static double interp_w(double u)   /* windowed sinc, |u| < QAM_INTERP */
{
    double s = fabs(u) < 1e-12 ? 1.0 : sin(PI * u) / (PI * u);
    return s * (0.42 + 0.5 * cos(PI * u / QAM_INTERP) + 0.08 * cos(2.0 * PI * u / QAM_INTERP));
}

int qam_fe_push(qam_fe *f, double x, cplx *out)
{
    double ph = SV_TWO_PI * f->fc * (double)f->n / f->fs;
    f->mix[f->mi] = x * (cos(ph) - I * sin(ph));
    cplx acc = 0.0;
    for (int i = 0; i < QAM_LPF; i++) acc += f->lpf[i] * f->mix[(f->mi - i + QAM_LPF) % QAM_LPF];
    f->mi = (f->mi + 1) % QAM_LPF;
    f->bb[f->bi] = acc;
    f->bi = (f->bi + 1) % QAM_FE_RING;
    long newest = f->n;                       /* bb index of the sample just added */
    f->n++;
    int no = 0;
    while (floor(f->t_next) + QAM_INTERP <= newest) {
        long c = (long)floor(f->t_next);
        double fr = f->t_next - (double)c;
        cplx y = 0.0;
        for (int i = -QAM_INTERP + 1; i <= QAM_INTERP; i++) {
            long idx = c + i;
            int r = (int)((f->bi - 1 - (newest - idx)) % QAM_FE_RING);
            if (r < 0) r += QAM_FE_RING;
            y += f->bb[r] * interp_w((double)i - fr);
        }
        out[no++] = y;
        f->t_next += f->step;
    }
    return no;
}

/* ---------------- equaliser ---------------- */
void qam_eq_init(qam_eq *e, int ntaps, double mu)
{
    memset(e, 0, sizeof *e);
    e->n = ntaps > QAM_EQ_MAX ? QAM_EQ_MAX : ntaps;
    e->mu = mu;
    e->w[e->n / 2] = 1.0;
}

cplx qam_eq_out(const qam_eq *e, const cplx *x)
{
    cplx y = 0.0;
    for (int i = 0; i < e->n; i++) y += e->w[i] * x[i];
    return y;
}

void qam_eq_update(qam_eq *e, const cplx *x, cplx err)
{
    double p = 1e-9;
    for (int i = 0; i < e->n; i++) p += creal(x[i] * conj(x[i]));
    cplx g = e->mu * err / p;
    for (int i = 0; i < e->n; i++) e->w[i] += g * conj(x[i]);
}

double qam_eq_train_ls(qam_eq *e, const cplx *const *X, const cplx *d, int K)
{
    int n = e->n;
    cplx *R = calloc((size_t)n * n, sizeof *R), p[QAM_EQ_MAX] = { 0 };
    if (!R) return -100.0;                    /* no memory: the worst fit, the taps untouched */
    for (int k = 0; k < K; k++)
        for (int i = 0; i < n; i++) {
            cplx ci = conj(X[k][i]);
            p[i] += ci * d[k];
            for (int j = 0; j <= i; j++) R[i * n + j] += ci * X[k][j];
        }
    double tr = 0.0;
    for (int i = 0; i < n; i++) tr += creal(R[i * n + i]);
    for (int i = 0; i < n; i++) R[i * n + i] += 1e-7 * tr / n;
    /* Cholesky R = L L^H (lower triangle; R[i][j] for j <= i holds sum conj(x_i) x_j = conj(R_ji)) */
    for (int j = 0; j < n; j++) {
        double dd = creal(R[j * n + j]);
        for (int k = 0; k < j; k++) dd -= creal(R[j * n + k] * conj(R[j * n + k]));
        R[j * n + j] = sqrt(dd > 1e-30 ? dd : 1e-30);
        for (int i = j + 1; i < n; i++) {
            cplx v = R[i * n + j];
            for (int k = 0; k < j; k++) v -= R[i * n + k] * conj(R[j * n + k]);
            R[i * n + j] = v / creal(R[j * n + j]);
        }
    }
    /* L y = p, then L^H w = y */
    cplx y[QAM_EQ_MAX];
    for (int i = 0; i < n; i++) {
        cplx v = p[i];
        for (int k = 0; k < i; k++) v -= R[i * n + k] * y[k];
        y[i] = v / creal(R[i * n + i]);
    }
    for (int i = n - 1; i >= 0; i--) {
        cplx v = y[i];
        for (int k = i + 1; k < n; k++) v -= conj(R[k * n + i]) * e->w[k];
        e->w[i] = v / creal(R[i * n + i]);
    }
    free(R);
    double se = 0.0, sd = 0.0;
    for (int k = 0; k < K; k++) {
        cplx r = d[k] - qam_eq_out(e, X[k]);
        se += creal(r * conj(r));
        sd += creal(d[k] * conj(d[k]));
    }
    return 10.0 * log10(sd / (se + 1e-30));
}
