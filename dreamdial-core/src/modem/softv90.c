/* SPDX-License-Identifier: MPL-2.0 */
/* softv90.c - see softv90.h: the V.8 menus and INFO0 defaults, same values
 * as src/hw/line.py and src/sim/native.py. */
#include "softv90.h"

#include <string.h>

static void clear(int m[SV_V8_N])
{
    memset(m, 0, SV_V8_N * sizeof *m);
    m[SV_V8_CALLF] = SV_CALLF_DATA;
}

void sv_menu_v34_server(int m[SV_V8_N])
{
    clear(m);
    m[SV_V8_MODN] = (1 << 1) | (1 << 2);
}

void sv_menu_v90_server(int m[SV_V8_N])
{
    sv_menu_v34_server(m);
    m[SV_V8_HAS_PCM] = 1;
    m[SV_V8_PCM_DIGITAL] = 1;
    m[SV_V8_HAS_ACCESS] = 1;
    m[SV_V8_ACC_DIGITAL] = 1;
}

void sv_menu_v90_client(int m[SV_V8_N])
{
    clear(m);
    m[SV_V8_MODN] = (1 << 0) | (1 << 1) | (1 << 2) | (1 << 3) | (1 << 4) | (1 << 12);
    m[SV_V8_HAS_PCM] = 1;
    m[SV_V8_PCM_ANALOG] = 1;
    m[SV_V8_HAS_ACCESS] = 1;
}

void sv_default_info0(int v[SV_INFO0_N])
{
    /* sr2743 sr2800 sr3429 lo3000 hi3000 lo3200 hi3200 allow3429 pwr_reduce_ok max_sr_diff cme c1664 clock_src ack */
    static const int d[SV_INFO0_N] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 5, 0, 1, 0, 0};
    memcpy(v, d, sizeof d);
}

void sv_default_d0(int v[SV_D0_N], int max_pwr)
{
    memset(v, 0, SV_D0_N * sizeof *v);
    v[0] = 3;          /* tx_pwr */
    v[1] = max_pwr;    /* INFO0d max power code: -0.5 - 0.5 * code dBm0 */
}
