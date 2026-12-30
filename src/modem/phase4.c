/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/phase4.h"
#include "modem/info.h"
#include <math.h>
#include <string.h>

static void put(uint8_t *b, int at, int v, int len)
{
    for (int i = 0; i < len; i++) b[at + i] = (uint8_t)((v >> i) & 1);
}

static int get(const uint8_t *b, int at, int len)
{
    int v = 0;
    for (int i = 0; i < len; i++) v |= b[at + i] << i;
    return v;
}

static int sext8(int v) { return v > 127 ? v - 256 : v; }

/* Frames are 17 ones, then 17-bit groups (start bit 0 + 16 payload bits); the CRC group's start bit
 * is at crc_at, and the CRC covers the payload bits of the groups before it. */
static uint16_t group_crc(const uint8_t *bits, int crc_at)
{
    uint8_t pl[CP_MAX_BITS];
    int np = 0;
    for (int g = 17; g < crc_at; g += 17) { memcpy(pl + np, bits + g + 1, 16); np += 16; }
    return info_crc(pl, 0, np - 1);
}

/* ================= CP ================= */
static const int cidx_at[6] = { 103, 107, 111, 115, 120, 124 };

int cp_bits_per_frame(const cp_t *c) { return c->drn + (c->is_cp ? 20 : 8); }

int cp_pack(const cp_t *c, uint8_t *bits)
{
    int maxi = c->nconst > 0 ? c->nconst - 1 : 0;
    int gam = 136 * maxi, del = c->codec_diff ? 2 * gam + 136 : gam;
    int len = 292 + del;
    memset(bits, 0, len);
    for (int i = 0; i < 17; i++) bits[i] = 1;
    bits[19] = (uint8_t)c->is_cp;
    put(bits, 20, c->drn, 5);
    bits[30] = (uint8_t)c->silence;
    put(bits, 31, c->sr, 2);
    bits[33] = (uint8_t)c->ack;
    bits[35] = (uint8_t)c->alaw;
    put(bits, 36, c->rates, 13);
    put(bits, 49, c->ld, 2);
    put(bits, 52, c->rms, 16);
    put(bits, 69, c->a1 & 255, 8); put(bits, 77, c->a2 & 255, 8);
    put(bits, 86, c->b1 & 255, 8); put(bits, 94, c->b2 & 255, 8);
    for (int i = 0; i < 6; i++) put(bits, cidx_at[i], c->cidx[i], 4);
    bits[128] = (uint8_t)c->codec_diff;
    int nslots = c->codec_diff ? 2 * (maxi + 1) : maxi + 1;
    for (int s = 0; s < nslots; s++)
        for (int ch = 0; ch < 8; ch++)
            for (int j = 0; j < 16; j++) bits[136 + 136 * s + 17 * ch + 1 + j] = c->mask[s][16 * ch + j] & 1;
    put(bits, 273 + del, group_crc(bits, 272 + del), 16);
    return len;
}

int cp_parse(const uint8_t *bits, int avail, cp_t *c)
{
    if (avail < 137) return 0;
    for (int i = 0; i < 17; i++) if (!bits[i]) return -1;
    for (int g = 17; g <= 136; g += 17) if (bits[g]) return -1;
    int maxi = 0;
    for (int i = 0; i < 6; i++) {
        int v = get(bits, cidx_at[i], 4);
        if (v >= CP_MAX_CONST) return -1;
        if (v > maxi) maxi = v;
    }
    int gam = 136 * maxi, del = bits[128] ? 2 * gam + 136 : gam;
    int len = 289 + del;
    if (avail < len) return 0;
    for (int g = 17; g <= 272 + del; g += 17) if (bits[g]) return -1;
    if (group_crc(bits, 272 + del) != (uint16_t)get(bits, 273 + del, 16)) return -1;
    memset(c, 0, sizeof *c);
    c->is_cp = bits[19];
    c->drn = get(bits, 20, 5);
    c->silence = bits[30];
    c->sr = get(bits, 31, 2);
    c->ack = bits[33];
    c->alaw = bits[35];
    c->rates = get(bits, 36, 13);
    c->ld = get(bits, 49, 2);
    c->rms = get(bits, 52, 16);
    c->a1 = sext8(get(bits, 69, 8)); c->a2 = sext8(get(bits, 77, 8));
    c->b1 = sext8(get(bits, 86, 8)); c->b2 = sext8(get(bits, 94, 8));
    for (int i = 0; i < 6; i++) c->cidx[i] = get(bits, cidx_at[i], 4);
    c->codec_diff = bits[128];
    c->nconst = maxi + 1;
    int nslots = c->codec_diff ? 2 * c->nconst : c->nconst;
    for (int s = 0; s < nslots; s++)
        for (int ch = 0; ch < 8; ch++)
            for (int j = 0; j < 16; j++) c->mask[s][16 * ch + j] = bits[136 + 136 * s + 17 * ch + 1 + j];
    return len;
}

/* ================= MP ================= */
/* V.34 maximum data rate per symbol rate (units of 2400 bit/s): 2400 2743 2800 3000 3200 3429 baud.
 * The client picks the symbol rate itself (the Dreamcast keeps 3200 even when INFO1d says 3429 can carry
 * 33 600), so the upstream rate offered in MP and the one decoded must respect it: offering 33 600 at
 * 3200 baud made v34rx_init refuse and the upstream stayed silent for the whole call (2026-11-28). */
static const int up_sym_max[6] = { 9, 11, 11, 12, 13, 14 };

/* Upstream rate from the measured receive SNR. The L1/L2 probe (INFO1d) only sees stationary line noise
 * and reads ~60 dB on our line; what limits the data mode is the SNR of our trained receiver (echo
 * residual, equaliser), which p3rx measures on the analogue modem's phase 4 signal before the first MP.
 * Needed SNR ~ 3 dB per bit / symbol: v34rx with the 16-state code is error-free (static channel,
 * 600 kbit) from 3.0 * bits/symbol + 4.5 dB (31 200 @ 3200 baud: 33 dB, 26 400: 28-29 dB); plus 2.5 dB
 * for the live decision-directed equaliser and the phase 4 -> data drop (measured 0-2 dB). Lenovo,
 * 2026-11-28: 31.4-32.2 dB, offered 31 200, data SNR 29.7 dB -> decisions collapsed within 0.15 s; the
 * Dreamcast measures 38-44 dB and decodes 31 200 cleanly at 38.5 dB. */
#define UP_SNR_DB_PER_BIT 3.0
#define UP_SNR_OFFSET_DB  7.75         /* 7.0 before the 4-point carrier loop (phase3.c p3d init) made
                                         * the MP SNR read above the data-mode SNR instead of below (ATA:
                                         * MP 35.2-36.3 / data 34.4-35.0, 28 800 error-free; Apple Lenovo
                                         * 44.8 / 39.6); 8.5 from 2026-12-05 21:00 left 3 of 5 ATA calls at
                                         * 26 400 with MP 34.8-35.2 / data 34.2-35.5, where 28 800 runs clean
                                         * (212544: data 34.3, 0 errors; speed test at data 33.5: 0.4 % bad
                                         * frames). 28 800 from MP 34.75, 31 200 from MP 37.0 */
int p4d_snr_rate(double snr_db, double sym_rate)
{
    if (!(snr_db > 0) || sym_rate < 2000) return 14;          /* no measurement: no cap */
    int k = (int)floor((snr_db - UP_SNR_OFFSET_DB) / UP_SNR_DB_PER_BIT * sym_rate / 2400.0);
    return k < 2 ? 2 : k > 14 ? 14 : k;
}

int p4d_up_ceiling(const p4d *d)
{
    int cap = d->up_max;
    for (int i = 0; i < 6; i++)
        if (d->rx && fabs(v34_sym_rate[i] - d->rx->S) < 1.0 && up_sym_max[i] < cap) cap = up_sym_max[i];
    return cap;
}
static int up_rate_cap(const p4d *d)
{
    int cap = p4d_up_ceiling(d);
    if (d->up_snr_cap >= 2 && d->up_snr_cap < cap) cap = d->up_snr_cap;
    return cap;
}
/* measured at every MP repetition until CP arrives; MP' repeats the last value */
static void mp_measure(p4d *d)
{
    if (!d->rx) return;
    d->up_snr_db = p3rx_snr(d->rx);
    if (d->up_snr_floor > d->up_snr_db) d->up_snr_db = d->up_snr_floor;
    d->up_snr_cap = p4d_snr_rate(d->up_snr_db, d->rx->S);
}
static void mp_clamp(p4d *d)
{
    if (d->clearing) { d->mp.drn = 0; d->mp.rates = 0; return; }   /* 9.7: MP with data rate 0 = cleardown */
    int cap = up_rate_cap(d);
    d->mp.drn = cap;
    d->mp.trellis = d->up_trellis;
    d->mp.rates = (1 << (cap - 1)) - 1;     /* 4800 .. cap * 2400 */
}

int mp_pack(const mp_t *m, uint8_t *bits, int D)
{
    int crc_at = m->type ? 170 : 68;
    int len = crc_at + 18;                     /* CRC + one fill bit */
    if (D > 0) len = (len + D - 1) / D * D;
    memset(bits, 0, len);
    for (int i = 0; i < 17; i++) bits[i] = 1;
    bits[18] = (uint8_t)m->type;
    put(bits, 24, m->drn, 4);
    put(bits, 29, m->trellis, 2);
    bits[31] = (uint8_t)m->nonlin;
    bits[32] = (uint8_t)m->shaping;
    bits[33] = (uint8_t)m->ack;
    put(bits, 36, m->rates, 13);
    if (m->type) {
        static const int at[6] = { 52, 69, 86, 103, 120, 137 };
        for (int i = 0; i < 6; i++) put(bits, at[i], m->h[i] & 0xFFFF, 16);
    }
    put(bits, crc_at + 1, group_crc(bits, crc_at), 16);
    return len;
}

int mp_parse(const uint8_t *bits, int avail, mp_t *m)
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
    m->drn = get(bits, 24, 4);
    m->trellis = get(bits, 29, 2);
    m->nonlin = bits[31];
    m->shaping = bits[32];
    m->ack = bits[33];
    m->rates = get(bits, 36, 13);
    if (m->type) {
        static const int at[6] = { 52, 69, 86, 103, 120, 137 };
        for (int i = 0; i < 6; i++) m->h[i] = get(bits, at[i], 16);
    }
    return crc_at + 17;
}

/* ================= PCM encoder ================= */
int pcm_enc_D(const pcm_enc *e) { return e->K + e->S; }

void pcm_enc_reset(pcm_enc *e)
{
    e->sgn5 = e->podd = 0;
    memset(e->tprev, 0, sizeof e->tprev);
    e->q = 0;
    e->fx = e->fy = e->fv = 0.0;
    e->nsf = e->ndec = 0;
}

int pcm_enc_init(pcm_enc *e, int K, int Sr, int ld, const uint8_t *const masks[6], int a1, int a2, int b1, int b2)
{
    memset(e, 0, sizeof *e);
    if (Sr < 0 || Sr > 3 || ld < 0 || ld > 3 || K < 1 || K > 42) return 0;
    e->K = K; e->Sr = Sr; e->S = 6 - Sr; e->ld = ld;
    e->L = Sr ? 6 / Sr : 6;
    double logp = 0;
    for (int i = 0; i < 6; i++) {
        int m = 0;
        for (int u = 127; u >= 0; u--) if (masks[i][u]) e->C[i][m++] = u;
        if (m == 0) return 0;
        e->M[i] = m;
        logp += log2((double)m);
    }
    if (logp + 1e-9 < K) return 0;
    e->a1 = a1 / 64.0; e->a2 = a2 / 64.0; e->b1 = b1 / 64.0; e->b2 = b2 / 64.0;
    e->xs = 1.0 / 32124.0;
    pcm_enc_reset(e);
    return 1;
}

void pcm_enc_push(pcm_enc *e, const uint8_t *d)
{
    const uint8_t *s = d, *b = d + e->S;
    uint64_t R = 0;
    for (int k = e->K - 1; k >= 0; k--) R = (R << 1) | b[k];
    int U[6];
    for (int i = 0; i < 6; i++) { U[i] = e->C[i][R % (uint64_t)e->M[i]]; R /= (uint64_t)e->M[i]; }
    if (e->nsf + (e->Sr ? e->Sr : 1) > PE_MAX_SF) return;     /* caller must pop */
    if (e->Sr == 0) {
        int f = e->nsf++;
        int prev = e->sgn5;
        for (int i = 0; i < 6; i++) {
            prev ^= s[i];
            e->t[f][i] = prev;
            e->ucode[f][i] = U[i];
            e->mag[f][i] = ucode_linear(U[i]) * e->xs;
        }
        e->sgn5 = prev;
        e->ndec = e->nsf;                    /* no shaping: signs are final */
        return;
    }
    int si = 0;
    for (int f0 = 0; f0 < e->Sr; f0++) {
        int f = e->nsf++;
        for (int k = 0; k < e->L; k++) {
            int p = k == 0 ? 0 : s[si++];
            if (k & 1) { p ^= e->podd; e->podd = p; }        /* odd-bit differential (Table 4) */
            int t = p ^ e->tprev[k];                           /* second differential */
            e->tprev[k] = t;
            e->t[f][k] = t;
            int sym = f0 * e->L + k;
            e->ucode[f][k] = U[sym];
            e->mag[f][k] = ucode_linear(U[sym]) * e->xs;
        }
    }
}

/* rule masks: A none, B all, C even positions, D odd positions */
static int rule_flip(int rule, int k) { return rule == 1 || (rule == 2 && !(k & 1)) || (rule == 3 && (k & 1)); }

typedef struct { double fx, fy, fv; } fstate;

static double run_frame(const pcm_enc *e, int f, int rule, fstate *st)
{
    double w = 0;
    for (int k = 0; k < e->L; k++) {
        int sg = e->t[f][k] ^ rule_flip(rule, k);
        double x = sg ? e->mag[f][k] : -e->mag[f][k];
        double y = x - e->b1 * st->fx + e->a1 * st->fy;
        double v = y - e->b2 * st->fy + e->a2 * st->fv;
        w += v * v;
        st->fx = x; st->fy = y; st->fv = v;
    }
    return w;
}

/* minimum metric over frames f .. f+depth starting in state q */
static double search(const pcm_enc *e, int f, int depth, int q, fstate st, int *first)
{
    double best = INFINITY;
    for (int r = 2 * q; r < 2 * q + 2; r++) {
        fstate s2 = st;
        double w = run_frame(e, f, r, &s2);
        if (depth > 0) w += search(e, f + 1, depth - 1, r & 1, s2, NULL);
        if (w < best) { best = w; if (first) *first = r; }
    }
    return best;
}

static void decide(pcm_enc *e, int flush)
{
    while (e->ndec < e->nsf && (e->nsf - e->ndec - 1 >= e->ld || flush)) {
        int f = e->ndec, depth = e->nsf - f - 1;
        if (depth > e->ld) depth = e->ld;
        fstate st = { e->fx, e->fy, e->fv };
        int rule = 2 * e->q;
        search(e, f, depth, e->q, st, &rule);
        run_frame(e, f, rule, &st);
        e->fx = st.fx; e->fy = st.fy; e->fv = st.fv;
        for (int k = 0; k < e->L; k++) e->t[f][k] ^= rule_flip(rule, k);
        e->q = rule & 1;                     /* B and D invert the odd bits -> state 1 */
        e->ndec++;
    }
}

int pcm_enc_pop(pcm_enc *e, int *ucode, int *sign, int flush)
{
    int spf = e->Sr ? e->Sr : 1;
    if (e->Sr) decide(e, flush);
    if (e->ndec < spf) return 0;
    for (int f = 0; f < spf; f++)
        for (int k = 0; k < e->L; k++) {
            ucode[f * e->L + k] = e->ucode[f][k];
            sign[f * e->L + k] = e->t[f][k];
        }
    int rest = e->nsf - spf;
    memmove(e->t, e->t + spf, sizeof e->t[0] * rest);
    memmove(e->ucode, e->ucode + spf, sizeof e->ucode[0] * rest);
    memmove(e->mag, e->mag + spf, sizeof e->mag[0] * rest);
    e->nsf -= spf; e->ndec -= spf;
    return 1;
}

/* ================= digital-modem phase 4 ================= */
enum { SRC_ONES = 0, SRC_MP, SRC_ZEROS, SRC_NONE };

static int cp_hook(void *ctx, const uint8_t *bits, int avail, long at)
{
    (void)at;
    p4d *d = ctx;
    cp_t c;
    int r = cp_parse(bits, avail, &c);
    if (r <= 0) return r;
    if (!c.is_cp) {
        if (!d->cpt_ok) { d->cpt = c; d->cpt_ok = 1; d->cpt_at = d->n; }
        return r;
    }
    if (c.drn == 0) { d->err = 4; d->state = P4D_FAILED; return r; }      /* 9.7 cleardown */
    if (d->cp_ok == d->cp_base) d->cp_at = d->n;
    d->cp = c; d->cp_ok++;
    if (c.silence) { if (c.ack) d->cps_ack = 1; }
    else {
        if (c.ack && !d->cpp_at) d->cpp_at = d->n;
        if (d->cps_ack) d->cp_clear = 1;                 /* 9.6.1.2.6: CP with bit 30 clear after CPs' */
    }
    return r;
}

void p4d_init(p4d *d, p3rx *rx, int uinfo, double scale, long rtd, int up_max)
{
    memset(d, 0, sizeof *d);
    d->rx = rx;
    d->up_pll_a = d->up_pll_b = -1;
    d->up_tkp = d->up_tki = -1;
    d->up_leak = -1;
    d->up_guard = -1;
    d->uinfo = uinfo;
    d->scale = scale;
    d->rtd = rtd > 0 ? rtd : 0;
    d->up_max = up_max >= 2 && up_max <= 14 ? up_max : 12;
    d->fpos = 6;
    d->ch_pos = 10;
    d->trn2d_len = P4D_TRN2D_LEN;
    rx->ext_parse = cp_hook;
    rx->ext_ctx = d;
    d->mp.drn = d->up_max;
    d->mp.rates = (1 << (d->up_max - 1)) - 1;     /* 4800 .. up_max * 2400 */
    for (int i = 0; i < 6; i++) d->pat_u[i] = uinfo;
}

static void enter(p4d *d, int st) { d->state = st; d->t_state = d->n; d->k = 0; }

/* Table 14: bits 103:106 = interval 0 ... 124:127 = interval 5. g_cidx_rev reverses that (experiment:
 * with the Dreamcast, rates whose CP mixes constellations across intervals showed garbage). */
static int g_cidx_rev;
static void masks_of(const cp_t *c, const uint8_t *m[6])
{
    for (int i = 0; i < 6; i++) m[i] = c->mask[c->cidx[g_cidx_rev ? 5 - i : i]];
}

/* the encoder for a CP / CPt: masks per interval, K = D - S */
static int enc_from_cp(pcm_enc *e, const cp_t *c)
{
    const uint8_t *m[6];
    masks_of(c, m);
    int D = cp_bits_per_frame(c), K = D - (6 - c->sr);
    return pcm_enc_init(e, K, c->sr, c->ld, m, c->a1, c->a2, c->b1, c->b2);
}

/* 8.6: during rate renegotiation TRN2d / MP / Ed use the CPt constellations and K, with the spectral
 * shaping parameters of the preceding data mode */
static int enc_reneg(pcm_enc *e, const cp_t *cpt, const cp_t *cp)
{
    const uint8_t *m[6];
    masks_of(cpt, m);
    int K = cp_bits_per_frame(cpt) - (6 - cpt->sr);
    return pcm_enc_init(e, K, cp->sr, cp->ld, m, cp->a1, cp->a2, cp->b1, cp->b2);
}

static int next_bit(p4d *d)
{
    switch (d->src_kind) {
    case SRC_MP: {
        int b = d->mp_bits[d->mp_pos++];
        if (d->mp_pos == d->mp_len) {               /* one MP sequence complete */
            d->mp_pos = 0;
            int got_cp = d->cp_ok > d->cp_base;
            if (d->mp.ack) d->mpp_sent++; else d->mp_sent++;
            if (!d->mp.ack && got_cp) {             /* 9.4.1.3: after CP, MP' */
                d->mp.ack = 1;
                mp_clamp(d);
                d->mp_len = mp_pack(&d->mp, d->mp_bits, pcm_enc_D(&d->enc));
            } else if (!d->mp.ack) {
                /* still waiting for CP: repeat the same MP. Every repetition must offer the same rate:
                 * re-measuring here (as until 2026-12-05) let the offer flip 28 800 <-> 26 400 when the SNR
                 * sat on a rate boundary, the Lenovo kept another repetition's offer than the one we
                 * decoded with, and the upstream was undecodable for the whole call (SNR 25 dB, points on
                 * no grid, V.42 never came up). The SNR is measured once, when the first MP is built; the
                 * 4-point carrier loop (phase3.c) has the receiver converged by then. */
                mp_clamp(d);
                d->mp_len = mp_pack(&d->mp, d->mp_bits, pcm_enc_D(&d->enc));
            } else if (d->mp.ack && d->mpp_sent >= 1) {
                if (got_cp && d->cp.silence && !d->cp_clear) {
                    if (d->cps_ack) {                /* 9.6.1.2.5: CPs' -> Ed, then silence */
                        d->src_kind = SRC_ZEROS; d->frames_left = 2; d->after_ed = P4D_SIL;
                    }
                } else if (d->cpp_at || d->e_at) {   /* 9.4.1.4: then one Ed (2 frames) */
                    d->src_kind = SRC_ZEROS; d->frames_left = 2; d->after_ed = P4D_B1D;
                }
            }
        }
        return b;
    }
    case SRC_ZEROS: return 0;
    default:
        if (d->gen_tag != P4D_DATA) return 1;
        if (d->ec) return v42_tx_bit(&d->lapm);
        /* data mode: async characters (V.14 style), ones when idle */
        if (d->ch_pos >= 10) {
            if (d->txq_tail == d->txq_head) return 1;
            d->ch_bits = (d->txq[d->txq_tail++ % P4D_TXQ] << 1) | (1 << 9);   /* start 0, data, stop 1 */
            d->ch_pos = 0;
            d->bytes_sent++;
        }
        return (d->ch_bits >> d->ch_pos++) & 1;
    }
}

void p4d_enable_v42(p4d *d, int comp) { d->ec = 1; d->up_fed = 0; v42_init(&d->lapm, 0); v42_set_comp(&d->lapm, comp, 0, 0); }

long p4d_queued(const p4d *d) { return d->ec ? v42_queued(&d->lapm) : d->txq_head - d->txq_tail; }

int p4d_write(p4d *d, const uint8_t *buf, int n)
{
    if (d->ec) return v42_write(&d->lapm, buf, n);
    int k = 0;
    while (k < n && d->txq_head - d->txq_tail < P4D_TXQ) d->txq[d->txq_head++ % P4D_TXQ] = buf[k++];
    return k;
}

static void q_push(p4d *d, const int *u, const int *s, int tag)
{
    if (d->nq >= P4D_OUTQ) return;
    memcpy(d->qu[d->nq], u, sizeof d->qu[0]);
    memcpy(d->qs[d->nq], s, sizeof d->qs[0]);
    d->qtag[d->nq++] = tag;
}

static void start_b1d(p4d *d)
{
    g_cidx_rev = d->cidx_rev;
    if (!enc_from_cp(&d->enc, &d->cp)) { d->err = 3; d->state = P4D_FAILED; return; }
    v34_scr_init(&d->scr, 0);               /* 8.6.1: scrambler, differential, shaper from zero */
    d->src_kind = SRC_ONES;
    d->frames_left = 48;
    d->gen_tag = P4D_B1D;
}

/* generate one data frame into the encoder, move finished frames to the output queue */
static void gen_frame(p4d *d)
{
    uint8_t bits[64];
    int D = pcm_enc_D(&d->enc);
    int tag = d->src_kind == SRC_MP ? P4D_MP : d->src_kind == SRC_ZEROS ? P4D_ED : d->gen_tag;
    int counted = d->frames_left > 0;       /* (next_bit may schedule Ed for the frames after this) */
    for (int i = 0; i < D; i++) bits[i] = (uint8_t)v34_scramble(&d->scr, next_bit(d));
    pcm_enc_push(&d->enc, bits);
    d->etag[d->netag++] = tag;
    int u[6], sg[6], flush = 0;
    if (counted && --d->frames_left == 0) {
        if (tag == P4D_TRN2D) {
            d->src_kind = SRC_MP;
            mp_measure(d);
            mp_clamp(d);
            d->mp_len = mp_pack(&d->mp, d->mp_bits, D);
            d->mp_pos = 0;
        } else if (tag == P4D_ED) {
            flush = 1;                          /* Ed must leave the shaper before B1d resets it */
        } else if (tag == P4D_B1D) {
            d->gen_tag = P4D_DATA;              /* data mode: scrambled ones until there is data */
        }
    }
    while (pcm_enc_pop(&d->enc, u, sg, flush)) {
        q_push(d, u, sg, d->etag[0]);
        memmove(d->etag, d->etag + 1, sizeof d->etag[0] * --d->netag);
    }
    if (flush) {
        if (d->after_ed == P4D_SIL) { d->src_kind = SRC_NONE; d->ed_done = 1; }
        else start_b1d(d);
    }
}

/* start the encoder: train = initial TRN2d (CPt parameters); otherwise renegotiation parameters with
 * TRN2d of trn_len symbols (0 = straight to MP with the given ack) */
static void enc_start(p4d *d, int reneg, int trn_len, int ack)
{
    g_cidx_rev = d->cidx_rev;
    int ok = reneg ? enc_reneg(&d->enc, &d->cpt, &d->cp) : enc_from_cp(&d->enc, &d->cpt);
    if (!ok) { d->err = reneg ? 3 : 1; enter(d, P4D_FAILED); return; }
    v34_scr_init(&d->scr, 0);               /* 8.6.5: scrambler, differential, shaper memory from zero */
    d->nq = d->netag = 0;
    d->fpos = 6;
    d->after_ed = P4D_B1D; d->ed_done = 0;
    d->mp.ack = ack;
    if (trn_len > 0) {
        d->src_kind = SRC_ONES; d->gen_tag = P4D_TRN2D; d->frames_left = trn_len / 6;
        enter(d, P4D_TRN2D);
    } else {
        d->src_kind = SRC_MP; d->frames_left = 0;
        if (!ack) mp_measure(d);
        mp_clamp(d);
        d->mp_len = mp_pack(&d->mp, d->mp_bits, pcm_enc_D(&d->enc));
        d->mp_pos = 0;
        enter(d, P4D_MP);
        d->mp_at = d->n;
    }
}

/* fixed 6-symbol patterns: R = + + + - - - (bar inverted), SIL = Ucode 0 */
static int pattern_state(int st) { return st == P4D_RI || st == P4D_RIBAR || st == P4D_RD || st == P4D_RDBAR || st == P4D_RT || st == P4D_RTBAR || st == P4D_SIL; }

static void begin_reneg(p4d *d)
{
    /* 9.6.1.2.2: Rd 384T + Rd-bar 24T with the largest PCM code of each data-mode interval */
    for (int i = 0; i < 6; i++) d->pat_u[i] = d->rd_ucode > 0 ? d->rd_ucode : d->enc.C[i][0];
    d->renegs++;
    d->reneg_pending = 0;
    d->cp_base = d->cp_ok;
    d->cpp_at = d->e_at = 0;
    d->rdbar_at = 0;                     /* the renegotiation timeout restarts at this Rd-bar */
    d->cps_ack = d->cp_clear = 0;
    d->mp_sent = d->mpp_sent = 0;
    enter(d, P4D_RD);
}

int p4d_up_rate(const p4d *d)
{
    int both = d->cp.rates & d->mp.rates, cap = up_rate_cap(d);
    for (int k = 12; k >= 0; k--)
        if ((both >> k & 1) && (k + 2) <= d->mp.drn && (k + 2) <= cap) return 2400 * (k + 2);
    return 0;
}

static int up_hook(void *ctx, long m, cplx y, cplx *ref)
{
    p4d *d = ctx;
    if (!d->up_on || m < d->up_m0) return 0;
    int r = v34rx_sym(&d->up, y, ref);
    if (d->ec) {                                   /* descrambled upstream bits -> V.42 */
        if (d->up.nout < d->up_fed) d->up_fed = 0; /* receiver restarted (renegotiation) */
        if (d->up.nout - d->up_fed > V34RX_OUT) d->up_fed = d->up.nout - V34RX_OUT;
        if (d->up_mute) d->up_fed = d->up.nout;
        for (; d->up_fed < d->up.nout; d->up_fed++) v42_rx_bit(&d->lapm, d->up.out[d->up_fed & (V34RX_OUT - 1)]);
    }
    return r;
}

static void up_start(p4d *d)
{
    p3rx *r = d->rx;
    int sidx = -1;
    for (int i = 0; i < 6; i++) if (fabs(v34_sym_rate[i] - r->S) < 1.0) sidx = i;
    d->up_rate = p4d_up_rate(d);
    d->up_on = sidx >= 0 && d->up_rate > 0 && v34rx_init(&d->up, d->up_rate, sidx);
    v34rx_set_trellis(&d->up, 16 << d->mp.trellis);
    d->up_m0 = r->ones20_m + 1;                /* B1 starts with the symbol after E */
    d->up_read = 0;
    d->up_starts++;
    r->data_hook = up_hook;
    r->data_ctx = d;
    r->data_mu = d->up_mu > 0 ? d->up_mu : 0.3;
    r->data_leak = d->up_leak >= 0 ? d->up_leak : 3e-5;
    r->bg_on = d->up_guard >= 0 ? d->up_guard : 1;     /* on by default since 2026-12-12 */
    p3rx_bg_reset(r);
    if (!(r->qpll_a > 0)) r->d_ph = r->d_fr = 0;     /* with the 4-point loop on, keep tracking */
    r->pll_a = d->up_pll_a >= 0 ? d->up_pll_a : 0.02;
    r->pll_b = d->up_pll_b >= 0 ? d->up_pll_b : 0.0002;
    r->t_kp = d->up_tkp >= 0 ? d->up_tkp : 0.003;    /* 0.01 oscillated on rec 10 (off-centre, two-peak response) */
    r->t_ki = d->up_tki >= 0 ? d->up_tki : 2.25e-6;  /* kp^2 / 4: critically damped */
    r->t_fr = r->t_adj = 0;
}

int p4d_read(p4d *d, uint8_t *buf, int max)
{
    if (d->ec) return v42_read(&d->lapm, buf, max);
    if (!d->up_on) return 0;
    long avail = d->up.nch - d->up_read;
    if (avail > V34RX_CH) { d->up_read = d->up.nch - V34RX_CH; avail = V34RX_CH; }   /* overrun */
    int n = avail < max ? (int)avail : max;
    for (int i = 0; i < n; i++) buf[i] = d->up.ch[(d->up_read + i) & (V34RX_CH - 1)];
    d->up_read += n;
    return n;
}

void p4d_run(p4d *d, const double *rx, double *tx, int n)
{
    static const int r_pat[6] = { 1, 1, 1, 0, 0, 0 };
    if (d->ec && d->state == P4D_DATA) v42_set_time(&d->lapm, (d->n + d->v42_n0) / 8000.0);
    for (int i = 0; i < n; i++, d->n++, d->k++) {
        p3rx_push(d->rx, rx[i]);
        if (d->cpp_at && !d->e_at && d->rx->ones_run >= 20) {
            d->e_at = d->n;
            d->rx->hold = 1;      /* B1 / data follow in V.34 data-mode modulation: the 4-point slicer stops */
            up_start(d);          /* ... and the V.34 data receiver takes over the equaliser */
        }
        if (d->state == P4D_DATA && d->rx->n_rev > d->rev_base) {
            /* 9.6.1.2.1-2: the analogue modem's S -> S-bar: rate renegotiation */
            d->rev_base = d->rx->n_rev;
            d->rephase_deg = p3rx_rephase(d->rx);
            d->reneg_pending = 1;
        } else if (d->renegs && d->state != P4D_DATA && d->state != P4D_FAILED && !d->e_at &&
                   d->rx->n_rev > d->rev_base) {
            /* our own renegotiation (9.6.1.1): the analogue modem answers S -> S-bar, then SCR and CP in
             * the 4-point constellation, so re-acquire the phase and let the 4-point slicer decode again */
            d->rev_base = d->rx->n_rev;
            d->rephase_deg = p3rx_rephase(d->rx);
        }
        if (d->reneg_request) {
            d->reneg_request = 0;
            if (d->state == P4D_DATA) { d->rev_base = d->rx->n_rev; d->reneg_pending = 1; }
        }
        /* fixed-pattern state transitions (all lengths are whole data frames) */
        if (d->k % 6 == 0) {
            switch (d->state) {
            case P4D_RI:      /* 9.4.1.1-2: Ri (>= 192T) until a CPt is received, then Ri-bar 24T */
                if (d->k >= P4D_RI_MIN && d->cpt_ok) enter(d, P4D_RIBAR);
                break;
            case P4D_RIBAR: if (d->k == 24) enc_start(d, 0, d->trn2d_len, 0); break;
            case P4D_RD:    if (d->k == 384) enter(d, P4D_RDBAR); break;
            case P4D_RDBAR:
                if (d->k == 24) { d->rdbar_at = d->n; enc_start(d, 1, d->rtrn2d_len > 0 ? d->rtrn2d_len : P4D_RTRN2D_LEN, 0); }
                break;
            case P4D_SIL:     /* 9.6.1.2.6: CP with bit 30 clear -> Rt 384T + Rt-bar 24T, then MP */
                if (d->cp_clear) {
                    g_cidx_rev = d->cidx_rev;
                    const uint8_t *m[6];
                    masks_of(&d->cpt, m);
                    for (int j = 0; j < 6; j++) { int u = 127; while (u > 0 && !m[j][u]) u--; d->pat_u[j] = d->rd_ucode > 0 ? d->rd_ucode : u; }
                    enter(d, P4D_RT);
                }
                break;
            case P4D_RT:    if (d->k == 384) enter(d, P4D_RTBAR); break;
            case P4D_RTBAR: if (d->k == 24) enc_start(d, 1, 0, 1); break;
            default: break;
            }
        }
        int u = -1, sg = 0;
        if (d->state == P4D_FAILED) {
            /* silent */
        } else if (pattern_state(d->state)) {
            int j = (int)(d->k % 6);
            u = d->state == P4D_SIL ? 0 : d->pat_u[j];
            sg = d->state == P4D_SIL ? 1 : (d->state == P4D_RIBAR || d->state == P4D_RDBAR || d->state == P4D_RTBAR) ? !r_pat[j] : r_pat[j];
        } else {
            if (d->fpos == 6) {
                if (d->state == P4D_DATA && d->reneg_pending) {
                    begin_reneg(d);
                    u = d->pat_u[0]; sg = r_pat[0];
                    goto out;
                }
                if (d->nq == 0 && d->ed_done) {   /* Ed sent before silence (CPs) */
                    enter(d, P4D_SIL);
                    u = 0; sg = 1;
                    goto out;
                }
                while (d->nq == 0 && d->state != P4D_FAILED && !d->ed_done) gen_frame(d);
                if (d->state == P4D_FAILED) goto out;
                if (d->nq == 0) { enter(d, P4D_SIL); u = 0; sg = 1; goto out; }
                memcpy(d->frame, d->qu[0], sizeof d->frame);
                memcpy(d->fsign, d->qs[0], sizeof d->fsign);
                int tag = d->qtag[0];
                d->nq--;
                memmove(d->qu, d->qu + 1, sizeof d->qu[0] * d->nq);
                memmove(d->qs, d->qs + 1, sizeof d->qs[0] * d->nq);
                memmove(d->qtag, d->qtag + 1, sizeof d->qtag[0] * d->nq);
                d->fpos = 0;
                if (tag != d->state) {               /* the state follows what is on the line */
                    enter(d, tag);
                    if (tag == P4D_MP) d->mp_at = d->n;
                    else if (tag == P4D_ED) d->ed_at = d->n;
                    else if (tag == P4D_B1D) d->b1d_at = d->n;
                    else if (tag == P4D_DATA) { d->data_at = d->n; d->rev_base = d->rx->n_rev; d->up_snr_floor = 0; }
                }
            }
            u = d->frame[d->fpos]; sg = d->fsign[d->fpos];
            d->fpos++;
        }
    out:
        if (d->state != P4D_FAILED) {
            if (!d->renegs && d->state < P4D_DATA && d->n > P4D_TIMEOUT + 5 * d->rtd) { d->err = 2; enter(d, P4D_FAILED); u = -1; }
            if (d->renegs && d->rdbar_at && !d->e_at && d->state != P4D_DATA &&
                d->n - d->rdbar_at > P4D_RENEG_TIMEOUT + 2 * d->rtd) { d->err = 5; enter(d, P4D_FAILED); u = -1; }
        }
        double y = 0.0;
        if (u >= 0) {
            y = ucode_linear(u) * d->scale;
            if (!sg) y = -y;
        }
        d->ucode_out = u; d->sign_out = sg;
        tx[i] = y;
    }
}
