/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/v34tx.h"
#include <math.h>
#include <string.h>

/* ---------------- convolutional encoders (Figures 10, 11, 12) ----------------
 * State bit k-1 = output of delay element k, counted from the left of the figure; Y0 = the last one.
 * Read from the figures:
 *  16-state: d1' = d4, d2' = d1 ^ Y2 ^ d4, d3' = d2 ^ Y2, d4' = d3 ^ Y1                (Y0 = d4)
 *  32-state: d1' = d5, d2' = d1 ^ Y2, d3' = d2 ^ Y1, d4' = d3 ^ Y4, d5' = d4 ^ Y2     (Y0 = d5)
 *  64-state: d1' = Y4 ^ d1 ^ d2 ^ (d3 & (d2 ^ Y1)), d2' = d1 ^ d2 ^ Y3 ^ (Y2 & d3) ^ d4,
 *            d3' = d2 ^ Y1 ^ d3, d4' = d3, d5' = d6, d6' = d5 ^ Y2 ^ d3               (Y0 = d6)
 * (the 16-state one is what v34rx decodes on real calls; tests check the free distances 4 / 4 / 5
 * of Wei's 4D codes for all three) */
#define B(s, k) (((s) >> ((k) - 1)) & 1)
int v34_conv_y0(int trellis, int s)
{
    return trellis == 64 ? B(s, 6) : trellis == 32 ? B(s, 5) : B(s, 4);
}
int v34_conv_next(int trellis, int s, int y)
{
    int Y1 = y & 1, Y2 = (y >> 1) & 1, Y3 = (y >> 2) & 1, Y4 = (y >> 3) & 1;
    int d1 = B(s, 1), d2 = B(s, 2), d3 = B(s, 3), d4 = B(s, 4), d5 = B(s, 5), d6 = B(s, 6);
    int n1, n2, n3, n4, n5 = 0, n6 = 0;
    if (trellis == 64) {
        n1 = Y4 ^ d1 ^ d2 ^ (d3 & (d2 ^ Y1));
        n2 = d1 ^ d2 ^ Y3 ^ (Y2 & d3) ^ d4;
        n3 = d2 ^ Y1 ^ d3;
        n4 = d3;
        n5 = d6;
        n6 = d5 ^ Y2 ^ d3;
    } else if (trellis == 32) {
        n1 = d5; n2 = d1 ^ Y2; n3 = d2 ^ Y1; n4 = d3 ^ Y4; n5 = d4 ^ Y2;
    } else {
        n1 = d4; n2 = d1 ^ Y2 ^ d4; n3 = d2 ^ Y2; n4 = d3 ^ Y1;
    }
    return n1 | n2 << 1 | n3 << 2 | n4 << 3 | n5 << 4 | n6 << 5;
}

/* ---------------- parameters ---------------- */
static const int sJ[6] = { 7, 8, 7, 7, 7, 8 }, sP[6] = { 12, 12, 14, 15, 16, 15 };
static const uint8_t inv7[14] = { 0, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0 };
static const uint8_t inv8[16] = { 0, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0 };

int v34tx_init(v34tx *t, int rate, int Sidx, int trellis, int expanded, const int *h, int nonlin, int answer)
{
    memset(t, 0, sizeof *t);
    if (Sidx < 0 || Sidx > 5 || rate < 2400 || rate > 33600 || rate % 2400) return 0;
    if (trellis != 16 && trellis != 32 && trellis != 64) return 0;
    t->R = rate; t->Sidx = Sidx; t->trellis = trellis; t->expanded = !!expanded;
    t->J = sJ[Sidx]; t->P = sP[Sidx];
    if ((rate * 28) % (100 * t->J)) return 0;
    t->N = rate * 28 / (100 * t->J);
    t->b = (t->N + t->P - 1) / t->P;
    t->r = t->N - (t->b - 1) * t->P;
    int cnt = 0;
    for (int f = 0; f < t->P; f++) {               /* Table 8 switching pattern, as v34rx */
        cnt += t->r;
        int hi = cnt >= t->P;
        if (hi) cnt -= t->P;
        t->swp = (t->swp << 1) | hi;
    }
    if (t->b <= 12) { t->K = 0; t->q = 0; }
    else { t->q = 0; t->K = t->b - 12; while (t->K >= 32) { t->q++; t->K -= 8; } }
    double m0 = pow(2.0, t->K / 8.0);
    t->M = 1;
    while (m0 > t->M + 1e-9) t->M++;               /* minimum: smallest integer >= 2^(K/8) */
    if (t->expanded && t->K > 0) {
        int me = (int)floor(1.25 * m0 + 0.5);       /* nearest integer to 1.25 * 2^(K/8) */
        if (me > t->M) t->M = me;
    }
    t->L = 4 * t->M * (1 << t->q);
    if (t->L / 4 > 416 || t->M > 18) return 0;
    t->w = t->b >= 56 ? 2 : 1;
    if (t->J == 7) { t->ninv = 14; for (int i = 0; i < 14; i++) t->inv[i] = inv7[i]; }
    else { t->ninv = 16; for (int i = 0; i < 16; i++) t->inv[i] = inv8[i]; }
    if (h) for (int k = 0; k < 3; k++) { t->h[k][0] = h[2 * k]; t->h[k][1] = h[2 * k + 1]; }
    t->theta = nonlin ? 0.3125 : 0.0;
    v34_shell_init(&t->sh, t->M);
    /* average energy: ring probabilities from evenly spread shell inputs, Q bits uniform */
    double er[18] = { 0 };
    int per = 1 << t->q;
    for (int rg = 0; rg < t->M; rg++) {
        double a = 0;
        for (int k = 0; k < per; k++) { int x, y; v34_quarter_point(rg * per + k, &x, &y); a += (double)x * x + (double)y * y; }
        er[rg] = a / per;
    }
    if (t->K == 0) t->e_avg = er[0];
    else {
        const int T = 2048;
        double acc = 0;
        for (int k = 0; k < T; k++) {
            int64_t R0 = (int64_t)(((double)k + 0.5) * (double)((int64_t)1 << t->K) / T);
            int ring[8];
            v34_shell_map_tab(&t->sh, R0, ring);
            for (int j = 0; j < 8; j++) acc += er[ring[j]];
        }
        t->e_avg = acc / (8.0 * T);
    }
    t->g = sqrt(t->e_avg);
    v34_scr_init(&t->scr, answer);
    return 1;
}

static int frame_high(const v34tx *t, long i) { return (t->swp >> (t->P - 1 - (int)(i % t->P))) & 1; }
int v34tx_frame_bits(const v34tx *t) { return frame_high(t, t->i) ? t->b : t->b - 1; }

static int getb(v34tx *t, v34tx_bit_src src, void *ctx) { return v34_scramble(&t->scr, src(ctx) & 1); }

/* round v (units 2^-sh_in) to the nearest multiple of 2^step (same units), ties to the smaller
 * magnitude (9.6.2 items 2 and 3) */
static int64_t round_tie_small(int64_t v, int step)
{
    int64_t S = (int64_t)1 << step, a = v < 0 ? -v : v;
    int64_t r = ((a + S / 2 - 1) >> step) << step;
    return v < 0 ? -r : r;
}

/* items 1-3: p(n), c(n) for the next symbol from x(n-1..n-3) */
static void precode_next(v34tx *t)
{
    int64_t qr = 0, qi = 0;                        /* units 2^-21 */
    for (int k = 0; k < 3; k++) {
        int64_t xr = t->xh[k][0], xi = t->xh[k][1], hr = t->h[k][0], hi = t->h[k][1];
        qr += xr * hr - xi * hi;
        qi += xr * hi + xi * hr;
    }
    int64_t pr = round_tie_small(qr, 14) >> 14, pi = round_tie_small(qi, 14) >> 14;   /* units 2^-7 */
    t->pc[0] = (int32_t)pr; t->pc[1] = (int32_t)pi;
    t->cc[0] = (int32_t)round_tie_small(pr, t->w + 7);
    t->cc[1] = (int32_t)round_tie_small(pi, t->w + 7);
}

/* item 4 + history: y = u + c, x = y - p; returns y (integer grid), writes x (2^-7 units) */
static void precode_sym(v34tx *t, int ux, int uy, int *yx, int *yy, int32_t *cx, int32_t *cy, double *xo)
{
    *cx = t->cc[0]; *cy = t->cc[1];
    int32_t Yx = (ux << 7) + t->cc[0], Yy = (uy << 7) + t->cc[1];
    int32_t Xx = Yx - t->pc[0], Xy = Yy - t->pc[1];
    *yx = Yx >> 7; *yy = Yy >> 7;                 /* c is a multiple of 2 (or 4): exact */
    xo[0] = Xx / 128.0; xo[1] = Xy / 128.0;
    t->xh[2][0] = t->xh[1][0]; t->xh[2][1] = t->xh[1][1];
    t->xh[1][0] = t->xh[0][0]; t->xh[1][1] = t->xh[0][1];
    t->xh[0][0] = Xx; t->xh[0][1] = Xy;
    precode_next(t);
}

static void rot_cw(int *x, int *y, int r)
{
    for (int i = 0; i < (r & 3); i++) { int a = *x; *x = *y; *y = -a; }
}

static cplx nonlin(const v34tx *t, const double *x)
{
    cplx v = x[0] + I * x[1];
    if (t->theta == 0.0) return v;
    double z = t->theta * (x[0] * x[0] + x[1] * x[1]) / t->e_avg;
    return v * (1.0 + z / 6.0 + z * z / 120.0);
}

void v34tx_frame(v34tx *t, v34tx_bit_src src, void *ctx, cplx out[8])
{
    int high = frame_high(t, t->i);
    int I1[4], I2[4], I3[4], Qa[4] = { 0 }, Qb[4] = { 0 }, ring[8] = { 0 };
    if (t->K > 0) {
        int64_t R0 = 0;
        int ns = high ? t->K : t->K - 1;            /* low frames: S(K) = 0 */
        for (int k = 0; k < ns; k++) R0 |= (int64_t)getb(t, src, ctx) << k;
        for (int j = 0; j < 4; j++) {
            I1[j] = getb(t, src, ctx); I2[j] = getb(t, src, ctx); I3[j] = getb(t, src, ctx);
            for (int k = 0; k < t->q; k++) Qa[j] |= getb(t, src, ctx) << k;
            for (int k = 0; k < t->q; k++) Qb[j] |= getb(t, src, ctx) << k;
        }
        v34_shell_map_tab(&t->sh, R0, ring);
    } else {
        int nb = high ? t->b : t->b - 1;            /* 8, 9, 11 or 12 bits (9.3.2) */
        for (int j = 0; j < 4; j++) {
            I1[j] = getb(t, src, ctx); I2[j] = getb(t, src, ctx);
            I3[j] = j < nb - 8 ? getb(t, src, ctx) : 0;
        }
    }
    for (int j = 0; j < 4; j++, t->m++) {
        long m = t->m;
        int Z = (t->zprev + I2[j] + 2 * I3[j]) & 3;
        t->zprev = Z;
        int x0, y0, x1, y1, yx0, yy0, yx1, yy1;
        int32_t c0x, c0y, c1x, c1y;
        double xo0[2], xo1[2];
        v34_quarter_point(Qa[j] + (ring[2 * j] << t->q), &x0, &y0);
        rot_cw(&x0, &y0, Z);
        precode_sym(t, x0, y0, &yx0, &yy0, &c0x, &c0y, xo0);       /* steps 1-3 */
        c1x = t->cc[0]; c1y = t->cc[1];                             /* c(2m + 1) */
        int C0 = (((c0x + c0y) >> 8) ^ ((c1x + c1y) >> 8)) & 1;     /* step 4: parity of (re + im) of c/2 */
        int V0 = 0;
        long hf = 2L * t->P;
        if (m % hf == 0) V0 = t->inv[(int)((m / hf + t->ninv - 2) % t->ninv)];
        int U0 = v34_conv_y0(t->trellis, t->cs) ^ C0 ^ V0;          /* step 5 */
        v34_quarter_point(Qb[j] + (ring[2 * j + 1] << t->q), &x1, &y1);
        rot_cw(&x1, &y1, Z + 2 * I1[j] + U0);                       /* step 6 */
        precode_sym(t, x1, y1, &yx1, &yy1, &c1x, &c1y, xo1);       /* steps 7-8 */
        int y = v34_t13(v34_subset(yx0, yy0), v34_subset(yx1, yy1)); /* step 9 */
        t->cs = v34_conv_next(t->trellis, t->cs, y);
        out[2 * j] = nonlin(t, xo0);
        out[2 * j + 1] = nonlin(t, xo1);
    }
    t->i++;
}

static int power_bit(void *ctx)
{
    uint32_t *x = ctx;
    *x = *x * 1664525u + 1013904223u;
    return (int)(*x >> 31);
}

double v34tx_power(const v34tx *t)
{
    int plain = t->theta == 0.0;
    for (int k = 0; k < 3; k++) plain &= !t->h[k][0] && !t->h[k][1];
    if (plain) return 1.0;
    v34tx c = *t;
    uint32_t x = 1;
    double acc = 0;
    for (int f = 0; f < 160; f++) {
        cplx s[8];
        v34tx_frame(&c, power_bit, &x, s);
        for (int j = 0; j < 8; j++) acc += creal(s[j] * conj(s[j]));
    }
    return acc / (160 * 8) / t->e_avg;
}
