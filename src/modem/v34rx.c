/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/v34rx.h"
#include "modem/v34tx.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- constellation tables ---------------- */
#define QN 416
static int16_t qpt[QN][2];
static int16_t qlab[25][25];          /* [ (y+47)/4 ][ (x+47)/4 ] for x, y = 1 mod 4 */
static int8_t  sub8[8][8];            /* Figure 9 label by (x mod 8, y mod 8) */
static int     tables_ready;

static void tables(void)
{
    if (tables_ready) return;
    int n = 0, xs[625], ys[625];
    for (int a = -12; a <= 12; a++)
        for (int c = -12; c <= 12; c++) { xs[n] = 4 * a + 1; ys[n] = 4 * c + 1; n++; }
    /* sort by magnitude, then the greater imaginary part first (9.1) */
    for (int i = 1; i < n; i++) {
        int x = xs[i], y = ys[i], j = i - 1;
        long e = (long)x * x + (long)y * y;
        while (j >= 0) {
            long ej = (long)xs[j] * xs[j] + (long)ys[j] * ys[j];
            if (ej < e || (ej == e && ys[j] >= y)) break;
            xs[j + 1] = xs[j]; ys[j + 1] = ys[j]; j--;
        }
        xs[j + 1] = x; ys[j + 1] = y;
    }
    for (int i = 0; i < 25; i++) for (int k = 0; k < 25; k++) qlab[i][k] = -1;
    for (int i = 0; i < QN; i++) {
        qpt[i][0] = (int16_t)xs[i]; qpt[i][1] = (int16_t)ys[i];
        qlab[(ys[i] + 47) / 4][(xs[i] + 47) / 4] = (int16_t)i;
    }
    /* Figure 9: rows y = 3, 1, -1, -3; columns x = -3, -1, 1, 3 */
    static const int f9[4][4] = { { 1, 6, 5, 2 }, { 4, 3, 0, 7 }, { 5, 2, 1, 6 }, { 0, 7, 4, 3 } };
    static const int yv[4] = { 3, 1, -1, -3 }, xv[4] = { -3, -1, 1, 3 };
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            int x = xv[c] & 7, y = yv[r] & 7;
            sub8[x][y] = (int8_t)f9[r][c];
            sub8[(x + 4) & 7][(y + 4) & 7] = (int8_t)f9[r][c];   /* period (4, 4) */
        }
    tables_ready = 1;
}

int v34_quarter_label(int x, int y)
{
    tables();
    if (((x & 3) != 1) || ((y & 3) != 1) || x < -47 || x > 49 || y < -47 || y > 49) return -1;
    return qlab[(y + 47) / 4][(x + 47) / 4];
}
void v34_quarter_point(int label, int *x, int *y) { tables(); *x = qpt[label][0]; *y = qpt[label][1]; }
int v34_subset(int x, int y) { tables(); return sub8[x & 7][y & 7]; }

/* rotation class r: the point is a quarter point rotated clockwise by r * 90 degrees */
static int rot_class(int x, int y)
{
    int a = x & 3, b = y & 3;
    return a == 1 ? (b == 1 ? 0 : 1) : (b == 3 ? 2 : 3);
}
/* label of the quarter point v with u = v rotated clockwise by r; -1 outside the table */
static int unrot_label(int x, int y, int r)
{
    for (int i = 0; i < r; i++) { int t = x; x = -y; y = t; }   /* counter-clockwise */
    return v34_quarter_label(x, y);
}
static void rot_cw(int *x, int *y, int r)
{
    for (int i = 0; i < (r & 3); i++) { int t = *x; *x = *y; *y = -t; }
}

/* Table 13: [s(2m)][s(2m+1)] -> Y4 Y3 Y2 Y1 */
static const uint8_t t13[8][8] = {
    { 0x0, 0x0, 0x1, 0x1, 0x8, 0x8, 0x9, 0x9 }, { 0x3, 0x2, 0x2, 0x3, 0xB, 0xA, 0xA, 0xB },
    { 0x5, 0x5, 0x4, 0x4, 0xD, 0xD, 0xC, 0xC }, { 0x6, 0x7, 0x7, 0x6, 0xE, 0xF, 0xF, 0xE },
    { 0x8, 0x8, 0x9, 0x9, 0x0, 0x0, 0x1, 0x1 }, { 0xB, 0xA, 0xA, 0xB, 0x3, 0x2, 0x2, 0x3 },
    { 0xD, 0xD, 0xC, 0xC, 0x5, 0x5, 0x4, 0x4 }, { 0xE, 0xF, 0xF, 0xE, 0x6, 0x7, 0x7, 0x6 } };

/* ---------------- shell mapping (9.4) ---------------- */
typedef v34_shell shell_t;
static int64_t g2f(int M, int p) { return (p < 0 || p > 2 * (M - 1)) ? 0 : M - abs(p - M + 1); }
static void shell_tables(shell_t *s, int M)
{
    s->M = M; s->n4 = 4 * (M - 1) + 1; s->n8 = 8 * (M - 1) + 1;
    for (int p = 0; p < s->n4; p++) { int64_t a = 0; for (int k = 0; k <= p; k++) a += g2f(M, k) * g2f(M, p - k); s->g4[p] = a; }
    for (int p = 0; p < s->n8; p++) {
        int64_t a = 0;
        for (int k = 0; k <= p; k++) if (k < s->n4 && p - k < s->n4) a += s->g4[k] * s->g4[p - k];
        s->g8[p] = a;
    }
    s->z8[0] = 0;
    for (int p = 0; p < s->n8; p++) s->z8[p + 1] = s->z8[p] + s->g8[p];
}
static int64_t G4(const shell_t *s, int p) { return (p < 0 || p >= s->n4) ? 0 : s->g4[p]; }

/* shell mapping with prepared tables (v34rx_init's energy estimate calls this 2048 times: rebuilding
 * the tables per call cost ~9 ms at the start of B1, enough to underrun the live audio stream) */
static int shell_map_t(const shell_t *sp, int64_t R0, int *ring)
{
    const shell_t *s = sp;
    int M = s->M;
    if (R0 < 0 || R0 >= s->z8[s->n8]) return 0;
    int A = 0;
    while (A + 1 < s->n8 && s->z8[A + 1] <= R0) A++;
    int64_t R1 = R0 - s->z8[A];
    int B = 0;
    while (R1 - G4(s, B) * G4(s, A - B) >= 0) { R1 -= G4(s, B) * G4(s, A - B); B++; }
    int64_t R2 = R1 % G4(s, B), R3 = R1 / G4(s, B);
    int C = 0; int64_t R4 = R2;
    while (R4 - g2f(M, C) * g2f(M, B - C) >= 0) { R4 -= g2f(M, C) * g2f(M, B - C); C++; }
    int D = 0; int64_t R5 = R3;
    while (R5 - g2f(M, D) * g2f(M, A - B - D) >= 0) { R5 -= g2f(M, D) * g2f(M, A - B - D); D++; }
    int64_t E = R4 % g2f(M, C), F = R4 / g2f(M, C), G = R5 % g2f(M, D), H = R5 / g2f(M, D);
    int sums[4] = { C, B - C, D, A - B - D };
    int64_t v[4] = { E, F, G, H };
    for (int k = 0; k < 4; k++) {
        if (sums[k] < M) { ring[2 * k] = (int)v[k]; ring[2 * k + 1] = sums[k] - (int)v[k]; }
        else { ring[2 * k + 1] = M - 1 - (int)v[k]; ring[2 * k] = sums[k] - ring[2 * k + 1]; }
    }
    return 1;
}

void v34_shell_init(v34_shell *s, int M) { shell_tables(s, M); }
int  v34_shell_map_tab(const v34_shell *s, int64_t R0, int *ring) { return shell_map_t(s, R0, ring); }
int  v34_t13(int s0, int s1) { return t13[s0 & 7][s1 & 7]; }

int v34_shell_map(int64_t R0, int M, int *ring)
{
    if (M < 1 || M > 18) return 0;
    shell_t s; shell_tables(&s, M);
    return shell_map_t(&s, R0, ring);
}

static int64_t shell_unmap_t(const shell_t *s, const int *m)
{
    int M = s->M;
    int sm[4] = { m[0] + m[1], m[2] + m[3], m[4] + m[5], m[6] + m[7] };
    int64_t v[4];
    for (int k = 0; k < 4; k++) v[k] = sm[k] < M ? m[2 * k] : M - 1 - m[2 * k + 1];
    int C = sm[0], B = sm[0] + sm[1], D = sm[2], A = B + sm[2] + sm[3];
    int64_t R4 = v[0] + v[1] * g2f(M, C), R5 = v[2] + v[3] * g2f(M, D);
    int64_t R2 = R4, R3 = R5;
    for (int p = 0; p < C; p++) R2 += g2f(M, p) * g2f(M, B - p);
    for (int p = 0; p < D; p++) R3 += g2f(M, p) * g2f(M, A - B - p);
    int64_t R1 = R2 + R3 * G4(s, B);
    for (int p = 0; p < B; p++) R1 += G4(s, p) * G4(s, A - p);
    return R1 + s->z8[A];
}
int64_t v34_shell_unmap(const int *ring, int M)
{
    shell_t s; shell_tables(&s, M);
    return shell_unmap_t(&s, ring);
}

/* ---------------- parameters (8.1, 8.2, 9.2) ---------------- */
static const int sJ[6] = { 7, 8, 7, 7, 7, 8 }, sP[6] = { 12, 12, 14, 15, 16, 15 };
static const uint8_t inv7[14] = { 0, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0 };
static const uint8_t inv8[16] = { 0, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0 };


static int valid_pt(const v34rx *v, int x, int y)
{
    int l = unrot_label(x, y, rot_class(x, y));
    return l >= 0 && l < v->L / 4;
}

int v34rx_init(v34rx *v, int rate, int Sidx)
{
    tables();
    memset(v, 0, sizeof *v);
    if (Sidx < 0 || Sidx > 5 || rate < 2400 || rate > 33600 || rate % 2400) return 0;
    v->R = rate; v->Sidx = Sidx; v->S = v34_sym_rate[Sidx];
    v->J = sJ[Sidx]; v->P = sP[Sidx];
    if ((rate * 28) % (100 * v->J)) return 0;
    v->N = rate * 28 / (100 * v->J);
    v->b = (v->N + v->P - 1) / v->P;
    v->r = v->N - (v->b - 1) * v->P;
    int cnt = 0;
    for (int f = 0; f < v->P; f++) {
        cnt += v->r;
        int hi = cnt >= v->P;
        if (hi) cnt -= v->P;
        v->swp = (v->swp << 1) | hi;
    }
    if (v->b <= 12) { v->K = 0; v->q = 0; }
    else { v->q = 0; v->K = v->b - 12; while (v->K >= 32) { v->q++; v->K -= 8; } }
    v->M = 1;
    while (pow(2.0, v->K / 8.0) > v->M + 1e-9) v->M++;
    v->L = 4 * v->M * (1 << v->q);
    if (v->L / 4 > QN || v->M > 18) return 0;
    if (v->J == 7) { v->ninv = 14; for (int i = 0; i < 14; i++) v->inv[i] = inv7[i]; }
    else { v->ninv = 16; for (int i = 0; i < 16; i++) v->inv[i] = inv8[i]; }
    shell_tables(&v->sh, v->M);
    /* average energy: ring probabilities from evenly spread shell inputs, Q bits uniform */
    double er[18] = { 0 };
    int per = 1 << v->q;
    for (int rg = 0; rg < v->M; rg++) {
        double a = 0;
        for (int k = 0; k < per; k++) { int l = rg * per + k; a += (double)qpt[l][0] * qpt[l][0] + (double)qpt[l][1] * qpt[l][1]; }
        er[rg] = a / per;
    }
    if (v->K == 0) v->e_avg = er[0];
    else {
        const int T = 2048;
        double acc = 0;
        for (int t = 0; t < T; t++) {
            int64_t R0 = (int64_t)(((double)t + 0.5) * (double)((int64_t)1 << v->K) / T);
            int ring[8];
            shell_map_t(&v->sh, R0, ring);
            for (int k = 0; k < 8; k++) acc += er[ring[k]];
        }
        v->e_avg = acc / (8.0 * T);
    }
    v->g = sqrt(v->e_avg);         /* training points have unit magnitude, same average power */
    v->mse = v->mse_v = v->e_avg * 1e-3;
    v34rx_set_trellis(v, 16);
    v34_scr_init(&v->dscr, 1);     /* GPA (V.90 6.5) */
    return 1;
}

void v34rx_set_trellis(v34rx *v, int states)
{
    v->ns = states;
    v->tb = states == 64 ? V34RX_TBM : states == 32 ? 32 : V34RX_TB;
}

/* SNR against the Viterbi decisions: the tentative slicer's error saturates at a uniform residual
 * (e_avg / 0.67, ~30 dB at 31 200) even when the points carry no grid at all; the decided points come
 * from subsets 4x sparser, so a dead link reads ~21 dB and a clean one ~38 dB. */
double v34rx_snr(const v34rx *v) { return 10.0 * log10(v->e_avg / ((v->dec_m ? v->mse_v : v->mse) + 1e-30)); }

/* nearest valid constellation point (any subset) */
static void slice_any(const v34rx *v, cplx z, int *px, int *py)
{
    int x = 2 * (int)floor(creal(z) / 2.0) + 1, y = 2 * (int)floor(cimag(z) / 2.0) + 1;
    x = x > 49 ? 49 : x < -49 ? -49 : x;
    y = y > 49 ? 49 : y < -49 ? -49 : y;
    if (valid_pt(v, x, y)) { *px = x; *py = y; return; }
    double best = 1e30;
    for (int l = 0; l < v->L / 4; l++)
        for (int r = 0; r < 4; r++) {
            int a = qpt[l][0], b = qpt[l][1];
            rot_cw(&a, &b, r);
            double d = (creal(z) - a) * (creal(z) - a) + (cimag(z) - b) * (cimag(z) - b);
            if (d < best) { best = d; *px = a; *py = b; }
        }
}

/* nearest valid point in subset s; returns squared distance */
static double slice_sub(const v34rx *v, cplx z, int s, int *px, int *py)
{
    double best = 1e30;
    /* the subset is two cosets of 8Z^2: try the nearest point of each */
    for (int a = 1; a < 8; a += 2)
        for (int b = 1; b < 8; b += 2) {
            if (sub8[a][b] != s) continue;
            int x = a + 8 * (int)floor((creal(z) - a) / 8.0 + 0.5);
            int y = b + 8 * (int)floor((cimag(z) - b) / 8.0 + 0.5);
            if (!valid_pt(v, x, y)) continue;
            double d = (creal(z) - x) * (creal(z) - x) + (cimag(z) - y) * (cimag(z) - y);
            if (d < best) { best = d; *px = x; *py = y; }
        }
    if (best < 1e29) return best;
    for (int l = 0; l < v->L / 4; l++)            /* outside the constellation edge: search */
        for (int r = 0; r < 4; r++) {
            int x = qpt[l][0], y = qpt[l][1];
            rot_cw(&x, &y, r);
            if (sub8[x & 7][y & 7] != s) continue;
            double d = (creal(z) - x) * (creal(z) - x) + (cimag(z) - y) * (cimag(z) - y);
            if (d < best) { best = d; *px = x; *py = y; }
        }
    return best;
}

/* ---------------- output: descrambler + V.14 async characters ---------------- */
static void put_bit(v34rx *v, int sb)
{
    int b = v34_descramble(&v->dscr, sb);
    v->out[v->nout++ & (V34RX_OUT - 1)] = (uint8_t)b;
    if (v->ch_state == 0) {
        if (b == 0) { v->ch_state = 1; v->ch_val = 0; v->ch_bits = 0; }
    } else if (v->ch_bits < 8) {
        v->ch_val |= b << v->ch_bits;
        v->ch_bits++;
    } else {
        v->ch[v->nch++ & (V34RX_CH - 1)] = (uint8_t)v->ch_val;
        if (b == 1) v->ch_state = 0;
        else { v->ch_framing++; v->ch_val = 0; v->ch_bits = 0; }   /* deleted stop bit: next start */
    }
}

/* one mapping frame of decided points */
static void demap_frame(v34rx *v, long i)
{
    int high = (v->swp >> (v->P - 1 - (int)(i % v->P))) & 1;
    int I1[4], I2[4], I3[4], Qa[4], Qb[4], ring[8];
    for (int j = 0; j < 4; j++) {
        int x0 = v->fp[2 * j][0], y0 = v->fp[2 * j][1], x1 = v->fp[2 * j + 1][0], y1 = v->fp[2 * j + 1][1];
        int Z = rot_class(x0, y0), r1 = rot_class(x1, y1);
        int l0 = unrot_label(x0, y0, Z), l1 = unrot_label(x1, y1, r1);
        if (l0 < 0) l0 = 0;
        if (l1 < 0) l1 = 0;
        int d = (r1 - Z) & 3, di = (Z - v->zprev) & 3;
        v->zprev = Z;
        I1[j] = d >> 1; I2[j] = di & 1; I3[j] = di >> 1;
        Qa[j] = l0 & ((1 << v->q) - 1); Qb[j] = l1 & ((1 << v->q) - 1);
        ring[2 * j] = l0 >> v->q; ring[2 * j + 1] = l1 >> v->q;
    }
    if (v->K > 0) {
        int bad = 0;
        for (int k = 0; k < 8; k++) if (ring[k] >= v->M) { ring[k] = v->M - 1; bad = 1; }
        int64_t R0 = shell_unmap_t(&v->sh, ring);
        if (R0 >= ((int64_t)1 << v->K)) { R0 &= ((int64_t)1 << v->K) - 1; bad = 1; }
        if (bad) v->nerr_frames++;
        int ns = high ? v->K : v->K - 1;
        for (int k = 0; k < ns; k++) put_bit(v, (int)((R0 >> k) & 1));
        for (int j = 0; j < 4; j++) {
            put_bit(v, I1[j]); put_bit(v, I2[j]); put_bit(v, I3[j]);
            for (int k = 0; k < v->q; k++) put_bit(v, (Qa[j] >> k) & 1);
            for (int k = 0; k < v->q; k++) put_bit(v, (Qb[j] >> k) & 1);
        }
    } else {
        int nb = high ? v->b : v->b - 1;            /* 8, 9, 11 or 12 bits */
        for (int j = 0; j < 4; j++) {
            put_bit(v, I1[j]); put_bit(v, I2[j]);
            if (j < nb - 8) put_bit(v, I3[j]);
        }
    }
}

static void demap_4d(v34rx *v, const int16_t *p)
{
    long md = v->dec_m++;
    for (int h = 0; h < 2; h++) {
        const float *z = v->zlog[(2 * md + h) & (V34RX_ZLOG - 1)];
        double ex = z[0] - p[2 * h], ey = z[1] - p[2 * h + 1];
        v->mse_v += 0.005 * (ex * ex + ey * ey - v->mse_v);
        v->ve_sum += ex * ex + ey * ey;
    }
    int j = (int)(md & 3);
    v->fp[2 * j][0] = p[0]; v->fp[2 * j][1] = p[1];
    v->fp[2 * j + 1][0] = p[2]; v->fp[2 * j + 1][1] = p[3];
    if (j == 3) demap_frame(v, md >> 2);
}

/* ---------------- Viterbi ---------------- */
static void viterbi(v34rx *v, cplx z0, cplx z1)
{
    long m = v->m;
    double d0[8], d1[8];
    int p0[8][2], p1[8][2];
    for (int s = 0; s < 8; s++) {
        d0[s] = slice_sub(v, z0, s, &p0[s][0], &p0[s][1]);
        d1[s] = slice_sub(v, z1, s, &p1[s][0], &p1[s][1]);
    }
    /* best subset pair per (U0, Y4..Y1) */
    double bm[2][16]; int ba[2][16], bb[2][16];
    const int ymask = v->ns == 64 ? 15 : v->ns == 32 ? 11 : 3;       /* the bits of Y4..Y1 this code looks at */
    for (int u = 0; u < 2; u++) for (int i = 0; i < 16; i++) bm[u][i] = 1e30;
    for (int a = 0; a < 8; a++)
        for (int b = 0; b < 8; b++) {
            int u = (a ^ b) & 1, i = t13[a][b] & ymask;
            double d = d0[a] + d1[b];
            if (d < bm[u][i]) { bm[u][i] = d; ba[u][i] = a; bb[u][i] = b; }
        }
    int V0 = 0;
    long hf = 2L * v->P;
    if (m % hf == 0) V0 = v->inv[(int)((m / hf + v->ninv - 2) % v->ninv)];
    int slot = (int)(m % (V34RX_TBM + 1));
    double npm[V34RX_NS];
    for (int s = 0; s < v->ns; s++) npm[s] = 1e300;
    for (int s = 0; s < v->ns; s++) {
        int u = v34_conv_y0(v->ns, s) ^ V0;
        for (int i = 0; i < 16; i++) {
            if ((i & ~ymask) || bm[u][i] >= 1e29) continue;     /* (low rates: not every subset has points) */
            int ns = v34_conv_next(v->ns, s, i);
            double c = v->pm[s] + bm[u][i];
            if (c < npm[ns]) {
                npm[ns] = c;
                v->prev[slot][ns] = (uint8_t)s;
                int a = ba[u][i], b = bb[u][i];
                v->pt[slot][ns][0] = (int16_t)p0[a][0]; v->pt[slot][ns][1] = (int16_t)p0[a][1];
                v->pt[slot][ns][2] = (int16_t)p1[b][0]; v->pt[slot][ns][3] = (int16_t)p1[b][1];
            }
        }
    }
    int best = 0;
    for (int s = 1; s < v->ns; s++) if (npm[s] < npm[best]) best = s;
    double mn = npm[best];
    for (int s = 0; s < v->ns; s++) v->pm[s] = npm[s] - mn;
    v->m++;
    /* Early decisions (latency): walk all survivors back together; where they meet in one state
     * at 4D symbol t, every later traceback passes through it too, so symbols dec_m..t are final and
     * leave now, not V34RX_TB symbols later (~15 ms at 3200 baud). On a clean line they meet a few
     * symbols back. If they have not met within V34RX_TB, the oldest symbol is forced from the best
     * state as before. Same decisions as a traceback of unlimited depth wherever they merge. */
    uint64_t cur = v->ns == 64 ? ~(uint64_t)0 : ((uint64_t)1 << v->ns) - 1;
    for (long t = m; t >= v->dec_m; t--) {
        if (!(cur & (cur - 1))) {                    /* one state left at the end of symbol t */
            int st = __builtin_ctzll(cur);
            const int16_t *path[V34RX_TBM + 1];
            int k = 0;
            for (long u = t; u >= v->dec_m; u--) {
                int sl = (int)(u % (V34RX_TBM + 1));
                path[k++] = v->pt[sl][st];
                st = v->prev[sl][st];
            }
            v->dly_sum += (m - t) * k; v->dly_n += k;
            while (k > 0) demap_4d(v, path[--k]);
            return;
        }
        uint64_t nx = 0;
        int sl = (int)(t % (V34RX_TBM + 1));
        for (uint64_t c = cur; c; c &= c - 1) nx |= (uint64_t)1 << v->prev[sl][__builtin_ctzll(c)];
        cur = nx;
    }
    if (m - v->dec_m >= v->tb) {
        int st = best;
        for (long t = m; t > v->dec_m; t--) st = v->prev[t % (V34RX_TBM + 1)][st];
        v->dly_sum += m - v->dec_m; v->dly_n++;
        demap_4d(v, v->pt[v->dec_m % (V34RX_TBM + 1)][st]);
    }
}

int v34rx_sym(v34rx *v, cplx y, cplx *ref)
{
    cplx z = y * v->g;
    v->zlog[v->n & (V34RX_ZLOG - 1)][0] = (float)creal(z);
    v->zlog[v->n & (V34RX_ZLOG - 1)][1] = (float)cimag(z);
    int x = 1, yy = 1;
    slice_any(v, z, &x, &yy);
    cplx d = x + I * yy;
    cplx e = z - d;
    v->mse += 0.005 * (creal(e * conj(e)) - v->mse);
    *ref = d / v->g;
    if ((v->n & 1) == 0) v->z0 = z;
    else viterbi(v, v->z0, z);
    v->n++;
    return 1;
}
