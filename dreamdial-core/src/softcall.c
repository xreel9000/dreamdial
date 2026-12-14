/* softcall.c - see softcall.h. Ported from src/hw/line.py (LineEngine,
 * SoftV90Link) and pppbridge.py's reports; the wording of the log lines is
 * kept so the analysis tools and the live view read both engines. */
#include "softcall.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "softv90.h"

#define FS 8000
#define BLOCK 80                    /* 10 ms, as the Python engine */
#define LOGQ 128                    /* queued log lines (power of 2) */
#define LOGLEN 400
#define CLEAR_TMO (4 * FS)          /* V.34 cleardown from our side */
#define LD(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define ST(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)

/* ------------------------------------------------------------------ G.711 */

double softcall_ulaw_decode(uint8_t c)
{
    int u = (uint8_t)~c, e = (u >> 4) & 7, m = u & 15;
    int mag = (((m << 3) + 0x84) << e) - 0x84;
    return (u & 0x80) ? -mag : mag;
}

uint8_t softcall_ulaw_encode(double x)
{
    long v;
    int sign, mag, e;
    if (x > 40000.0)
        x = 40000.0;
    else if (x < -40000.0)
        x = -40000.0;
    else if (x != x)
        x = 0.0;
    v = lrint(x);                   /* nearest, ties to even: numpy's rint */
    sign = v < 0;
    mag = (int)(sign ? -v : v);
    if (mag > 32635)
        mag = 32635;
    mag += 0x84;
    for (e = 7; e > 0 && !(mag & (0x80 << e)); e--)
        ;
    return (uint8_t)~((sign << 7) | (e << 4) | ((mag >> (e + 3)) & 15));
}

/* ------------------------------------------------------------------ state */

typedef struct {
    int level;                      /* LOG_*, or STATUS_ENT: msg = key, val = value */
    char msg[LOGLEN];
    char val[48];
} logent;
#define STATUS_ENT (-1)

struct softcall {
    softcall_cfg cfg;
    softline line;
    plat_sock sock;                 /* our end of the sockpair to link.c */
    plat_thread *th;
    void *sess;

    /* shared (atomics) */
    int carrier, done, stop;
    char stop_why[96];              /* written before stop */
    char end_why[160];              /* written before done */
    logent logq[LOGQ];
    unsigned log_w, log_r, log_lost;

    /* DSP thread only */
    long n, answer_n, data_n, end_at, end_n;
    int answered, data, ended, clearing, clear_started, ending;
    long stage, retrains, data_rt, marks, p2_rec;
    long p3_seen, reneg_seen, v34_renegs;
    int p4_seen_state;
    long down_rate, up_rate;
    unsigned long up_bytes, down_bytes, up_dropped;
    uint8_t up[4096];
    size_t up_len;
    uint8_t dn[1024];
    size_t dn_len, dn_off;
    int data_eof;
    /* auto renegotiation (line.py LineEngine._run) */
    double ar_base;
    int ar_have_base, ar_low;
    long ar_last, ar_next, ar_renegs;
    /* 5 s report */
    long rep_next;
    long guard_seen;
    /* DSP timing */
    uint64_t run_ms_max;
    unsigned long blocks_slow;
    char why[160];
};

static void slog(softcall *sc, int level, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

static void slog(softcall *sc, int level, const char *fmt, ...)
{
    unsigned w = sc->log_w, r = LD(sc->log_r);
    va_list ap;
    if (w - r >= LOGQ) {
        __atomic_add_fetch(&sc->log_lost, 1, __ATOMIC_RELAXED);
        return;
    }
    va_start(ap, fmt);
    vsnprintf(sc->logq[w & (LOGQ - 1)].msg, LOGLEN, fmt, ap);
    va_end(ap);
    sc->logq[w & (LOGQ - 1)].level = level;
    ST(sc->log_w, w + 1);
}

static void sstatus(softcall *sc, const char *key, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

/* status goes through the log queue, so the owner sees it in order with the log lines */
static void sstatus(softcall *sc, const char *key, const char *fmt, ...)
{
    unsigned w = sc->log_w, r = LD(sc->log_r);
    logent *e = &sc->logq[w & (LOGQ - 1)];
    va_list ap;
    if (w - r >= LOGQ)
        return;
    snprintf(e->msg, LOGLEN, "%s", key);
    va_start(ap, fmt);
    vsnprintf(e->val, sizeof e->val, fmt, ap);
    va_end(ap);
    e->level = STATUS_ENT;
    ST(sc->log_w, w + 1);
}

/* the call is over for the session: let the last tones out, then go */
static void sess_end(softcall *sc, const char *why)
{
    if (sc->ended)
        return;
    sc->ended = 1;
    if (!sc->ending)                /* we are ending it: our reason stays (line.py) */
        snprintf(sc->why, sizeof sc->why, "%s", why);
    slog(sc, LOG_INFO, "SoftV90: call over: %s", why);
}

/* ------------------------------------------------------------------ session checks */

static const char *retrain_err(long e, char *buf, size_t n)
{
    static const char *v34[] = { "", "no S -> S-bar from the client after our J (phase 3)",
        "no J from the client (phase 3)", "no S / S-bar (call role)", "phase 4 timeout (no E from the client)",
        "no usable data rate / transmitter parameters", "no usable upstream data rate",
        "cleardown (the call ended by V.34 11.7)", "rate renegotiation timeout (no E)" };
    if (e <= -100) {
        long k = -100 - e;
        if (k >= 1 && k <= 8)
            snprintf(buf, n, "V.34 %s", v34[k]);
        else
            snprintf(buf, n, "V.34 error %ld", k);
        return buf;
    }
    switch (e) {
    case -2: return "phase 2 failed";
    case -3: return "phase 3 failed";
    case -4: return "V.34 INFOMARKS recovery got no INFO1c";
    case -5: return "INFO1a asked for a mode / symbol rate we cannot run";
    case 1: return "bad CPt";
    case 2: return "phase 4 timeout";
    case 3: return "bad CP";
    case 5: return "renegotiation timeout";
    }
    snprintf(buf, n, "error %ld", e);
    return buf;
}

static long cp_rate(void *p4)
{
    int p[SV_CP_N];
    static uint8_t masks[12 * 128];  /* DSP thread only */
    if (!sv_p4d_cp(p4, 1, p, masks))
        return 0;
    return (long)((p[SV_CP_DRN] + (p[SV_CP_IS_CP] ? 20 : 8)) * 8000.0 / 6.0 + 0.5);
}

static void check_v90(softcall *sc, long rt)
{
    void *p4 = sv_sess_p4(sc->sess);
    long pi[SV_P4_INFO_N];
    double up[SV_UP_N];
    sv_p4d_info(p4, pi);
    if (pi[SV_P4_STATE] == SV_P4_FAILED) {
        static const char *errs[] = { "", "bad CPt", "timeout", "bad CP", "cleardown", "renegotiation timeout" };
        char why[64];
        long e = pi[SV_P4_ERR];
        snprintf(why, sizeof why, "phase 4 ended: %s", e >= 1 && e <= 5 ? errs[e] : "error");
        sess_end(sc, why);
        return;
    }
    /* rate renegotiation progress */
    if (pi[SV_P4_RENEGS] != sc->reneg_seen) {
        if (pi[SV_P4_RENEGS] > sc->reneg_seen) {   /* (a retrain may start the count again) */
            slog(sc, LOG_INFO, "SoftV90: rate renegotiation #%ld started (sending Rd)", pi[SV_P4_RENEGS]);
            sstatus(sc, "renegotiation", "%ld", pi[SV_P4_RENEGS]);
        }
        sc->reneg_seen = pi[SV_P4_RENEGS];
    }
    if (pi[SV_P4_STATE] == SV_P4_DATA && sc->p4_seen_state != SV_P4_DATA && sc->data && pi[SV_P4_RENEGS] &&
        sc->data_rt == rt) {
        sc->down_rate = cp_rate(p4);
        slog(sc, LOG_INFO, "SoftV90: renegotiation #%ld DONE: back in data mode, downstream %ld bit/s",
             pi[SV_P4_RENEGS], sc->down_rate);
        sstatus(sc, "speed", "%ld bit/s", sc->down_rate);
    }
    sc->p4_seen_state = (int)pi[SV_P4_STATE];
    if (pi[SV_P4_STATE] != SV_P4_DATA)
        return;
    sv_p4d_up_info(p4, up);
    if (sc->data && sc->data_rt != rt) {
        sc->data_rt = rt;
        sc->down_rate = cp_rate(p4);
        slog(sc, LOG_INFO, "SoftV90: back in DATA MODE after retrain #%ld, downstream %ld bit/s, upstream %.0f bit/s",
             rt, sc->down_rate, up[SV_UP_RATE]);
        sstatus(sc, "speed", "%ld bit/s", sc->down_rate);
    }
    if (!sc->data) {
        sc->data = 1;
        sc->data_rt = rt;
        sc->data_n = sc->n;
        sc->down_rate = cp_rate(p4);
        sc->up_rate = (long)up[SV_UP_RATE];
        if (up[SV_UP_ON] > 0)
            slog(sc, LOG_INFO, "SoftV90: DATA MODE, downstream %ld bit/s, upstream %.0f bit/s "
                 "(receive SNR at MP %.1f dB -> up to %.0f bit/s)",
                 sc->down_rate, up[SV_UP_RATE], up[SV_UP_MP_SNR], up[SV_UP_SNR_CAP] * 2400);
        else                        /* the upstream receiver starts a moment later (line.py) */
            slog(sc, LOG_INFO, "SoftV90: DATA MODE, downstream %ld bit/s (receive SNR at MP %.1f dB -> up to %.0f bit/s)",
                 sc->down_rate, up[SV_UP_MP_SNR], up[SV_UP_SNR_CAP] * 2400);
        sstatus(sc, "speed", "%ld bit/s", sc->down_rate);
        ST(sc->carrier, 1);
    }
}

static void check_v34(softcall *sc, long rt)
{
    long v[SV_V34_INFO_N];
    sv_v34p_info(sv_sess_v34(sc->sess), v);
    if (v[SV_V34_TSTATE] == SV_V34_FAILED) {
        char buf[96], why[128];
        snprintf(why, sizeof why, "%s", retrain_err(-100 - v[SV_V34_ERR], buf, sizeof buf));
        sess_end(sc, why);
        return;
    }
    if (v[SV_V34_RENEGS] != sc->v34_renegs) {
        sc->v34_renegs = v[SV_V34_RENEGS];
        slog(sc, LOG_INFO, "SoftV90: back in DATA MODE after V.34 renegotiation #%ld: downstream %ld bit/s, "
             "upstream %ld bit/s", v[SV_V34_RENEGS], v[SV_V34_RATE_TX], v[SV_V34_RATE_RX]);
        sstatus(sc, "speed", "%ld bit/s", v[SV_V34_RATE_TX]);
    }
    if (v[SV_V34_TSTATE] != SV_V34_DATA || !v[SV_V34_UP_ON])
        return;
    sc->down_rate = v[SV_V34_RATE_TX];
    sc->up_rate = v[SV_V34_RATE_RX];
    if (sc->data && sc->data_rt != rt) {
        sc->data_rt = rt;
        slog(sc, LOG_INFO, "SoftV90: back in V.34 DATA MODE after retrain #%ld: downstream %ld bit/s, upstream %ld bit/s",
             rt, v[SV_V34_RATE_TX], v[SV_V34_RATE_RX]);
        sstatus(sc, "speed", "%ld bit/s", v[SV_V34_RATE_TX]);
    } else if (!sc->data) {
        sc->data = 1;
        sc->data_rt = rt;
        sc->data_n = sc->n;
        slog(sc, LOG_INFO, "SoftV90: DATA MODE, downstream %ld bit/s, upstream %ld bit/s (V.34, receive SNR %.1f dB)",
             v[SV_V34_RATE_TX], v[SV_V34_RATE_RX], v[SV_V34_SNR_NOW] / 100.0);
        sstatus(sc, "speed", "%ld bit/s", v[SV_V34_RATE_TX]);
        ST(sc->carrier, 1);
    }
}

static void check(softcall *sc)
{
    static const char *stage_names[] = { "V.8", "phase 2 (probing / ranging)", "", "phase 3 (training)",
                                         "phase 4 (rates, then data)", "V.34 phases 3-4 (training, rates, then data)" };
    long i[SV_I_N];
    long st, rt;
    sv_sess_info(sc->sess, i);
    st = i[SV_I_STAGE];
    rt = i[SV_I_RETRAINS];
    if (st != sc->stage) {
        sc->stage = st;
        if (st == 1 || st == 3 || st == 4)
            slog(sc, LOG_INFO, "SoftV90: phase %ld: %s", st == 1 ? 2L : st, stage_names[st]);
        else if (st == 5)
            slog(sc, LOG_INFO, "SoftV90: %s", stage_names[5]);
    }
    if (rt != sc->retrains) {
        char buf[96];
        long e = i[SV_I_RETRAIN_ERR];
        sc->retrains = rt;
        if (i[SV_I_RETRAIN_CAUSE] == 1)
            slog(sc, LOG_INFO, "SoftV90: RETRAIN #%ld (the client asked): back to phase 2 on the same call%s",
                 rt, sc->data ? ", V.42 link kept" : "");
        else
            slog(sc, LOG_INFO, "SoftV90: RETRAIN #%ld (%s%s): back to phase 2 on the same call%s", rt,
                 e == 0 ? "requested from our side" : "ours, after ", e == 0 ? "" : retrain_err(e, buf, sizeof buf),
                 sc->data ? ", V.42 link kept" : "");
        sstatus(sc, "retrain", "%ld", rt);
    }
    if (i[SV_I_MARKS] != sc->marks) {
        sc->marks = i[SV_I_MARKS];
        slog(sc, LOG_INFO, "SoftV90: V.34 PHASE 3 RECOVERY #%ld (INFOMARKS, 11.3.2): the client did not answer our "
             "phase 3, asking for its INFO1c again", sc->marks);
    }
    if (st == 1 && rt && i[SV_I_RECOVERIES] != sc->p2_rec)
        slog(sc, LOG_INFO, "SoftV90: retrain phase 2 recovery #%ld (resent INFO0d / restarted Tone B)",
             i[SV_I_RECOVERIES]);
    sc->p2_rec = i[SV_I_RECOVERIES];
    if (st == 2) {
        sess_end(sc, "V.8 failed / no common mode");
    } else if (st == 1 && i[SV_I_STATUS] == 2) {
        sess_end(sc, "phase 2 failed");
    } else if (st == 3) {
        long p3[9];
        double d;
        sv_p3d_info(sv_sess_p3(sc->sess), p3, &d);
        if (p3[0] == SV_P3_FAILED)
            sess_end(sc, "phase 3 failed");
    } else if (st == 4) {
        check_v90(sc, rt);
    } else if (st == 5) {
        check_v34(sc, rt);
    }
}

/* after a line hit the upstream can stay broken without anyone renegotiating:
 * a renegotiation from our side retrains both directions (line.py) */
static void auto_reneg(softcall *sc)
{
    void *p4;
    long pi[SV_P4_INFO_N];
    double up[SV_UP_N], snr;
    if (sc->cfg.no_auto_reneg || !sc->data || sc->n < sc->ar_next || sc->stage != 4)
        return;
    sc->ar_next = sc->n + FS;
    p4 = sv_sess_p4(sc->sess);
    sv_p4d_info(p4, pi);
    if (pi[SV_P4_RENEGS] != sc->ar_renegs) {         /* after any renegotiation: new baseline */
        sc->ar_renegs = pi[SV_P4_RENEGS];
        sc->ar_have_base = 0;
        sc->ar_low = 0;
        sc->ar_next = sc->n + 5 * FS;
        return;
    }
    if (pi[SV_P4_STATE] != SV_P4_DATA)
        return;
    sv_p4d_up_info(p4, up);
    snr = up[SV_UP_SNR];
    if (!sc->ar_have_base) {
        sc->ar_base = snr;
        sc->ar_have_base = 1;
    } else if (snr > sc->ar_base - 3) {
        sc->ar_base = 0.9 * sc->ar_base + 0.1 * snr;
        sc->ar_low = 0;
    } else if (snr < sc->ar_base - 6) {
        sc->ar_low++;
        if (sc->ar_low >= 3 && sc->n - sc->ar_last > 15L * FS) {
            int ok;
            /* first collapse since the last one: keep the clean SNR for the
             * renegotiation's MP (+0.5: MP reads ~1 dB above data mode) */
            if (sc->n - sc->ar_last > 60L * FS)
                sv_p4d_set_up_snr_floor(p4, sc->ar_base + 0.5);
            sc->ar_last = sc->n;
            sc->ar_low = 0;
            ok = sv_sess_reneg(sc->sess);
            slog(sc, LOG_INFO, "upstream collapsed (SNR %.1f dB, usually %.1f): asking for a rate renegotiation "
                 "to recover (%s)", snr, sc->ar_base, ok ? "requested" : "not possible now");
        }
    }
}

/* pppbridge.py's 5 s report (the same first words: tools grep them) */
static void report(softcall *sc)
{
    if (!sc->data || sc->n < sc->rep_next)
        return;
    sc->rep_next = sc->n + 5L * FS;
    if (sc->stage == 5) {
        long v[SV_V34_INFO_N];
        sv_v34p_info(sv_sess_v34(sc->sess), v);
        slog(sc, LOG_INFO, "upstream %ld bit/s: SNR %.1f dB; downstream %lu B, upstream %lu B",
             v[SV_V34_RATE_RX], v[SV_V34_SNR_NOW] / 100.0, sc->down_bytes, sc->up_bytes);
    } else if (sc->stage == 4) {
        void *p4 = sv_sess_p4(sc->sess);
        double up[SV_UP_N];
        long g[4];
        sv_p3rx_guard_info(sv_p4d_rx(p4), g);
        if (g[0] != sc->guard_seen) {
            slog(sc, LOG_INFO, "upstream burst guard: rode through %ld burst(s) (total %ld, tap rollbacks %ld, "
                 "longer than 0.5 s %ld)", g[0] - sc->guard_seen, g[0], g[1], g[2]);
            sc->guard_seen = g[0];
        }
        sv_p4d_up_info(p4, up);
        if (up[SV_UP_ON] <= 0)
            return;
        slog(sc, LOG_INFO, "upstream %.0f bit/s: SNR %.1f dB, shell errors %.0f, %.0f chars (no stop bit %.0f); "
             "downstream %lu B, upstream %lu B",
             up[SV_UP_RATE], up[SV_UP_SNR], up[SV_UP_BAD_FRAMES], up[SV_UP_CHARS], up[SV_UP_FRAMING],
             sc->down_bytes, sc->up_bytes);
    }
}

/* ------------------------------------------------------------------ bytes <-> link.c */

static void flush_up(softcall *sc)
{
    while (sc->up_len) {
        long w = plat_send(sc->sock, sc->up, sc->up_len);
        if (w <= 0)
            return;
        memmove(sc->up, sc->up + w, sc->up_len - (size_t)w);
        sc->up_len -= (size_t)w;
    }
}

static void data_io(softcall *sc)
{
    uint8_t b[1024];
    int k;
    long q[2];
    if (sc->stage != 4 && sc->stage != 5)
        return;
    flush_up(sc);
    while ((k = sv_sess_read(sc->sess, b, sizeof b)) > 0) {
        size_t room = sizeof sc->up - sc->up_len, take = (size_t)k < room ? (size_t)k : room;
        memcpy(sc->up + sc->up_len, b, take);
        sc->up_len += take;
        sc->up_bytes += (unsigned long)k;
        sc->up_dropped += (unsigned long)((size_t)k - take);   /* link.c not reading: PPP resends */
        flush_up(sc);
    }
    if (sc->data_eof)
        return;
    if (sc->dn_off >= sc->dn_len) {
        long room, r;
        sv_sess_txq(sc->sess, q);
        room = (long)sc->cfg.max_queue - q[0];
        if (room <= 0)
            return;
        r = plat_recv(sc->sock, sc->dn, room < (long)sizeof sc->dn ? (size_t)room : sizeof sc->dn);
        if (r == 0) {
            sc->data_eof = 1;               /* link.c closed its end: PPP is over */
            return;
        }
        if (r < 0)
            return;
        sc->dn_len = (size_t)r;
        sc->dn_off = 0;
    }
    k = sv_sess_write(sc->sess, sc->dn + sc->dn_off, (int)(sc->dn_len - sc->dn_off));
    if (k > 0) {
        sc->dn_off += (size_t)k;
        sc->down_bytes += (unsigned long)k;
    }
}

/* ------------------------------------------------------------------ the DSP thread */

static void new_session(softcall *sc)
{
    int menu[SV_V8_N], i0[SV_INFO0_N], d0[SV_D0_N];
    long mp = lrint((-0.5 - sc->cfg.max_pwr) / 0.5);
    if (mp < 0)
        mp = 0;
    if (mp > 31)
        mp = 31;
    if (sc->cfg.v34_only)
        sv_menu_v34_server(menu);
    else
        sv_menu_v90_server(menu);
    sv_default_info0(i0);
    sv_default_d0(d0, (int)mp);
    d0[4] = 1;                              /* up3429: the client may pick 3429 baud upstream (33600) */
    sc->sess = sv_sess_new(1, menu, i0, d0, 4000.0, 4000);
    if (!sc->sess)
        return;
    sv_sess_set_up_max(sc->sess, sc->cfg.up_max);
    sv_sess_set_down_max(sc->sess, sc->cfg.down_max);
    sv_sess_set_v34_auto(sc->sess, 1);
    if (sc->cfg.v42)
        sv_sess_set_v42(sc->sess, sc->cfg.v42bis ? 2 : 1);
    slog(sc, LOG_INFO, "SoftV90 answering: %s, INFO0d max power %.1f dBm0, gain %g%s%s",
         sc->cfg.v34_only ? "V.34 only (V.90 not offered)" : "V.90 server", -0.5 - 0.5 * (double)mp, sc->cfg.gain,
         sc->cfg.down_max ? ", downstream cap set" : "",
         sc->cfg.v42 ? (sc->cfg.v42bis ? ", V.42 + V.42bis" : ", V.42 on") : "");
}

/* we end the call (stop, call limit): in data mode clear it down first
 * (V.34 11.7) so the client hangs up cleanly. 1 = go now. */
static int ending(softcall *sc, const char *why)
{
    if (!sc->ending) {
        sc->ending = 1;
        sc->end_n = sc->n;
        snprintf(sc->why, sizeof sc->why, "%s", why);
        if (!(sc->sess && sc->data && !sc->ended && (sc->stage == 4 || sc->stage == 5)))
            return 1;
        sc->clearing = 1;
    }
    if (!sc->clearing)
        return 1;
    if (!sc->clear_started) {
        sc->clear_started = sv_sess_cleardown(sc->sess);
        if (sc->clear_started)
            slog(sc, LOG_INFO, "ending the call (%s): cleardown to the client", sc->why);
    }
    if (sc->n - sc->end_n > CLEAR_TMO) {
        slog(sc, LOG_INFO, "cleardown not acknowledged in time: hanging up anyway");
        return 1;
    }
    return 0;
}

static void dsp_main(void *a)
{
    softcall *sc = a;
    double rx[BLOCK], out[BLOCK], tx[BLOCK];
    unsigned answer_n = (unsigned)((uint64_t)sc->cfg.answer_delay_ms * FS / 1000);
    const char *far_end = NULL;
    int i, rt = plat_thread_realtime();
    size_t dropped;

    slog(sc, LOG_INFO, "Softmodem started%s; answering in %.1f s", rt ? " (real-time priority)" : "",
         sc->cfg.answer_delay_ms / 1000.0);
    if (sc->line.drop_backlog && (dropped = sc->line.drop_backlog(sc->line.ctx)))
        slog(sc, LOG_INFO, "dropped %.0f ms of queued adapter audio (before the first block) so it adds no delay",
             dropped * 1000.0 / FS);
    for (;;) {
        int r = sc->line.read(sc->line.ctx, rx, BLOCK, 2000);
        if (r < 0) {
            far_end = sc->line.ended ? sc->line.ended(sc->line.ctx) : NULL;
            snprintf(sc->why, sizeof sc->why, "%s", far_end ? far_end : "line stream ended");
            if (!far_end)
                far_end = "";
            break;
        }
        if (r == 0) {
            snprintf(sc->why, sizeof sc->why, "no audio from the line for 2 s");
            break;
        }
        if (!sc->sess && sc->n >= (long)answer_n) {
            if (sc->line.drop_backlog && (dropped = sc->line.drop_backlog(sc->line.ctx)))
                slog(sc, LOG_INFO, "dropped %.0f ms of queued adapter audio (at the answer) so it adds no delay",
                     dropped * 1000.0 / FS);
            new_session(sc);
            if (!sc->sess) {
                snprintf(sc->why, sizeof sc->why, "out of memory for the softmodem");
                break;
            }
            sc->answer_n = sc->n;
        }
        if (sc->sess) {
            uint64_t t0 = plat_now_ms(), dt;
            sv_sess_run(sc->sess, rx, out, BLOCK);
            dt = plat_now_ms() - t0;
            if (dt > sc->run_ms_max)
                sc->run_ms_max = dt;
            if (dt > 5)
                sc->blocks_slow++;
            for (i = 0; i < BLOCK; i++)
                tx[i] = out[i] * sc->cfg.gain;
        } else {
            memset(tx, 0, sizeof tx);
        }
        sc->line.write(sc->line.ctx, tx, BLOCK);
        sc->n += BLOCK;
        if (!sc->sess) {
            if (LD(sc->stop)) {             /* before the answer: nothing to clear down */
                snprintf(sc->why, sizeof sc->why, "%s", sc->stop_why);
                break;
            }
            continue;
        }
        check(sc);
        data_io(sc);
        auto_reneg(sc);
        report(sc);
        if (sc->ended && sc->end_at == 0)
            sc->end_at = sc->n;
        if (sc->end_at && sc->n - sc->end_at > FS / 2) {
            if (sc->clearing)
                slog(sc, LOG_INFO, "cleardown complete after %.2f s", (sc->n - sc->end_n) / (double)FS);
            break;                              /* sc->why: ours if we were ending, else the session's */
        }
        if (sc->cfg.max_secs && !sc->ending && sc->n - sc->answer_n > (long)sc->cfg.max_secs * FS) {
            char why[64];
            snprintf(why, sizeof why, "%u s call limit reached", sc->cfg.max_secs);
            if (ending(sc, why))
                break;
        } else if (!sc->ending && sc->data_eof) {
            if (ending(sc, "PPP ended"))
                break;
        } else if (!sc->ending && LD(sc->stop)) {
            if (ending(sc, sc->stop_why))
                break;
        } else if (sc->ending && ending(sc, sc->why)) {
            break;
        }
    }
    ST(sc->carrier, 0);
    if (!far_end && sc->line.hang_up)
        sc->line.hang_up(sc->line.ctx, "call over");
    if (sc->sess) {
        long q[2] = { 0, 0 };
        if (sc->stage == 4 || sc->stage == 5)
            sv_sess_txq(sc->sess, q);
        slog(sc, LOG_INFO, "SoftV90: %lu bytes upstream, %lu bytes queued downstream, %ld sent%s",
             sc->up_bytes, sc->down_bytes, q[1], sc->up_dropped ? " (some upstream dropped: PPP side not reading)" : "");
        slog(sc, LOG_INFO, "softmodem timing: slowest 10 ms block took %u ms, %lu blocks over 5 ms",
             (unsigned)sc->run_ms_max, sc->blocks_slow);
        sv_sess_free(sc->sess);
        sc->sess = NULL;
    }
    slog(sc, LOG_INFO, "call ended: %s", sc->why);
    snprintf(sc->end_why, sizeof sc->end_why, "%s", sc->why);
    ST(sc->done, 1);
}

/* ------------------------------------------------------------------ owner API */

softcall *softcall_start(const softcall_cfg *cfg, const softline *line, plat_sock data)
{
    softcall *sc = calloc(1, sizeof *sc);
    if (!sc)
        return NULL;
    sc->cfg = *cfg;
    if (!sc->cfg.up_max)
        sc->cfg.up_max = 14;
    if (sc->cfg.gain <= 0)
        sc->cfg.gain = 1.4;
    if (!sc->cfg.answer_delay_ms)
        sc->cfg.answer_delay_ms = 2500;
    if (!sc->cfg.max_queue)
        sc->cfg.max_queue = 512;
    sc->line = *line;
    sc->sock = data;
    sc->stage = -1;
    sc->p4_seen_state = -1;
    sc->th = plat_thread_start(dsp_main, sc);
    if (!sc->th) {
        free(sc);
        return NULL;
    }
    return sc;
}

int softcall_carrier(void *sc)
{
    return LD(((softcall *)sc)->carrier);
}

int softcall_done(softcall *sc)
{
    return LD(sc->done);
}

void softcall_stop(softcall *sc, const char *why)
{
    if (LD(sc->stop))
        return;
    snprintf(sc->stop_why, sizeof sc->stop_why, "%s", why ? why : "stopped");
    ST(sc->stop, 1);
}

int softcall_drain(softcall *sc)
{
    unsigned r = sc->log_r, w = LD(sc->log_w), lost;
    for (; r != w; r++) {
        logent *e = &sc->logq[r & (LOGQ - 1)];
        if (e->level != STATUS_ENT)
            dpc_log(e->level, "%s", e->msg);
        else if (sc->cfg.status)
            sc->cfg.status(sc->cfg.ctx, e->msg, e->val);
        ST(sc->log_r, r + 1);
    }
    lost = __atomic_exchange_n(&sc->log_lost, 0, __ATOMIC_RELAXED);
    if (lost)
        dpc_log(LOG_WARN, "softmodem: %u log lines lost (log too slow)", lost);
    return 50;
}

void softcall_finish(softcall *sc, char *why, size_t whylen)
{
    if (!sc)
        return;
    plat_thread_join(sc->th);
    softcall_drain(sc);
    if (why && whylen)
        snprintf(why, whylen, "%s", sc->end_why);
    free(sc);
}

/* ------------------------------------------------------------------ the phone adapter as the line */

static int ata_read(void *ctx, double *rx, int n, int timeout_ms)
{
    sip_t *s = ctx;
    uint8_t b[BLOCK];
    uint64_t t0 = plat_now_ms();
    int i;
    if (n > BLOCK)
        n = BLOCK;
    for (;;) {
        plat_pollent e[4];
        size_t k;
        int to, left;
        if (s->state == SIP_IDLE)
            return -1;
        if (rtp_read(&s->rtp, b, (size_t)n) == (size_t)n) {
            for (i = 0; i < n; i++)
                rx[i] = softcall_ulaw_decode(b[i]);
            return n;
        }
        left = timeout_ms - (int)(plat_now_ms() - t0);
        if (left <= 0)
            return 0;
        to = left;
        k = sip_poll_fill(s, e, 4, &to);
        plat_poll(e, k, to);
        sip_poll_done(s, e, k, plat_now_ms());
    }
}

static void ata_write(void *ctx, const double *tx, int n)
{
    sip_t *s = ctx;
    uint8_t b[BLOCK];
    int i;
    if (n > BLOCK)
        n = BLOCK;
    for (i = 0; i < n; i++)
        b[i] = softcall_ulaw_encode(tx[i]);
    if (s->state != SIP_IDLE)
        rtp_write(&s->rtp, b, (size_t)n);
}

static const char *ata_ended(void *ctx)
{
    static char buf[128];           /* one call at a time: the DSP thread only */
    sip_t *s = ctx;
    if (s->state != SIP_IDLE)
        return NULL;
    /* "Dreamcast hung up" is the shared wording for a normal end (the GUI
     * keys on it); anything else the adapter reports is a real problem */
    if (!strcmp(s->ended_why, "caller hung up") || !strcmp(s->ended_why, "caller cancelled"))
        snprintf(buf, sizeof buf, "Dreamcast hung up (ATA: %s)", s->ended_why);
    else
        snprintf(buf, sizeof buf, "ATA ended the call (%s)", s->ended_why[0] ? s->ended_why : "unknown");
    return buf;
}

static size_t ata_drop_backlog(void *ctx)
{
    sip_t *s = ctx;
    if (rtp_backlog(&s->rtp) <= 2 * BLOCK)  /* sipline.py MAX_BACKLOG */
        return 0;
    return rtp_flush(&s->rtp);
}

static void ata_hang_up(void *ctx, const char *why)
{
    sip_t *s = ctx;
    if (s->state != SIP_IDLE)
        sip_hang_up(s, why);
}

void softline_ata(softline *out, sip_t *sip)
{
    memset(out, 0, sizeof *out);
    out->ctx = sip;
    out->read = ata_read;
    out->write = ata_write;
    out->ended = ata_ended;
    out->drop_backlog = ata_drop_backlog;
    out->hang_up = ata_hang_up;
}
