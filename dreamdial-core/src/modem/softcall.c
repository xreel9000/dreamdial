/* SPDX-License-Identifier: MPL-2.0 */
/* softcall.c - see softcall.h. Ported from src/hw/line.py (LineEngine,
 * SoftV90Link) and pppbridge.py's reports; the wording of the log lines is
 * kept so the analysis tools and the live view read both engines. */
#include "softcall.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#include "../app/log.h"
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

/* audio kept around each short gap of a line.zero_gaps modem (hiccup_put) */
#define HIC_MAX 8                   /* per call */
#define HIC_PRE (10 * FS)
#define HIC_LEN (35 * FS)
#define HIC_RUN_MIN 40              /* zero samples: the Apple modem's gap is 72 (81 as it sends them) */
#define HIC_RUN_MAX (FS / 10)       /* longer = the line is off, not a gap */

typedef struct {
    int16_t *rx, *tx;               /* HIC_LEN samples each, inside softcall.hic_mem */
    size_t len, gap;                /* samples kept; where the gap starts */
    double at;                      /* the same, s into the call */
} hiccup;

struct softcall {
    softcall_cfg cfg;
    softline line;
    plat_sock sock;                 /* our end of the sockpair to link.c */
    plat_thread *th;
    void *sess;

    /* shared (atomics) */
    int carrier, done, stop;
    char stop_why[96];              /* written before stop */
    char end_why[160];              /* written before ended_set */
    int ended_set;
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
    /* recovery(): the V.42 counters at the start of the 5 s window, what they said, what we did */
    long rc_next, rc_v[32];
    int rc_have, rc_bad, rc_dead, rc_steps, rc_ups, rc_told;
    long rc_last, rc_clean;         /* sample of the last step; the line has been fine since */
    double rc_snr;                  /* lowest upstream SNR since the last change */
    int up_lim, down_lim;           /* limits after trouble: x 2400, bit/s (0 = the settings') */
    int quick;                      /* retrains in a row, each less than QUICK_RT after the last data mode */
    long rt_data_n;                 /* sample data mode last came up */
    /* totals (totals()) */
    int tot_rt_ours, tot_rt, tot_reneg;
    double tot_snr;
    long tot_down0;
    /* 5 s report */
    long rep_next, trk_next;
    long guard_seen, guard_giveups;
    long slip_seen, slip_fixed;     /* audio dropouts (slip.h) */
    /* DSP timing */
    uint64_t run_ms_max;
    unsigned long blocks_slow;
    char why[160];
    int up_shown;                   /* the speed status has the upstream */
    /* step logs (line.py _check / _check_v34 / _log_reneg, pppbridge.py V.42) */
    long v34_seen, rn_seen, v42_seen, p4t_seen;
    int dead_link;                /* V.42 failed: end the call (sc->why says how) */
    int peer_disc;                /* V.42 released by the client's DISC: it hung up properly */
    /* the last cfg.ring_secs of line audio (softcall_save) */
    int16_t *ring_rx, *ring_tx;
    size_t ring_cap, ring_w, ring_len;
    long ring_n;                    /* samples put in the ring so far */
    long ring_pub;                  /* the same for the full_wav writer, once per block */
    plat_thread *full_th;           /* writes cfg.full_wav (full_main) */
    int full_quit, full_err;        /* full_err: 1 = could not write, 2 = fell behind the ring */
    int16_t *hic_mem;               /* NULL = not kept */
    hiccup hic[HIC_MAX];
    int hic_n, hic_full;
    unsigned zrun;                  /* zero samples in a row, up to now */
    int forced;                     /* the --retrain-at / --reneg-at test has fired */
    int reneg_asked;                /* we asked for the renegotiation under way (not the Dreamcast) */
    /* cfg.step_down_retrain */
    int sd_pending, sd_count;
    long sd_from, sd_to, sd_last;
    int stopped;                    /* in data mode but the line isn't moving data (retrain, renegotiation) */
    unsigned long stale;            /* downstream bytes thrown away while it was stopped */
    /* modem speaker (cfg.listen) */
    int spk_fd, spk_done;           /* spk_fd: 0+ = open (Windows: spk_h is the pipe) */
#ifdef _WIN32
    HANDLE spk_h;
    int spk_pad;                    /* a full pipe took half a sample: one byte owed */
#endif
    long spk_retry;
    softcall_spk_level spk_lv;
    long calm_next, calm_good;      /* line.calm: next look, last time the call was healthy */
    double calm_snr;                /* the best upload SNR since the line last trained */
    int calm;
    long drop_n;                    /* cfg.drop_every: sample count of the last fake dropout */
    int shift_skip;                 /* cfg.shift_ms: playback samples still to leave out */
    long shift_back;
    int drop_zeros, drop_lost;      /* what is left of it */
    long report_n;                  /* line.report: sample count of the last one */
};

static void sstatus(softcall *sc, const char *key, const char *fmt, ...);
static void slog(softcall *sc, int level, const char *fmt, ...);

/* "45333 / 28800 bit/s (V.90)": the Python engine's form plus the standard the
 * call is in; "?" until the upstream is up. after: NULL = the status only (a
 * renegotiation says the new speed in its own line), else what follows the
 * standard on the CONNECT line ("", ", after retrain"). */
static void speed(softcall *sc, const char *std, const char *after)
{
    char up[24] = "?", d[24], u[24];
    if (sc->up_rate > 0) {
        snprintf(up, sizeof up, "%ld", sc->up_rate);
        sc->up_shown = 1;
    }
    sstatus(sc, "speed", "%ld / %s bit/s (%s)", sc->down_rate, up, std);
    if (sc->up_rate > 0 && after)   /* a modem-style result line, easy to spot in the log */
        slog(sc, LOG_INFO, "CONNECT %s / %s bit/s (%s%s)", dpc_num(sc->down_rate, d, sizeof d),
             dpc_num(sc->up_rate, u, sizeof u), std, after);
}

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
    slog(sc, LOG_TECH, "SoftV90: call over: %s", why);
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

/* what the client asked for at the start of the call, for comparing calls (detailed log only) */
static void requests(softcall *sc, int from, int to)
{
    static const char *const cp[] = { "CPt: ", "CP: " };
    char b[LOGLEN - 40];
    for (int k = from; k <= to; k++)
        if (sv_sess_requests(sc->sess, k, b, sizeof b))
            slog(sc, LOG_DEBUG, "SoftV90: request: %s%s", k >= 5 ? cp[k - 5] : "", b);
}

static long cp_rate(void *p4)
{
    int p[SV_CP_N];
    static uint8_t masks[12 * 128];  /* DSP thread only */
    if (!sv_p4d_cp(p4, 1, p, masks))
        return 0;
    return (long)((p[SV_CP_DRN] + (p[SV_CP_IS_CP] ? 20 : 8)) * 8000.0 / 6.0 + 0.5);
}

/* V.42 (pppbridge.py on_block): its phase as it changes, for the GUI log */
static void v42_log(softcall *sc)
{
    static const char *const phases[] = { "detect", "estab", "data", "async", "down" };
    static const char *const rel[] = { "", "DISC received", "N400 retries", "DM", "FRMR", "establishment failed",
                                       "V.42bis C-ERROR" };
    long v[32];
    if (!sc->cfg.v42)
        return;
    sv_sess_v42_info(sc->sess, v);
    if (v[0] < 0 || v[0] > 4 || v[0] == sc->v42_seen)
        return;
    sc->v42_seen = v[0];
    if (v[0] == 1)
        slog(sc, LOG_DEBUG, "V.42: estab (ODP seen / flags: LAPM starting)");
    else if (v[0] == 2 && (v[24] || v[25]))
        slog(sc, LOG_TECH, "V.42: LAPM connected, N401 %ld/%ld, k %ld/%ld, V.42bis %s%s%s N2 %ld N7 %ld",
             v[1], v[2], v[3], v[4], v[24] ? "down" : "", v[24] && v[25] ? "+" : "", v[25] ? "up" : "", v[26], v[27]);
    else if (v[0] == 2)
        slog(sc, LOG_TECH, "V.42: LAPM connected, N401 %ld/%ld, k %ld/%ld, no compression", v[1], v[2], v[3], v[4]);
    else if (v[0] == 3)
        slog(sc, LOG_TECH, "V.42: none from the Dreamcast, plain async");
    else if (v[0] == 4)
    {
        ST(sc->peer_disc, v[19] == 1);
        slog(sc, LOG_INFO, "V.42: down - released: %s", v[19] >= 0 && v[19] <= 6 ? rel[v[19]] : "?");
        /* the link is gone for good and no data can move any more: a real modem hangs up here. After
         * the client's DISC it is the one that hangs up */
        if (v[19] != 1 && !LD(sc->stop) && !sc->ending) {
            sc->dead_link = 1;
            snprintf(sc->why, sizeof sc->why, "Error correction with the Dreamcast failed (%s)",
                     v[19] == 2 ? "it stopped answering" : v[19] == 3 || v[19] == 4 ? "it reported a link error"
                     : v[19] == 6 ? "compression out of step" : "could not be set up");
        }
    }
    else
        slog(sc, LOG_DEBUG, "V.42: %s", phases[v[0]]);
}

/* the 5 s V.42 counters (pppbridge.py) */
static void v42_report(softcall *sc)
{
    long v[32];
    if (!sc->cfg.v42)
        return;
    sv_sess_v42_info(sc->sess, v);
    if (v[0] < 0)
        return;
    slog(sc, LOG_DEBUG, "V.42: frames ok %ld / bad %ld, I sent %ld (+%ld again) / received %ld, REJ sent %ld / "
         "received %ld, T401 %ld, bytes in %ld out %ld; line bytes in %ld out %ld",
         v[5], v[6], v[7], v[9], v[8], v[10], v[11], v[12], v[14], v[15], v[29], v[28]);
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
    /* phase 4 steps of a training (first or after a retrain): what we send, and whether the client's
     * CPt / CP got through. A client that retrains ~2 s into phase 4 and no "CPt received" = we never
     * decoded its CPt, so we stayed on Ri and never sent Ri-bar / TRN2d / MP. */
    if (!pi[SV_P4_RENEGS] && pi[SV_P4_STATE] != SV_P4_DATA) {
        static const char *const st[] = { "Ri", "Ri-bar", "TRN2d", "MP", "Ed", "B1d", "data", "failed", "Rd", "Rd-bar",
                                          "silence", "Rt", "Rt-bar" };
        long key = (pi[SV_P4_STATE] & 255) | (pi[SV_P4_CPT_OK] > 0) << 8 | (pi[SV_P4_CP_OK] > 0) << 9 |
                   (pi[SV_P4_CPP_AT] > 0) << 10 | (pi[SV_P4_E_AT] > 0) << 11;
        if (key != sc->p4t_seen) {
            long was = sc->p4t_seen < 0 ? 0 : sc->p4t_seen;
            if ((sc->p4t_seen < 0 || (was & 255) != (key & 255)) && pi[SV_P4_STATE] >= 0 && pi[SV_P4_STATE] <= 12)
                slog(sc, LOG_DEBUG, "SoftV90: phase 4: sending %s", st[pi[SV_P4_STATE]]);
            if ((key & 256) && !(was & 256)) {
                int cp[SV_CP_N];
                static uint8_t masks[12 * 128];
                if (sv_p4d_cp(p4, 0, cp, masks) > 0)
                    slog(sc, LOG_DEBUG, "SoftV90: phase 4: client CPt received (drn %d)", cp[SV_CP_DRN]);
                else
                    slog(sc, LOG_DEBUG, "SoftV90: phase 4: client CPt received");
            }
            if ((key & 512) && !(was & 512))
                slog(sc, LOG_DEBUG, "SoftV90: phase 4: client CP received (it accepted our TRN2d)");
            if ((key & 1024) && !(was & 1024))
                slog(sc, LOG_DEBUG, "SoftV90: phase 4: client CP' received (it accepted our MP)");
            if ((key & 2048) && !(was & 2048))
                slog(sc, LOG_DEBUG, "SoftV90: phase 4: client E received");
            sc->p4t_seen = key;
        }
    } else if (pi[SV_P4_STATE] == SV_P4_DATA)
        sc->p4t_seen = -1;              /* the next training logs from its first step */
    /* rate renegotiation progress */
    if (pi[SV_P4_RENEGS] != sc->reneg_seen) {
        if (pi[SV_P4_RENEGS] > sc->reneg_seen) {   /* (a retrain may start the count again) */
            sc->tot_reneg += !sc->ending;
            slog(sc, LOG_DEBUG, "SoftV90: rate renegotiation #%ld started (sending Rd)", pi[SV_P4_RENEGS]);
            sstatus(sc, "renegotiation", "%ld", pi[SV_P4_RENEGS]);
        }
        sc->reneg_seen = pi[SV_P4_RENEGS];
    }
    if (pi[SV_P4_RENEGS]) {                 /* renegotiation steps (line.py _log_reneg) */
        static const char *const st[] = { "Ri", "Ri-bar", "TRN2d", "MP", "Ed", "B1d", "data", "failed", "Rd", "Rd-bar",
                                          "silence", "Rt", "Rt-bar" };
        long key = pi[SV_P4_STATE] | (pi[SV_P4_CPP_AT] > 0) << 8 | (pi[SV_P4_E_AT] > 0) << 9;
        if (key != sc->rn_seen && sc->rn_seen >= 0 && pi[SV_P4_STATE] != SV_P4_DATA) {
            if ((sc->rn_seen & 255) != pi[SV_P4_STATE] && pi[SV_P4_STATE] >= 0 && pi[SV_P4_STATE] <= 12)
                slog(sc, LOG_DEBUG, "SoftV90: renegotiation: sending %s", st[pi[SV_P4_STATE]]);
            if ((key & 256) && !(sc->rn_seen & 256))
                slog(sc, LOG_DEBUG, "SoftV90: renegotiation: CP' received (the client accepted our MP)");
            if ((key & 512) && !(sc->rn_seen & 512))
                slog(sc, LOG_DEBUG, "SoftV90: renegotiation: E received");
        }
        sc->rn_seen = key;
    }
    if (pi[SV_P4_STATE] == SV_P4_DATA && sc->p4_seen_state != SV_P4_DATA && sc->data && pi[SV_P4_RENEGS] &&
        sc->data_rt == rt) {
        long was = sc->down_rate;
        char a[24], b[24];
        sc->down_rate = cp_rate(p4);
        if (sc->ending) {               /* our cleardown goes through a renegotiation: not news */
            slog(sc, LOG_DEBUG, "SoftV90: renegotiation #%ld DONE (cleardown)", pi[SV_P4_RENEGS]);
        } else {
            const char *who = sc->reneg_asked ? "we asked" : "the Dreamcast asked";
            if (was > 0 && was != sc->down_rate)
                slog(sc, LOG_WARN, "Renegotiation: %s -> %s bit/s (%s)", dpc_num(was, a, sizeof a),
                     dpc_num(sc->down_rate, b, sizeof b), who);
            else
                slog(sc, LOG_WARN, "Renegotiation: still %s bit/s (%s)", dpc_num(sc->down_rate, b, sizeof b), who);
            slog(sc, LOG_TECH, "SoftV90: rate renegotiation #%ld DONE, back in data mode", pi[SV_P4_RENEGS]);
        }
        sc->reneg_asked = 0;
        if (sc->cfg.step_down_retrain && !sc->ending && was > 0 && sc->down_rate < was) {
            sc->sd_pending = 1;
            sc->sd_from = was;
            sc->sd_to = sc->down_rate;
        }
        if (!sc->ending)
            speed(sc, "V.90", NULL);
    }
    sc->p4_seen_state = (int)pi[SV_P4_STATE];
    if (pi[SV_P4_STATE] != SV_P4_DATA)
        return;
    sv_p4d_up_info(p4, up);
    if (sc->data && sc->data_rt != rt) {
        sc->data_rt = rt;
        sc->rt_data_n = sc->n;
        sc->down_rate = cp_rate(p4);
        if (up[SV_UP_ON] > 0)
            sc->up_rate = (long)up[SV_UP_RATE];
        /* the upstream decoder may not be on yet: show the rate the CONNECT line shows */
        slog(sc, LOG_TECH, "SoftV90: back in DATA MODE after retrain #%ld, receive SNR at MP %.1f dB -> up to %.0f bit/s",
             rt, up[SV_UP_MP_SNR], up[SV_UP_SNR_CAP] * 2400);
        speed(sc, "V.90", ", after retrain");
    }
    if (!sc->data) {
        sc->data = 1;
        sc->data_rt = rt;
        sc->rt_data_n = sc->n;
        sc->data_n = sc->n;
        sc->down_rate = cp_rate(p4);
        sc->up_rate = up[SV_UP_ON] > 0 ? (long)up[SV_UP_RATE] : 0;
        {
            int cp[SV_CP_N];
            static uint8_t masks[12 * 128];
            if (sv_p4d_cp(p4, 1, cp, masks) > 0)
                slog(sc, LOG_DEBUG, "SoftV90: client CP: drn %d (%s)", cp[SV_CP_DRN], cp[SV_CP_IS_CP] ? "CP" : "CPt");
        }
        requests(sc, 5, 6);
        /* the speeds are on the CONNECT line (the upstream receiver may start a moment later) */
        slog(sc, LOG_TECH, "SoftV90: DATA MODE, receive SNR at MP %.1f dB -> up to %.0f bit/s",
             up[SV_UP_MP_SNR], up[SV_UP_SNR_CAP] * 2400);
        speed(sc, "V.90", "");
        ST(sc->carrier, 1);
    } else if (!sc->up_shown && up[SV_UP_ON] > 0 && up[SV_UP_RATE] > 0) {
        sc->up_rate = (long)up[SV_UP_RATE];   /* the upstream came up after data mode */
        speed(sc, "V.90", "");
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
    {                                       /* V.34 steps (line.py _check_v34) */
        static const char *const ts[] = { "SIL", "S", "SBAR", "PP", "TRN", "J", "WAIT", "S4", "SBAR4", "JP", "TRN4",
                                          "MP", "E", "B1", "DATA", "FAILED" };
        long key = v[SV_V34_TSTATE] | (v[3] != 0) << 8 | (v[4] != 0) << 9 | (v[5] != 0) << 10 | (v[6] != 0) << 11 |
                   (v[7] != 0) << 12;
        if (key != sc->v34_seen) {
            if (sc->v34_seen < 0 || (sc->v34_seen & 255) != v[SV_V34_TSTATE])
                slog(sc, LOG_DEBUG, "SoftV90: V.34: we send %s", v[SV_V34_TSTATE] >= 0 && v[SV_V34_TSTATE] <= 15
                     ? ts[v[SV_V34_TSTATE]] : "?");
            if ((key & 256) && !(sc->v34_seen > 0 && (sc->v34_seen & 256)))
                slog(sc, LOG_DEBUG, "SoftV90: V.34: client J (%ld-point phase 4 asked of us)", v[3]);
            if ((key & 1024) && !(sc->v34_seen > 0 && (sc->v34_seen & 1024)))
                slog(sc, LOG_DEBUG, "SoftV90: V.34: client MP: max %ld up / %ld down", (v[31] >> 8) * 2400,
                     (v[31] & 255) * 2400);
            if ((key & 4096) && !(sc->v34_seen > 0 && (sc->v34_seen & 4096)))
                slog(sc, LOG_DEBUG, "SoftV90: V.34: client E");
            sc->v34_seen = key;
        }
    }
    if (v[SV_V34_RENEGS] != sc->v34_renegs) {
        sc->tot_reneg += v[SV_V34_RENEGS] > sc->v34_renegs && !sc->ending;
        sc->v34_renegs = v[SV_V34_RENEGS];
        char a[24], b[24], c[24], d[24];
        slog(sc, LOG_WARN, "Renegotiation: %s / %s -> %s / %s bit/s (%s)", dpc_num(sc->down_rate, a, sizeof a),
             dpc_num(sc->up_rate, b, sizeof b), dpc_num(v[SV_V34_RATE_TX], c, sizeof c),
             dpc_num(v[SV_V34_RATE_RX], d, sizeof d), sc->reneg_asked ? "we asked" : "the Dreamcast asked");
        slog(sc, LOG_TECH, "SoftV90: V.34 renegotiation #%ld DONE, back in data mode", v[SV_V34_RENEGS]);
        sc->reneg_asked = 0;
        sc->down_rate = v[SV_V34_RATE_TX];
        sc->up_rate = v[SV_V34_RATE_RX];
        speed(sc, "V.34", NULL);
    }
    if (v[SV_V34_TSTATE] != SV_V34_DATA || !v[SV_V34_UP_ON])
        return;
    sc->down_rate = v[SV_V34_RATE_TX];
    sc->up_rate = v[SV_V34_RATE_RX];
    if (sc->data && sc->data_rt != rt) {
        sc->data_rt = rt;
        sc->rt_data_n = sc->n;
        slog(sc, LOG_TECH, "SoftV90: back in V.34 DATA MODE after retrain #%ld, receive SNR %.1f dB", rt,
             v[SV_V34_SNR_NOW] / 100.0);
        speed(sc, "V.34", ", after retrain");
    } else if (!sc->data) {
        sc->data = 1;
        sc->data_rt = rt;
        sc->rt_data_n = sc->n;
        sc->data_n = sc->n;
        slog(sc, LOG_TECH, "SoftV90: DATA MODE (V.34), receive SNR %.1f dB", v[SV_V34_SNR_NOW] / 100.0);
        speed(sc, "V.34", "");
        ST(sc->carrier, 1);
    }
}

/* the modes in a V.8 menu, "V.90, V.34, V.32bis"; the fax-only ones just with all */
static const char *v8_modes(const int m[SV_V8_N], int all, char *buf, size_t cap)
{
    static const struct { int item, fax; const char *name; } t[] = {
        { 1, 0, "V.34" }, { 3, 0, "V.32bis" }, { 4, 0, "V.22bis" }, { 8, 0, "V.26ter" }, { 9, 0, "V.26bis" },
        { 10, 0, "V.23" }, { 12, 0, "V.21" }, { 2, 1, "V.34 fax" }, { 5, 1, "V.17 fax" }, { 6, 1, "V.29 fax" },
        { 7, 1, "V.27ter fax" }, { 11, 1, "V.23 half-duplex" },
    };
    size_t i, len = 0;
    buf[0] = 0;
    if (m[SV_V8_HAS_PCM] && m[SV_V8_PCM_ANALOG])
        len = (size_t)snprintf(buf, cap, "V.90");
    for (i = 0; i < sizeof t / sizeof t[0]; i++)
        if ((m[SV_V8_MODN] >> t[i].item & 1) && (all || !t[i].fax) && len < cap)
            len += (size_t)snprintf(buf + len, cap - len, "%s%s", len ? ", " : "", t[i].name);
    return buf[0] ? buf : "no mode we know";
}

/* V.8 is over: one line with what the client offers and what was picked, or why it failed;
 * the raw exchange with -v */
static void v8_report(softcall *sc)
{
    long o[SV_V8R_N];
    int peer[SV_V8_N], sent[SV_V8_N], k, n;
    uint8_t oct[SV_V8_OCT];
    char m[160], j[160], hex[3 * SV_V8_OCT + 1] = "", why[160];
    n = sv_sess_v8_result(sc->sess, o, peer, sent, oct);
    if (o[SV_V8R_RESULT] == SV_V8_OK)
        slog(sc, LOG_TECH, "SoftV90: V.8 done: the client offers %s. Using %s", v8_modes(peer, 0, m, sizeof m),
             o[SV_V8R_V90] ? "V.90" : "V.34");
    for (k = 0; k < n; k++)
        snprintf(hex + 3 * k, sizeof hex - 3 * (size_t)k, " %02x", oct[k]);
    slog(sc, LOG_DEBUG, "SoftV90: V.8: heard the client for %ld ms during our answer tone, %ld clean CM, last one:%s",
         o[SV_V8R_HEARD_MS], o[SV_V8R_CMS], n ? hex : " none");
    if (o[SV_V8R_RESULT] != SV_V8_NO_CM)
        slog(sc, LOG_DEBUG, "SoftV90: V.8: CM: %s; V.42 %s; call type %d%s. Our JM: %s", v8_modes(peer, 1, m, sizeof m),
             peer[SV_V8_LAPM] ? "asked for" : "not mentioned", peer[SV_V8_CALLF],
             peer[SV_V8_CALLF] == SV_CALLF_DATA ? " (data)" : "", v8_modes(sent, 1, j, sizeof j));
    switch (o[SV_V8R_RESULT]) {
    case SV_V8_OK:
        return;
    case SV_V8_NO_CM:
        /* a whole CM lasts over 0.2 s: less than that was a click or an echo */
        snprintf(why, sizeof why, "V.8 failed: %s", o[SV_V8R_HEARD_MS] < 200 ? "no reply to our answer tone (no CM)"
                 : "heard the client, but its CM was damaged");
        break;
    case SV_V8_NO_CJ:
        snprintf(why, sizeof why, "V.8 failed: the client never confirmed our reply (no CJ)");
        break;
    default:
        if (peer[SV_V8_CALLF] != SV_CALLF_DATA)
            snprintf(why, sizeof why, "V.8 failed: not a data call (call type %d)", peer[SV_V8_CALLF]);
        else
            snprintf(why, sizeof why, "V.8 failed: no common mode, the client offers %.100s",
                     v8_modes(peer, 1, m, sizeof m));
    }
    sess_end(sc, why);
}

/* one speed step down each way after trouble; holds until the end of the call */
static void lower(softcall *sc, int up, int down)
{
    char a[24], b[24];
    if (up && sc->up_rate > 4800) {
        int want = (int)(sc->up_rate / 2400) - up;
        sc->up_lim = want < 2 ? 2 : want;
        sv_sess_limit_up(sc->sess, sc->up_lim);
    }
    if (down && sc->down_rate > (sc->stage == 5 ? 4800 : 28000)) {
        if (sc->stage == 5) {
            sc->down_lim = (int)sc->down_rate - down * 2400;
        } else {
            /* the Dreamcast takes about 3 steps less than the highest speed offered: lower the offer,
             * not the speed it chose */
            int from = sc->down_lim ? sc->down_lim : sc->cfg.down_max ? sc->cfg.down_max : 56000;
            if (from > sc->down_rate + 4000)
                from = (int)sc->down_rate + 4000;
            sc->down_lim = from - down * 8000 / 6 + 1;
            if (sc->down_lim < 28000)
                sc->down_lim = 28000;
        }
        sv_sess_set_down_max(sc->sess, sc->down_lim);
    }
    slog(sc, LOG_TECH, "SoftV90: speed limits from now on: download %s, upload %s bit/s",
         sc->down_lim ? dpc_num(sc->down_lim, a, sizeof a) : "unchanged",
         sc->up_lim ? dpc_num(sc->up_lim * 2400L, b, sizeof b) : "unchanged");
}

/* A retrain comes back with the speeds it had, and if those were the trouble the next one follows:
 * from the second quick one on we offer less, and after QUICK_MAX the call ends with a reason. */
#define QUICK_RT (30L * FS)
#define QUICK_MAX 6
static void quick_retrain(softcall *sc, int theirs)
{
    sc->tot_rt++;
    sc->tot_rt_ours += !theirs;
    if (!sc->data || sc->ending)
        return;
    /* (rt_data_n = 0: this one never got back to data mode either) */
    sc->quick = !sc->rt_data_n || sc->n - sc->rt_data_n < QUICK_RT ? sc->quick + 1 : 0;
    sc->rt_data_n = 0;
    if (sc->cfg.no_auto_reneg)
        return;
    if (sc->quick >= QUICK_MAX) {
        char why[96];
        snprintf(why, sizeof why, "The line is too bad: %d retrains in a row did not help", sc->quick);
        sess_end(sc, why);
    } else if (sc->quick >= 2)
        lower(sc, 1, 2);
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
        if (sc->stage <= 0 && st > 0)
            v8_report(sc);
        sc->stage = st;
        if (st == 4)
            sc->guard_seen = sc->guard_giveups = 0;     /* a new receiver after a full retrain */
        if (st == 1 || st == 3 || st == 4)
            slog(sc, LOG_DEBUG, "SoftV90: phase %ld: %s", st == 1 ? 2L : st, stage_names[st]);
        else if (st == 5) {
            static const int sym[] = { 2400, 2743, 2800, 3000, 3200, 3429 };
            long v[SV_V34_INFO_N];
            sv_v34p_info(sv_sess_v34(sc->sess), v);
            slog(sc, LOG_DEBUG, "SoftV90: %s: we send %d baud on %.0f Hz, client %d baud on %.0f Hz", stage_names[5],
                 v[32] >= 0 && v[32] < 6 ? sym[v[32]] : 0, v[34] / 10.0, v[33] >= 0 && v[33] < 6 ? sym[v[33]] : 0,
                 v[35] / 10.0);
        }
        sc->p3_seen = -1;
        if (st == 4)
            requests(sc, 0, 4);
    }
    if (st == 3) {                          /* phase 3 step by step (line.py: where its ~8.6 s go) */
        static const char *const we[] = { "rx", "wait", "Sd", "Sd-bar", "TRN1d", "Jd", "Jd'", "DIL", "DONE", "FAILED" };
        static const char *const cl[] = { "search", "S", "S-bar", "PP", "TRN", "Ja", "DONE" };
        long o[9];
        double d[1];
        sv_p3d_info(sv_sess_p3(sc->sess), o, d);
        if ((o[0] | o[6] << 8) != sc->p3_seen) {
            sc->p3_seen = o[0] | o[6] << 8;
            slog(sc, LOG_DEBUG, "SoftV90: phase 3: we send %s, client %s", o[0] >= 0 && o[0] <= 9 ? we[o[0]] : "?",
                 o[6] >= 0 && o[6] <= 6 ? cl[o[6]] : "?");
        }
    }
    if (rt != sc->retrains) {
        char buf[96];
        long e = i[SV_I_RETRAIN_ERR];
        sc->retrains = rt;
        quick_retrain(sc, i[SV_I_RETRAIN_CAUSE] == 1);
        if (!sc->ending)
            slog(sc, LOG_WARN, "Retrain: %s to train again. %s", i[SV_I_RETRAIN_CAUSE] == 1 ? "the Dreamcast asked"
                 : "we asked", sc->data ? "The connection pauses for about 15 s" : "Still connecting");
        if (i[SV_I_RETRAIN_CAUSE] == 1)
            slog(sc, LOG_TECH, "SoftV90: RETRAIN #%ld (the client asked): back to phase 2 on the same call%s",
                 rt, sc->data ? ", V.42 link kept" : "");
        else
            slog(sc, LOG_TECH, "SoftV90: RETRAIN #%ld (%s%s): back to phase 2 on the same call%s", rt,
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
    if (st == 1 && i[SV_I_STATUS] == 2) {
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
            if (ok)
                sc->reneg_asked = 1;
            slog(sc, LOG_INFO, "upstream collapsed (SNR %.1f dB, usually %.1f): asking for a rate renegotiation "
                 "to recover (%s)", snr, sc->ar_base, ok ? "requested" : "not possible now");
        }
    }
}

static int flowing(softcall *sc);

/* What a real server's modem does when the line goes bad and nobody else reacts (Cisco's MICA:
 * S19 / S32): judge it by V.42's own counters, every 5 s. Two bad windows in a row, then
 *  - a rate renegotiation, one step slower upstream if it's the upstream that breaks;
 *  - again within 3 minutes, or the client answers nothing: a full retrain, one step slower;
 *  - after RC_STEPS of those without 5 good minutes: leave it, V.42 ends the call if it dies.
 * Upload again faster: once per call, when the SNR has allowed 4,800 bit/s more for 3 minutes
 * (not for less: the Dreamcast may pick a lower download at any renegotiation).
 * On the 40 calls logged 2026-12-20..29 two windows in a row were bad only on calls in trouble. */
#define RC_STEPS 4
static void recovery(softcall *sc)
{
    long v[32], ok, bad, rej, t401;
    int up_bad, down_bad, done;
    const char *what;
    if (sc->cfg.no_auto_reneg || !sc->cfg.v42 || sc->ending || sc->ended || sc->n < sc->rc_next)
        return;
    if (!flowing(sc) || sc->v42_seen != 2) {
        sc->rc_have = sc->rc_bad = sc->rc_dead = 0;
        return;
    }
    sc->rc_next = sc->n + 5L * FS;
    sv_sess_v42_info(sc->sess, v);
    if (!sc->rc_have) {
        memcpy(sc->rc_v, v, sizeof v);
        sc->rc_have = 1;
        sc->rc_clean = sc->n;
        sc->rc_snr = 1e9;
        return;
    }
    ok = v[5] - sc->rc_v[5];
    bad = v[6] - sc->rc_v[6];
    rej = v[11] - sc->rc_v[11];
    t401 = v[12] - sc->rc_v[12];
    memcpy(sc->rc_v, v, sizeof v);
    up_bad = bad >= 5 && bad * 10 >= ok + bad;
    down_bad = rej >= 3;
    sc->rc_dead = t401 >= 2 && ok == 0 ? sc->rc_dead + 1 : 0;
    if (sc->stage == 4) {
        double up[SV_UP_N];
        sv_p4d_up_info(sv_sess_p4(sc->sess), up);
        if (up[SV_UP_ON] > 0 && up[SV_UP_SNR] < sc->rc_snr)
            sc->rc_snr = up[SV_UP_SNR];
    }
    if (!up_bad && !down_bad && !sc->rc_dead) {
        long rate = sc->up_rate / 2400;
        sc->rc_bad = 0;
        if (sc->n - sc->rc_clean > 300L * FS)
            sc->rc_steps = sc->rc_told = 0;
        if (sc->stage == 4 && !sc->rc_ups && !sc->up_lim && !sc->rc_steps && rate > 0 && sc->rc_snr < 1e8 &&
            sc->n - sc->rc_clean > 180L * FS) {
            double cfg3[4];
            int can;
            sv_sess_p3cfg(sc->sess, cfg3);
            can = sv_p4d_snr_rate(sc->rc_snr, cfg3[0]);
            if (can > sv_sess_up_ceiling(sc->sess))
                can = sv_sess_up_ceiling(sc->sess);
            if (can >= rate + 2) {
                sc->rc_ups++;
                sv_p4d_set_up_snr_floor(sv_sess_p4(sc->sess), sc->rc_snr);
                done = sv_sess_reneg(sc->sess);
                sc->reneg_asked = done;
                slog(sc, LOG_INFO, "The line allows a faster upload now (SNR at least %.1f dB): asking for %ld bit/s (%s)",
                     sc->rc_snr, can * 2400L, done ? "requested" : "not possible now");
            }
        }
        return;
    }
    sc->rc_clean = sc->n;
    sc->rc_snr = 1e9;
    if (++sc->rc_bad < 2)
        return;
    sc->rc_bad = 0;
    what = sc->rc_dead ? "The Dreamcast stopped answering" : up_bad ? "Upload keeps breaking" : "Download keeps breaking";
    if (sc->rc_steps >= RC_STEPS) {
        if (!sc->rc_told)
            slog(sc, LOG_WARN, "%s: already tried %d times, leaving the line as it is", what, RC_STEPS);
        sc->rc_told = 1;
        return;
    }
    if (sc->rc_dead || (sc->rc_steps && sc->n - sc->rc_last < 180L * FS)) {
        lower(sc, up_bad, down_bad);
        done = sv_sess_retrain(sc->sess);
        slog(sc, LOG_WARN, "%s: training the line again (%s)", what, done ? "started" : "not possible now");
    } else {
        if (up_bad)
            lower(sc, 1, 0);
        done = sv_sess_reneg(sc->sess);
        if (done)
            sc->reneg_asked = 1;
        slog(sc, LOG_WARN, "%s: asking for a rate renegotiation (%s)", what, done ? "requested" : "not possible now");
    }
    slog(sc, LOG_TECH, "SoftV90: last 5 s: V.42 frames ok %ld, bad %ld, REJ from the client %ld, T401 %ld", ok, bad, rej, t401);
    sc->rc_steps++;
    sc->rc_last = sc->n;
}

/* one line at the end of a call that reached data mode, for comparing calls */
static void totals(softcall *sc)
{
    long v[32], s = sc->data ? (sc->n - sc->data_n) / FS : 0;
    char a[24], b[24], snr[48] = "";
    if (!sc->data)
        return;
    sv_sess_v42_info(sc->sess, v);
    if (sc->tot_snr < 1e8)
        snprintf(snr, sizeof snr, ", lowest upload SNR %.1f dB", sc->tot_snr);
    slog(sc, LOG_TECH, "Call totals: %ld:%02ld in data mode, download %s -> %s bit/s, retrains %d (%d ours), "
         "renegotiations %d%s", s / 60, s % 60, dpc_num(sc->tot_down0, a, sizeof a), dpc_num(sc->down_rate, b, sizeof b),
         sc->tot_rt, sc->tot_rt_ours, sc->tot_reneg, snr);
    if (v[0] == 2 || v[0] == 4)
        slog(sc, LOG_TECH, "Call totals: V.42 frames received %ld, damaged %ld; sent %ld, sent again %ld", v[5], v[6],
             v[7], v[9]);
}

/* pppbridge.py's 5 s report (the same first words: tools grep them) */
static void report(softcall *sc)
{
    /* Log the triggering 10 ms block on the audio clock. A five-second
     * summary can put the burst after the client's loss of lock. */
    if (sc->data && sc->stage == 4) {
        long g[4];
        sv_p3rx_guard_info(sv_p4d_rx(sv_sess_p4(sc->sess)), g);
        if (g[0] > sc->guard_seen)
            slog(sc, LOG_DEBUG, "upstream burst guard: detected %ld burst(s) by call %.3f s "
                 "(total %ld, tap rollbacks %ld)", g[0] - sc->guard_seen, sc->n / (double)FS, g[0], g[1]);
        sc->guard_seen = g[0];
        if (g[2] > sc->guard_giveups)
            slog(sc, LOG_DEBUG, "upstream burst guard: longer than 0.5 s at call %.3f s (total %ld)",
                 sc->n / (double)FS, g[2]);
        sc->guard_giveups = g[2];
    }
    if (sc->data && sc->cfg.echo_tracking) {
        long d[4];
        sv_sess_slip_info(sc->sess, d);
        if (d[0] < sc->slip_seen)
            sc->slip_seen = sc->slip_fixed = 0;
        /* the frames broken by the dropout are no reason to train again (recovery()): it judges the
         * line from after the repair, or 6 s later when there is none */
        if (d[0] > sc->slip_seen) {
            slog(sc, LOG_DEBUG, "audio dropout at call %.1f s: looking for the lost samples", sc->n / (double)FS);
            sc->rc_have = sc->rc_bad = sc->rc_dead = 0;
            sc->rc_next = sc->n + 6L * FS;
        }
        if (d[1] > sc->slip_fixed) {
            sc->rc_next = sc->n + FS;
            slog(sc, LOG_DEBUG, "audio dropout repaired at call %.1f s: %ld samples were lost in receiving, %ld added in sending",
                 sc->n / (double)FS, d[2], d[3]);
        }
        sc->slip_seen = d[0];
        sc->slip_fixed = d[1];
    }
    if (!sc->data || sc->n < sc->rep_next)
        return;
    if (!sc->tot_down0)
        sc->tot_down0 = sc->down_rate;
    sc->rep_next = sc->n + 5L * FS;
    if (sc->cfg.echo_tracking && sc->n >= sc->trk_next) {
        double t[5];
        sc->trk_next = sc->n + 60L * FS;
        sv_sess_ec_track_info(sc->sess, t);
        slog(sc, LOG_DEBUG, "echo tracking: correction %.1f %% of the echo filter, %.0f blocks used, %.0f thrown away, "
             "%.0f resets", 100.0 * t[0], t[1], t[2], t[4]);
    }
    v42_report(sc);
    if (sc->stage == 5) {
        long v[SV_V34_INFO_N];
        sv_v34p_info(sv_sess_v34(sc->sess), v);
        if (v[SV_V34_SNR_NOW] / 100.0 < sc->tot_snr)
            sc->tot_snr = v[SV_V34_SNR_NOW] / 100.0;
        slog(sc, LOG_DEBUG, "upstream %ld bit/s: SNR %.1f dB; downstream %lu B, upstream %lu B",
             v[SV_V34_RATE_RX], v[SV_V34_SNR_NOW] / 100.0, sc->down_bytes, sc->up_bytes);
    } else if (sc->stage == 4) {
        void *p4 = sv_sess_p4(sc->sess);
        double up[SV_UP_N];
        sv_p4d_up_info(p4, up);
        if (up[SV_UP_ON] <= 0)
            return;
        if (up[SV_UP_SNR] < sc->tot_snr)
            sc->tot_snr = up[SV_UP_SNR];
        slog(sc, LOG_DEBUG, "upstream %.0f bit/s: SNR %.1f dB, shell errors %.0f, %.0f chars (no stop bit %.0f); "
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

/* Data actually moves on the line: data mode, and not inside a retrain or a
 * rate renegotiation (sc->data stays set through those: V.42 is kept).
 * line.py SoftV90Link.flowing(). */
static int flowing(softcall *sc)
{
    if (!sc->data || sc->retrains != sc->data_rt)
        return 0;
    if (sc->stage == 4) {
        long pi[SV_P4_INFO_N];
        sv_p4d_info(sv_sess_p4(sc->sess), pi);
        return pi[SV_P4_STATE] == SV_P4_DATA;
    }
    if (sc->stage == 5) {
        long v[SV_V34_INFO_N];
        sv_v34p_info(sv_sess_v34(sc->sess), v);
        return v[SV_V34_TSTATE] == SV_V34_DATA && v[SV_V34_UP_ON] && !v[SV_V34_RENEG];
    }
    return 0;
}

/* Test option (--retrain-at / --reneg-at): once per call, force_at seconds
 * after data mode first came up, ask for a full retrain (new echo canceller
 * and equaliser on both sides) or a rate renegotiation. Waits while the line
 * is already retraining / renegotiating. */
static void forced_test(softcall *sc)
{
    int ok;
    if (!sc->cfg.force_at || sc->forced || !sc->data)
        return;
    if (sc->n - sc->data_n < (long)sc->cfg.force_at * FS || !flowing(sc))
        return;
    sc->forced = 1;
    if (sc->cfg.force_kind == 1) {
        ok = sv_sess_retrain(sc->sess);
        slog(sc, LOG_INFO, "TEST: forcing a full retrain %u s into the call, downstream was %ld bit/s (%s)",
             sc->cfg.force_at, sc->down_rate, ok ? "started" : "not possible now");
    } else {
        ok = sv_sess_reneg(sc->sess);
        if (ok)
            sc->reneg_asked = 1;
        slog(sc, LOG_INFO, "TEST: forcing a rate renegotiation %u s into the call, downstream was %ld bit/s (%s)",
             sc->cfg.force_at, sc->down_rate, ok ? "started" : "not possible now");
    }
}

/* Healthy call: tell the line it needn't look for a hang-up (the Apple modem's loop current
 * reads are USB commands in the middle of the audio stream). V.42's DISC reports a normal one;
 * when the signal goes bad for 3 s the line checks again. */
static void calm(softcall *sc)
{
    double snr = 0;
    int good = 0;
    if (!sc->line.calm || sc->cfg.line_check_always || sc->n < sc->calm_next)
        return;
    sc->calm_next = sc->n + FS / 10;
    if (LD(sc->peer_disc)) {            /* it said goodbye: look for the hang-up right away */
        sc->calm_good = sc->n - 4L * FS;
    } else if (flowing(sc) && !sc->ending && !sc->ended) {
        if (sc->stage == 4) {
            double up[SV_UP_N];
            sv_p4d_up_info(sv_sess_p4(sc->sess), up);
            snr = up[SV_UP_ON] > 0 ? up[SV_UP_SNR] : 0;
        } else {
            long v[SV_V34_INFO_N];
            sv_v34p_info(sv_sess_v34(sc->sess), v);
            snr = v[SV_V34_SNR_NOW] / 100.0;
        }
        if (snr > sc->calm_snr)
            sc->calm_snr = snr;
        good = snr > 10 && snr > sc->calm_snr - 8;
    } else {
        sc->calm_snr = 0;
    }
    if (good)
        sc->calm_good = sc->n;
    if (good != sc->calm && (good || sc->n - sc->calm_good > 3L * FS)) {
        sc->calm = good;
        sc->line.calm(sc->line.ctx, good);
        slog(sc, LOG_DEBUG, "line check for a hang-up: %s", good ? "paused, the call is healthy" : "on again");
    }
}

/* Test (cfg.drop_every): what the Apple modem does now and then. 72 zeros arrive, then drop_lost
 * samples of the line are never delivered while the playback gets drop_lost + 1 extra ones.
 * 1 = this chunk is one of the lost ones: nothing for the session. */
static int fake_dropout(softcall *sc, double *rx, int r)
{
    static const double none[BLOCK];
    if (!sc->drop_zeros && !sc->drop_lost) {
        if (!sc->data || sc->n - (sc->drop_n ? sc->drop_n : sc->data_n) < (long)sc->cfg.drop_every * FS || !flowing(sc))
            return 0;
        sc->drop_n = sc->n;
        if (sc->cfg.shift_ms) {
            for (int i = 0; i < 320; i += 8)
                sc->line.write(sc->line.ctx, none, 8);
            sc->line.write(sc->line.ctx, none, 1);
            sc->shift_back = sc->n + (long)sc->cfg.shift_ms * FS / 1000;
            slog(sc, LOG_INFO, "TEST: playback 321 samples late for %u ms", sc->cfg.shift_ms);
            return 0;
        }
        sc->drop_zeros = 72;
        sc->drop_lost = (int)sc->cfg.drop_lost;
        slog(sc, LOG_INFO, "TEST: faking a dropout (%d samples lost in receiving, %d added in sending)",
             sc->drop_lost, sc->drop_lost + 1);
    }
    if (sc->drop_zeros > 0) {
        memset(rx, 0, (size_t)r * sizeof *rx);
        sc->drop_zeros = sc->drop_zeros > r ? sc->drop_zeros - r : 0;
        return 0;
    }
    sc->line.write(sc->line.ctx, none, r);
    sc->drop_lost = sc->drop_lost > r ? sc->drop_lost - r : 0;
    if (!sc->drop_lost)
        sc->line.write(sc->line.ctx, none, 1);
    return 1;
}

/* A line test asked for live (plat_take_line_test: the GUI or SIGUSR1 /
 * SIGUSR2): a rate renegotiation or a full retrain now, if the line is in
 * data mode and not already changing. Otherwise it's dropped, with a note. */
static void live_test(softcall *sc)
{
    int kind = plat_take_line_test(), ok;
    const char *what = kind == 2 ? "a full retrain" : "a rate renegotiation";
    if (!kind)
        return;
    if (!sc->sess || !sc->data || !flowing(sc)) {
        slog(sc, LOG_INFO, "line test: %s asked for, but the line is not in data mode now (skipped)", what);
        return;
    }
    ok = kind == 2 ? sv_sess_retrain(sc->sess) : sv_sess_reneg(sc->sess);
    if (ok && kind != 2)
        sc->reneg_asked = 1;
    slog(sc, LOG_INFO, "line test: asking for %s, downstream was %ld bit/s (%s)", what, sc->down_rate,
         ok ? "started" : "not possible now");
}

/* cfg.step_down_retrain (phone adapters): a rate renegotiation only changes
 * the speed, the Dreamcast keeps its echo canceller from the start of the
 * call. When that has drifted (Rockwell guide 15.1.7: the modem warming up)
 * every speed change lands with the same stale canceller and the next one
 * follows: 42k -> 30k in steps, then the Dreamcast hangs up. A full retrain
 * trains a new one. At most STEP_RETRAINS per call, one per STEP_GAP. */
#define STEP_RETRAINS 3
#define STEP_GAP (60L * FS)

static void step_down_retrain(softcall *sc)
{
    int ok;
    if (!sc->sd_pending || !flowing(sc))
        return;
    sc->sd_pending = 0;
    if (sc->sd_count >= STEP_RETRAINS) {
        slog(sc, LOG_INFO, "speed stepped down %ld -> %ld bit/s: no retrain (already %d this call)", sc->sd_from,
             sc->sd_to, sc->sd_count);
        return;
    }
    if (sc->sd_count && sc->n - sc->sd_last < STEP_GAP) {
        slog(sc, LOG_INFO, "speed stepped down %ld -> %ld bit/s: no retrain (the last one was %ld s ago)",
             sc->sd_from, sc->sd_to, (sc->n - sc->sd_last) / FS);
        return;
    }
    ok = sv_sess_retrain(sc->sess);
    if (ok) {
        sc->sd_count++;
        sc->sd_last = sc->n;
    }
    slog(sc, LOG_INFO, "speed stepped down %ld -> %ld bit/s: full retrain for a fresh echo canceller (%s, %d of %d)",
         sc->sd_from, sc->sd_to, ok ? "started" : "not possible now", sc->sd_count, STEP_RETRAINS);
}

/* While the line is stopped, PPP keeps sending at the shaper's rate: after an
 * 18 s retrain that was seconds of stale data in front of every packet and
 * the Dreamcast gave up (call 222430, pppbridge.py's _pause_shaper). So throw
 * it away, as a full router queue would; TCP resends what it needs. */
static int line_stopped(softcall *sc)
{
    int stop = sc->data && !flowing(sc);
    if (stop != sc->stopped) {
        ST(sc->stopped, stop);
        if (stop) {
            sc->stale = sc->dn_len - sc->dn_off;
            sc->dn_off = sc->dn_len = 0;
            slog(sc, LOG_DEBUG, "line stopped (retrain / renegotiation): dropping downstream until it moves again");
        } else {
            slog(sc, LOG_DEBUG, "line moving again: %lu stale downstream bytes dropped", sc->stale);
        }
    }
    if (stop) {
        uint8_t b[1024];
        long r;
        while ((r = plat_recv(sc->sock, b, sizeof b)) > 0)
            sc->stale += (unsigned long)r;
        if (r == 0)
            sc->data_eof = 1;
    }
    return stop;
}

static void data_io(softcall *sc)
{
    uint8_t b[1024];
    int k;
    long q[2];
    int stopped = line_stopped(sc);         /* in every stage: a retrain goes back to phase 2 */
    if (sc->stage != 4 && sc->stage != 5)
        return;
    if (sc->data)
        v42_log(sc);
    flush_up(sc);
    while ((k = sv_sess_read(sc->sess, b, sizeof b)) > 0) {
        size_t room = sizeof sc->up - sc->up_len, take = (size_t)k < room ? (size_t)k : room;
        memcpy(sc->up + sc->up_len, b, take);
        sc->up_len += take;
        sc->up_bytes += (unsigned long)k;
        sc->up_dropped += (unsigned long)((size_t)k - take);   /* link.c not reading: PPP resends */
        flush_up(sc);
    }
    if (sc->data_eof || stopped)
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
    if (sc->cfg.up_max < 14)
        slog(sc, LOG_INFO, "Upload speed capped at %d bit/s", sc->cfg.up_max * 2400);
    sv_sess_set_down_max(sc->sess, sc->cfg.down_max);
    if (sc->cfg.down_max && !sc->cfg.v34_only)
        slog(sc, LOG_DEBUG, "V.90 download offer capped at %d bit/s", sc->cfg.down_max);
    if (sc->cfg.info1_add_pwr_red > 0) {
        sv_sess_set_info1_add_pwr_red(sc->sess, sc->cfg.info1_add_pwr_red);
        slog(sc, LOG_INFO, "EXPERIMENT: INFO1d lets the client transmit up to %d dB quieter (bits 15:17)",
             sc->cfg.info1_add_pwr_red);
    }
    if (sc->cfg.up_trellis > 16) {
        sv_sess_set_up_trellis(sc->sess, sc->cfg.up_trellis);
        slog(sc, LOG_INFO, "EXPERIMENT: %d-state trellis code asked for the upload (normally 16)", sc->cfg.up_trellis);
    }
    if (sc->cfg.jd_lookahead > 1) {
        sv_sess_set_jd_lookahead(sc->sess, sc->cfg.jd_lookahead);
        slog(sc, LOG_INFO, "EXPERIMENT: spectral shaping look-ahead %d offered (normally 1)", sc->cfg.jd_lookahead);
    }
    if (sc->cfg.reneg_trn2d_ms) {
        int len = (int)sc->cfg.reneg_trn2d_ms * 8;
        sv_sess_set_rtrn2d(sc->sess, len > 15996 ? 15996 : len);    /* its limit; above it means the default */
        slog(sc, LOG_INFO, "EXPERIMENT: renegotiation TRN2d %u ms (normally 255 ms)", sc->cfg.reneg_trn2d_ms);
    }
    if (sc->cfg.echo_tracking) {
        sv_sess_set_ec_track(sc->sess, 1);
        slog(sc, LOG_TECH, "TEST: echo tracking on (the echo canceller follows slow changes of the line)");
    }
    sv_sess_set_v34_auto(sc->sess, 1);
    if (sc->cfg.v42)
        sv_sess_set_v42(sc->sess, sc->cfg.v42bis ? 2 : 1);
    slog(sc, LOG_TECH, "SoftV90 answering: %s, INFO0d max power %.1f dBm0, gain %g%s%s",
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
            slog(sc, LOG_TECH, "SoftV90: ending the call (%s): cleardown to the client", sc->why);
    }
    if (sc->n - sc->end_n > CLEAR_TMO) {
        slog(sc, LOG_INFO, "cleardown not acknowledged in time: hanging up anyway");
        return 1;
    }
    return 0;
}

/* Like an old modem's speaker (pppbridge.py HandshakeSpeaker): both sides of
 * the line as 8 kHz mono s16 to cfg.listen (a FIFO, on Windows a named pipe,
 * that the GUI plays) from the
 * start of the call until 0.5 s into data mode (or the whole call with
 * listen_always). Level-capped, faded in and out, and never blocks: no
 * reader = try again in a second, full pipe = the block is dropped. */
#define SPK_CAP_RMS 2500.0          /* ~ -22 dBFS whatever the line does */
#define SPK_FADE (FS * 3 / 100)     /* 30 ms */

/* The GUI's end: a FIFO (POSIX) or a named pipe (Windows), never waited on. */
static int spk_open(softcall *sc)
{
#ifdef _WIN32
    DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
    sc->spk_h = CreateFileA(sc->cfg.listen, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (sc->spk_h == INVALID_HANDLE_VALUE)
        return -1;
    sc->spk_pad = 0;
    SetNamedPipeHandleState(sc->spk_h, &mode, NULL, NULL);   /* full = WriteFile writes less */
    return 0;
#else
    int fd = open(sc->cfg.listen, O_WRONLY | O_NONBLOCK);
    if (fd >= 0)
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
#endif
}

static void spk_close(softcall *sc)
{
    if (sc->spk_fd < 0)
        return;
#ifdef _WIN32
    CloseHandle(sc->spk_h);
#else
    close(sc->spk_fd);
#endif
    sc->spk_fd = -1;
}

/* 0 = written or dropped (pipe full), -1 = the GUI went away */
static int spk_write(softcall *sc, const void *p, size_t n)
{
#ifdef _WIN32
    /* PIPE_NOWAIT byte mode writes what fits, maybe an odd number of bytes:
     * then the next write starts with one byte to keep the samples aligned */
    DWORD done = 0;
    if (sc->spk_pad) {
        static const char zero = 0;
        if (!WriteFile(sc->spk_h, &zero, 1, &done, NULL))
            return -1;
        if (done == 0)
            return 0;                   /* still full: drop this block */
        sc->spk_pad = 0;
    }
    if (!WriteFile(sc->spk_h, p, (DWORD)n, &done, NULL))
        return -1;
    sc->spk_pad = done & 1;
    return 0;
#else
    return write(sc->spk_fd, p, n) < 0 && errno != EAGAIN ? -1 : 0;
#endif
}

void softcall_spk_mix(softcall_spk_level *l, const double *rx, const double *tx, int16_t *out, int last)
{
    double mix[BLOCK], e = 0.0, want, g0, g1;
    int i;
    if (l->n == 0)
        l->gain = 1.0;
    for (i = 0; i < BLOCK; i++) {         /* rx already carries some of our own echo */
        mix[i] = rx[i] + 0.5 * tx[i];
        e += mix[i] * mix[i];
    }
    want = SPK_CAP_RMS / (sqrt(e / BLOCK) + 1e-9);
    if (want > 1.0)
        want = 1.0;
    g0 = l->gain;                         /* down in one block, up over ~0.3 s */
    g1 = want < g0 ? want : g0 + (want - g0) * 0.03;
    l->gain = g1;
    for (i = 0; i < BLOCK; i++) {
        double env = g0 + (g1 - g0) * i / (BLOCK - 1), v;
        if (l->n + i < SPK_FADE)
            env *= (double)(l->n + i) / SPK_FADE;
        if (last)
            env *= 1.0 - (double)i / (BLOCK - 1);
        v = mix[i] * env;
        out[i] = (int16_t)lrint(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
    }
    l->n += BLOCK;
}

static void speaker(softcall *sc, const double *rx, const double *tx, int last)
{
    int16_t out[BLOCK];
    if (!sc->cfg.listen || !sc->cfg.listen[0] || sc->spk_done)
        return;
    if (!last && sc->data && !sc->cfg.listen_always && sc->n - sc->data_n > FS / 2)
        last = 1;
    if (sc->spk_fd < 0) {
        if (last) {
            sc->spk_done = 1;
            return;
        }
        if (sc->n < sc->spk_retry)
            return;
        sc->spk_retry = sc->n + FS;
        sc->spk_fd = spk_open(sc);
        if (sc->spk_fd < 0)
            return;
        /* the Apple modem's dial tone kept the stream going: no fade-in again */
        sc->spk_lv.n = sc->cfg.listen_continues ? SPK_FADE : 0;
        sc->spk_lv.gain = 1.0;
    }
    softcall_spk_mix(&sc->spk_lv, rx, tx, out, last);
    if (spk_write(sc, out, sizeof out) < 0)
        spk_close(sc);                    /* the player went away: try again later */
    if (last && sc->spk_fd >= 0) {
        spk_close(sc);
        sc->spk_done = 1;
    }
}

static int16_t s16(double x)
{
    return (int16_t)lrint(x > 32767 ? 32767 : x < -32767 ? -32767 : x);
}

/* A gap of `run` samples ended just before ring sample ring_n - 1: open a clip
 * with the ring's last 10 s. The memory was touched in softcall_start, so this
 * is one short copy on the DSP thread. */
static void hiccup_open(softcall *sc, unsigned run)
{
    hiccup *h;
    size_t have = sc->ring_len, back = (size_t)run + 1 + HIC_PRE, i, j;
    if (sc->hic_n && sc->hic[sc->hic_n - 1].len < HIC_LEN)
        return;                         /* still inside the last clip */
    if (sc->hic_n == HIC_MAX) {
        if (!sc->hic_full)
            slog(sc, LOG_DEBUG, "hiccup audio: %d kept in this call, no room for more", HIC_MAX);
        sc->hic_full = 1;
        return;
    }
    if (back > have)
        back = have;
    if (back < (size_t)run + 1)
        return;
    h = &sc->hic[sc->hic_n];
    j = (sc->ring_w + sc->ring_cap - back) % sc->ring_cap;
    for (i = 0; i < back; i++) {
        h->rx[i] = sc->ring_rx[j];
        h->tx[i] = sc->ring_tx[j];
        if (++j == sc->ring_cap)
            j = 0;
    }
    h->len = back;
    h->gap = back - run - 1;
    h->at = (double)(sc->ring_n - (long)run - 1) / FS;
    sc->hic_n++;
    slog(sc, LOG_DEBUG, "hiccup audio #%d: gap of %u samples at call %.3f s, at %.3f s in its clip",
         sc->hic_n, run, h->at, (double)h->gap / FS);
}

/* the ring's newest sample: into the open clip, and look for the end of a gap */
static void hiccup_put(softcall *sc, int16_t rx, int16_t tx)
{
    if (sc->hic_n && sc->hic[sc->hic_n - 1].len < HIC_LEN) {
        hiccup *h = &sc->hic[sc->hic_n - 1];
        h->rx[h->len] = rx;
        h->tx[h->len++] = tx;
    }
    if (rx == 0) {
        sc->zrun++;
        return;
    }
    if (sc->data && sc->zrun >= HIC_RUN_MIN && sc->zrun <= HIC_RUN_MAX)
        hiccup_open(sc, sc->zrun);
    sc->zrun = 0;
}

static void ring_put(softcall *sc, const double *rx, const double *tx)
{
    int i;
    for (i = 0; i < BLOCK; i++) {
        int16_t r = s16(rx[i]), t = s16(tx[i]);
        sc->ring_rx[sc->ring_w] = r;
        sc->ring_tx[sc->ring_w] = t;
        if (++sc->ring_w == sc->ring_cap)
            sc->ring_w = 0;
        if (sc->ring_len < sc->ring_cap)
            sc->ring_len++;
        sc->ring_n++;
        if (sc->hic_mem)
            hiccup_put(sc, r, t);
    }
    ST(sc->ring_pub, sc->ring_n);
}

static void put_le(uint8_t *p, uint32_t v, int n)
{
    int i;
    for (i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* the 44-byte header of a 16-bit 8 kHz WAV */
static void wav_head(uint8_t *h, unsigned ch, uint32_t bytes)
{
    memcpy(h, "RIFF", 4);
    put_le(h + 4, 36 + bytes, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le(h + 16, 16, 4);
    put_le(h + 20, 1, 2);                       /* PCM */
    put_le(h + 22, ch, 2);
    put_le(h + 24, FS, 4);
    put_le(h + 28, FS * 2 * ch, 4);
    put_le(h + 32, 2 * ch, 2);
    put_le(h + 34, 16, 2);
    memcpy(h + 36, "data", 4);
    put_le(h + 40, bytes, 4);
}

/* The whole call to cfg.full_wav, from the ring, on its own ordinary thread: a
 * slow disk only delays this file (the ring holds minutes). The header is
 * brought up to date each time, so a killed DreamDial leaves a good file. */
static void full_main(void *a)
{
    softcall *sc = a;
    uint8_t h[44], buf[4096];
    long done = 0;
    int ok, last;
    FILE *f = fopen(sc->cfg.full_wav, "wb");
    wav_head(h, 2, 0);
    ok = f && fwrite(h, 1, sizeof h, f) == sizeof h;
    do {
        long to;
        last = LD(sc->full_quit);               /* before ring_pub: then this pass gets everything */
        to = LD(sc->ring_pub);
        if (ok && to > done) {
            size_t k = 0;
            for (; ok && done < to; done++) {
                size_t j = (size_t)done % sc->ring_cap;
                if (k == 0 && LD(sc->ring_pub) - done > (long)sc->ring_cap - FS) {
                    ST(sc->full_err, 2);
                    ok = 0;
                    break;
                }
                put_le(buf + k, (uint16_t)sc->ring_rx[j], 2);
                put_le(buf + k + 2, (uint16_t)sc->ring_tx[j], 2);
                k += 4;
                if (k == sizeof buf || done + 1 == to) {
                    ok = fwrite(buf, 1, k, f) == k;
                    k = 0;
                }
            }
            wav_head(h, 2, (uint32_t)done * 4);
            ok = ok && fseek(f, 0, SEEK_SET) == 0 && fwrite(h, 1, sizeof h, f) == sizeof h &&
                 fseek(f, 0, SEEK_END) == 0 && fflush(f) == 0;
        }
        if (!last)
            plat_sleep_ms(200);
    } while (!last);
    if (f && fclose(f) != 0)
        ok = 0;
    if (!ok && !LD(sc->full_err))
        ST(sc->full_err, 1);
}

/* a 16-bit 8 kHz WAV of len samples from start in a ring of cap: which = 0 line, 1 SoftV90, 2 both (stereo) */
static int ring_wav(const char *path, int which, const int16_t *rx, const int16_t *tx, size_t cap, size_t start, size_t len)
{
    uint8_t h[44], buf[4096];
    unsigned ch = which == 2 ? 2 : 1;
    uint32_t bytes = (uint32_t)(len * 2 * ch);
    size_t i, k = 0;
    FILE *f = fopen(path, "wb");
    int ok;
    if (!f)
        return -1;
    wav_head(h, ch, bytes);
    ok = fwrite(h, 1, sizeof h, f) == sizeof h;
    for (i = 0; ok && i < len; i++) {
        size_t j = (start + i) % cap;
        if (which != 1) {
            put_le(buf + k, (uint16_t)rx[j], 2);
            k += 2;
        }
        if (which != 0) {
            put_le(buf + k, (uint16_t)tx[j], 2);
            k += 2;
        }
        if (k > sizeof buf - 4 || i + 1 == len) {
            ok = fwrite(buf, 1, k, f) == k;
            k = 0;
        }
    }
    return fclose(f) == 0 && ok ? 0 : -1;
}

double softcall_save(softcall *sc, const char *prefix)
{
    static const char *const names[] = { "rx", "tx", "both" };
    char path[1024];
    int which, i;
    size_t start;
    if (!sc->ring_cap || !sc->ring_len || !LD(sc->done))
        return 0.0;
    for (i = 0; i < sc->hic_n; i++) {
        const hiccup *h = &sc->hic[i];
        snprintf(path, sizeof path, "%s-hiccup-%d-at-%.0fs-both.wav", prefix, i + 1, h->at);
        if (ring_wav(path, 2, h->rx, h->tx, HIC_LEN, 0, h->len) != 0)
            dpc_log(LOG_WARN, "Could not write %s", path);
        else
            dpc_log(LOG_TECH, "Hiccup at %.0f s: saved the audio around it", h->at);
    }
    start = (sc->ring_w + sc->ring_cap - sc->ring_len) % sc->ring_cap;
    for (which = 0; which < 3; which++) {
        snprintf(path, sizeof path, "%s-%s.wav", prefix, names[which]);
        if (ring_wav(path, which, sc->ring_rx, sc->ring_tx, sc->ring_cap, start, sc->ring_len) != 0) {
            dpc_log(LOG_WARN, "Could not write %s", path);
            return 0.0;
        }
    }
    return (double)sc->ring_len / FS;
}

static void dsp_main(void *a)
{
    softcall *sc = a;
    double rx[BLOCK], out[BLOCK], tx[BLOCK];
    double rxb[BLOCK], txb[BLOCK];      /* chunks gathered into 10 ms blocks (speaker, recording) */
    unsigned answer_n = (unsigned)((uint64_t)sc->cfg.answer_delay_ms * FS / 1000);
    const char *far_end = NULL;
    int i, staged = 0, rt = plat_thread_realtime();
    int chunk = sc->line.chunk > 0 && sc->line.chunk < BLOCK && BLOCK % sc->line.chunk == 0 ? sc->line.chunk : BLOCK;
    size_t dropped;

    slog(sc, LOG_DEBUG, "Softmodem started%s; answering in %.1f s", rt ? " (real-time priority)" : "",
         sc->cfg.answer_delay_ms / 1000.0);
    if (sc->line.drop_backlog && (dropped = sc->line.drop_backlog(sc->line.ctx)))
        slog(sc, LOG_DEBUG, "dropped %.0f ms of queued adapter audio (before the first block) so it adds no delay",
             dropped * 1000.0 / FS);
    for (;;) {
        int r = sc->line.read(sc->line.ctx, rx, chunk, 2000);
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
        if (r > chunk)
            r = chunk;
        if (sc->cfg.drop_every && fake_dropout(sc, rx, r))
            continue;
        if (!sc->sess && sc->n >= (long)answer_n) {
            if (sc->line.drop_backlog && (dropped = sc->line.drop_backlog(sc->line.ctx)))
                slog(sc, LOG_DEBUG, "dropped %.0f ms of queued adapter audio (at the answer) so it adds no delay",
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
            sv_sess_run(sc->sess, rx, out, r);
            dt = plat_now_ms() - t0;
            if (dt > sc->run_ms_max)
                sc->run_ms_max = dt;
            if (dt > 5)
                sc->blocks_slow++;
            for (i = 0; i < r; i++)
                tx[i] = out[i] * sc->cfg.gain;
        } else {
            memset(tx, 0, (size_t)r * sizeof *tx);
        }
        if (sc->shift_back && sc->n >= sc->shift_back) {
            sc->shift_back = 0;
            sc->shift_skip = 321;
        }
        if (sc->shift_skip) {
            int k = sc->shift_skip < r ? sc->shift_skip : r;
            sc->shift_skip -= k;
            if (k < r)
                sc->line.write(sc->line.ctx, tx + k, r - k);
        } else {
            sc->line.write(sc->line.ctx, tx, r);
        }
        sc->n += r;
        /* the rest runs every 10 ms, also when the line works in smaller chunks */
        if (staged + r > BLOCK)
            staged = 0;                     /* a short read broke the block grid: start a new block */
        memcpy(rxb + staged, rx, (size_t)r * sizeof *rx);
        memcpy(txb + staged, tx, (size_t)r * sizeof *tx);
        staged += r;
        if (staged < BLOCK)
            continue;
        staged = 0;
        speaker(sc, rxb, txb, LD(sc->stop) || sc->ending || sc->ended);
        if (sc->ring_cap)
            ring_put(sc, rxb, txb);
        if (sc->line.report && sc->n - sc->report_n >= FS) {
            char news[240];
            sc->report_n = sc->n;
            int lv;
            while ((lv = sc->line.report(sc->line.ctx, news, sizeof news)) > 0)
                slog(sc, lv, "%s", news);
        }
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
        recovery(sc);
        forced_test(sc);
        live_test(sc);
        calm(sc);
        step_down_retrain(sc);
        report(sc);
        if (sc->ended && sc->end_at == 0)
            sc->end_at = sc->n;
        if (sc->end_at && sc->n - sc->end_at > FS / 2) {
            if (sc->clearing)
                slog(sc, LOG_TECH, "SoftV90: cleardown complete after %.2f s", (sc->n - sc->end_n) / (double)FS);
            break;                              /* sc->why: ours if we were ending, else the session's */
        }
        if (sc->cfg.max_secs && !sc->ending && sc->n - sc->answer_n > (long)sc->cfg.max_secs * FS) {
            char why[64];
            snprintf(why, sizeof why, "%u s call limit reached", sc->cfg.max_secs);
            if (ending(sc, why))
                break;
        } else if (!sc->ending && sc->dead_link) {
            char why[sizeof sc->why];
            snprintf(why, sizeof why, "%s", sc->why);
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
    snprintf(sc->end_why, sizeof sc->end_why, "%s", sc->why);
    ST(sc->ended_set, 1);
    ST(sc->carrier, 0);
    spk_close(sc);
    if (!far_end && sc->line.hang_up)
        sc->line.hang_up(sc->line.ctx, "call over");
    if (sc->sess) {
        long q[2] = { 0, 0 };
        if (sc->stage == 4 || sc->stage == 5)
            sv_sess_txq(sc->sess, q);
        slog(sc, LOG_DEBUG, "SoftV90: %lu bytes upstream, %lu bytes queued downstream, %ld sent%s",
             sc->up_bytes, sc->down_bytes, q[1], sc->up_dropped ? " (some upstream dropped: PPP side not reading)" : "");
        totals(sc);
        slog(sc, LOG_DEBUG, "softmodem timing: slowest %g ms block took %u ms, %lu blocks over 5 ms",
             chunk * 1000.0 / FS, (unsigned)sc->run_ms_max, sc->blocks_slow);
        sv_sess_free(sc->sess);
        sc->sess = NULL;
    }
    slog(sc, LOG_DEBUG, "SoftV90: call ended: %s", sc->why);   /* the call loop says "Disconnected ..." */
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
    sc->tot_snr = 1e9;
    sc->stage = -1;
    sc->p4_seen_state = -1;
    sc->spk_fd = -1;
    sc->p3_seen = sc->v34_seen = sc->rn_seen = sc->v42_seen = sc->p4t_seen = -1;
    if (sc->cfg.ring_secs) {
        size_t cap = (size_t)sc->cfg.ring_secs * FS;
        sc->ring_rx = malloc(cap * sizeof *sc->ring_rx);
        sc->ring_tx = malloc(cap * sizeof *sc->ring_tx);
        if (sc->ring_rx && sc->ring_tx) {
            sc->ring_cap = cap;
            if (sc->line.zero_gaps && (sc->hic_mem = malloc(2u * HIC_MAX * HIC_LEN * sizeof *sc->hic_mem))) {
                int i;
                /* touch it now: no page faults on the DSP thread */
                memset(sc->hic_mem, 0, 2u * HIC_MAX * HIC_LEN * sizeof *sc->hic_mem);
                for (i = 0; i < HIC_MAX; i++) {
                    sc->hic[i].rx = sc->hic_mem + (size_t)(2 * i) * HIC_LEN;
                    sc->hic[i].tx = sc->hic_mem + (size_t)(2 * i + 1) * HIC_LEN;
                }
            }
        } else {
            free(sc->ring_rx);
            free(sc->ring_tx);
            sc->ring_rx = sc->ring_tx = NULL;
            dpc_log(LOG_WARN, "No memory to keep %u s of call audio: not recording this call", sc->cfg.ring_secs);
        }
    }
    sc->th = plat_thread_start(dsp_main, sc);
    if (!sc->th) {
        free(sc->ring_rx);
        free(sc->ring_tx);
        free(sc->hic_mem);
        free(sc);
        return NULL;
    }
    if (sc->ring_cap && sc->cfg.full_wav && !(sc->full_th = plat_thread_start(full_main, sc)))
        sc->full_err = 1;
    return sc;
}

int softcall_carrier(void *sc)
{
    return LD(((softcall *)sc)->carrier);
}

int softcall_stopped(void *sc)
{
    return LD(((softcall *)sc)->stopped);
}

int softcall_answered(softcall *sc)
{
    return LD(sc->done) && sc->answer_n > 0;
}

int softcall_peer_disc(softcall *sc)
{
    return LD(sc->peer_disc);
}

const char *softcall_why(softcall *sc)
{
    return LD(sc->ended_set) ? sc->end_why : "";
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
    if (sc->full_th) {
        ST(sc->full_quit, 1);
        plat_thread_join(sc->full_th);
    }
    if (sc->full_err)
        dpc_log(LOG_WARN, "The full call recording is not complete (%s)",
                sc->full_err == 2 ? "the disk was too slow" : "could not write the file");
    if (why && whylen)
        snprintf(why, whylen, "%s", sc->end_why);
    free(sc->ring_rx);
    free(sc->ring_tx);
    free(sc->hic_mem);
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
