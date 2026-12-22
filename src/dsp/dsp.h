/* SPDX-License-Identifier: MPL-2.0 */
/* DSP primitives. Sample-driven, no wall clock, float64 in int16 units. */
#ifndef SV_DSP_H
#define SV_DSP_H

#define SV_FS 8000.0
#define SV_TWO_PI 6.283185307179586476925287

/* Numerically controlled oscillator (phase accumulator in cycles, 0..1). */
typedef struct { double phase, inc; } dsp_nco;
void   dsp_nco_init(dsp_nco *n, double freq_hz, double fs);
void   dsp_nco_set_freq(dsp_nco *n, double freq_hz, double fs);
double dsp_nco_sin(dsp_nco *n);   /* returns sin(phase) then advances */

/* Biquad, direct form II transposed. */
typedef struct { double b0, b1, b2, a1, a2, z1, z2; } dsp_biquad;
void   dsp_biquad_init(dsp_biquad *q, double b0, double b1, double b2, double a1, double a2);
double dsp_biquad_run(dsp_biquad *q, double x);

/* Goertzel: block power at one frequency. */
typedef struct { double coeff, s1, s2, energy; int n, count; } dsp_goertzel;
void   dsp_goertzel_init(dsp_goertzel *g, double freq_hz, double fs, int block);
/* Push one sample. Returns 1 when a block completes; then *frac is the fraction of block
 * energy at the target frequency (1.0 = pure tone on the bin) and *rms the block rms. */
int    dsp_goertzel_push(dsp_goertzel *g, double x, double *frac, double *rms);

/* Root raised cosine impulse response at x = t/T (unnormalised); roll-off beta.
 * Passband edge (1-beta)/(2T), stopband edge (1+beta)/(2T). */
double dsp_rrc(double x, double beta);

#endif
