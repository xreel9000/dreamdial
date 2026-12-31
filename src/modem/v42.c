/* SPDX-License-Identifier: MPL-2.0 */
/* V.42 LAPM, see v42.h. Clause numbers refer to ITU-T V.42 (03/2002). */
#include "modem/v42.h"
#include <string.h>

#define K_SLOTS   V42_MAX_K
#define DIST(a, b) (((b) - (a)) & 127)          /* b - a, modulo 128 */

/* address octets (8.2.1, Table 6): DLCI 0, EA 1; C/R depends on role and command/response */
#define ADDR_CMD(v)  ((v)->originator ? 0x03 : 0x01)
#define ADDR_RESP(v) ((v)->originator ? 0x01 : 0x03)

/* U-frame control fields without the P/F bit (Table 8) */
#define U_SABME 0x6F
#define U_DM    0x0F
#define U_UI    0x03
#define U_DISC  0x43
#define U_UA    0x63
#define U_FRMR  0x87
#define U_XID   0xAF
#define U_TEST  0xE3
#define U_PF    0x10
/* S-frame types (first control octet) */
#define S_RR    0x01
#define S_RNR   0x05
#define S_REJ   0x09
#define S_SREJ  0x0D

/* released_why */
enum { REL_NONE, REL_DISC, REL_N400, REL_DM, REL_FRMR, REL_ESTAB, REL_COMP };

static uint16_t fcs16_update(uint16_t f, const uint8_t *p, int n)
{
    while (n-- > 0) {
        f ^= *p++;
        for (int i = 0; i < 8; i++) f = (f & 1) ? (uint16_t)((f >> 1) ^ 0x8408) : (uint16_t)(f >> 1);
    }
    return f;
}

void v42_init(v42 *v, int originator)
{
    memset(v, 0, sizeof *v);
    v->originator = originator;
    v->t400 = originator ? 0.75 : 3.0;      /* answerer: from the first upstream bit; PPP ends it sooner */
    v->t401 = 1.5;                          /* RTT ~0.3 s + the peer's queued frames (Appendix IV) */
    v->n400 = 10;                           /* Appendix III.2: large */
    v->want_n401 = 256;
    v->want_k = 15;
    v->n401_tx = v->n401_rx = 128;          /* defaults (9.2.3, 9.2.4) */
    v->k_tx = v->k_rx = 15;
    v->phase = V42_DETECT;
    v->rx_nbits = -1;                       /* hunting for a flag */
    v->tx_chpos = 10;
    v->tx_mode = 0;                         /* answerer: marks (7.2.1.3) */
    v->comp_max_n2 = 2048;
    v->comp_max_n7 = 32;
}

void v42_set_comp(v42 *v, int want, int max_n2, int max_n7)
{
    v->comp_want = want;
    if (max_n2 >= 512) v->comp_max_n2 = max_n2 < V42BIS_MAX_N2 ? max_n2 : V42BIS_MAX_N2;
    if (max_n7 >= 6) v->comp_max_n7 = max_n7 < V42_MAX_N7 ? max_n7 : V42_MAX_N7;
}

/* ------------------------------------------------------------------ async patterns (detection phase) */
static void pat_char(v42 *v, int c, int ones)
{
    v->pat[v->npat++] = 0;                                  /* start */
    for (int i = 0; i < 8; i++) v->pat[v->npat++] = (c >> i) & 1;
    v->pat[v->npat++] = 1;                                  /* stop */
    for (int i = 0; i < ones; i++) v->pat[v->npat++] = 1;
}

static void make_pattern(v42 *v)
{
    v->npat = v->ppat = 0;
    if (v->originator) { pat_char(v, 0x11, 9); pat_char(v, 0x91, 9); }   /* ODP: DC1 even, DC1 odd (7.2.1.2) */
    else               { pat_char(v, 0x45, 9); pat_char(v, 0x43, 9); }   /* ADP: "E", "C" (Table 3) */
}

static void go_async(v42 *v)
{
    v->phase = V42_ASYNC;
    v->tx_mode = 3;
    for (int i = 0; i < v->npre; i++)                       /* characters that arrived during detection */
        if (v->rxr_head - v->rxr_tail < V42_RING) v->rxr[v->rxr_head++ & (V42_RING - 1)] = v->pre[i];
    v->npre = 0;
}

static void go_hdlc(v42 *v)
{
    if (v->t_hdlc == 0) v->t_hdlc = v->now > 0 ? v->now : 1e-9;
    if (v->phase == V42_DETECT || v->phase == V42_ASYNC) v->phase = V42_ESTAB;
    if (v->tx_mode != 2) { v->tx_mode = 2; v->tx_flag = 0; v->in_frame = 0; v->flags_sent = 0; }
}

/* after the fallback to ASYNC: may LAPM still start? Only while we have sent the client nothing it
 * could have used (a LAPM client drops such characters anyway) */
static int late_ok(const v42 *v)
{
    return !v->originator && !v->monitor && v->phase == V42_ASYNC && !v->ppp_seen && v->bytes_out == 0;
}

static void release(v42 *v, int why)
{
    if (v->phase == V42_DOWN) return;
    v->phase = V42_DOWN;
    v->released_why = why;
    v->t401_on = 0;
    v->pend_s = 0; v->ack_pending = 0; v->poll_out = 0;
}

/* ------------------------------------------------------------------ XID (12.2) */
static int put_param(uint8_t *o, int pi, unsigned val)
{
    int pl = val > 0xFFFF ? 3 : val > 0xFF ? 2 : 1;
    o[0] = (uint8_t)pi; o[1] = (uint8_t)pl;
    for (int i = 0; i < pl; i++) o[2 + i] = (uint8_t)(val >> (8 * (pl - 1 - i)));
    return 2 + pl;
}

/* initiator -> responder values first (PI 5 / 7), then responder -> initiator (PI 6 / 8) */
/* p0 < 0: no private parameter subfield; otherwise V.42bis P0 (and P1 / P2 when P0 != 0) */
static int build_xid(uint8_t *o, int n401_ir, int n401_ri, int k_ir, int k_ri, int p0, int n2, int n7, int optlen)
{
    int n = 0;
    o[n++] = 0x82;                                          /* FI: general purpose */
    o[n++] = 0x80;                                          /* GI: parameter negotiation */
    int gl = n; n += 2;
    /* HDLC optional functions: none of ours, bits 2 4 8 9 12 16 as ISO 8885 asks. Real modems send the
     * mask in 3 octets and some drop the rest of an XID whose mask has another length, so answers copy
     * the command's length (some modems, e.g. Agere ones, expect this; our Lenovo never accepted 4) */
    if (optlen < 2 || optlen > 4) optlen = 3;
    o[n++] = 3; o[n++] = (uint8_t)optlen;
    o[n++] = 0x8A; o[n++] = 0x89;
    for (int i = 2; i < optlen; i++) o[n++] = 0x00;
    n += put_param(o + n, 5, (unsigned)n401_ir * 8);        /* N401 in bits */
    n += put_param(o + n, 6, (unsigned)n401_ri * 8);
    n += put_param(o + n, 7, (unsigned)k_ir);
    n += put_param(o + n, 8, (unsigned)k_ri);
    o[gl] = (uint8_t)((n - gl - 2) >> 8); o[gl + 1] = (uint8_t)(n - gl - 2);
    if (p0 >= 0) {                                          /* V.42bis (Annex A) */
        o[n++] = 0xF0;
        int g2 = n; n += 2;
        o[n++] = 0; o[n++] = 3; o[n++] = 'V'; o[n++] = '4'; o[n++] = '2';    /* parameter set "V42" (ASCII, as V.42bis and
                                                                                 real modems have it; V.42's octets are a misprint) */
        o[n++] = 1; o[n++] = 1; o[n++] = (uint8_t)p0;                           /* P0: directions */
        if (p0 > 0) {
            o[n++] = 2; o[n++] = 2; o[n++] = (uint8_t)(n2 >> 8); o[n++] = (uint8_t)n2;   /* P1: codewords */
            o[n++] = 3; o[n++] = 1; o[n++] = (uint8_t)n7;                             /* P2: string length */
        }
        o[g2] = (uint8_t)((n - g2 - 2) >> 8); o[g2 + 1] = (uint8_t)(n - g2 - 2);
    }
    return n;
}

typedef struct { long n401_ir, n401_ri, k_ir, k_ri, p1, p2; int priv, optlen, p0; } xid_vals;

static int parse_xid(const uint8_t *p, int n, xid_vals *x)
{
    memset(x, 0, sizeof *x);
    x->p0 = -1;
    if (n < 1 || p[0] != 0x82) return 0;
    int i = 1;
    while (i < n) {
        int gi = p[i];
        if (gi == 0xFF) break;                              /* user data subfield (V.44, manufacturer) */
        if (i + 3 > n) break;
        int gl = (p[i + 1] << 8) | p[i + 2];
        i += 3;
        int end = i + gl < n ? i + gl : n;
        if (gi == 0xF0) x->priv = 1;
        while (i + 2 <= end) {
            int pi = p[i], pl = p[i + 1];
            if (i + 2 + pl > end) break;
            long val = 0;
            for (int j = 0; j < pl && j < 4; j++) val = (val << 8) | p[i + 2 + j];
            if (gi == 0x80) {
                if (pi == 3) x->optlen = pl;
                else if (pi == 5) x->n401_ir = val / 8;
                else if (pi == 6) x->n401_ri = val / 8;
                else if (pi == 7) x->k_ir = val;
                else if (pi == 8) x->k_ri = val;
            } else if (gi == 0xF0) {
                if (pi == 1) x->p0 = (int)(val & 3);
                else if (pi == 2) x->p1 = val;
                else if (pi == 3) x->p2 = val;
            }
            i += 2 + pl;
        }
        i = end;
    }
    return 1;
}

/* responder's choice: between the initiator's value and the default, inclusive (9.2.3, 9.2.4) */
static int choose(long req, int def, int max)
{
    if (req <= 0) return def;
    if (req > def) return req < max ? (int)req : max;
    return (int)req;
}

/* ------------------------------------------------------------------ frame building */
static void frame_finish(v42_frame *f)
{
    uint16_t c = (uint16_t)~fcs16_update(0xFFFF, f->b, f->len);
    f->b[f->len++] = (uint8_t)(c & 0xFF);
    f->b[f->len++] = (uint8_t)(c >> 8);
}

static void frame_u(v42_frame *f, int addr, int ctrl, const uint8_t *info, int n)
{
    f->b[0] = (uint8_t)addr; f->b[1] = (uint8_t)ctrl;
    if (n > 0) memcpy(f->b + 2, info, (size_t)n);
    f->len = 2 + (n > 0 ? n : 0);
    frame_finish(f);
}

static void frame_s(v42_frame *f, int addr, int type, int nr, int pf)
{
    f->b[0] = (uint8_t)addr; f->b[1] = (uint8_t)type; f->b[2] = (uint8_t)((nr << 1) | (pf & 1));
    f->len = 3;
    frame_finish(f);
}

static void t401_start(v42 *v) { v->t401_on = 1; v->t401_at = v->now + v->t401; }

static int appropriate_s(const v42 *v) { return v->own_busy ? S_RNR : S_RR; }   /* Note 2 in 8.4.6 */

/* V.42bis: top up the encoded staging buffer to one I frame from the raw user ring; when the ring runs
 * dry, flush the encoder (5.7) so nothing waits for more data. Returns 1 if there is something to send. */
static int fill_cbuf(v42 *v)
{
    while (v->cbuf_len < v->n401_tx && v->txr_head != v->txr_tail) {
        uint8_t raw[64];
        long avail = v->txr_head - v->txr_tail;
        int n = avail < 64 ? (int)avail : 64;
        for (int i = 0; i < n; i++) raw[i] = v->txr[(v->txr_tail + i) & (V42_RING - 1)];
        v->txr_tail += n; v->bytes_out += n;
        v->cbuf_len += v42bis_encode(&v->enc, raw, n, v->cbuf + v->cbuf_len, (int)sizeof v->cbuf - v->cbuf_len);
    }
    if (v->cbuf_len < v->n401_tx && v->txr_head == v->txr_tail && v42bis_enc_pending(&v->enc))
        v->cbuf_len += v42bis_flush(&v->enc, v->cbuf + v->cbuf_len, (int)sizeof v->cbuf - v->cbuf_len);
    return v->cbuf_len > 0;
}

/* the next frame to transmit, by priority; 0 = nothing (send a flag) */
static int next_frame(v42 *v, v42_frame *f)
{
    int min_flags = v->originator && !v->xid_done && !v->xid_rc ? 16 : 2;    /* 8.3.2.1 Note 2 */
    if (v->flags_sent < min_flags) return 0;
    if (v->pend_ua) { v->pend_ua = 0; frame_u(f, ADDR_RESP(v), U_UA | (v->pend_ua_f ? U_PF : 0), 0, 0); return 1; }
    if (v->pend_dm) { v->pend_dm = 0; frame_u(f, ADDR_RESP(v), U_DM | (v->pend_dm_f ? U_PF : 0), 0, 0); return 1; }
    if (v->pend_xid_resp) { v->pend_xid_resp = 0; frame_u(f, ADDR_RESP(v), U_XID, v->xid_resp, v->xid_resp_len); return 1; }
    if (v->pend_xid_cmd) {
        uint8_t x[64];
        int n = build_xid(x, v->want_n401, v->want_n401, v->want_k, v->want_k,
                          v->comp_want ? 3 : -1, v->comp_max_n2, v->comp_max_n7, 3);
        v->pend_xid_cmd = 0;
        frame_u(f, ADDR_CMD(v), U_XID, x, n);
        t401_start(v);
        return 1;
    }
    if (v->pend_sabme) { v->pend_sabme = 0; frame_u(f, ADDR_CMD(v), U_SABME | U_PF, 0, 0); t401_start(v); return 1; }
    if (v->pend_disc) { v->pend_disc = 0; frame_u(f, ADDR_CMD(v), U_DISC | U_PF, 0, 0); t401_start(v); return 1; }
    if (v->phase != V42_DATA) return 0;
    if (v->pend_s == -1) {                                  /* enquiry: supervisory command, P = 1 (8.4.8) */
        v->pend_s = 0;
        frame_s(f, ADDR_CMD(v), appropriate_s(v), v->vr, 1);
        v->poll_out = 1; v->ack_pending = 0;
        return 1;
    }
    if (v->pend_s > 0) {
        frame_s(f, ADDR_RESP(v), v->pend_s, v->vr, v->pend_s_pf);
        v->pend_s = 0; v->pend_s_pf = 0; v->ack_pending = 0;
        return 1;
    }
    if (!v->timer_recovery && !v->peer_busy) {
        int ns = -1;
        if (v->vs != v->vh) {                               /* retransmission after REJ / recovery */
            ns = v->vs; v->i_retx++;
        } else if (DIST(v->va, v->vh) < v->k_tx && (v->comp_tx ? fill_cbuf(v) : v->txr_head != v->txr_tail)) {
            v42_frame *s = &v->store[v->vh % K_SLOTS];
            int n;
            if (v->comp_tx) {
                n = v->cbuf_len < v->n401_tx ? v->cbuf_len : v->n401_tx;
                memcpy(s->b, v->cbuf, (size_t)n);
                memmove(v->cbuf, v->cbuf + n, (size_t)(v->cbuf_len - n));
                v->cbuf_len -= n;
            } else {
                long avail = v->txr_head - v->txr_tail;
                n = avail < v->n401_tx ? (int)avail : v->n401_tx;
                for (int i = 0; i < n; i++) s->b[i] = v->txr[(v->txr_tail + i) & (V42_RING - 1)];
                v->txr_tail += n; v->bytes_out += n;
            }
            s->len = n;
            v->coded_out += n;
            ns = v->vh; v->vh = (v->vh + 1) & 127; v->i_tx++;
        }
        if (ns >= 0) {
            v42_frame *s = &v->store[ns % K_SLOTS];
            f->b[0] = (uint8_t)ADDR_CMD(v);
            f->b[1] = (uint8_t)(ns << 1);
            f->b[2] = (uint8_t)(v->vr << 1);
            memcpy(f->b + 3, s->b, (size_t)s->len);
            f->len = 3 + s->len;
            frame_finish(f);
            v->vs = (ns + 1) & 127;
            v->ack_pending = 0;
            if (!v->t401_on) t401_start(v);
            return 1;
        }
    }
    if (v->ack_pending) { v->ack_pending = 0; frame_s(f, ADDR_RESP(v), appropriate_s(v), v->vr, 0); return 1; }
    return 0;
}

/* ------------------------------------------------------------------ transmit bit stream */
int v42_tx_bit(v42 *v)
{
    v->bits_tx++;
    switch (v->tx_mode) {
    case 1:                                                 /* ODP / ADP */
        if (v->ppat >= v->npat) { v->pat_reps++; make_pattern(v); }
        return v->pat[v->ppat++];
    case 2:                                                 /* HDLC */
        for (;;) {
            if (v->in_frame) {
                if (v->tx_ones == 5) { v->tx_ones = 0; return 0; }      /* zero insertion */
                if (v->tx_bit < v->txf.len * 8) {
                    int b = (v->txf.b[v->tx_bit >> 3] >> (v->tx_bit & 7)) & 1;
                    v->tx_bit++;
                    v->tx_ones = b ? v->tx_ones + 1 : 0;
                    return b;
                }
                v->in_frame = 0;
                v->tx_flag = 8;                             /* closing flag */
            }
            if (v->tx_flag > 0) {
                int b = (0x7E >> (8 - v->tx_flag)) & 1;
                if (--v->tx_flag == 0) v->flags_sent++;
                return b;
            }
            if (next_frame(v, &v->txf)) {
                v->in_frame = 1; v->tx_bit = 0; v->tx_ones = 0; v->frames_tx++; v->t_last_tx = v->now;
                v->last_tx_len = v->txf.len < 16 ? v->txf.len : 16;
                memcpy(v->last_tx, v->txf.b, (size_t)v->last_tx_len);
                continue;
            }
            v->tx_flag = 8;                                 /* interframe fill */
        }
    case 3:                                                 /* ASYNC: V.14 characters, marks when idle */
        if (v->tx_chpos >= 10) {
            if (v->txr_head == v->txr_tail) return 1;
            v->tx_ch = (v->txr[v->txr_tail++ & (V42_RING - 1)] << 1) | (1 << 9);
            v->tx_chpos = 0;
            v->bytes_out++;
        }
        return (v->tx_ch >> v->tx_chpos++) & 1;
    default:
        return 1;                                           /* marks */
    }
}

/* ------------------------------------------------------------------ received frames */
static void ack_to(v42 *v, int nr)
{
    if (DIST(v->va, nr) == 0) return;
    v->va = nr;
    if (DIST(v->va, v->vs) > DIST(v->va, v->vh)) v->vs = v->va;
    if (v->timer_recovery) return;                          /* T401 belongs to the enquiry */
    if (v->va == v->vh) v->t401_on = 0;
    else t401_start(v);
}

static int nr_valid(const v42 *v, int nr) { return DIST(v->va, nr) <= DIST(v->va, v->vh); }

static void set_pend_s(v42 *v, int type, int pf)
{
    if (v->pend_s > 0) {
        if (type == S_REJ || v->pend_s == S_RR) v->pend_s = type;
        v->pend_s_pf |= pf;
    } else if (v->pend_s == 0) {
        v->pend_s = type; v->pend_s_pf = pf;
    }
}

static void reset_link(v42 *v)
{
    v->vs = v->va = v->vr = v->vh = 0;
    v->t401_on = 0; v->rc = 0;
    v->timer_recovery = v->peer_busy = v->rej_sent = 0;
    v->pend_s = 0; v->ack_pending = 0; v->poll_out = 0;
    if (v->comp_tx) v42bis_enc_init(&v->enc, v->comp_n2, v->comp_n7);   /* C-INIT (5.2, 5.6) */
    if (v->comp_rx) v42bis_dec_init(&v->dec, v->comp_n2, v->comp_n7);
    v->cbuf_len = 0;
}

static void rx_u(v42 *v, const uint8_t *p, int n, int is_cmd)
{
    int ctrl = p[1] & ~U_PF, pf = (p[1] & U_PF) != 0;
    switch (ctrl) {
    case U_SABME:
        if (!is_cmd) return;
        reset_link(v);
        v->phase = V42_DATA;
        v->pend_ua = 1; v->pend_ua_f = pf;
        return;
    case U_UA:
        if (is_cmd || !pf) return;
        if (v->phase == V42_ESTAB && v->xid_done) { reset_link(v); v->phase = V42_DATA; }
        else if (v->phase == V42_DOWN && v->released_why == REL_DISC) v->t401_on = 0;   /* our DISC confirmed */
        return;                                             /* otherwise unsolicited: ignore (Table 9) */
    case U_DM:
        if (is_cmd) return;
        if (v->phase == V42_ESTAB && pf) release(v, REL_ESTAB);
        else if (v->phase == V42_DATA && !pf) release(v, REL_DM);
        return;
    case U_DISC:
        if (!is_cmd) return;
        v->pend_ua = 1; v->pend_ua_f = pf;
        release(v, REL_DISC);
        return;
    case U_XID:
        if (is_cmd) {                                       /* we are the negotiation responder */
            xid_vals x;
            if (!parse_xid(p + 2, n - 2, &x)) return;
            v->n401_rx = choose(x.n401_ir, 128, V42_MAX_N401);
            v->n401_tx = choose(x.n401_ri, 128, V42_MAX_N401);
            v->k_rx = choose(x.k_ir, 15, 127);
            v->k_tx = choose(x.k_ri, 15, V42_MAX_K);
            int p0 = x.priv ? 0 : -1;
            v->comp_tx = v->comp_rx = 0;
            if (v->comp_want && x.p0 > 0) {          /* V.42bis 5.1: the lower P1 / P2 win */
                long p1 = x.p1 ? x.p1 : 512, p2 = x.p2 ? x.p2 : 6;
                v->comp_n2 = (int)(p1 < v->comp_max_n2 ? p1 : v->comp_max_n2);
                v->comp_n7 = (int)(p2 < v->comp_max_n7 ? p2 : v->comp_max_n7);
                if (v->comp_n2 >= 512 && v->comp_n7 >= 6) {
                    p0 = x.p0;
                    v->comp_rx = (p0 & 1) != 0;      /* initiator -> responder: we decode */
                    v->comp_tx = (p0 & 2) != 0;
                }
            }
            v->xid_resp_len = build_xid(v->xid_resp, v->n401_rx, v->n401_tx, v->k_rx, v->k_tx,
                                        p0, v->comp_n2, v->comp_n7, x.optlen);
            v->pend_xid_resp = 1;
            if (v->phase == V42_DETECT) go_hdlc(v);
        } else if (v->originator && v->phase == V42_ESTAB && !v->xid_done) {
            xid_vals x;
            if (!parse_xid(p + 2, n - 2, &x)) return;
            v->n401_tx = choose(x.n401_ir, 128, V42_MAX_N401);
            v->n401_rx = choose(x.n401_ri, 128, V42_MAX_N401);
            v->k_tx = choose(x.k_ir, 15, V42_MAX_K);
            v->k_rx = choose(x.k_ri, 15, 127);
            v->comp_tx = v->comp_rx = 0;
            if (v->comp_want && x.p0 > 0) {
                long p1 = x.p1 ? x.p1 : 512, p2 = x.p2 ? x.p2 : 6;
                v->comp_n2 = (int)(p1 < v->comp_max_n2 ? p1 : v->comp_max_n2);
                v->comp_n7 = (int)(p2 < v->comp_max_n7 ? p2 : v->comp_max_n7);
                v->comp_tx = (x.p0 & 1) != 0;        /* initiator -> responder: we encode */
                v->comp_rx = (x.p0 & 2) != 0;
            }
            v->xid_done = 1; v->t401_on = 0;
            v->pend_sabme = 1; v->sabme_rc = 0;
        }
        return;
    case U_FRMR:
        if (v->phase == V42_DATA) release(v, REL_FRMR);
        return;
    default:                                                /* UI (break), TEST: not used */
        return;
    }
}

static void rx_s(v42 *v, const uint8_t *p, int is_cmd)
{
    int type = p[1], nr = p[2] >> 1, pf = p[2] & 1;
    if (v->monitor) return;
    if (!nr_valid(v, nr)) { v->bad_nr++; return; }
    if (is_cmd && pf) set_pend_s(v, appropriate_s(v), 1);
    if (!is_cmd && pf && v->timer_recovery) {               /* answer to our enquiry (8.4.8) */
        v->timer_recovery = 0; v->poll_out = 0; v->t401_on = 0; v->rc = 0;
        v->va = nr;
        v->vs = nr;                                         /* retransmit whatever is still unacknowledged */
        v->peer_busy = type == S_RNR;
        if (type == S_RNR) { v->rnr_rx++; t401_start(v); }
        else if (v->va != v->vh) t401_start(v);
        if (type == S_REJ) v->rej_rx++;
        return;
    }
    switch (type) {
    case S_RR:
        v->peer_busy = 0;
        ack_to(v, nr);
        break;
    case S_RNR:
        v->rnr_rx++;
        v->peer_busy = 1;
        ack_to(v, nr);
        if (!v->timer_recovery) t401_start(v);              /* poll the peer when T401 runs out */
        break;
    case S_REJ:
    case S_SREJ:                                            /* not negotiated: treat as REJ */
        v->rej_rx++;
        v->peer_busy = 0;
        ack_to(v, nr);
        if (!v->timer_recovery) {
            v->vs = nr;
            v->t401_on = 0;                                 /* restarted with the retransmission */
        }
        break;
    default:
        break;
    }
}

static void rx_i(v42 *v, const uint8_t *p, int n, int is_cmd)
{
    int ns = p[1] >> 1, nr = p[2] >> 1, P = p[2] & 1;
    int len = n - 3;
    if (!is_cmd) return;                                    /* I frames are always commands */
    if (len > V42_MAX_N401) return;
    if (!v->monitor) {
        if (!nr_valid(v, nr)) { v->bad_nr++; return; }
        ack_to(v, nr);
    }
    if (v->own_busy) { if (P) set_pend_s(v, S_RNR, 1); return; }
    if (ns != v->vr) {                                      /* N(S) sequence error (8.5.1): REJ */
        v->seq_err++;
        if (!v->rej_sent) { set_pend_s(v, S_REJ, P); v->rej_sent = 1; v->rej_tx++; }
        else if (P) set_pend_s(v, S_RR, 1);
        return;
    }
    long need = v->comp_rx ? (long)len * v->comp_n7 + v->comp_n7 : len;
    if (V42_RING - (v->rxr_head - v->rxr_tail) < need) {   /* no room: own-receiver busy (8.4.7) */
        v->own_busy = 1;
        set_pend_s(v, S_RNR, P);
        return;
    }
    v->coded_in += len;
    if (v->comp_rx) {
        int m = v42bis_decode(&v->dec, p + 3, len, v->dbuf, (int)sizeof v->dbuf);
        if (m < 0) { release(v, REL_COMP); return; }  /* C-ERROR (5.8) */
        for (int i = 0; i < m; i++) v->rxr[v->rxr_head++ & (V42_RING - 1)] = v->dbuf[i];
        v->bytes_in += m;
    } else {
        for (int i = 0; i < len; i++) v->rxr[v->rxr_head++ & (V42_RING - 1)] = p[3 + i];
        v->bytes_in += len;
    }
    v->vr = (v->vr + 1) & 127;
    v->i_rx++;
    v->rej_sent = 0;
    if (P) set_pend_s(v, S_RR, 1);
    else v->ack_pending = 1;
}

static void frame_in(v42 *v, const uint8_t *p, int n)
{
    if (n < 4 || fcs16_update(0xFFFF, p, n) != 0xF0B8) { v->frames_bad += v->phase != V42_ASYNC; return; }
    n -= 2;
    v->frames_ok++;
    int addr = p[0];
    if (addr != 0x01 && addr != 0x03) return;               /* DLCI 0, one-octet address only */
    if (v->phase == V42_DETECT) go_hdlc(v);                 /* start of the protocol phase (7.2.1.3) */
    if (v->phase == V42_ASYNC) {                            /* the client's XID / SABME after we gave up */
        int u = p[1] & ~U_PF;
        if (!late_ok(v) || addr != ADDR_RESP(v) || (u != U_XID && u != U_SABME)) return;
        v->rxr_tail = v->rxr_head;                          /* what we took for characters was LAPM */
        go_hdlc(v);
    }
    int is_cmd = addr == ADDR_RESP(v);                      /* the peer's commands carry our response address */
    int c = p[1];
    if ((c & 1) == 0) {
        if (n >= 3 && v->phase == V42_DATA) rx_i(v, p, n, is_cmd);
    } else if ((c & 3) == 1) {
        if (n == 3 && v->phase == V42_DATA) rx_s(v, p, is_cmd);
    } else {
        rx_u(v, p, n, is_cmd);
    }
}

/* ------------------------------------------------------------------ receive bit stream */
static void hdlc_flag(v42 *v)
{
    if (v->rx_nbits >= 0) {
        int nb = v->rx_nbits - 7;                           /* the flag's own 0 + six 1s were collected */
        if (nb <= 0) v->rx_flags_run++;
        else {
            if (nb % 8 || v->rx_too_long) v->frames_bad += v->phase != V42_ASYNC;
            else frame_in(v, v->rx_buf, nb / 8);
            v->rx_flags_run = 0;
        }
    }
    v->rx_nbits = 0;
    v->rx_too_long = 0;
}

static void hdlc_rx(v42 *v, int b)
{
    if (b) {
        if (++v->rx_ones >= 7) {                            /* abort / idle (8.1.4) */
            if (v->rx_nbits > 7 + 8) v->frames_aborted++;
            v->rx_nbits = -1; v->rx_flags_run = 0;
            return;
        }
    } else {
        if (v->rx_ones == 6) { v->rx_ones = 0; hdlc_flag(v); return; }
        if (v->rx_ones == 5) { v->rx_ones = 0; return; }   /* inserted zero */
        v->rx_ones = 0;
    }
    if (v->rx_nbits < 0) return;
    int i = v->rx_nbits;
    if (i >= (int)sizeof v->rx_buf * 8) { v->rx_too_long = 1; return; }
    if ((i & 7) == 0) v->rx_buf[i >> 3] = 0;
    v->rx_buf[i >> 3] |= (uint8_t)(b << (i & 7));
    v->rx_nbits++;
}

static void async_char(v42 *v, int c)
{
    v->ach_total++;
    if (!v->originator) {
        v->chsh = v->chsh << 8 | (uint32_t)c;
        if (v->chsh == 0x7EFF7D23u || (v->chsh & 0xFFFFFF) == 0x7EFF03u) {   /* a PPP frame starts: no V.42 */
            v->ppp_seen = 1;
            if (v->phase == V42_DETECT) { if (v->npre < (int)sizeof v->pre) v->pre[v->npre++] = (uint8_t)c; go_async(v); return; }
        }
        if (late_ok(v)) {                                   /* an ODP after we gave up: detection again */
            int par = c >> 7, dc1 = c == 0x11 || c == 0x91;
            v->odp_seen = !dc1 ? 0 : v->odp_seen && par != v->odp_last ? v->odp_seen + 1 : 1;
            v->odp_last = par;
            if (v->odp_seen >= 4) {
                v->phase = V42_DETECT;
                v->rxr_tail = v->rxr_head;
                v->tx_mode = 1; make_pattern(v); v->pat_reps = 0;
                v->odp_other = 0; v->t_start = v->now;
                return;
            }
        }
    }
    if (v->phase == V42_ASYNC) {
        if (v->rxr_head - v->rxr_tail < V42_RING) { v->rxr[v->rxr_head++ & (V42_RING - 1)] = (uint8_t)c; v->bytes_in++; }
        return;
    }
    if (v->phase != V42_DETECT) return;
    if (v->npre < (int)sizeof v->pre) v->pre[v->npre++] = (uint8_t)c;
    if (!v->originator) {                                   /* ODP: alternating-parity DC1s (7.2.1.3) */
        if (c == 0x11 || c == 0x91) {
            int par = c >> 7;
            v->odp_seen = (v->odp_seen && par != v->odp_last) ? v->odp_seen + 1 : 1;
            v->odp_last = par;
            if (v->odp_seen >= 4 && v->tx_mode == 0) { v->tx_mode = 1; make_pattern(v); v->pat_reps = 0; }
            v->odp_other = 0;
        } else {
            v->odp_seen = 0;
            /* after the ODP, a run of ordinary characters means the originator gave up on V.42 and
             * went async (its flags would be found first: 3 flags = 24 bits vs 16 characters). Not the
             * Dreamcast's DC1s back to back, which it sends for a while when it hasn't heard our ADP
             * yet: they come out misframed here (2026-12-29 00:20, V.42 lost for the whole call) */
            if (v->tx_mode == 1 && v->odp_run < 40 && ++v->odp_other >= 16) go_async(v);
        }
    } else {                                                /* ADP: "E" "C" from two adjacent patterns */
        if (c == 0x45) v->adp_prev = 'E';
        else if (c == 0x43 && v->adp_prev == 'E') {
            v->adp_prev = 0;
            if (++v->adp_seen >= 2) { go_hdlc(v); v->pend_xid_cmd = 1; v->xid_rc = 0; }
        } else if (c == 0x00 && v->adp_prev == 'E') go_async(v);   /* "no error correction desired" */
        else v->adp_prev = 0;
    }
}

void v42_rx_bit(v42 *v, int b)
{
    if (v->bits_rx++ == 0 && v->phase == V42_DETECT && !v->originator) v->t_start = v->now;
    if (v->phase == V42_DETECT && !v->originator) {
        int rep = (int)(v->rxsh >> 19 & 1) == b;
        v->rxsh = v->rxsh << 1 | (uint64_t)b;
        v->odp_run = !rep || (v->rxsh & 0xFFFFF) == 0xFFFFF ? 0 : v->odp_run + 1;
    }
    if (v->phase == V42_DETECT || v->phase == V42_ASYNC) {   /* V.14 character framing */
        if (v->ach_state == 0) {
            if (b == 0) { v->ach_state = 1; v->ach_val = 0; v->ach_bits = 0; }
        } else if (v->ach_bits < 8) {
            v->ach_val |= b << v->ach_bits++;
        } else {
            async_char(v, v->ach_val);
            if (b == 1) v->ach_state = 0;
            else { v->ach_val = 0; v->ach_bits = 0; }       /* deleted stop bit: next start */
        }
    }
    if (v->phase == V42_ASYNC && !late_ok(v)) return;
    hdlc_rx(v, b);
    if (v->phase == V42_DETECT && !v->originator && v->rx_flags_run >= 3) go_hdlc(v);   /* continuous flags */
}

/* ------------------------------------------------------------------ time, user side */
void v42_set_time(v42 *v, double t)
{
    v->now = t;
    if (!v->started) { v->started = 1; v->t_start = t; }
    double el = t - v->t_start;
    if (v->phase == V42_DETECT) {
        if (v->originator) {
            if (v->tx_mode == 0) { v->tx_mode = 1; make_pattern(v); }
            if (el > v->t400) go_async(v);
        } else if (v->tx_mode == 0 ? el > v->t400 + (v->bits_rx ? 0.0 : 5.0) : el > v->t400 + 5.0) {
            go_async(v);                                    /* no ODP (or no flags after our ADP) */
        }
        return;
    }
    if (!v->t401_on || t < v->t401_at) return;
    v->t401_on = 0;
    v->t401_exp++;
    if (v->phase == V42_ESTAB && v->originator) {
        if (!v->xid_done) {
            if (++v->xid_rc > v->n400) release(v, REL_ESTAB);
            else v->pend_xid_cmd = 1;
        } else {
            if (++v->sabme_rc > v->n400) release(v, REL_ESTAB);
            else v->pend_sabme = 1;
        }
        return;
    }
    if (v->phase == V42_DOWN) return;
    if (v->phase != V42_DATA) return;
    if (!v->timer_recovery) { v->timer_recovery = 1; v->rc = 0; }
    else v->rc++;
    if (v->rc >= v->n400) { release(v, REL_N400); return; }
    v->pend_s = -1;                                         /* enquiry: RR / RNR command with P = 1 */
    t401_start(v);
}

int v42_write(v42 *v, const uint8_t *buf, int n)
{
    int k = 0;
    while (k < n && v->txr_head - v->txr_tail < V42_RING) v->txr[v->txr_head++ & (V42_RING - 1)] = buf[k++];
    return k;
}

int v42_read(v42 *v, uint8_t *buf, int max)
{
    long avail = v->rxr_head - v->rxr_tail;
    int n = avail < max ? (int)avail : max;
    for (int i = 0; i < n; i++) buf[i] = v->rxr[(v->rxr_tail + i) & (V42_RING - 1)];
    v->rxr_tail += n;
    if (v->own_busy && v->rxr_head - v->rxr_tail < V42_RING / 2) {
        v->own_busy = 0;
        set_pend_s(v, S_RR, 0);                             /* clear the busy condition (8.4.7) */
    }
    return n;
}

long v42_queued(const v42 *v) { return v->txr_head - v->txr_tail + v->cbuf_len; }

void v42_disconnect(v42 *v)
{
    if (v->phase == V42_DATA) { v->pend_disc = 1; release(v, REL_DISC); }
}

void v42_info(const v42 *v, long *o)
{
    o[0] = v->phase; o[1] = v->n401_tx; o[2] = v->n401_rx; o[3] = v->k_tx; o[4] = v->k_rx;
    o[5] = v->frames_ok; o[6] = v->frames_bad; o[7] = v->i_tx; o[8] = v->i_rx; o[9] = v->i_retx;
    o[10] = v->rej_tx; o[11] = v->rej_rx; o[12] = v->t401_exp; o[13] = v->seq_err;
    o[14] = v->bytes_in; o[15] = v->bytes_out; o[16] = v->rnr_rx; o[17] = v->bad_nr;
    o[18] = v->frames_aborted; o[19] = v->released_why;
    o[20] = v->originator ? v->adp_seen : v->tx_mode >= 1 && v->odp_seen >= 4 ? 1 : (v->pat_reps > 0);
    o[23] = v->frames_tx;
    o[24] = v->comp_tx; o[25] = v->comp_rx; o[26] = v->comp_n2; o[27] = v->comp_n7;
    o[28] = v->coded_out; o[29] = v->coded_in; o[30] = v->enc.compressed; o[31] = v->enc.flushes;
    o[21] = v->pat_reps; o[22] = (long)(((v->t_hdlc > 0 ? v->t_hdlc : v->now) - v->t_start) * 1000);
}
