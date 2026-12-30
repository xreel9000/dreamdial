/* SPDX-License-Identifier: MPL-2.0 */
/* softv90.h - the part of SoftV90's session API (../src/api/api.c) the core
 * uses for softmodem calls. The modem itself is built from ../src (dsp,
 * modem, api) into build/libsoftv90.a.
 *
 * Samples are doubles at 8 kHz in SoftV90's scale (µ-law full scale = 8031
 * after the line gain). One session belongs to one thread at a time. */
#ifndef DPC_SOFTV90_H
#define DPC_SOFTV90_H

#include <stddef.h>
#include <stdint.h>

/* V.8 menu: the 13 values in this order */
enum {
    SV_V8_CALLF, SV_V8_MODN, SV_V8_HAS_PROT, SV_V8_LAPM, SV_V8_HAS_PCM, SV_V8_PCM_ANALOG,
    SV_V8_PCM_DIGITAL, SV_V8_PCM_V91, SV_V8_HAS_ACCESS, SV_V8_ACC_CALL_CELL, SV_V8_ACC_ANS_CELL,
    SV_V8_ACC_DIGITAL, SV_V8_MODN_OCTETS, SV_V8_N
};
#define SV_CALLF_DATA 6
/* INFO0: 14 values (sr2743, sr2800, sr3429, lo3000, hi3000, lo3200, hi3200,
 * allow3429, pwr_reduce_ok, max_sr_diff, cme, c1664, clock_src, ack) */
#define SV_INFO0_N 14
/* INFO0d extra: tx_pwr, max_pwr, pwr_at_codec, alaw, up3429 */
#define SV_D0_N 5
/* sv_sess_info: stage, role, v90, status, rtd, p2_start, recoveries,
 * retrains, retrain_cause, retrain_err, marks */
enum {
    SV_I_STAGE, SV_I_ROLE, SV_I_V90, SV_I_STATUS, SV_I_RTD, SV_I_P2_START, SV_I_RECOVERIES,
    SV_I_RETRAINS, SV_I_RETRAIN_CAUSE, SV_I_RETRAIN_ERR, SV_I_MARKS, SV_I_N
};
/* stages: 0 V.8, 1 phase 2, 2 V.8 failed, 3 phase 3, 4 V.90 phase 4 / data, 5 V.34 */

void *sv_sess_new(int server, const int *menu, const int *info0p, const int *d0p, double amp, long te);
void sv_sess_free(void *h);
void sv_sess_run(void *h, const double *rx, double *tx, int n);
void sv_sess_info(void *h, long *out);
int sv_sess_write(void *h, const uint8_t *buf, int n);   /* data mode only; bytes taken */
int sv_sess_read(void *h, uint8_t *buf, int max);
/* how V.8 went (see api.c): o = SV_V8R_N longs, peer / sent = the client's CM and our JM as
 * SV_V8_N menu values, oct = room for SV_V8_OCT; returns the CM's octet count */
enum { SV_V8R_RESULT, SV_V8R_HEARD_MS, SV_V8R_CMS, SV_V8R_IDENTICAL, SV_V8R_V90, SV_V8R_ITEM, SV_V8R_N };
enum { SV_V8_RUNNING, SV_V8_OK, SV_V8_NO_CM, SV_V8_NO_CJ, SV_V8_NO_COMMON };   /* SV_V8R_RESULT */
#define SV_V8_OCT 32
int sv_sess_v8_result(void *h, long *o, int *peer, int *sent, uint8_t *oct);
void sv_sess_txq(void *h, long *out);                    /* [bytes queued, bytes sent] */
void sv_sess_set_up_max(void *h, int drn);
void sv_sess_set_down_max(void *h, int max_bps);         /* during a call: from the next retrain on */
void sv_sess_limit_up(void *h, int drn);                 /* x 2400, during a call: from the next renegotiation on */
void sv_sess_set_up_trellis(void *h, int states);       /* trellis code asked of the client: 16, 32, 64 */
void sv_sess_set_jd_lookahead(void *h, int ld);          /* spectral shaping look-ahead offered, 1-3 (0 = 1) */
void sv_sess_p3cfg(void *h, double *out4);               /* upstream symbol rate first */
int sv_sess_up_ceiling(void *h);                         /* x 2400: the most this V.90 call could send */
int sv_p4d_snr_rate(double snr_db, double sym_rate);     /* upstream rate (x 2400) that SNR supports */
/* TRN2d before MP in a rate renegotiation, samples (multiple of 6, <= 15996); 0 = 2040 */
void sv_sess_set_rtrn2d(void *h, int len);
/* follow slow echo changes in data mode (default off); info: size of the correction / the filter,
 * blocks used, blocks thrown away, updates, resets */
void sv_sess_set_ec_track(void *h, int on);
void sv_sess_ec_track_info(void *h, double *out5);
void sv_sess_slip_info(void *h, long *out4);
void sv_sess_set_info1_add_pwr_red(void *h, int db);  /* INFO1d bits 15:17 (dB, 0-7) */
void sv_sess_set_v42(void *h, int on);
void sv_sess_set_v34_auto(void *h, int on);
int sv_sess_cleardown(void *h);

int sv_sess_reneg(void *h);                              /* 1 = started (V.90 / V.34 data mode) */
int sv_sess_retrain(void *h);
void sv_sess_v42_info(void *h, long *out);

/* phase 3 (stage 3): state 9 = failed */
void *sv_sess_p3(void *h);
void sv_p3d_info(void *h, long *out, double *d);         /* 9 longs (state first), 1 double */
#define SV_P3_FAILED 9

/* V.90 phase 4 / data mode (stage 4): sv_sess_p4 -> sv_p4d_* */
void *sv_sess_p4(void *h);
enum {
    SV_P4_STATE, SV_P4_CPT_OK, SV_P4_CP_OK, SV_P4_MP_SENT, SV_P4_MPP_SENT, SV_P4_ERR, SV_P4_CPT_AT,
    SV_P4_CP_AT, SV_P4_CPP_AT, SV_P4_E_AT, SV_P4_MP_AT, SV_P4_ED_AT, SV_P4_B1D_AT, SV_P4_DATA_AT,
    SV_P4_N, SV_P4_K, SV_P4_RENEGS, SV_P4_RDBAR_AT, SV_P4_REPHASE_X10, SV_P4_INFO_N
};
#define SV_P4_DATA 6                 /* SV_P4_STATE values */
#define SV_P4_FAILED 7
void sv_p4d_info(void *h, long *out);                    /* SV_P4_INFO_N longs */
/* the client's CP: which 0 = CPt in use, 1 = latest CP; p = 21 ints (SV_CP_*), masks = 12 x 128 */
enum { SV_CP_IS_CP, SV_CP_DRN, SV_CP_N = 21 };
int sv_p4d_cp(void *h, int which, int *p, uint8_t *masks);
/* what the V.90 client asked for at the start (see api.c): parts 0-4 after phase 3, 5-6 (CPt, CP) after
 * phase 4; 0 = not there */
int sv_sess_requests(void *h, int part, char *buf, size_t cap);
int sv_p4d_read(void *h, uint8_t *buf, int max);         /* data-mode bytes (rtline) */
enum {
    SV_UP_ON, SV_UP_RATE, SV_UP_SNR, SV_UP_SYMBOLS, SV_UP_BITS, SV_UP_CHARS, SV_UP_FRAMING,
    SV_UP_BAD_FRAMES, SV_UP_B, SV_UP_K, SV_UP_M, SV_UP_L, SV_UP_STARTS, SV_UP_GAIN, SV_UP_T_SHIFTS,
    SV_UP_MP_SNR, SV_UP_SNR_CAP, SV_UP_DELAY_MS, SV_UP_N
};
void sv_p4d_up_info(void *h, double *out);               /* SV_UP_N doubles */
void sv_p4d_set_up_snr_floor(void *h, double db);
void *sv_p4d_rx(void *h);
void sv_p3rx_guard_info(void *h, long *out);             /* events, rollbacks, giveups, active */

/* V.34 answer mode (stage 5) */
void *sv_sess_v34(void *h);
enum { SV_V34_TSTATE = 0, SV_V34_ERR = 1, SV_V34_RATE_TX = 10, SV_V34_RATE_RX = 11, SV_V34_UP_ON = 12,
       SV_V34_SNR_NOW = 20 /* dB x 100 */, SV_V34_RENEGS = 40, SV_V34_RENEG = 41, SV_V34_INFO_N = 48 };
#define SV_V34_DATA 14               /* SV_V34_TSTATE values */
#define SV_V34_FAILED 15
void sv_v34p_info(void *h, long *o);                     /* SV_V34_INFO_N longs */

/* the menus and defaults line.py / native.py use */
void sv_menu_v90_server(int m[SV_V8_N]);
void sv_menu_v34_server(int m[SV_V8_N]);   /* no PCM offered: the call goes V.34 */
void sv_menu_v90_client(int m[SV_V8_N]);   /* a V.90 caller (tests) */
void sv_default_info0(int v[SV_INFO0_N]);
void sv_default_d0(int v[SV_D0_N], int max_pwr);

#endif
