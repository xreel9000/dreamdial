/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/ec.h"
#include <math.h>
#include <string.h>

void ec_init(echo_c *e)
{
    memset(e, 0, sizeof *e);
    e->d0 = -1;
    e->trk.first = -1;
    /* 2nd-order Butterworth high-pass, 300 Hz at 8 kHz (bilinear) */
    double K = tan(3.14159265358979323846 * 300.0 / 8000.0), q = sqrt(2.0), nrm = 1.0 / (1.0 + q * K + K * K);
    e->hb[0] = nrm; e->hb[1] = -2.0 * nrm; e->hb[2] = nrm;
    e->ha[0] = 2.0 * (K * K - 1.0) * nrm; e->ha[1] = (1.0 - q * K + K * K) * nrm;
}

/* tx sample transmitted k samples before the current one (k >= 1) */
static double txat(const echo_c *e, long k) { return k <= e->n ? e->tx[(e->n - k) & (EC_HIST - 1)] : 0.0; }

static void pick_delay(echo_c *e)
{
    int best = 1;
    for (int d = 1; d < EC_MAX_DELAY; d++) if (fabs(e->xc[d]) > fabs(e->xc[best])) best = d;
    e->d0 = best - EC_PRE < 1 ? 1 : best - EC_PRE;
}

/* solve the symmetric Toeplitz system R w = p (Cholesky, light diagonal loading). r[] is not a proper
 * (biased) autocorrelation estimate, so R need not be positive definite for a band-limited tx (V.34
 * TRN, simulated pstn_good: failed at row 55 with 3120 samples, which left the taps at zero): then retry
 * with 10x the loading, up to 1e-1 r[0]. */
static void solve(echo_c *e)
{
    static double L[EC_TAPS][EC_TAPS];
    double y[EC_TAPS];
    int ok = 0;
    for (double rel = 1e-4; !ok && rel < 0.2; rel *= 10.0) {
        double load = rel * e->r[0] + 1e-9;
        ok = 1;
        for (int i = 0; ok && i < EC_TAPS; i++) {
            for (int j = 0; j <= i; j++) {
                double s = e->r[i - j] + (i == j ? load : 0.0);
                for (int k = 0; k < j; k++) s -= L[i][k] * L[j][k];
                if (i == j) { if (s <= 0) { ok = 0; break; } L[i][i] = sqrt(s); }
                else L[i][j] = s / L[j][j];
            }
        }
    }
    if (!ok) return;
    for (int i = 0; i < EC_TAPS; i++) {
        double s = e->p[i];
        for (int k = 0; k < i; k++) s -= L[i][k] * y[k];
        y[i] = s / L[i][i];
    }
    for (int i = EC_TAPS - 1; i >= 0; i--) {
        double s = y[i];
        for (int k = i + 1; k < EC_TAPS; k++) s -= L[k][i] * e->w[k];
        e->w[i] = s / L[i][i];
    }
    e->dirty = 0;
}

/* c = (R + load) \ p, R Toeplitz from r[]; load = noise / prior variance (see ec.h) */
static void track_solve(echo_c *e, double peak)
{
    ec_track_t *t = &e->trk;
    double L[EC_TRK][EC_TRK], y[EC_TRK], c[EC_TRK], sum = 0.0;
    /* a fresh filter can't have drifted yet: a full prior from the start put 4-5 % of noise in c within
     * seconds (0.4-0.8 dB of upstream SNR, 2 replayed calls) */
    double age = t->blocks < EC_TRK_RAMP ? t->blocks / EC_TRK_RAMP : 1.0;
    double sd = EC_TRK_PRIOR * age * peak, load = t->lvl / EC_TRK_BLOCK / (sd * sd) + 1e-3 * t->r[0];
    for (int i = 0; i < EC_TRK; i++)
        for (int j = 0; j <= i; j++) {
            double s = t->r[i - j] + (i == j ? load : 0.0);
            for (int k = 0; k < j; k++) s -= L[i][k] * L[j][k];
            if (i == j) { if (!(s > 0)) return; L[i][i] = sqrt(s); }
            else L[i][j] = s / L[j][j];
        }
    for (int i = 0; i < EC_TRK; i++) {
        double s = t->p[i];
        for (int k = 0; k < i; k++) s -= L[i][k] * y[k];
        y[i] = s / L[i][i];
    }
    for (int i = EC_TRK - 1; i >= 0; i--) {
        double s = y[i];
        for (int k = i + 1; k < EC_TRK; k++) s -= L[k][i] * c[k];
        c[i] = s / L[i][i];
        sum += c[i] * c[i];
    }
    if (!(sum < peak * peak * 0.25)) return;    /* half the main echo: not a slow drift (or NaN) */
    memcpy(t->c, c, sizeof c);
    t->solves++;
}

/* err0 = what w alone leaves of this sample; returns what is left after c too */
static double track(echo_c *e, double err0)
{
    ec_track_t *t = &e->trk;
    double tx[EC_TRK], v = 0.0;
    if (t->first < 0) {
        int m = 0;
        if (!t->on) return err0;
        for (int i = 1; i < EC_TAPS; i++) if (fabs(e->w[i]) > fabs(e->w[m])) m = i;
        if (e->w[m] == 0.0) return err0;
        m -= EC_TRK / 2;
        t->first = m < 0 ? 0 : m > EC_TAPS - EC_TRK ? EC_TAPS - EC_TRK : m;
    }
    for (int i = 0; i < EC_TRK; i++) { tx[i] = txat(e, e->d0 + t->first + i); v += t->c[i] * tx[i]; }
    if (!t->on) { t->bn = 0; return err0 - v; }
    if (t->bn == 0) {
        memset(t->br, 0, sizeof t->br); memset(t->bp, 0, sizeof t->bp);
        t->be = t->bg = t->bv = 0.0;
    }
    for (int i = 0; i < EC_TRK; i++) { t->br[i] += tx[0] * tx[i]; t->bp[i] += err0 * tx[i]; }
    t->be += err0 * err0;
    t->bg += (2.0 * err0 - v) * v;
    t->bv += 4.0 * err0 * err0 * v * v;
    if (++t->bn < EC_TRK_BLOCK) return err0 - v;
    t->bn = 0;
    if (t->lvl == 0.0) t->lvl = t->be;
    /* noise bursts, USB gaps, the edges of a renegotiation; a level that stays is the new normal */
    if (t->be > 2.0 * t->lvl && t->loud < 50) { t->loud++; t->dropped++; return err0 - v; }
    t->loud = 0;
    t->lvl += 0.02 * (t->be - t->lvl);
    double keep = 1.0 - 1.0 / EC_TRK_MEM, k2 = 1.0 - 1.0 / (6.0 * EC_TRK_SOLVE);
    for (int i = 0; i < EC_TRK; i++) { t->r[i] = keep * t->r[i] + t->br[i]; t->p[i] = keep * t->p[i] + t->bp[i]; }
    t->nn = keep * t->nn + EC_TRK_BLOCK;
    t->gain = k2 * t->gain + t->bg;
    t->var = k2 * t->var + t->bv;
    if (++t->blocks % EC_TRK_SOLVE) return err0 - v;
    if (t->gain < 0.0 && t->gain * t->gain > 9.0 * t->var) {    /* c does harm, 3 sigma: start again */
        memset(t->c, 0, sizeof t->c); memset(t->r, 0, sizeof t->r); memset(t->p, 0, sizeof t->p);
        t->nn = t->gain = t->var = 0.0;
        t->resets++;
    } else {
        double peak = 0.0;
        for (int i = 0; i < EC_TAPS; i++) if (fabs(e->w[i]) > peak) peak = fabs(e->w[i]);
        track_solve(e, peak);
    }
    return err0 - v;
}

/* one sample of the search for the echo's new delay (see ec.h); rx is high-passed */
static void relock(echo_c *e, double rx)
{
    int k = e->rl_n++ - EC_RL_WAIT, best = EC_RL_MAX;
    double z = 0.0, sd;
    if (k < -256) return;                       /* the ring needs only the last 2 * EC_RL_MAX */
    for (int i = 0; i < EC_TAPS; i++) z += e->w[i] * txat(e, e->d0 - EC_RL_MAX + i);
    e->rl_z[e->n & 255] = z;
    if (k < 0) return;
    for (int j = 0; j <= 2 * EC_RL_MAX; j++) e->rl_c[j] += rx * e->rl_z[(e->n - j) & 255];
    e->rl_e += z * z;
    e->rl_p += rx * rx;
    if (k + 1 < EC_RL_LEN || (k + 1) % (EC_RL_LEN / 4)) return;
    for (int j = 0; j <= 2 * EC_RL_MAX; j++) if (e->rl_c[j] > e->rl_c[best]) best = j;
    sd = sqrt(e->rl_e * e->rl_p / (k + 1));     /* of a correlation with no echo in it */
    /* the right shift gives about the energy of the prediction, any other one little */
    int clear = e->rl_c[best] > 4.5 * sd && e->rl_c[best] > 0.6 * e->rl_e && e->rl_c[best] < 1.5 * e->rl_e;
    if (!clear && k + 1 < 3 * EC_RL_LEN) return;
    e->rl_n = 0;
    e->rl_tries++;
    if (!clear || (best != EC_RL_MAX && e->rl_c[EC_RL_MAX] > 0.6 * e->rl_c[best])) return;
    e->rl_shift = best - EC_RL_MAX;
    e->rl_clear++;
    if (!e->rl_shift) return;
    e->d0 += e->rl_shift;
    e->relocks++;
    e->trk.bn = 0;                              /* the block under way mixes both delays */
}

static void relock_watch(echo_c *e, double raw, double rx)
{
    if (raw == 0.0) { e->zrun++; return; }
    if (e->zrun >= EC_RL_ZEROS && e->d0 > EC_RL_MAX && e->d0 + EC_TAPS + 3 * EC_RL_MAX < EC_HIST) {
        memset(e->rl_c, 0, sizeof e->rl_c);
        e->rl_e = e->rl_p = 0.0;
        e->rl_n = 1;
    }
    e->zrun = 0;
    if (e->rl_n) relock(e, rx);
}

double ec_process(echo_c *e, double rx, int train)
{
    double x = rx;
    rx = e->hb[0] * x + e->hb[1] * e->hx[0] + e->hb[2] * e->hx[1] - e->ha[0] * e->hy[0] - e->ha[1] * e->hy[1];
    e->hx[1] = e->hx[0]; e->hx[0] = x; e->hy[1] = e->hy[0]; e->hy[0] = rx;
    if (!train && e->was_train && e->dirty) solve(e);
    e->was_train = train;
    double y = 0.0;
    if (e->d0 > 0)
        for (int i = 0; i < EC_TAPS; i++) y += e->w[i] * txat(e, e->d0 + i);
    double err = rx - y;
    if (train) {
        if (e->d0 < 0) {
            for (int d = 1; d < EC_MAX_DELAY; d++) e->xc[d] += rx * txat(e, d);
            if (++e->xc_n >= EC_XC_LEN) pick_delay(e);
        } else {
            double t0 = txat(e, e->d0);
            for (int i = 0; i < EC_TAPS; i++) {
                e->r[i] += t0 * txat(e, e->d0 + i);
                e->p[i] += rx * txat(e, e->d0 + i);
            }
            e->dirty = 1;
            if (++e->trained % EC_SOLVE_EVERY == 0) solve(e);
            e->erle_in += 0.001 * (rx * rx - e->erle_in);
            e->erle_out += 0.001 * (err * err - e->erle_out);
        }
        e->rl_n = e->zrun = 0;
        return err;
    }
    if (e->relock_on) relock_watch(e, x, rx);
    return e->trk.on || e->trk.first >= 0 ? track(e, err) : err;
}

void ec_tx(echo_c *e, double tx)
{
    e->tx[e->n & (EC_HIST - 1)] = tx;
    e->n++;
}

double ec_erle_db(const echo_c *e)
{
    return e->erle_out > 0 ? 10.0 * log10(e->erle_in / e->erle_out) : 0.0;
}
