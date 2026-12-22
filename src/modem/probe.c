/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/probe.h"
#include <math.h>
#include <string.h>

/* Table 17/V.34 */
const int probe_freq[PROBE_NT] = {
    150, 300, 450, 600, 750, 1050, 1350, 1500, 1650, 1950, 2100,
    2250, 2550, 2700, 2850, 3000, 3150, 3300, 3450, 3600, 3750 };
const int probe_ph180[PROBE_NT] = {
    0, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0,
    1, 0, 1, 0, 1, 1, 1, 1, 0, 0 };

/* Table 2/V.34 and the V.34 data rate limits per symbol rate (multiples of 2400 bit/s). */
const double probe_sym_rate[6] = { 2400.0, 8000.0 * 12 / 35, 2800.0, 3000.0, 3200.0, 8000.0 * 3 / 7 };
const double probe_carrier[6][2] = {
    /* fc = S * d / e */
    { 2400.0 * 2 / 3, 2400.0 * 3 / 4 },
    { 8000.0 * 12 / 35 * 3 / 5, 8000.0 * 12 / 35 * 2 / 3 },
    { 2800.0 * 3 / 5, 2800.0 * 2 / 3 },
    { 3000.0 * 3 / 5, 3000.0 * 2 / 3 },
    { 3200.0 * 4 / 7, 3200.0 * 3 / 5 },
    { 8000.0 * 3 / 7 * 4 / 7, 8000.0 * 3 / 7 * 4 / 7 } };
const int probe_max_rate[6] = { 9, 11, 11, 12, 13, 14 };

#define FRAME_SEC (PROBE_N / 8000.0)

/* ---------------- generator ---------------- */
void probe_tx_init(probe_tx *t, double amp)
{
    double a = amp / sqrt((double)PROBE_NT);   /* L2 total power = amp^2 / 2 */
    for (int n = 0; n < PROBE_N; n++) {
        double y = 0.0;
        for (int k = 0; k < PROBE_NT; k++)
            y += cos(SV_TWO_PI * probe_freq[k] * n / 8000.0 + (probe_ph180[k] ? SV_TWO_PI / 2 : 0.0));
        t->tab[n] = a * y;
    }
    t->pos = 0;
}

double probe_tx_sample(probe_tx *t, int l1)
{
    double y = t->tab[t->pos];
    if (++t->pos == PROBE_N) t->pos = 0;
    return l1 ? 2.0 * y : y;
}

/* ---------------- receiver ---------------- */
#define PURITY_MIN 0.7     /* ~0.85 is reached at a 12 Hz offset; real lines are near 0 */
#define MIN_TONES  15      /* tones within 7 dB of the mean: rejects single tones (ANSam 2100) */
#define L2_TOL_DB  1.5

void probe_rx_init(probe_rx *r, double min_pow)
{
    memset(r, 0, sizeof *r);
    r->min_pow = min_pow;
    r->l1_at = r->l2_at = r->end_at = -1;
}

static void frame(probe_rx *r, long start)
{
    double mean = 0.0, pow = 0.0, tone = 0.0;
    double re[PROBE_NT], im[PROBE_NT];
    for (int i = 0; i < PROBE_N; i++) mean += r->buf[i];
    mean /= PROBE_N;
    double xf[PROBE_N];
    for (int i = 0; i < PROBE_N; i++) { xf[i] = r->buf[i] - mean; pow += xf[i] * xf[i]; }
    for (int k = 0; k < PROBE_NT; k++) {
        int bin = probe_freq[k] / 50;
        double sr = 0.0, si = 0.0;
        for (int i = 0; i < PROBE_N; i++) {
            double w = SV_TWO_PI * bin * i / PROBE_N;
            sr += xf[i] * cos(w);
            si -= xf[i] * sin(w);
        }
        re[k] = sr; im[k] = si;
        tone += sr * sr + si * si;
    }
    double purity = pow > 0.0 ? 2.0 * tone / PROBE_N / pow : 0.0;
    int ntones = 0;
    for (int k = 0; k < PROBE_NT; k++)
        if (re[k] * re[k] + im[k] * im[k] > 0.2 * tone / PROBE_NT) ntones++;
    pow /= PROBE_N;
    r->last_pow = pow;
    r->last_purity = purity;
    int comb = purity >= PURITY_MIN && ntones >= MIN_TONES && pow >= r->min_pow;

    switch (r->state) {
    case PR_IDLE:
        /* the first comb frame may be only partly filled: note it, store from the next one */
        if (comb) { r->state = PR_L1; r->l1_at = start; r->l1_pow = pow; r->n1 = 0; }
        break;
    case PR_L1:
        if (comb && pow > 0.5 * r->l1_pow) {
            if (r->n1 == 0 && pow > r->l1_pow) r->l1_pow = pow;  /* first frame was partial */
            if (r->n1 < PROBE_MAXF1) {
                memcpy(r->re1[r->n1], re, sizeof re);
                memcpy(r->im1[r->n1], im, sizeof im);
                memcpy(r->x1[r->n1], xf, sizeof xf);
                r->l1_pow += (pow - r->l1_pow) / (r->n1 + 1);
                r->n1++;
            }
        } else if (comb) {
            r->state = PR_GAP;     /* L1 -> L2 step (-6 dB); this frame may straddle it */
        } else if (r->n1 >= 2) {
            r->state = PR_END; r->end_at = start;
        } else {
            r->state = PR_IDLE; r->l1_at = -1;
        }
        break;
    case PR_GAP:
        if (comb) {
            r->state = PR_L2; r->l2_at = start; r->l2_pow = pow; r->n2 = 0;
        } else {
            r->state = PR_END; r->end_at = start; break;
        }
        /* fall through: store as the first L2 frame */
        __attribute__((fallthrough));
    case PR_L2:
        if (comb && fabs(10.0 * log10(pow / r->l2_pow)) < L2_TOL_DB) {
            if (r->n2 < PROBE_MAXF) {
                memcpy(r->re2[r->n2], re, sizeof re);
                memcpy(r->im2[r->n2], im, sizeof im);
                memcpy(r->x2[r->n2], xf, sizeof xf);
                r->l2_pow += (pow - r->l2_pow) / (r->n2 + 1);
                r->n2++;
            }
        } else {
            r->state = PR_END; r->end_at = start;
        }
        break;
    default:
        break;
    }
}

int probe_rx_push(probe_rx *r, double x)
{
    r->buf[r->pos++] = x;
    r->n++;
    if (r->pos < PROBE_N) return 0;
    r->pos = 0;
    frame(r, r->n - PROBE_N);
    return 1;
}

/* ---------------- analysis ---------------- */
double probe_preemph_db(int idx, double f, double s)
{
    double u = f / s;
    if (idx <= 5) return 2.0 * idx * u;                    /* Figure 1: alpha * f/S, alpha = 2*idx dB */
    double beta = 0.5 * (idx - 5), gamma = 2.0 * beta;     /* Table 4 */
    if (u < 0.8) return 0.0;                               /* Figure 2 */
    return beta + (gamma - beta) * (u - 0.8) / 0.4;
}

/* linear interpolation over the tone grid (clamped outside 150..3750 Hz) */
static double interp(const double *v, double f)
{
    if (f <= probe_freq[0]) return v[0];
    for (int k = 1; k < PROBE_NT; k++)
        if (f <= probe_freq[k]) {
            double t = (f - probe_freq[k - 1]) / (probe_freq[k] - probe_freq[k - 1]);
            return v[k - 1] + t * (v[k] - v[k - 1]);
        }
    return v[PROBE_NT - 1];
}

#define NPTS 64
#define NB (2 * PROBE_NT + 1)   /* LS basis: DC + cos/sin per tone */

/* weighted fit of the per-tone frame-to-frame phase advance: dF(f) = c0 + c1 f */
static void drift_fit(const double (*re)[PROBE_NT], const double (*im)[PROBE_NT], int K,
                      double *c0, double *c1)
{
    double sw = 0, swf = 0, swff = 0, swd = 0, swfd = 0;
    for (int t = 0; t < PROBE_NT; t++) {
        double zr = 0, zi = 0;
        for (int k = 0; k + 1 < K; k++) {
            zr += re[k + 1][t] * re[k][t] + im[k + 1][t] * im[k][t];
            zi += im[k + 1][t] * re[k][t] - re[k + 1][t] * im[k][t];
        }
        double w = hypot(zr, zi), f = probe_freq[t];
        double d = atan2(zi, zr) / (SV_TWO_PI * FRAME_SEC);
        sw += w; swf += w * f; swff += w * f * f; swd += w * d; swfd += w * f * d;
    }
    double det = sw * swff - swf * swf;
    *c1 = det > 0 ? (sw * swfd - swf * swd) / det : 0.0;
    *c0 = sw > 0 ? (swd - *c1 * swf) / sw : 0.0;
}

/* Least-squares phasors per frame, scaled like a DFT bin (A*N/2 * e^{j phi} for A cos(wn + phi)),
 * phase referenced to the frame start. Absolute drift is left in (removed by the caller). */
static void ls_phasors(const double (*xr)[PROBE_N], int K, double c0, double c1,
                       double (*yr)[PROBE_NT], double (*yi)[PROBE_NT])
{
    static double B[NB][PROBE_N], G[NB][NB];
    for (int i = 0; i < PROBE_N; i++) {
        B[0][i] = 1.0;
        for (int t = 0; t < PROBE_NT; t++) {
            double w = SV_TWO_PI * (probe_freq[t] * (1.0 + c1) + c0) / 8000.0;
            B[1 + 2 * t][i] = cos(w * i);
            B[2 + 2 * t][i] = sin(w * i);
        }
    }
    for (int a = 0; a < NB; a++)
        for (int b = 0; b <= a; b++) {
            double acc = 0;
            for (int i = 0; i < PROBE_N; i++) acc += B[a][i] * B[b][i];
            G[a][b] = G[b][a] = acc;
        }
    /* Cholesky G = L L^T (in place, lower triangle) */
    for (int j = 0; j < NB; j++) {
        double d = G[j][j];
        for (int k = 0; k < j; k++) d -= G[j][k] * G[j][k];
        G[j][j] = sqrt(d > 1e-12 ? d : 1e-12);
        for (int i = j + 1; i < NB; i++) {
            double v = G[i][j];
            for (int k = 0; k < j; k++) v -= G[i][k] * G[j][k];
            G[i][j] = v / G[j][j];
        }
    }
    for (int k = 0; k < K; k++) {
        double c[NB];
        for (int a = 0; a < NB; a++) {
            double acc = 0;
            for (int i = 0; i < PROBE_N; i++) acc += B[a][i] * xr[k][i];
            c[a] = acc;
        }
        for (int i = 0; i < NB; i++) {          /* forward: L y = c */
            for (int j = 0; j < i; j++) c[i] -= G[i][j] * c[j];
            c[i] /= G[i][i];
        }
        for (int i = NB - 1; i >= 0; i--) {     /* back: L^T x = y */
            for (int j = i + 1; j < NB; j++) c[i] -= G[j][i] * c[j];
            c[i] /= G[i][i];
        }
        for (int t = 0; t < PROBE_NT; t++) {
            yr[k][t] = 0.5 * PROBE_N * c[1 + 2 * t];
            yi[k][t] = -0.5 * PROBE_N * c[2 + 2 * t];
        }
    }
}

void probe_analyse(const probe_rx *r, double gap_db, probe_result *out)
{
    memset(out, 0, sizeof *out);
    const double (*re)[PROBE_NT] = r->re2, (*im)[PROBE_NT] = r->im2, (*xr)[PROBE_N] = r->x2;
    int K = r->n2;
    if (K < 4) { re = r->re1; im = r->im1; xr = r->x1; K = r->n1; out->from_l1 = 1; }
    out->nframes = K;
    if (K < 4) return;

    /* 1. drift per tone dF = c0 + c1 f. First estimate from the plain DFT bins, then refined
     * once from the least-squares phasors of step 2. */
    double c0 = 0.0, c1 = 0.0;
    drift_fit(re, im, K, &c0, &c1);

    /* 2. per frame, a joint least-squares fit of DC + 21 cos/sin pairs at the offset-corrected
     * frequencies. Plain correlation is not enough once there is a carrier offset: each tone's
     * negative-frequency image sits 2*dF off the 50 Hz grid and leaks into the others (-33 dB at
     * 1.5 Hz). Then derotate the frame-to-frame drift and take mean / residual per tone. */
    static double yr[PROBE_MAXF][PROBE_NT], yi[PROBE_MAXF][PROBE_NT];
    for (int pass = 0; pass < 2; pass++) {
        ls_phasors(xr, K, c0, c1, yr, yi);
        if (pass == 0) drift_fit((const double (*)[PROBE_NT])yr, (const double (*)[PROBE_NT])yi, K, &c0, &c1);
    }
    out->freq_off = c0 + c1 * 1050.0;
    out->ppm = c1 * 1e6;

    double lvl[PROBE_NT], ptot = 0.0;
    for (int t = 0; t < PROBE_NT; t++) {
        double w = SV_TWO_PI * (c0 + c1 * probe_freq[t]) * FRAME_SEC;
        double mr = 0, mi = 0;
        for (int k = 0; k < K; k++) {
            double c = cos(w * k), s = sin(w * k);
            double ar = yr[k][t], ai = yi[k][t];
            yr[k][t] = ar * c + ai * s;
            yi[k][t] = ai * c - ar * s;
            mr += yr[k][t]; mi += yi[k][t];
        }
        mr /= K; mi /= K;
        double v = 0;
        for (int k = 0; k < K; k++) v += (yr[k][t] - mr) * (yr[k][t] - mr) + (yi[k][t] - mi) * (yi[k][t] - mi);
        v /= (K - 1);
        double s2 = mr * mr + mi * mi - v / K;
        if (s2 < 1e-9 * (mr * mr + mi * mi) + 1e-12) s2 = 1e-9 * (mr * mr + mi * mi) + 1e-12;
        if (v < 1e-12) v = 1e-12;
        out->snr_db[t] = 10.0 * log10(s2 / v);
        double a = 2.0 * sqrt(mr * mr + mi * mi) / PROBE_N;   /* tone amplitude */
        lvl[t] = 20.0 * log10(a + 1e-12);
        ptot += a * a;
    }
    out->level_dbfs = 10.0 * log10(ptot / (32767.0 * 32767.0) + 1e-30);
    double ref = 0; int nref = 0;
    for (int t = 0; t < PROBE_NT; t++)
        if (probe_freq[t] >= 1050 && probe_freq[t] <= 2100) { ref += lvl[t]; nref++; }
    ref /= nref;
    for (int t = 0; t < PROBE_NT; t++) out->gain_db[t] = lvl[t] - ref;

    /* 3. per symbol rate and carrier. SNR density: a tone carries the power of 150 Hz of a flat
     * signal, the noise was measured in a 50 Hz bin -> -4.77 dB. */
    double dens[PROBE_NT];
    for (int t = 0; t < PROBE_NT; t++) dens[t] = out->snr_db[t] - 10.0 * log10(3.0);
    double gap = pow(10.0, gap_db / 10.0);
    for (int i = 0; i < 6; i++) {
        double S = probe_sym_rate[i];
        for (int c = 0; c < 2; c++) {
            double fc = probe_carrier[i][c], acc = 0.0, hm = 0.0;
            for (int j = 0; j < NPTS; j++) {
                double f = fc - S / 2 + S * (j + 0.5) / NPTS;
                double sf = pow(10.0, interp(dens, f) / 10.0);
                acc += log1p(sf);
                hm += 1.0 / (1.0 + sf);
            }
            double snr = expm1(acc / NPTS);
            /* linear MMSE equaliser: 1 + SNR = 1 / mean(1 / (1 + SNR(f))) - band-edge losses count in full */
            double sle = NPTS / hm - 1.0;
            out->snr_le[i][c] = 10.0 * log10(sle + 1e-12);
            int rle = (int)floor(S * log2(1.0 + sle / gap) / 2400.0);
            out->rate_le[i][c] = rle < 1 ? 0 : rle > probe_max_rate[i] ? probe_max_rate[i] : rle;
            out->snr_eq[i][c] = 10.0 * log10(snr + 1e-12);
            int rate = (int)floor(S * log2(1.0 + snr / gap) / 2400.0);
            if (rate < 1) rate = 0;
            if (rate > probe_max_rate[i]) rate = probe_max_rate[i];
            out->rate[i][c] = rate;

            /* pre-emphasis: flattest received spectrum over fc +- 0.45 S; lowest index on near-ties */
            double spread[11], best = 1e9;
            for (int idx = 0; idx <= 10; idx++) {
                double m = 0, m2 = 0;
                for (int j = 0; j < NPTS; j++) {
                    double f = fc - 0.45 * S + 0.9 * S * (j + 0.5) / NPTS;
                    double g = interp(out->gain_db, f) + probe_preemph_db(idx, f, S);
                    m += g; m2 += g * g;
                }
                m /= NPTS;
                spread[idx] = sqrt(fmax(m2 / NPTS - m * m, 0.0));
                if (spread[idx] < best) best = spread[idx];
            }
            int pick = 0;
            while (spread[pick] > best + 0.1) pick++;
            out->preemph[i][c] = pick;
        }
    }
    out->ok = 1;
}

void probe_fill_info1_le(const probe_result *res, const info0_t *peer, info1c_t *v)
{
    probe_result r = *res;
    memcpy(r.rate, r.rate_le, sizeof r.rate);
    memcpy(r.snr_eq, r.snr_le, sizeof r.snr_eq);
    probe_fill_info1(&r, peer, v);
}

void probe_fill_info1(const probe_result *res, const info0_t *peer, info1c_t *v)
{
    for (int i = 0; i < 6; i++) {
        int lo_ok = 1, hi_ok = i != 5;    /* 3429 has a single carrier: report it as "low" */
        switch (i) {
        case 1: lo_ok = hi_ok = peer->sr2743; break;
        case 2: lo_ok = hi_ok = peer->sr2800; break;
        case 3: lo_ok = peer->lo3000; hi_ok = peer->hi3000; break;
        case 4: lo_ok = peer->lo3200; hi_ok = peer->hi3200; break;
        case 5: lo_ok = peer->sr3429 && peer->allow3429; break;
        default: break;
        }
        int cap = peer->c1664 ? probe_max_rate[i] : (probe_max_rate[i] < 12 ? probe_max_rate[i] : 12);
        int rl = 0, rh = 0, pl = 0, ph = 0;
        if (res->ok) {
            rl = res->rate[i][PROBE_LO]; rh = res->rate[i][PROBE_HI];
            pl = res->preemph[i][PROBE_LO]; ph = res->preemph[i][PROBE_HI];
        } else {
            rl = rh = probe_max_rate[i] < 10 ? probe_max_rate[i] : 10;  /* no measurement: guess */
        }
        if (!lo_ok) rl = 0;
        if (!hi_ok) rh = 0;
        info_rate_t *o = &v->r[i];
        /* equal rates: take the carrier with the clearly better equalised SNR (more margin) */
        int hi = rh > rl || (rh == rl && rh > 0 && res->ok &&
                             res->snr_eq[i][PROBE_HI] > res->snr_eq[i][PROBE_LO] + 0.5);
        if (hi)      { o->hi_carrier = 1; o->preemph = ph; o->max_rate = rh; }
        else         { o->hi_carrier = 0; o->preemph = pl; o->max_rate = rl; }
        if (o->max_rate > cap) o->max_rate = cap;
    }
    int fo = (int)lround(res->freq_off / 0.02);
    v->freq_offset = (!res->ok || fo < -511 || fo > 511) ? -512 : fo;
}
