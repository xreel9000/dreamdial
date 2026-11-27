#include "modem/phase3.h"
#include "modem/info.h"
#include <math.h>
#include <string.h>

#define PI 3.14159265358979323846

/* PP(i), V.34 10.1.3.6 */
static cplx pp_sym(int i)
{
    int k = i / 4, n = i % 4;
    double a = (k % 3 == 1) ? PI * (k * n + 4) / 6.0 : PI * k * n / 6.0;
    return cos(a) + I * sin(a);
}

/* ================= DIL descriptor ================= */
static void put(uint8_t *b, int *n, int v, int len)
{
    for (int i = 0; i < len; i++) b[(*n)++] = (uint8_t)((v >> i) & 1);
}

int dil_pack(const dil_t *d, uint8_t *bits)
{
    uint8_t pl[DIL_MAX_BITS];
    int np = 0;
    put(pl, &np, d->n, 8); put(pl, &np, 0, 8);
    put(pl, &np, d->lsp - 1, 7); put(pl, &np, 0, 1); put(pl, &np, d->ltp - 1, 7); put(pl, &np, 0, 1);
    for (int i = 0; i < d->lsp; i++) pl[np++] = d->sp[i] & 1;
    while (np % 16) pl[np++] = 0;
    for (int i = 0; i < d->ltp; i++) pl[np++] = d->tp[i] & 1;
    while (np % 16) pl[np++] = 0;
    for (int i = 0; i < 8; i++) { put(pl, &np, d->h[i], 7); put(pl, &np, 0, 1); }
    for (int i = 0; i < 8; i++) { put(pl, &np, d->ref[i], 7); put(pl, &np, 0, 1); }
    for (int i = 0; i < d->n; i++) { put(pl, &np, d->ucode[i], 7); put(pl, &np, 0, 1); }
    while (np % 16) pl[np++] = 0;
    put(pl, &np, info_crc(pl, 0, np - 1), 16);
    int n = 0;
    for (int i = 0; i < 17; i++) bits[n++] = 1;
    for (int g = 0; g < np / 16; g++) {
        bits[n++] = 0;
        memcpy(bits + n, pl + 16 * g, 16);
        n += 16;
    }
    bits[n++] = 0;                 /* fill */
    if (n & 1) bits[n++] = 0;      /* even length */
    return n;
}

static int get(const uint8_t *b, int at, int len)
{
    int v = 0;
    for (int i = 0; i < len; i++) v |= b[at + i] << i;
    return v;
}

int dil_parse(const uint8_t *bits, int avail, dil_t *d)
{
    if (avail < 17 + 2 * 17) return 0;
    for (int i = 0; i < 17; i++) if (!bits[i]) return -1;
    if (bits[17] || bits[34]) return -1;
    int n = get(bits, 18, 8), lsp = get(bits, 35, 7) + 1, ltp = get(bits, 43, 7) + 1;
    int groups = 2 + (lsp + 15) / 16 + (ltp + 15) / 16 + 4 + 4 + (n + 1) / 2 + 1;
    int len = 17 + 17 * groups + 1;
    if (len & 1) len++;
    if (avail < len) return 0;
    uint8_t pl[DIL_MAX_BITS];
    for (int g = 0; g < groups; g++) {
        if (bits[17 + 17 * g]) return -1;                       /* start bit */
        memcpy(pl + 16 * g, bits + 18 + 17 * g, 16);
    }
    int np = 16 * (groups - 1);
    if (info_crc(pl, 0, np - 1) != (uint16_t)get(pl, np, 16)) return -1;
    memset(d, 0, sizeof *d);
    d->n = n; d->lsp = lsp; d->ltp = ltp;
    int p = 32;
    for (int i = 0; i < lsp; i++) d->sp[i] = pl[p + i];
    p += 16 * ((lsp + 15) / 16);
    for (int i = 0; i < ltp; i++) d->tp[i] = pl[p + i];
    p += 16 * ((ltp + 15) / 16);
    for (int i = 0; i < 8; i++) d->h[i] = get(pl, p + 8 * i, 7);
    p += 64;
    for (int i = 0; i < 8; i++) d->ref[i] = get(pl, p + 8 * i, 7);
    p += 64;
    for (int i = 0; i < n; i++) d->ucode[i] = get(pl, p + 8 * i, 7);
    return len;
}

/* ================= digital-modem receiver ================= */
#define LONG_W 32
#define SHORT_W 8

void p3rx_init(p3rx *r, double S, double fc, double min_pow)
{
    memset(r, 0, sizeof *r);
    r->S = S; r->fc = fc; r->min_pow = min_pow;
    qam_fe_init(&r->fe, S, fc);
    qam_eq_init(&r->eq, P3_EQ_TAPS, 0.25);
    r->s_at = r->rev_at = r->st = r->trn0 = r->ja_at = -1;
    r->mse = 1.0;
    v34_scr_init(&r->dscr, 1);
}

static cplx ring_at(const p3rx *r, long j) { return r->ring[((j % P3_RING) + P3_RING) % P3_RING]; }

/* equaliser input for symbol m (relative to st), newest first */
static void vec(const p3rx *r, long st, long m, cplx *x)
{
    long c = st + 2 * m;
    for (int i = 0; i < P3_EQ_TAPS; i++) x[i] = ring_at(r, c + P3_EQ_HALF - i);
}

static void push_bit(p3rx *r, int b)
{
    if (r->nbits >= P3_BITS) {                 /* keep the newest 3000 bits */
        int drop = r->nbits - 3000;
        memmove(r->bits, r->bits + drop, 3000);
        r->nbits = 3000;
        r->bits_base += drop;
        int k = 0;
        for (int i = 0; i < r->ncand; i++) if (r->cand[i] >= r->bits_base) r->cand[k++] = r->cand[i];
        r->ncand = k;
    }
    r->bits[r->nbits++] = (uint8_t)b;
    long a = r->bits_base + r->nbits - 1;
    /* sync: 17 ones then the 0 start bit */
    if (b == 0 && r->nbits >= 18) {
        int ok = 1;
        for (int i = 2; i <= 18 && ok; i++) ok = r->bits[r->nbits - i] == 1;
        if (ok && r->ncand < 16) r->cand[r->ncand++] = a - 17;
    }
    int k = 0;
    for (int i = 0; i < r->ncand; i++) {
        long off = r->cand[i] - r->bits_base;
        dil_t d;
        int res = dil_parse(r->bits + off, r->nbits - (int)off, &d);
        if (res > 0) {
            if (r->dil_count == 0) { r->dil = d; r->ja_at = r->m; }
            r->dil_count++;
            if (r->state < P3RX_DONE) r->state = P3RX_DONE;
        } else if (res == 0) {
            r->cand[k++] = r->cand[i];
        }
    }
    r->ncand = k;
}

static void align_pp(p3rx *r, long st0)
{
    static cplx X[288][P3_EQ_TAPS];
    const cplx *Xp[288];
    cplx d[288];
    double best = -1e9;
    qam_eq beq = r->eq;
    for (long st = st0 - 12; st <= st0 + 12; st++) {
        int K = 0;
        for (int m = 4; m < 284; m++, K++) {
            vec(r, st, m, X[K]);
            Xp[K] = X[K];
            d[K] = pp_sym(m);
        }
        qam_eq e;
        qam_eq_init(&e, P3_EQ_TAPS, r->eq.mu);
        double snr = qam_eq_train_ls(&e, Xp, d, K);
        if (snr > best) { best = snr; beq = e; r->st = st; }
    }
    r->eq = beq;
    r->pp_snr = best;
}

static void find_trn(p3rx *r)
{
    cplx x[P3_EQ_TAPS];
    double best = -1;
    for (long t = 288; t <= 292; t++) {
        v34_scr s;
        v34_scr_init(&s, 1);
        cplx acc = 0.0;
        for (int i = 0; i < 64; i++) {
            int b1 = v34_scramble(&s, 1), b2 = v34_scramble(&s, 1);
            vec(r, r->st, t + i, x);
            acc += qam_eq_out(&r->eq, x) * conj(qam4_point(b1 + 2 * b2));
        }
        if (cabs(acc) > best) { best = cabs(acc); r->trn0 = t; }
    }
    v34_scr_init(&r->ref_scr, 1);
    r->m = 288;
}

static void symbol(p3rx *r)
{
    cplx x[P3_EQ_TAPS];
    vec(r, r->st, r->m, x);
    cplx y = qam_eq_out(&r->eq, x);
    long m = r->m;
    if (m >= r->trn0) {
        int z;
        if (m < r->trn0 + P3_TRN_KNOWN) {
            int b1 = v34_scramble(&r->ref_scr, 1), b2 = v34_scramble(&r->ref_scr, 1);
            z = b1 + 2 * b2;
        } else {
            z = qam4_decide(y);
            if (r->state == P3RX_TRN) r->state = P3RX_JA;
        }
        cplx e = qam4_point(z) - y;
        qam_eq_update(&r->eq, x, e);
        if (m >= r->trn0 + 64) r->mse += 0.01 * (creal(e * conj(e)) - r->mse);
        if (m > r->trn0) {
            int in = (z - r->zprev + 4) & 3;
            push_bit(r, v34_descramble(&r->dscr, in & 1));
            push_bit(r, v34_descramble(&r->dscr, in >> 1));
        }
        r->zprev = z;
    }
    r->m++;
}

static void t2_sample(p3rx *r, cplx y)
{
    long j = r->nh;
    cplx old_l = j >= LONG_W ? ring_at(r, j - LONG_W) : 0.0;
    cplx old_s = j >= SHORT_W ? ring_at(r, j - SHORT_W) : 0.0;
    r->ring[j % P3_RING] = y;
    r->nh++;
    r->acc_long += y - old_l;
    r->acc_short += y - old_s;
    r->pow_long += creal(y * conj(y)) - creal(old_l * conj(old_l));
    double pw = r->pow_long / LONG_W;
    cplx dc = r->acc_long / LONG_W;

    switch (r->state) {
    case P3RX_SEARCH:
        /* S: strong DC term (mean of p0 and p0*j) with a steady phase for 10 ms (rejects the 1800 Hz
         * guard tone of INFO1a, which sits only ~29 Hz from DC at the 1829 Hz carrier) */
        if (pw > r->min_pow && creal(dc * conj(dc)) > 0.25 * pw) {
            if (r->s_run == 16) r->s_ref = dc;
            if (r->s_run > 16 && creal(dc * conj(r->s_ref)) < cos(15.0 * PI / 180) * cabs(dc) * cabs(r->s_ref))
                r->s_run = 0;
            else if (++r->s_run >= 16 + 64) {
                r->state = P3RX_S;
                r->s_at = j - r->s_run - LONG_W;
                r->s_ref = dc;
            }
        } else {
            r->s_run = 0;
        }
        break;
    case P3RX_S:
        if (creal(r->acc_short * conj(r->s_ref)) < 0) {
            if (++r->rev_run >= 4) {
                /* the short window flips sign once half of it holds S-bar */
                r->rev_at = j - r->rev_run - SHORT_W / 2 + 1;
                r->state = P3RX_SBAR;
            }
        } else {
            r->rev_run = 0;
            r->s_ref = dc;
        }
        break;
    case P3RX_SBAR: {
        long st0 = r->rev_at + 32;              /* S-bar lasts 16T */
        if (j >= st0 + 12 + 2 * 288 + P3_EQ_HALF) {
            align_pp(r, st0);
            r->state = P3RX_PP;
        }
        break;
    }
    case P3RX_PP:
        if (j >= r->st + 2 * (292 + 64) + P3_EQ_HALF) {
            find_trn(r);
            r->state = P3RX_TRN;
        }
        break;
    default:
        break;
    }
    if (r->state >= P3RX_TRN)
        while (r->st + 2 * r->m + P3_EQ_HALF <= j) symbol(r);
}

void p3rx_push(p3rx *r, double x)
{
    cplx out[4];
    int k = qam_fe_push(&r->fe, x, out);
    for (int i = 0; i < k; i++) t2_sample(r, out[i]);
}

double p3rx_snr(const p3rx *r) { return -10.0 * log10(r->mse + 1e-30); }

/* ================= analogue-modem transmitter (simulation) ================= */
static int p3a_src(void *ctx, cplx *sym)
{
    p3a_tx *t = ctx;
    long k = t->k++;
    if (k < 128) { *sym = qam4_point(0) * ((k & 1) ? I : 1.0); return 1; }          /* S */
    k -= 128;
    if (k < 16) { *sym = -qam4_point(0) * ((k & 1) ? I : 1.0); return 1; }          /* S-bar */
    k -= 16;
    if (k < 288) { *sym = pp_sym((int)k); return 1; }                                /* PP */
    k -= 288;
    if (k == 0) v34_scr_init(&t->scr, 1);
    if (k < t->ntrn) {                                                               /* TRN */
        int b1 = v34_scramble(&t->scr, 1), b2 = v34_scramble(&t->scr, 1);
        t->z = b1 + 2 * b2;
        *sym = qam4_point(t->z);
        return 1;
    }
    int b1 = v34_scramble(&t->scr, t->dbits[t->dpos]);                              /* Ja */
    t->dpos = (t->dpos + 1) % t->dn;
    int b2 = v34_scramble(&t->scr, t->dbits[t->dpos]);
    t->dpos = (t->dpos + 1) % t->dn;
    t->z = (t->z + b1 + 2 * b2) & 3;
    *sym = qam4_point(t->z);
    return 1;
}

void p3a_tx_init(p3a_tx *t, double S, double fc, double amp, int ntrn, const dil_t *dil)
{
    memset(t, 0, sizeof *t);
    t->dil = *dil;
    t->dn = dil_pack(dil, t->dbits);
    t->ntrn = ntrn;
    t->silence = 560;                   /* 70 ms (9.3.2.1) */
    qam_tx_init(&t->tx, S, fc, 0.25, amp, p3a_src, t);
}

double p3a_tx_sample(p3a_tx *t)
{
    if (t->silence > 0) { t->silence--; return 0.0; }
    return qam_tx_sample(&t->tx);
}
