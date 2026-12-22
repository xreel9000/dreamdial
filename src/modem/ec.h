/* SPDX-License-Identifier: MPL-2.0 */
/* Line echo canceller for the digital modem: removes the echo of our own PCM transmission from the
 * received line signal, so the upstream QAM receiver can decode CP while we send TRN2d / MP / data.
 *
 * Measured on the real call (recordings/9): with the Apple USB modem the echo arrives with a bulk delay
 * equal to the USB round trip (607 samples, = the phase 2 RTD on this setup), ~14-20 dB under the
 * Dreamcast's signal in band; it is linear and stable, and a 96-tap filter trained on Jd removes
 * ~24 dB (CP decision SNR 15 -> 34 dB).
 *
 * Use: train = 1 while the peer is silent and we send something spectrally rich (Jd). The first
 * EC_XC_LEN training samples estimate the bulk delay by cross-correlation; the rest accumulate the tx
 * autocorrelation and the rx / tx cross-correlation, and the taps are the least-squares (Toeplitz)
 * solution, re-solved every EC_SOLVE_EVERY samples and when training ends. (NLMS does not work here:
 * mains hum and noise of the line interface are stronger than the echo, so its misadjustment swamps
 * it; the long-window least-squares average removes them.) Outside training the filter only subtracts. */
#ifndef SV_EC_H
#define SV_EC_H

#define EC_TAPS 128
#define EC_PRE 32                 /* taps before the correlation peak */
#define EC_MAX_DELAY 2048          /* the USB round trip of the Apple modem varies per call: 575 .. 1374 seen */
#define EC_XC_LEN 2000            /* training samples used for the delay estimate */
#define EC_HIST 4096              /* power of two, > EC_MAX_DELAY + EC_TAPS */
#define EC_SOLVE_EVERY 4000

typedef struct {
    double tx[EC_HIST];           /* our transmitted samples */
    long   n;                     /* samples processed */
    double w[EC_TAPS];
    int    d0;                    /* delay of tap 0; -1 = not estimated yet */
    double xc[EC_MAX_DELAY];
    long   xc_n, trained;         /* correlation samples / least-squares samples so far */
    double r[EC_TAPS], p[EC_TAPS];   /* tx autocorrelation, rx / tx cross-correlation */
    int    dirty, was_train;
    double erle_in, erle_out;     /* smoothed power before / after cancellation (training only) */
    double hb[3], ha[2], hx[2], hy[2];   /* rx high-pass (DC + mains hum of the line interface) */
} echo_c;

void   ec_init(echo_c *e);
/* rx = line sample, returns high-passed (300 Hz) rx minus the echo estimate. Call ec_tx() with the sample we transmit at
 * the same instant afterwards. train = adapt on this sample (peer silent). */
double ec_process(echo_c *e, double rx, int train);
void   ec_tx(echo_c *e, double tx);
double ec_erle_db(const echo_c *e);

#endif
