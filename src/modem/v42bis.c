/* SPDX-License-Identifier: MPL-2.0 */
/* V.42bis, see v42bis.h. Clause numbers refer to ITU-T V.42 bis (01/90). */
#include "modem/v42bis.h"
#include <string.h>

#define N6 3                      /* control codewords */
#define N5 (256 + N6)             /* first string entry */
#define ETM 0                     /* compressed-mode control codewords */
#define FLUSH 1
#define STEPUP 2
#define ECM 0                     /* transparent-mode command codes */
#define EID 1
#define RESET 2
#define NONE V42BIS_NONE
#define WINDOW 256

/* ------------------------------------------------------------------ dictionary (6) */
static void dict_init(v42bis_dict *d, int n2, int n7)
{
    if (n2 < 512) n2 = 512;
    if (n2 > V42BIS_MAX_N2) n2 = V42BIS_MAX_N2;
    if (n7 < 6) n7 = 6;
    if (n7 > 250) n7 = 250;
    memset(d, 0, sizeof *d);
    d->n2 = n2; d->n7 = n7;
    for (int c = 0; c < 256; c++) {
        int r = N6 + c;
        d->used[r] = 1; d->depth[r] = 1; d->ch[r] = (uint8_t)c;
        d->parent[r] = NONE; d->first[r] = NONE; d->next[r] = NONE;
    }
    d->c1 = N5;
    d->latest = d->cur = d->pend = NONE;
}

static int find(const v42bis_dict *d, int parent, int c)
{
    for (int k = d->first[parent]; k != NONE; k = d->next[k])
        if (d->ch[k] == c) return k;
    return NONE;
}

static void detach(v42bis_dict *d, int k)
{
    int p = d->parent[k];
    if (d->first[p] == k) d->first[p] = d->next[k];
    else
        for (int j = d->first[p]; j != NONE; j = d->next[j])
            if (d->next[j] == k) { d->next[j] = d->next[k]; break; }
    d->used[k] = 0;
}

/* 6.4 + 6.5: new string prefix + c at C1, then move C1 to the next free entry, freeing a leaf */
static void add(v42bis_dict *d, int prefix, int c)
{
    d->latest = NONE;
    if (d->depth[prefix] >= d->n7 || find(d, prefix, c) != NONE) return;
    int k = d->c1;
    d->used[k] = 1; d->ch[k] = (uint8_t)c; d->depth[k] = (uint8_t)(d->depth[prefix] + 1);
    d->parent[k] = (uint16_t)prefix; d->first[k] = NONE;
    d->next[k] = d->first[prefix]; d->first[prefix] = (uint16_t)k;
    d->latest = k;
    for (;;) {
        if (++d->c1 > d->n2 - 1) d->c1 = N5;
        if (!d->used[d->c1]) break;
        if (d->first[d->c1] == NONE) { detach(d, d->c1); break; }
    }
}

/* one character through the string matching procedure (6.3); returns the terminated string's
 * codeword, or NONE while the string is still growing */
static int match(v42bis_dict *d, int c)
{
    if (d->cur == NONE) {
        if (d->pend != NONE) { add(d, d->pend, c); d->pend = NONE; }
        d->cur = N6 + c;
        return NONE;
    }
    int k = find(d, d->cur, c);
    if (k != NONE && k != d->latest) { d->cur = k; return NONE; }
    int out = d->cur;
    add(d, out, c);
    d->cur = N6 + c;
    return out;
}

/* terminate the current string early (flush, mode change); the next character finishes the update */
static int terminate(v42bis_dict *d)
{
    int out = d->cur;
    if (out != NONE) { d->pend = out; d->cur = NONE; }
    return out;
}

static int log2up(int n) { int b = 0; while ((1 << b) < n) b++; return b; }

/* ------------------------------------------------------------------ encoder (7) */
void v42bis_enc_init(v42bis_enc *e, int n2, int n7)
{
    memset(e, 0, sizeof *e);
    dict_init(&e->d, n2, n7);
    e->n1 = log2up(e->d.n2);
    e->c2 = 9;                    /* N3 + 1 */
    e->c3 = 512;                  /* N4 * 2 */
}

static void put(v42bis_enc *e, int b) { if (e->nout < e->max) e->out[e->nout++] = (uint8_t)b; }

static void bits_out(v42bis_enc *e, int v, int n)
{
    e->bits |= (uint32_t)v << e->nbits;
    e->nbits += n;
    e->win_bits += n;
    while (e->nbits >= 8) { put(e, (int)(e->bits & 0xFF)); e->bits >>= 8; e->nbits -= 8; }
}

static void align(v42bis_enc *e)
{
    if (e->nbits > 0) { e->win_bits += 8 - e->nbits; put(e, (int)(e->bits & 0xFF)); }
    e->bits = 0; e->nbits = 0;
}

static void emit(v42bis_enc *e, int code)       /* 7.4 */
{
    while (code >= e->c3) { bits_out(e, STEPUP, e->c2); e->c2++; e->c3 <<= 1; }
    bits_out(e, code, e->c2);
}

static void switch_mode(v42bis_enc *e)
{
    int code = terminate(&e->d);
    if (!e->compressed) {                       /* 7.8.1 */
        put(e, e->esc); put(e, ECM);
        e->compressed = 1; e->ecm++;
    } else {                                    /* 7.8.2 */
        if (code != NONE) emit(e, code);
        bits_out(e, ETM, e->c2);
        align(e);
        e->compressed = 0; e->etm++;
    }
}

static void enc_char(v42bis_enc *e, int c)
{
    if (e->want_switch) { switch_mode(e); e->want_switch = 0; }
    if (!e->compressed) {
        put(e, c);
        if (c == e->esc) put(e, EID);
        e->win_bits += 8;
    }
    if (c == e->esc) e->esc = (e->esc + 51) & 0xFF;
    int code = match(&e->d, c);
    if (code != NONE) {
        if (e->compressed) emit(e, code);
        else e->win_est += e->c2;
    }
    if (++e->win_in >= WINDOW) {
        long raw = e->win_in * 8;
        if (e->force == 2) e->want_switch = !e->compressed;
        else if (e->force == 1) e->want_switch = e->compressed;
        else if (!e->compressed) e->want_switch = e->win_est + 16 < raw * 7 / 8;
        else e->want_switch = e->win_bits > raw;
        e->win_in = e->win_bits = e->win_est = 0;
    }
}

int v42bis_encode(v42bis_enc *e, const uint8_t *in, int n, uint8_t *out, int max)
{
    e->out = out; e->nout = 0; e->max = max;
    for (int i = 0; i < n; i++) enc_char(e, in[i]);
    e->user_bytes += n; e->coded_bytes += e->nout;
    return e->nout;
}

int v42bis_enc_pending(const v42bis_enc *e) { return e->compressed && (e->d.cur != NONE || e->nbits > 0); }

int v42bis_flush(v42bis_enc *e, uint8_t *out, int max)     /* 7.9 */
{
    e->out = out; e->nout = 0; e->max = max;
    if (e->compressed) {
        int code = terminate(&e->d);
        if (code != NONE) emit(e, code);
        if (e->nbits > 0) { bits_out(e, FLUSH, e->c2); align(e); }
        if (e->nout) e->flushes++;
    }
    e->coded_bytes += e->nout;
    return e->nout;
}

/* ------------------------------------------------------------------ decoder (8) */
void v42bis_dec_init(v42bis_dec *d, int n2, int n7)
{
    memset(d, 0, sizeof *d);
    dict_init(&d->d, n2, n7);
    d->n1 = log2up(d->d.n2);
    d->c2 = 9;
    d->prev = NONE;
}

typedef struct { uint8_t *out; int n, max; } sink;

static void data_char(v42bis_dec *d, sink *s, int c)
{
    if (s->n < s->max) s->out[s->n++] = (uint8_t)c;
    if (c == d->esc) d->esc = (d->esc + 51) & 0xFF;
}

static int codeword(v42bis_dec *d, sink *s, int code)
{
    switch (code) {
    case ETM:                                   /* -> transparent; the rest of this octet is padding */
        d->compressed = 0; d->bits = 0; d->nbits = 0;
        d->d.pend = d->prev; d->d.cur = NONE;
        return 0;
    case FLUSH:
        d->bits = 0; d->nbits = 0;
        return 0;
    case STEPUP:
        if (++d->c2 > d->n1) return -1;         /* 5.8 a */
        return 0;
    default:
        break;
    }
    if (code >= d->d.n2 || !d->d.used[code]) return -1;   /* 5.8 b, c */
    uint8_t str[256];
    int len = d->d.depth[code];
    if (len < 1) return -1;
    for (int k = code, i = len - 1; i >= 0; i--, k = d->d.parent[k]) str[i] = d->d.ch[k];
    if (d->prev != NONE) add(&d->d, d->prev, str[0]);
    d->prev = code;
    for (int i = 0; i < len; i++) data_char(d, s, str[i]);
    return 0;
}

int v42bis_decode(v42bis_dec *d, const uint8_t *in, int n, uint8_t *out, int max)
{
    sink s = { out, 0, max };
    if (d->error) return -1;
    for (int i = 0; i < n; i++) {
        int b = in[i];
        if (d->compressed) {
            d->bits |= (uint32_t)b << d->nbits;
            d->nbits += 8;
            while (d->compressed && d->nbits >= d->c2) {
                int code = (int)(d->bits & ((1u << d->c2) - 1));
                d->bits >>= d->c2; d->nbits -= d->c2;
                if (codeword(d, &s, code) < 0) { d->error = 1; return -1; }
            }
            continue;
        }
        if (d->esc_seen) {
            d->esc_seen = 0;
            if (b == ECM) {                     /* the transparent string ends here (7.8.1 a) */
                d->prev = d->d.cur != NONE ? d->d.cur : d->d.pend;
                d->d.cur = d->d.pend = NONE;
                d->compressed = 1; d->bits = 0; d->nbits = 0;
            } else if (b == EID) {
                match(&d->d, d->esc);
                data_char(d, &s, d->esc);
            } else if (b == RESET) {
                int n2 = d->d.n2, n7 = d->d.n7;
                long cb = d->coded_bytes, ub = d->user_bytes;
                v42bis_dec_init(d, n2, n7);
                d->coded_bytes = cb; d->user_bytes = ub;
            } else { d->error = 1; return -1; }  /* 5.8 d */
        } else if (b == d->esc) {
            d->esc_seen = 1;
        } else {
            match(&d->d, b);
            data_char(d, &s, b);
        }
    }
    d->coded_bytes += n; d->user_bytes += s.n;
    return s.n;
}
