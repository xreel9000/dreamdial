/* softv90.h - the part of SoftV90's session API (../src/api/api.c) the core
 * uses for softmodem calls. The modem itself is built from ../src (dsp,
 * modem, api) into build/libsoftv90.a.
 *
 * Samples are doubles at 8 kHz in SoftV90's scale (µ-law full scale = 8031
 * after the line gain). One session belongs to one thread at a time. */
#ifndef DPC_SOFTV90_H
#define DPC_SOFTV90_H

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
void sv_sess_txq(void *h, long *out);                    /* [bytes queued, bytes sent] */
void sv_sess_set_up_max(void *h, int drn);
void sv_sess_set_down_max(void *h, int max_bps);
void sv_sess_set_v42(void *h, int on);
void sv_sess_set_v34_auto(void *h, int on);
int sv_sess_cleardown(void *h);

/* the menus and defaults line.py / native.py use */
void sv_menu_v90_server(int m[SV_V8_N]);
void sv_menu_v34_server(int m[SV_V8_N]);   /* no PCM offered: the call goes V.34 */
void sv_menu_v90_client(int m[SV_V8_N]);   /* a V.90 caller (tests) */
void sv_default_info0(int v[SV_INFO0_N]);
void sv_default_d0(int v[SV_D0_N], int max_pwr);

#endif
