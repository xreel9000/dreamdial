/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/v34p.h"
#include "modem/info.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846

/* Table 18 / 19, left-most bit first in time = bit 15 here (the receiver's shift register reads the
 * same way: newest bit in bit 0) */
#define PAT_J4  0x0991     /* 0000100110010001 */
#define PAT_J16 0x0D91     /* 0000110110010001 */
#define PAT_JP  0xF991     /* 1111100110010001 */

static const int sym_max[6] = { 9, 11, 11, 12, 13, 14 };   /* x 2400 per symbol rate (Table 7 ... 33 600) */

/* ================= MP ================= */
static void put(uint8_t *b, int at, int v, int len) { for (int i = 0; i < len; i++) b[at + i] = (uint8_t)((v >> i) & 1); }
static int get(const uint8_t *b, int at, int len) { int v = 0; for (int i = 0; i < len; i++) v |= b[at + i] << i; return v; }

/* 17 ones, then 17-bit groups (start bit 0 + 16 bits); the CRC (10.1.2.3.2, the INFO generator) covers
 * the 16-bit payloads of the groups before the CRC group, as in V.90 (same convention as phase4.c) */
static uint16_t group_crc(const uint8_t *bits, int crc_at)
{
    uint8_t pl[V34MP_MAX_BITS];
    int np = 0;
    for (int g = 17; g < crc_at; g += 17) { memcpy(pl + np, bits + g + 1, 16); np += 16; }
    return info_crc(pl, 0, np - 1);
}

int v34mp_pack(const v34mp_t *m, uint8_t *bits)
{
    int crc_at = m->type ? 170 : 68, len = m->type ? 188 : 88;
    memset(bits, 0, len);
    for (int i = 0; i < 17; i++) bits[i] = 1;
    bits[18] = (uint8_t)m->type;
    put(bits, 20, m->c2a, 4);
    put(bits, 24, m->a2c, 4);
    bits[28] = (uint8_t)m->aux;
    put(bits, 29, m->trellis, 2);
    bits[31] = (uint8_t)m->nonlin;
    bits[32] = (uint8_t)m->shaping;
    bits[33] = (uint8_t)m->ack;
    put(bits, 35, m->rates & 0x3FFF, 14);
    bits[50] = (uint8_t)m->asym;
    if (m->type) {
        static const int at[6] = { 52, 69, 86, 103, 120, 137 };
        for (int i = 0; i < 6; i++) put(bits, at[i], m->h[i] & 0xFFFF, 16);
    }
    put(bits, crc_at + 1, group_crc(bits, crc_at), 16);
    return len;
}

int v34mp_parse(const uint8_t *bits, int avail, v34mp_t *m)
{
    if (avail < 19) return 0;
    for (int i = 0; i < 17; i++) if (!bits[i]) return -1;
    if (bits[17]) return -1;
    int crc_at = bits[18] ? 170 : 68;
    if (avail < crc_at + 17) return 0;
    for (int g = 17; g <= crc_at; g += 17) if (bits[g]) return -1;
    if (group_crc(bits, crc_at) != (uint16_t)get(bits, crc_at + 1, 16)) return -1;
    memset(m, 0, sizeof *m);
    m->type = bits[18];
    m->c2a = get(bits, 20, 4);
    m->a2c = get(bits, 24, 4);
    m->aux = bits[28];
    m->trellis = get(bits, 29, 2);
    m->nonlin = bits[31];
    m->shaping = bits[32];
    m->ack = bits[33];
    m->rates = get(bits, 35, 14);
    m->asym = bits[50];
    if (m->type) {
        static const int at[6] = { 52, 69, 86, 103, 120, 137 };
        for (int i = 0; i < 6; i++) { int v = get(bits, at[i], 16); m->h[i] = v >= 32768 ? v - 65536 : v; }
    }
    return crc_at + 17;
}

/* ================= transmitter ================= */
static cplx pp_sym(int i)                          /* 10.1.3.6 */
{
    int k = i / 4, n = i % 4;
    double a = (k % 3 == 1) ? PI * (k * n + 4) / 6.0 : PI * k * n / 6.0;
    return cos(a) + I * sin(a);
}
static cplx s_sym(long k, int bar)                 /* 10.1.3.7: p0, p0 rotated 90 ccw, ...; S-bar negated */
{
    cplx p = qam4_point(0) * ((k & 1) ? I : 1.0);
    return bar ? -p : p;
}
/* 16-point: quarter-superconstellation point q (Figure 5) rotated clockwise by r * 90 degrees, at the
 * same average power as the 4-point signals (grid energy 10) */
static cplx pt16(int q, int r)
{
    int x, y;
    v34_quarter_point(q, &x, &y);
    cplx c = (x + I * y) / sqrt(10.0);
    for (int i = 0; i < (r & 3); i++) c *= -I;
    return c;
}

static void tenter(v34p *p, int st) { p->tstate = st; p->tk = 0; }
static void load_pat(v34p *p, int pat)
{
    for (int i = 0; i < 16; i++) p->bits[i] = (uint8_t)((pat >> (15 - i)) & 1);
    p->nbits = 16; p->bpos = 0;
}
static void load_ones(v34p *p, int n) { memset(p->bits, 1, n); p->nbits = n; p->bpos = 0; }

static int sbit(v34p *p, int b) { return v34_scramble(&p->scr, b); }
/* next symbol of the pattern in p->bits: scrambled, differentially encoded, 4 or 16 points (10.1.3.3,
 * 10.1.3.9); wraps around (J) */
static cplx pat_sym(v34p *p, int c16)
{
    int b[4];
    for (int i = 0; i < (c16 ? 4 : 2); i++) { b[i] = p->bits[p->bpos++]; if (p->bpos == p->nbits) p->bpos = 0; }
    int I1 = sbit(p, b[0]), I2 = sbit(p, b[1]);
    p->z = (p->z + I1 + 2 * I2) & 3;
    if (!c16) return qam4_point(p->z);
    int Q1 = sbit(p, b[2]), Q2 = sbit(p, b[3]);
    return pt16(2 * Q2 + Q1, p->z);
}
static cplx trn_sym(v34p *p, int c16)              /* 10.1.3.8 */
{
    int I1 = sbit(p, 1), I2 = sbit(p, 1);
    p->z = I1 + 2 * I2;                            /* J / MP continue from the last TRN symbol */
    if (!c16) return qam4_point(p->z);
    int Q1 = sbit(p, 1), Q2 = sbit(p, 1);
    return pt16(2 * Q2 + Q1, p->z);
}

/* the highest receive rate (x 2400) we ask for on this SNR: ~3 dB per bit and symbol as for the V.90
 * upstream (p4d_snr_rate), but with V34P_SNR_OFFSET instead of 7 dB: in simulation (pstn_good) the
 * data-mode SNR sits 1-2 dB under the phase 4 estimate and random data at 21 600 / 3200 baud on 27.4 dB
 * gave bad frames (V.42 resends) */
static int rx_limit(const v34p *p, double snr)
{
    int rx = sym_max[p->sidx_rx];
    if (snr > 0) {
        int k = (int)floor((snr - V34P_SNR_OFFSET) / 3.0 * v34_sym_rate[p->sidx_rx] / 2400.0);
        if (k < rx) rx = k;
    }
    if (p->max_rx > 0 && p->max_rx < rx) rx = p->max_rx;
    if (!p->c1664 && rx > 12) rx = 12;
    return rx < 1 ? 1 : rx;
}

static void mp_build(v34p *p)
{
    /* in a renegotiation: the data-mode SNR from just before it (the phase 4 estimate comes from a
     * barely trained equaliser: live 34 dB at MP, 44-46 dB in data mode) */
    p->snr_rx = p->reneg && p->snr_data > 0 ? p->snr_data : p3rx_snr(&p->rx);
    int rx = p->force_rx > 0 ? p->force_rx : rx_limit(p, p->snr_rx), tx = sym_max[p->sidx_tx];
    if (p->max_tx > 0 && p->max_tx < tx) tx = p->max_tx;
    if (!p->c1664 && tx > 12) tx = 12;
    if (tx < 1) tx = 1;
    if (p->clear) rx = tx = 0;                     /* 11.7: cleardown = MP asking for zero rates */
    int ack = p->mp.ack;
    memset(&p->mp, 0, sizeof p->mp);
    p->mp.ack = ack;
    p->mp.trellis = p->trellis;                    /* what v34rx decodes: any code, no precoding, ... */
    p->mp.asym = 1;
    p->mp.rates = 0x3FFF;
    if (p->test_sym) p->mp.asym = 0;
    if (p->test_mp_on) {
        p->mp.type = p->test_mp.type; p->mp.trellis = p->test_mp.trellis;
        p->mp.nonlin = p->test_mp.nonlin; p->mp.shaping = p->test_mp.shaping;
        memcpy(p->mp.h, p->test_mp.h, sizeof p->mp.h);
    }
    if (p->role == V34P_ANSWER) { p->mp.c2a = rx; p->mp.a2c = tx; }
    else { p->mp.c2a = tx; p->mp.a2c = rx; }
    if (p->test_clear4 && !p->reneg) p->mp.c2a = p->mp.a2c = 0;
    p->nbits = v34mp_pack(&p->mp, p->bits);
    p->bpos = 0;
}

/* 11.4.1.x.3: the rates from both MP sequences */
static int pick(int lim, int mask, int sidx)
{
    for (int k = 13; k >= 0; k--)
        if ((mask >> k & 1) && k + 1 <= lim && k + 1 <= sym_max[sidx] && (k >= 1 || sidx == 0)) return 2400 * (k + 1);
    return 0;
}
static void work_out_rates(v34p *p)
{
    const v34mp_t *a = &p->mp, *b = &p->peer;
    int mask = a->rates & b->rates;
    int c2a = a->c2a < b->c2a ? a->c2a : b->c2a, a2c = a->a2c < b->a2c ? a->a2c : b->a2c;
    if (!(a->asym && b->asym)) { int m = c2a < a2c ? c2a : a2c; c2a = a2c = m; }
    int tx_lim = p->role == V34P_ANSWER ? a2c : c2a, rx_lim = p->role == V34P_ANSWER ? c2a : a2c;
    p->rate_tx = pick(tx_lim, mask, p->sidx_tx);
    p->rate_rx = pick(rx_lim, mask, p->sidx_rx);
    if (!(a->asym && b->asym)) {                   /* symmetric: one rate valid at both symbol rates */
        int r = p->rate_tx < p->rate_rx ? p->rate_tx : p->rate_rx;
        p->rate_tx = p->rate_rx = r;
    }
}

static int data_bit(void *ctx)
{
    v34p *p = ctx;
    if (p->dframes < p->dtx.P) return 1;           /* B1: one data frame of (scrambled) ones */
    if (p->ec) return v42_tx_bit(&p->lapm);
    if (p->ch_pos >= 10) {                         /* V.14-style async characters, ones when idle */
        if (p->txq_tail == p->txq_head) return 1;
        p->ch_bits = (p->txq[p->txq_tail++ % V34P_DQ] << 1) | (1 << 9);
        p->ch_pos = 0;
        p->bytes_sent++;
    }
    return (p->ch_bits >> p->ch_pos++) & 1;
}

static int tx_trained(const v34p *p)
{
    return p->rx_trn_m >= 0 && p->rx.m >= p->rx_trn_m + V34P_TRN4_MIN;
}

static void fail(v34p *p, int err) { if (p->tstate != V34T_FAILED) { p->err = err; tenter(p, V34T_FAILED); } }

/* 11.6.1.1.1 / 11.6.1.2.2: data off, S 128T, S-bar 16T, TRN, MP (the S4 .. B1 states of phase 4) */
static void reneg_tx_start(v34p *p)
{
    p->reneg_go = 0;
    p->mp.ack = 0;
    p->mp_sent = p->mpp_sent = 0;
    if (!p->reneg_rx) {                            /* we initiate: forget phase 4's peer MP / TRN */
        p->peer_mp = p->peer_mpp = p->peer_e = 0;
        p->rx_trn_m = -1;
    }
    if (!p->reneg_at) p->reneg_at = p->n;
    tenter(p, V34T_S4);
}

static int tx_src(void *ctx, cplx *sym)
{
    v34p *p = ctx;
    *sym = 0.0;
    for (;;) {
        switch (p->tstate) {
        case V34T_SIL:
            if (p->tk < p->nsil) goto out;
            tenter(p, V34T_S); continue;
        case V34T_S:
        case V34T_S4:
            if (p->tk < 128) { *sym = s_sym(p->tk, 0); goto out; }
            tenter(p, p->tstate == V34T_S ? V34T_SBAR : V34T_SBAR4); continue;
        case V34T_SBAR:
        case V34T_SBAR4:
            if (p->tk < 16) { *sym = s_sym(p->tk, 1); goto out; }
            if (p->tstate == V34T_SBAR && p->md_tx > 0 && p->tk < 16 + p->md_tx + 144) {   /* MD, S, S-bar */
                long k = p->tk - 16;
                if (k < p->md_tx) *sym = qam4_point((int)(((uint32_t)k * 2654435761u) >> 30));
                else *sym = s_sym(k - p->md_tx, k - p->md_tx >= 128);
                goto out;
            }
            if (p->tstate == V34T_SBAR) { tenter(p, V34T_PP); continue; }
            v34_scr_init(&p->scr, p->role == V34P_ANSWER);
            p->trn4_from = p->tsym;
            p->c16 = !p->reneg && p->peer_j == 16;   /* 11.6: TRN / MP / E in 4 points */
            if (p->clear_req) { mp_build(p); tenter(p, V34T_MP); continue; }   /* 11.7.1.1: no TRN */
            tenter(p, V34T_TRN4); continue;
        case V34T_PP:
            if (p->tk < 288) { *sym = pp_sym((int)p->tk); goto out; }
            v34_scr_init(&p->scr, p->role == V34P_ANSWER);
            tenter(p, V34T_TRN); continue;
        case V34T_TRN:
            if (p->tk < p->trn3_len) { *sym = trn_sym(p, 0); goto out; }
            load_pat(p, p->want16 ? PAT_J16 : PAT_J4);   /* we ask for the 4-point phase 4 */
            p->s_base = p->rx.n_s; p->rev_base = p->rx.n_rev;
            p->j_from = p->n;
            if (p->role == V34P_ANSWER) p->rx_on = 1;
            tenter(p, V34T_J); continue;
        case V34T_J:
            if (p->role == V34P_ANSWER && p->sbar_seen) { tenter(p, V34T_WAIT); continue; }
            if (p->role == V34P_CALL && p->jstop && p->bpos == 0) {   /* 11.4.1.1.1: one J', TRN */
                load_pat(p, PAT_JP);
                tenter(p, V34T_JP); continue;
            }
            *sym = pat_sym(p, 0); goto out;
        case V34T_WAIT:
            if (!p->go) goto out;
            p->go = 0;
            if (p->role == V34P_ANSWER) p->p4_at = p->n;
            tenter(p, p->role == V34P_ANSWER ? V34T_S4 : V34T_S); continue;
        case V34T_JP:
            if (p->tk < 8) { *sym = pat_sym(p, 0); goto out; }
            v34_scr_init(&p->scr, p->role == V34P_ANSWER);
            p->trn4_from = p->tsym;
            p->p4_at = p->n;
            p->c16 = p->peer_j == 16;
            tenter(p, V34T_TRN4); continue;
        case V34T_TRN4: {
            long cap = (long)((2.0 + p->rtd / 8000.0) * v34_sym_rate[p->sidx_tx]);   /* <= 2000 ms + RTD */
            if (p->tk < p->trn4_len || (!tx_trained(p) && p->tk < cap)) { *sym = trn_sym(p, p->c16); goto out; }
            mp_build(p);
            tenter(p, V34T_MP); continue;
        }
        case V34T_MP:
            if (p->bpos == 0 && p->tk > 0) {       /* one MP / MP' complete (bpos wrapped) */
                if (p->mp.ack) p->mpp_sent++; else p->mp_sent++;
                if (p->mp.ack && (p->peer_mpp || p->peer_e)) {    /* then a single E */
                    /* 11.7.1.4 / 11.7.2.3: MP' both ways ends the call; one more MP' first so the peer
                     * decodes a whole one before our transmitter goes quiet */
                    if (p->clear && ++p->clear_end >= 2) { fail(p, 7); continue; }
                    if (p->clear) { *sym = pat_sym(p, p->c16); goto out; }
                    load_ones(p, 20);
                    tenter(p, V34T_E); continue;
                }
                if (p->peer_mp) p->mp.ack = 1;
                if (p->clear) p->mp.c2a = p->mp.a2c = 0;         /* the peer asked for a cleardown */
                p->nbits = v34mp_pack(&p->mp, p->bits);
            }
            *sym = pat_sym(p, p->c16);
            goto out;
        case V34T_E:
            if (p->tk < p->nbits / (p->c16 ? 4 : 2)) { *sym = pat_sym(p, p->c16); goto out; }
            work_out_rates(p);
            {
                int tr = p->peer.trellis == 2 ? 64 : p->peer.trellis == 1 ? 32 : 16;
                if (!p->rate_tx || !v34tx_init(&p->dtx, p->rate_tx, p->sidx_tx, tr, p->peer.shaping,
                                               p->peer.h, p->peer.nonlin, p->role == V34P_ANSWER)) {
                    fail(p, 5); continue;
                }
            }
            p->dpos = 8; p->dframes = 0;
            p->dscale = 1.0 / (p->dtx.g * sqrt(v34tx_power(&p->dtx)));
            p->b1_at = p->n;
            tenter(p, V34T_B1); continue;
        case V34T_B1:
        case V34T_DATA:
            if (p->dpos == 8) {
                if (p->reneg_go && p->tstate == V34T_DATA) { reneg_tx_start(p); continue; }
                if (p->dframes == p->dtx.P && p->tstate == V34T_B1) { p->data_at = p->n; tenter(p, V34T_DATA); }
                v34tx_frame(&p->dtx, data_bit, p, p->dsym);
                p->dframes++;
                p->dpos = 0;
            }
            *sym = p->dsym[p->dpos++] * p->dscale * (p->test_dgain > 0 ? p->test_dgain : 1.0);
            goto out;
        case V34T_FAILED:
        default:
            goto out;
        }
    }
out:
    if (p->slog && p->slog_n < p->slog_cap) { p->slog[p->slog_n] = *sym; p->slog_st[p->slog_n++] = (uint8_t)p->tstate; }
    p->tk++;
    p->tsym++;
    return 1;
}

/* ================= receiver ================= */
static int is_rot(int v, int pat)
{
    for (int r = 0; r < 16; r++) if ((((pat << r) | (pat >> (16 - r))) & 0xFFFF) == v) return 1;
    return 0;
}

static void feed_v42(v34p *p)
{
    if (!p->ec) return;
    if (p->up_mute) p->up_fed = p->up.nout;
    if (p->up.nout - p->up_fed > V34RX_OUT) p->up_fed = p->up.nout - V34RX_OUT;
    for (; p->up_fed < p->up.nout; p->up_fed++) v42_rx_bit(&p->lapm, p->up.out[p->up_fed & (V34RX_OUT - 1)]);
}

/* mean squared distance (grid units) of the held points, scaled by sc and rotated by e^(i th), to the
 * odd-integer lattice */
static double lattice_mse(const v34p *p, double sc, double th)
{
    cplx k = p->up.g * sc * cexp(I * th * PI / 180.0);
    double acc = 0;
    for (int i = 0; i < p->acq_n; i++) {
        cplx z = p->acq[i] * k;
        double x = creal(z), y = cimag(z);
        double ex = x - (2.0 * floor(x / 2.0) + 1.0), ey = y - (2.0 * floor(y / 2.0) + 1.0);
        acc += ex * ex + ey * ey;
    }
    return acc / p->acq_n;
}

/* coarse-to-fine search: scale 0.90 .. 1.10, rotation -3 .. +3 deg */
static void acq_fit(v34p *p)
{
    double bs = 1.0, bt = 0.0, bm = lattice_mse(p, 1.0, 0.0), m0 = bm;
    for (double sc = 0.90; sc <= 1.1001; sc += 0.01)
        for (double th = -3.0; th <= 3.001; th += 0.5) {
            double m = lattice_mse(p, sc, th);
            if (m < bm) { bm = m; bs = sc; bt = th; }
        }
    double cs = bs, ct = bt;
    for (double sc = cs - 0.005; sc <= cs + 0.0051; sc += 0.00125)
        for (double th = ct - 0.25; th <= ct + 0.251; th += 0.05) {
            double m = lattice_mse(p, sc, th);
            if (m < bm) { bm = m; bs = sc; bt = th; }
        }
    /* only a clear lattice counts (random points: 0.667); otherwise keep the nominal scale */
    if (bm > 0.45 || bm > 0.8 * m0) { bs = 1.0; bt = 0.0; bm = m0; }
    p->acq_scale = bs; p->acq_rot = bt; p->acq_mse = bm;
    p->up.g *= bs;
    p->rx.d_ph -= bt * PI / 180.0;                 /* the carrier loop rotates every later symbol */
    cplx rot = cexp(I * bt * PI / 180.0), ref;
    for (int i = 0; i < p->acq_n; i++) v34rx_sym(&p->up, p->acq[i] * rot, &ref);
    feed_v42(p);
}

static int up_hook(void *ctx, long m, cplx y, cplx *ref)
{
    v34p *p = ctx;
    if (!p->up_on || m < p->up_m0) return 0;
    if (p->acq_on) {                               /* held: no decisions, no adaptation yet */
        p->acq[p->acq_n++] = y;
        if (p->acq_n == V34P_ACQ) { acq_fit(p); p->acq_on = 0; }
        return 0;
    }
    int r = v34rx_sym(&p->up, y, ref);
    feed_v42(p);
    return r;
}

/* the peer's E: B1 then data in the V.34 data-mode modulation from the next symbol (as p4d up_start) */
static void up_start(v34p *p)
{
    p3rx *r = &p->rx;
    work_out_rates(p);
    p->up_on = p->rate_rx > 0 && v34rx_init(&p->up, p->rate_rx, p->sidx_rx);
    if (!p->up_on) { fail(p, 6); return; }
    v34rx_set_trellis(&p->up, 16 << p->mp.trellis);
    if (p->role == V34P_ANSWER) v34_scr_init(&p->up.dscr, 0);   /* a call modem scrambles with GPC */
    p->up_m0 = p->e_m + 1;
    p->up_fed = p->up_read = 0;                    /* v34rx_init restarted its counters */
    p->acq_n = 0;
    p->acq_on = 1;
    p->mse_avg = 0;
    p->snr_set = 0;
    p->s_base_d = r->n_s;                          /* a later S = the peer renegotiates */
    p->reneg_rx = 0;
    double t_fr = r->t_fr;
    r->hold = 1;
    r->data_hook = up_hook;
    r->data_ctx = p;
    /* decision-directed NLMS step: 0.3 tracks best on good lines (simulated pi_direct 39.5 dB vs 30.6
     * at 0.03; live Lenovo ran clean on it), but on a noisy line the wrong decisions make it diverge at
     * the start of data (simulated pstn_poor ~17-20 dB: every rate above 4800 failed, data SNR ~7 dB;
     * at 0.03 all clean) */
    r->data_mu = p->snr_rx > 0 && p->snr_rx < V34P_LOW_SNR ? 0.03 : 0.3;
    r->data_leak = 3e-5;
    r->d_ph = r->d_fr = 0;
    r->pll_a = 0.02;
    r->pll_b = 0.0002;
    r->t_kp = 0.003;
    r->t_ki = 2.25e-6;
    r->t_fr = r->t_adj = 0;
    if (p->reneg) { r->t_fr = t_fr; r->tc0 = -1.0; }   /* keep the clock correction, new delay reference */
}

/* the peer's S in data mode (11.6.1.1.2 / 11.6.1.2.1): back to the 4-point receiver for its S-bar, TRN,
 * MP and E. The data-mode carrier loop's phase goes into the taps; no adaptation on S / S-bar. */
static double snr_avg(const v34p *p)
{
    return p->mse_avg > 0 ? -10.0 * log10(p->mse_avg) : p3rx_snr(&p->rx);
}

static void rx_leave_data(v34p *p)
{
    p3rx *r = &p->rx;
    if (!p->snr_set) p->snr_data = snr_avg(p);    /* (an auto up-shift has set it already) */
    cplx rot = cexp(-I * r->d_ph);
    for (int i = 0; i < r->eq.n; i++) r->eq.w[i] *= rot;
    r->d_ph = r->d_fr = 0;
    r->data_hook = NULL;
    r->hold = 1;
    p->up_on = 0;
    p->peer_mp = p->peer_mpp = p->peer_e = 0;
    p->ones = 0;
    p->rx_trn_m = -1;
    p->rev_base_d = r->n_rev;
    p->reneg_rx = 1;
    if (!p->reneg) { p->reneg = 2; p->reneg_go = 1; }   /* the peer started it: we respond */
    if (!p->reneg_at) p->reneg_at = p->n;
}

static void auto_check(v34p *p)
{
    if (p->n < p->auto_next) return;
    p->auto_next = p->n + 800;
    if (p->n - p->data_at < V34P_AUTO_SETTLE) { p->auto_min = 1e9; p->auto_win = 0; p->auto_bad = p->up.nerr_frames; return; }
    double s = p3rx_snr(&p->rx);
    if (s < p->auto_min) p->auto_min = s;
    if (++p->auto_win < V34P_AUTO_WIN) return;
    int k = rx_limit(p, p->auto_min);
    /* the peer's MP caps our receive rate - unless it only repeated our own offer (the live Lenovo's MP
     * always carried exactly the upstream maximum our MP had offered: 19 200, 28 800) */
    int peer = p->role == V34P_ANSWER ? p->peer.c2a : p->peer.a2c;
    int ours = p->role == V34P_ANSWER ? p->mp.c2a : p->mp.a2c;
    if (peer > 0 && peer < ours && peer < k) k = peer;
    p->auto_win = 0;
    double m = p->auto_min;
    p->auto_min = 1e9;
    long bad = p->up.nerr_frames - p->auto_bad;
    p->auto_bad = p->up.nerr_frames;
    /* up when the SNR allows it; down only if it is also costing frames (the offset is a margin) */
    if ((2400 * k > p->rate_rx || (2400 * k < p->rate_rx && bad >= 2)) && v34p_reneg(p)) {
        p->auto_done++; p->auto_at = p->n; p->snr_data = m; p->snr_set = 1;
    }
}

static void bit_hook(void *ctx, int b)
{
    v34p *p = ctx;
    p->sh = (p->sh << 1) | (uint64_t)b;
    p->nbit++;
    int v = (int)(p->sh & 0xFFFF), prev = (int)((p->sh >> 16) & 0xFFFF);
    if (p->peer_mp && !p->peer_e) {
        p->ones = b ? p->ones + 1 : 0;
        if (p->ones == 20) {                       /* E (10.1.3.2) */
            p->peer_e = 1;
            p->e_m = p->rx.m;
            p->e_at = p->n;
            up_start(p);
        }
    }
    if (!p->peer_j) {
        if (p->nbit >= 32 && v == prev && (is_rot(v, PAT_J4) || is_rot(v, PAT_J16))) {
            if (++p->jrep >= 32) {                 /* 48 bits = 3 periods */
                p->peer_j = is_rot(v, PAT_J16) ? 16 : 4;
                p->j_at = p->n;
            }
        } else p->jrep = 0;
    } else if (!p->jp && p->role == V34P_ANSWER && v == PAT_JP) {
        p->jp = 1;
        p->rx_trn_m = p->rx.m + 1;                 /* the call modem's phase 4 TRN follows J' */
    }
}

static int mp_hook(void *ctx, const uint8_t *bits, int avail, long at)
{
    (void)at;
    v34p *p = ctx;
    v34mp_t m;
    int r = v34mp_parse(bits, avail, &m);
    if (r > 0 && p->tstate >= V34T_S4 && p->tstate != V34T_FAILED && !p->peer_e) {
        if (!m.type) memcpy(m.h, p->peer.h, sizeof m.h);   /* type 0 leaves the coefficients alone */
        if (!m.c2a && !m.a2c) p->clear = 1;    /* 11.7.2: the peer clears down (also in phase 4) */
        p->peer = m;
        p->peer_mp++;
        if (m.ack) p->peer_mpp++;
    }
    return r;
}

/* ================= public ================= */
void v34p_free_logs(v34p *p)
{
    free(p->slog); p->slog = NULL;
    free(p->slog_st); p->slog_st = NULL; p->slog_n = p->slog_cap = 0;
    p3rx_free_logs(&p->rx);
}

void v34p_init(v34p *p, int role, int sidx_tx, double fc_tx, int sidx_rx, double fc_rx, double amp, long rtd)
{
    memset(p, 0, sizeof *p);
    p->role = role; p->amp = amp;
    p->sidx_tx = sidx_tx < 0 || sidx_tx > 5 ? 4 : sidx_tx;
    p->sidx_rx = sidx_rx < 0 || sidx_rx > 5 ? 4 : sidx_rx;
    p->rtd = rtd > 0 ? rtd : 0;
    p3rx_init(&p->rx, v34_sym_rate[p->sidx_rx], fc_rx, 1e4);
    p->rx.v34 = 1;
    p->rx.ext_parse = mp_hook;
    p->rx.bit_hook = bit_hook;
    p->rx.ext_ctx = p;
    if (role == V34P_ANSWER) p3rx_set_gpc(&p->rx);
    qam_tx_init(&p->tx, v34_sym_rate[p->sidx_tx], fc_tx, 0.25, amp, tx_src, p);
    p->nsil = (long)ceil(0.070 * v34_sym_rate[p->sidx_tx]);     /* 11.3.1.2.1: 70 ms after INFO1a */
    p->tstate = role == V34P_ANSWER ? V34T_SIL : V34T_WAIT;
    p->rx_on = role == V34P_CALL;
    p->trn3_len = V34P_TRN3;
    p->trn4_len = V34P_TRN4_MIN;
    p->rx_trn_m = p->e_m = p->j_at = -1;
    p->go_at = -1;
    p->ch_pos = 10;
    p->c1664 = 1;
    p->auto_max = 2;
    p->auto_min = 1e9;
}

void v34p_set_line(v34p *p, int preemph_tx, int peer_md_len)
{
    qam_tx_set_preemph(&p->tx, preemph_tx);
    if (peer_md_len > 0) {
        p->md_wait = 280L * peer_md_len + (long)(160.0 * 8000.0 / v34_sym_rate[p->sidx_rx]);   /* + 2nd S, S-bar */
        p->rx.md_t2 = (long)(0.035 * peer_md_len * 2.0 * v34_sym_rate[p->sidx_rx]);
    }
}

void v34p_enable_v42(v34p *p, int comp)
{
    p->ec = 1; p->up_fed = 0;
    v42_init(&p->lapm, p->role == V34P_CALL);
    v42_set_comp(&p->lapm, comp, 0, 0);
}

void v34p_skip_tx(v34p *p, int n)
{
    if (p->tstate == V34T_DATA) while (n-- > 0) (void)qam_tx_sample(&p->tx);
}

void v34p_run(v34p *p, const double *rx, double *tx, int n)
{
    if (p->ec && p->tstate == V34T_DATA) v42_set_time(&p->lapm, (p->n + p->v42_n0) / 8000.0);
    for (int i = 0; i < n; i++, p->n++) {
        if (p->rx_on) p3rx_push(&p->rx, rx[i]);
        int st = p->tstate;
        if (st != V34T_FAILED) {
            /* phase 3, answer: the call modem's S -> S-bar ends our J (11.3.1.2.4) */
            if (p->role == V34P_ANSWER && st == V34T_J && !p->sbar_seen) {
                if (p->rx.n_rev > p->rev_base) { p->sbar_seen = 1; p->sbar_wait = p->n - p->j_from; p->j_from = p->n; }
                else if (p->n - p->j_from > V34P_SBAR_TMO + p->rtd) fail(p, 1);
            }
            /* the peer's J: phase 4 (answer) / our phase 3 signals (call) after up to 500 ms */
            if (p->peer_j && p->go_at != -2) {
                if (p->go_at < 0) p->go_at = p->n + V34P_J_WAIT;
                if (p->n >= p->go_at && st == V34T_WAIT) { p->go = 1; p->go_at = -2; }
            }
            if (!p->peer_j) {
                long ref = p->role == V34P_ANSWER ? (p->sbar_seen ? p->j_from : -1) : 0;
                long lim = (p->role == V34P_ANSWER ? 20800 : V34P_JWAIT_CALL) + 2 * p->rtd + p->md_wait;
                if (ref >= 0 && p->n - ref > lim) fail(p, 2);
            }
            /* phase 3 -> 4, call: the answer modem's S followed by S-bar (11.4.1.1.1) */
            if (p->role == V34P_CALL && st == V34T_J && !p->jstop) {
                if (p->rx.n_s > p->s_base && p->rx.n_rev > p->rev_base) {
                    p->jstop = 1;
                    p3rx_rephase(&p->rx);          /* the answer modem was silent for a while */
                    p->rx_trn_m = p->rx.m + 16;    /* its TRN follows 16T of S-bar */
                } else if (p->n - p->j_from > 20800 + 2 * p->rtd) fail(p, 3);
            }
            if (p->p4_at > 0 && !p->up_on && !p->reneg && p->n - p->p4_at > 64000 + 2 * p->rtd) fail(p, 4);
            /* rate renegotiation / cleardown */
            if (p->up_on && !p->reneg && p->n >= p->mse_next) {
                p->mse_next = p->n + 160;          /* 20 ms readings, ~0.5 s average */
                double e = p->rx.mse;
                p->mse_avg = p->mse_avg > 0 ? p->mse_avg + 0.04 * (e - p->mse_avg) : e;
            }
            if (p->up_on && p->rx.n_s > p->s_base_d) rx_leave_data(p);
            if (p->reneg_rx && p->rx_trn_m < 0 && p->rx.n_rev > p->rev_base_d)
                p->rx_trn_m = p->rx.m + 16;        /* its TRN (or MP, cleardown) follows 16T of S-bar */
            if (p->reneg_rx && p->rx.hold && p->rx_trn_m >= 0 && p->rx.m >= p->rx_trn_m + 8)
                p->rx.hold = 0;                    /* adapt again on its 4-point TRN */
            if (p->reneg && !p->peer_e && p->n - p->reneg_at > V34P_RENEG_TMO + 3 * p->rtd)
                fail(p, p->clear ? 7 : 8);         /* a cleardown whose last MP' got lost: still over */
            if (p->reneg && p->tstate == V34T_DATA && p->data_at > p->reneg_at && p->up_on && p->peer_e && !p->reneg_rx) {
                p->reneg = 0; p->reneg_at = 0; p->renegs++;   /* both directions in data mode again */
            }
            if (p->auto_done && p->n - p->auto_at > V34P_AUTO_AGAIN) { p->auto_done--; p->auto_at = p->n; }
            if (p->auto_up && p->tstate == V34T_DATA && p->up_on && !p->reneg && p->auto_done < p->auto_max)
                auto_check(p);
        }
        /* echo canceller training: we send, the peer is silent */
        /* only S .. TRN, not J: the peer starts its S during our J (live Lenovo ~55 ms in) and n_s needs
         * a few symbols to see it; those samples of a signal ~34 dB above the echo spoilt the
         * least-squares taps, so the canceller added noise ~26 dB down whenever we sent (replay of
         * 2026-11-30 145152 with the recorded tx as reference: MP SNR 26.3 dB before, 34.2 dB after;
         * simulated ideal channel 30.3 -> 48.7 dB) */
        if (p->role == V34P_ANSWER)
            p->ec_train = p->tstate >= V34T_S && p->tstate <= V34T_TRN && p->rx.n_s == 0;
        else
            p->ec_train = p->tstate == V34T_TRN;
        tx[i] = p->tstate == V34T_FAILED ? 0.0 : qam_tx_sample(&p->tx);
    }
}

int v34p_write(v34p *p, const uint8_t *buf, int n)
{
    if (p->ec) return v42_write(&p->lapm, buf, n);
    int k = 0;
    while (k < n && p->txq_head - p->txq_tail < V34P_DQ) p->txq[p->txq_head++ % V34P_DQ] = buf[k++];
    return k;
}

int v34p_read(v34p *p, uint8_t *buf, int max)
{
    if (p->ec) return v42_read(&p->lapm, buf, max);
    if (!p->up_on) return 0;
    long avail = p->up.nch - p->up_read;
    if (avail > V34RX_CH) { p->up_read = p->up.nch - V34RX_CH; avail = V34RX_CH; }
    int n = avail < max ? (int)avail : max;
    for (int i = 0; i < n; i++) buf[i] = p->up.ch[(p->up_read + i) & (V34RX_CH - 1)];
    p->up_read += n;
    return n;
}

long v34p_queued(const v34p *p) { return p->ec ? v42_queued(&p->lapm) : p->txq_head - p->txq_tail; }
int  v34p_failed(const v34p *p) { return p->tstate == V34T_FAILED; }
int  v34p_data(const v34p *p) { return p->tstate == V34T_DATA && p->up_on; }

int v34p_reneg(v34p *p)
{
    if (!v34p_data(p) || p->reneg) return 0;
    p->reneg = 1;
    p->reneg_go = 1;
    p->reneg_at = p->n;
    return 1;
}

int v34p_cleardown(v34p *p)
{
    if (!v34p_data(p) || p->reneg) return 0;
    p->clear_req = p->clear = 1;                   /* before the renegotiation flags: another thread runs us */
    return v34p_reneg(p);
}
