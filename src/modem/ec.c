/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/ec.h"
#include <math.h>
#include <string.h>

void ec_init(echo_c *e)
{
    memset(e, 0, sizeof *e);
    e->d0 = -1;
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
    }
    return err;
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
