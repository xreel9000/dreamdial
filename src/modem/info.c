/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/info.h"
#include <math.h>
#include <string.h>

/* ---- bit helpers (bit 0 is transmitted first) ---- */
static void put(uint8_t *b, int start, int len, int v)
{
    for (int i = 0; i < len; i++) b[start + i] = (uint8_t)((v >> i) & 1);
}
static int get(const uint8_t *b, int start, int len)
{
    int v = 0;
    for (int i = 0; i < len; i++) v |= b[start + i] << i;
    return v;
}
static int sext(int v, int bits) { return (v & (1 << (bits - 1))) ? v - (1 << bits) : v; }

/* Reflected CRC per Figure 14: register shifts toward bit 0, feedback = bit0 ^ input,
 * taps into bits 15, 10, 3 (polynomial x16+x12+x5+1). Preset all ones. The 16 CRC bits are
 * sent register-bit-0 first. No final complement is applied (the text specifies none). */
uint16_t info_crc(const uint8_t *bits, int first, int last)
{
    uint16_t crc = 0xFFFF;
    for (int i = first; i <= last; i++) {
        int fb = (crc & 1) ^ bits[i];
        crc >>= 1;
        if (fb) crc ^= 0x8408;
    }
    return crc;
}

static void frame_begin(uint8_t *b)
{
    static const uint8_t sync[8] = {0, 1, 1, 1, 0, 0, 1, 0};
    put(b, 0, 4, 0xF);
    for (int i = 0; i < 8; i++) b[4 + i] = sync[i];
}
static int frame_end(uint8_t *b, int crc_at)
{
    put(b, crc_at, 16, info_crc(b, 12, crc_at - 1));
    put(b, crc_at + 16, 4, 0xF);
    return crc_at + 20;
}

int info0_pack(const info0_t *v, uint8_t *b)
{
    frame_begin(b);
    b[12] = v->sr2743; b[13] = v->sr2800; b[14] = v->sr3429;
    b[15] = v->lo3000; b[16] = v->hi3000; b[17] = v->lo3200; b[18] = v->hi3200;
    b[19] = v->allow3429; b[20] = v->pwr_reduce_ok;
    put(b, 21, 3, v->max_sr_diff);
    b[24] = v->cme; b[25] = v->c1664;
    put(b, 26, 2, v->clock_src);
    b[28] = v->ack;
    return frame_end(b, 29);
}

void info0_unpack(info0_t *v, const uint8_t *b)
{
    v->sr2743 = b[12]; v->sr2800 = b[13]; v->sr3429 = b[14];
    v->lo3000 = b[15]; v->hi3000 = b[16]; v->lo3200 = b[17]; v->hi3200 = b[18];
    v->allow3429 = b[19]; v->pwr_reduce_ok = b[20];
    v->max_sr_diff = get(b, 21, 3);
    v->cme = b[24]; v->c1664 = b[25];
    v->clock_src = get(b, 26, 2);
    v->ack = b[28];
}

/* V.90 Table 7 */
int info0d_pack(const info0d_t *v, uint8_t *b)
{
    info0_t base = v->base;
    base.clock_src = 0; /* bits 26-27 reserved in INFO0d */
    info0_pack(&base, b); /* writes 12-28; CRC/fill rewritten below */
    put(b, 29, 4, v->tx_pwr);
    put(b, 33, 5, v->max_pwr);
    b[38] = v->pwr_at_codec;
    b[39] = v->alaw;
    b[40] = v->up3429;
    b[41] = 0;
    return frame_end(b, 42);
}

void info0d_unpack(info0d_t *v, const uint8_t *b)
{
    info0_unpack(&v->base, b);
    v->tx_pwr = get(b, 29, 4);
    v->max_pwr = get(b, 33, 5);
    v->pwr_at_codec = b[38];
    v->alaw = b[39];
    v->up3429 = b[40];
}

static void rate_put(uint8_t *b, int at, const info_rate_t *r)
{
    b[at] = r->hi_carrier;
    put(b, at + 1, 4, r->preemph);
    put(b, at + 5, 4, r->max_rate);
}
static void rate_get(info_rate_t *r, const uint8_t *b, int at)
{
    r->hi_carrier = b[at];
    r->preemph = get(b, at + 1, 4);
    r->max_rate = get(b, at + 5, 4);
}

int info1c_pack(const info1c_t *v, uint8_t *b)
{
    frame_begin(b);
    put(b, 12, 3, v->min_pwr_red);
    put(b, 15, 3, v->add_pwr_red);
    put(b, 18, 7, v->md_len);
    rate_put(b, 25, &v->r[0]);
    for (int i = 1; i < 6; i++) rate_put(b, 34 + 9 * (i - 1), &v->r[i]);
    put(b, 79, 10, v->freq_offset & 0x3FF);
    return frame_end(b, 89);
}

void info1c_unpack(info1c_t *v, const uint8_t *b)
{
    v->min_pwr_red = get(b, 12, 3);
    v->add_pwr_red = get(b, 15, 3);
    v->md_len = get(b, 18, 7);
    rate_get(&v->r[0], b, 25);
    for (int i = 1; i < 6; i++) rate_get(&v->r[i], b, 34 + 9 * (i - 1));
    v->freq_offset = sext(get(b, 79, 10), 10);
}

int info1a_pack(const info1a_t *v, uint8_t *b)
{
    frame_begin(b);
    put(b, 12, 3, v->min_pwr_red);
    put(b, 15, 3, v->add_pwr_red);
    put(b, 18, 7, v->md_len);
    rate_put(b, 25, &v->r);
    put(b, 34, 3, v->sr_a2c);
    put(b, 37, 3, v->sr_c2a);
    put(b, 40, 10, v->freq_offset & 0x3FF);
    return frame_end(b, 50);
}

int info1av_pack(const info1av_t *v, uint8_t *b)
{
    frame_begin(b);
    put(b, 12, 6, 0);
    put(b, 18, 7, v->md_len);
    put(b, 25, 7, v->uinfo);
    put(b, 32, 2, 0);
    put(b, 34, 3, v->sr_a2c);
    put(b, 37, 3, INFO1A_V90_CODE);
    put(b, 40, 10, v->freq_offset & 0x3FF);
    return frame_end(b, 50);
}

void info1av_unpack(info1av_t *v, const uint8_t *b)
{
    v->md_len = get(b, 18, 7);
    v->uinfo = get(b, 25, 7);
    v->sr_a2c = get(b, 34, 3);
    v->freq_offset = sext(get(b, 40, 10), 10);
}

int info1a_mode(const uint8_t *b) { return get(b, 37, 3); }

void info1a_unpack(info1a_t *v, const uint8_t *b)
{
    v->min_pwr_red = get(b, 12, 3);
    v->add_pwr_red = get(b, 15, 3);
    v->md_len = get(b, 18, 7);
    rate_get(&v->r, b, 25);
    v->sr_a2c = get(b, 34, 3);
    v->sr_c2a = get(b, 37, 3);
    v->freq_offset = sext(get(b, 40, 10), 10);
}

/* receiver check: leading fill + sync + CRC; the trailing fill bits are not required (the Lenovo /
 * Conexant modem stops sending after two of them, recordings/11) */
static int info_check_rx(const uint8_t *b, int n)
{
    static const uint8_t sync[8] = {0, 1, 1, 1, 0, 0, 1, 0};
    for (int i = 0; i < 4; i++) if (b[i] != 1) return 0;
    for (int i = 0; i < 8; i++) if (b[4 + i] != sync[i]) return 0;
    int crc_at = n - 20;
    return info_crc(b, 12, crc_at - 1) == (uint16_t)get(b, crc_at, 16);
}

int info_check(const uint8_t *b, int n)
{
    static const uint8_t sync[8] = {0, 1, 1, 1, 0, 0, 1, 0};
    if (n != INFO0_BITS && n != INFO0D_BITS && n != INFO1A_BITS && n != INFO1C_BITS)
        return 0;
    for (int i = 0; i < 4; i++)
        if (b[i] != 1 || b[n - 4 + i] != 1) return 0;
    for (int i = 0; i < 8; i++)
        if (b[4 + i] != sync[i]) return 0;
    int crc_at = n - 20;
    return info_crc(b, 12, crc_at - 1) == (uint16_t)get(b, crc_at, 16);
}

/* ======================= DPSK modulator ======================= */
#define NS (2 * INFO_SPAN + 3)

void info_tx_init(info_tx *t, double fc, double amp, double guard_amp, info_bit_src src, void *ctx)
{
    memset(t, 0, sizeof *t);
    t->fc = fc; t->amp = amp; t->guard_amp = guard_amp;
    t->T = SV_FS / INFO_BAUD;
    t->src = src; t->ctx = ctx;
    t->cur_re = 1.0; t->cur_im = 0.0; /* reference point at an arbitrary phase */
    t->k_next = 0;
    t->end_n = -1;
    dsp_nco_init(&t->car, fc, SV_FS);
    dsp_nco_init(&t->guard, 1800.0, SV_FS);
    /* normalise so a constant symbol train gives envelope 1 */
    double s = 0.0;
    for (int k = -INFO_SPAN - 1; k <= INFO_SPAN + 1; k++)
        s += dsp_rrc((0.5 - k), INFO_BETA);
    t->norm = s;
}

static void gen_symbol(info_tx *t)
{
    long k = t->k_next++;
    double re, im;
    if (t->finished) {
        re = im = 0.0;
    } else if (k == 0) {
        re = t->cur_re; im = t->cur_im; /* reference point */
    } else {
        int bit = t->src(t->ctx);
        if (bit < 0) {
            t->finished = 1;
            t->end_n = (long)((double)k * t->T) + (long)(INFO_SPAN * t->T) + 2;
            re = im = 0.0;
        } else {
            if (bit) { t->cur_re = -t->cur_re; t->cur_im = -t->cur_im; }
            re = t->cur_re; im = t->cur_im;
        }
    }
    t->sre[k % NS] = re;
    t->sim[k % NS] = im;
}

double info_tx_sample(info_tx *t)
{
    /* symbol k is centred at (k + SPAN) * T so the first pulse starts at n = 0 */
    while (((double)t->k_next + INFO_SPAN) * t->T <= (double)t->n + INFO_SPAN * t->T + t->T)
        gen_symbol(t);
    double bre = 0.0, bim = 0.0;
    long k0 = (long)floor(((double)t->n - INFO_SPAN * t->T) / t->T) - INFO_SPAN;
    long k1 = k0 + 2 * INFO_SPAN + 2;
    for (long k = k0; k <= k1; k++) {
        if ((k < 0 && !t->pre) || k >= t->k_next) continue;
        double x = ((double)t->n - ((double)k + INFO_SPAN) * t->T) / t->T;
        if (fabs(x) > INFO_SPAN) continue;
        double g = dsp_rrc(x, INFO_BETA);
        if (k < 0) { bre += g; continue; }         /* the tone before: reference point 1 + 0j */
        bre += t->sre[k % NS] * g;
        bim += t->sim[k % NS] * g;
    }
    t->n++;
    /* passband: Re(b * e^{j w n}) using the NCO for the carrier */
    double ph = SV_TWO_PI * t->car.phase;
    double c = cos(ph), s = sin(ph);
    t->car.phase += t->car.inc; t->car.phase -= floor(t->car.phase);
    double y = t->amp * (bre * c - bim * s) / t->norm;
    if (t->guard_amp > 0.0) y += t->guard_amp * dsp_nco_sin(&t->guard);
    return y;
}

int info_tx_done(const info_tx *t) { return t->finished && t->n > t->end_n; }

void info_tx_follow_tone(info_tx *t, double tone_phase, double sign, double guard_phase)
{
    /* tone: sign * sin(2 pi phase); here: Re(b e^{j 2 pi phase}) = cos with b = 1 (the reference point)
     * -> one quarter cycle back, half a cycle more for a reversed tone */
    double ph = tone_phase - 0.25 + (sign < 0 ? 0.5 : 0.0);
    t->car.phase = ph - floor(ph);
    t->guard.phase = guard_phase;
    t->pre = 1;
}

/* ======================= DPSK demodulator ======================= */
void info_rx_init(info_rx *r, double fc, double min_amp)
{
    memset(r, 0, sizeof *r);
    r->fc = fc;
    r->min_amp = min_amp;
    double T = SV_FS / INFO_BAUD;
    int H = INFO_MFLEN / 2;
    for (int m = 0; m < INFO_MFLEN; m++)
        r->tap[m] = dsp_rrc((double)(m - H) / T, INFO_BETA);
    for (int c = 0; c < INFO_NCAND; c++)
        r->next_t[c] = T * (double)c / INFO_NCAND;
    r->last_at = -100000;
}

void info_rx_push(info_rx *r, double x)
{
    const double T = SV_FS / INFO_BAUD;
    double ph = SV_TWO_PI * r->ph;
    r->ph += r->fc / SV_FS; r->ph -= floor(r->ph);
    r->mre[r->mpos] = x * cos(ph);
    r->mim[r->mpos] = -x * sin(ph);
    r->mpos = (r->mpos + 1) % INFO_MFLEN;

    /* matched filter output (delayed by half the filter length) */
    int need = 0;
    for (int c = 0; c < INFO_NCAND; c++)
        if ((double)r->n >= r->next_t[c] - 0.5) { need = 1; break; }
    if (need) {
        double yr = 0.0, yi = 0.0;
        int p = r->mpos; /* oldest sample */
        for (int m = 0; m < INFO_MFLEN; m++) {
            yr += r->tap[m] * r->mre[p];
            yi += r->tap[m] * r->mim[p];
            if (++p == INFO_MFLEN) p = 0;
        }
        double mag = sqrt(yr * yr + yi * yi);
        /* tap sum for the unit-amplitude carrier: ~ norm/2 per quadrature */
        for (int c = 0; c < INFO_NCAND; c++) {
            if ((double)r->n < r->next_t[c] - 0.5) continue;
            r->next_t[c] += T;
            if (mag < r->min_amp * 3.0) { /* no signal: reset this candidate */
                r->have_prev[c] = 0;
                r->nbits[c] = 0;
                continue;
            }
            if (r->have_prev[c]) {
                int bit = (yr * r->pre[c] + yi * r->pim[c]) < 0.0;
                uint8_t *b = r->bits[c];
                int *nb = &r->nbits[c];
                if (*nb == INFO_MAX_BITS) {
                    memmove(b, b + 1, INFO_MAX_BITS - 1);
                    (*nb)--;
                }
                b[(*nb)++] = (uint8_t)bit;
                static const int lens[4] = {INFO0_BITS, INFO0D_BITS, INFO1A_BITS, INFO1C_BITS};
                for (int li = 0; li < 4; li++) {
                    int L = lens[li];
                    /* the frame ends 4 fill bits after the CRC; accept it as soon as the CRC is in */
                    /* (info_check_rx reads only bits 0 .. L-5, so L-4 received bits suffice) */
                    if (*nb >= L - 4 && info_check_rx(b + *nb - (L - 4), L) && r->n - r->last_at > (long)(2 * T)) {
                        memcpy(r->frame, b + *nb - (L - 4), (size_t)(L - 4));
                        memset(r->frame + L - 4, 1, 4);
                        r->frame_n = L;
                        r->frames++;
                        r->last_at = r->n;
                        r->frame_at = r->n;
                    }
                }
            }
            r->pre[c] = yr; r->pim[c] = yi;
            r->have_prev[c] = 1;
        }
    }
    r->n++;
}
