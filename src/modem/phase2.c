/* SPDX-License-Identifier: MPL-2.0 */
#include "modem/phase2.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Levels (V.34 10.1.2.1, 10.1.2.3.1; V.90 8.2.3.1):
 *   call/digital INFO and Tone B: nominal power.
 *   answer/analogue INFO and Tone A: 1 dB below nominal, plus 1800 Hz guard tone 7 dB below nominal.
 *   (10.1.2.1 as transcribed says the Tone A guard is "at the nominal transmit power"; the INFO
 *   text says -7 dB. We use -7 dB for both; revisit with a real capture.) */
#define LVL_M1DB 0.8913
#define LVL_M7DB 0.4467

enum { ST_INFO, ST_TONE_C, ST_C_REV, ST_C_WAIT2, ST_C_WAITA,
       ST_TONE_A, ST_A_WAITB, ST_A_REV2, ST_DONE,
       /* after ranging, call / digital side (V.90 9.2.1.1.5-8) */
       ST_C_PROBE, ST_C_TONEB2, ST_C_REV3, ST_C_L1L2, ST_C_INFO1, ST_C_WAIT1A,
       /* after ranging, answer / analogue side (V.90 9.2.2.1.5-9) */
       ST_A_L1L2, ST_A_TONEA2, ST_A_WAITREVB, ST_A_PROBE, ST_A_WAIT1, ST_A_INFO1A,
       ST_RT_SIL /* retrain: silence before Tone B */,
       ST_A_MARKS, ST_C_MARKS /* V.34 INFOMARKS recovery */ };

/* ---- tone presence, 160-sample sliding DFT. 1200 / 1800 / 2400 Hz are the comb slots that
 * L1/L2 leave out, and 160 samples hold whole comb periods, so L1/L2 (ours echoed or the peer's)
 * does not leak into it. ---- */
static void sd_init(p2_sd *d, double f)
{
    memset(d, 0, sizeof *d);
    d->w = SV_TWO_PI * f / 8000.0;
    d->since = -1;
    d->on_from = d->on_to = -1000000;
}
static void sd_push(p2_sd *d, double x)
{
    double ph = d->w * (double)(d->n % 8000);   /* the tones here have whole cycles per second */
    double cr = x * cos(ph), ci = -x * sin(ph);
    d->sr += cr - d->cr[d->pos];
    d->si += ci - d->ci[d->pos];
    d->cr[d->pos] = cr;
    d->ci[d->pos] = ci;
    if (++d->pos == P2_SD_N) {                  /* refresh the running sums (no drift) */
        d->pos = 0;
        d->sr = d->si = 0.0;
        for (int i = 0; i < P2_SD_N; i++) { d->sr += d->cr[i]; d->si += d->ci[i]; }
    }
    double amp = 2.0 * hypot(d->sr, d->si) / P2_SD_N;
    if (amp > P2_SD_AMP) {
        if (d->since < 0) d->since = d->on_from = d->n;
        d->on_to = d->n;
    } else d->since = -1;
    d->n++;
}
static int sd_held(const p2_sd *d, long now) { return d->since >= 0 && now - d->since >= P2_SD_HOLD; }

static void repack(phase2 *p)
{
    int ack = p->peer_frames > 0;
    if (p->role == P2_CALL && p->v90) {
        info0d_t d;
        info0d_unpack(&d, p->my_bits);
        d.base.ack = ack;
        p->my_n = info0d_pack(&d, p->my_bits);
    } else {
        info0_t v;
        info0_unpack(&v, p->my_bits);
        v.ack = ack;
        p->my_n = info0_pack(&v, p->my_bits);
    }
}

static int info_src(void *ctx)
{
    phase2 *p = ctx;
    if (p->marks_mode) return 1;               /* INFOMARKSa: binary ones until stopped */
    if (p->info1_mode) {                       /* INFO1: one frame, sent as built */
        if (p->itx_pos >= p->info1_n) return -1;
        return p->info1_bits[p->itx_pos++];
    }
    if (p->itx_pos == 0) {
        /* frame boundary: stop unless still repeating (the first frame of a burst always goes) */
        if (p->burst_frames > 0 && !p->repeat_info) return -1;
        repack(p);
        p->sent_frames++;
        p->burst_frames++;
    }
    int b = p->my_bits[p->itx_pos++];
    if (p->itx_pos == p->my_n) p->itx_pos = 0;
    return b;
}

static void start_info(phase2 *p, int repeat)
{
    double fc = p->role == P2_CALL ? 1200.0 : 2400.0;
    double a = p->role == P2_CALL ? p->amp : p->amp * LVL_M1DB;
    double g = p->role == P2_CALL ? 0.0 : p->amp * LVL_M7DB;
    info_tx_init(&p->itx, fc, a, g, info_src, p);
    if (p->tone.on)                            /* INFO after our tone (INFO1a after Tone A): no seam */
        info_tx_follow_tone(&p->itx, p->tone.car.phase, p->tone.sign, p->tone.guard.phase);
    p->itx_active = 1;
    p->itx_pos = 0;
    p->burst_frames = 0;
    p->repeat_info = repeat;
    tone_tx_set(&p->tone, 0);
    p->rev_tx_at = p->stop_at = -1;
    p->state = ST_INFO;
    p->t_state = p->n;
}

/* one INFO1 frame (no repetition); the caller sets the state */
static void start_info1(phase2 *p)
{
    int st = p->state;
    start_info(p, 0);
    p->info1_mode = 1;
    p->state = st;
    p->t_state = p->n;
}

static void probe_rx_begin(phase2 *p)
{
    probe_rx_init(&p->prx, 1e4);
    p->probe_rx_from = p->n;
}

static void probe_tx_begin(phase2 *p)
{
    p->ptx.pos = 0;
    p->ptx_on = 1;
    p->l1_from = p->n;
}

/* receive side of L1/L2 is complete enough to answer */
static int probe_rx_done(const phase2 *p)
{
    long t = p->n - p->probe_rx_from;
    return p->prx.state == PR_END || p->prx.n2 >= P2_L2_FRAMES ||
           (p->prx.state == PR_IDLE && t > P2_PROBE_TMO) || t > 2 * P2_PROBE_TMO;
}

static int best_rate(const info_rate_t *r, int lo, int hi)
{
    int best = lo;
    for (int i = lo; i <= hi; i++)
        if (r[i].max_rate >= r[best].max_rate && r[i].max_rate > 0) best = i;
    return best;
}

/* V.34: the two symbol rates may differ by at most maxd steps (INFO0 bits 21:23): keep the pair with the
 * best sum of projected rates among those both directions can use */
static void limit_sr_diff(const info_rate_t *a2c, const info_rate_t *c2a, int maxd, int *sa, int *sc)
{
    if (abs(*sa - *sc) <= maxd) return;
    int best = -1;
    for (int i = 0; i < 6; i++)
        for (int j = 0; j < 6; j++) {
            if (abs(i - j) > maxd || !a2c[i].max_rate || !c2a[j].max_rate) continue;
            int v = a2c[i].max_rate + c2a[j].max_rate;
            if (v >= best) { best = v; *sa = i; *sc = j; }
        }
}

/* call / digital: INFO1d (V.90) or INFO1c (V.34) from our L1/L2 measurement */
static void build_info1c(phase2 *p)
{
    info1c_t v;
    info0_t peer;
    memset(&v, 0, sizeof v);
    info0_unpack(&peer, p->peer_bits);
    if (p->v90) probe_fill_info1(&p->probe, &peer, &v);
    else probe_fill_info1_le(&p->probe, &peer, &v);      /* V.34: v34p's linear-equaliser receiver */
    for (int i = 0; i < 6; i++)
        if (p->info1_cap[i] > 0 && v.r[i].max_rate > p->info1_cap[i]) v.r[i].max_rate = p->info1_cap[i];
        else if (p->info1_cap[i] < 0) v.r[i].max_rate = 0;    /* Table 9/V.90: 0 = "cannot be used" */
    if (p->info1_pwr_red > 0) v.min_pwr_red = p->info1_pwr_red > 7 ? 7 : p->info1_pwr_red;
    /* bits 15:17 shall be 0 if INFO0a said the analogue transmitter cannot reduce its power */
    if (p->info1_add_pwr_red > 0 && peer.pwr_reduce_ok)
        v.add_pwr_red = p->info1_add_pwr_red > 7 ? 7 : p->info1_add_pwr_red;
    for (int i = 0; i < 5; i++) {                         /* 3429 has one carrier */
        int want = p->info1_carrier[i], hi = want == 2, c = hi ? PROBE_HI : PROBE_LO;
        int has = i == 3 ? (hi ? peer.hi3000 : peer.lo3000) : i == 4 ? (hi ? peer.hi3200 : peer.lo3200) : 1;
        if (!want || !has || v.r[i].hi_carrier == hi || v.r[i].max_rate == 0) continue;
        v.r[i].hi_carrier = hi;
        if (p->probe.ok) {                                /* that carrier's own measurement, never above the pick */
            int r = p->v90 ? p->probe.rate[i][c] : p->probe.rate_le[i][c];
            v.r[i].preemph = p->probe.preemph[i][c];
            if (r < v.r[i].max_rate) v.r[i].max_rate = r;
        }
    }
    p->info1_n = info1c_pack(&v, p->info1_bits);
}

/* answer / analogue: INFO1a from the received INFO1c/d (and our own measurement for V.34) */
static void build_info1a(phase2 *p)
{
    info1c_t d;
    info1c_unpack(&d, p->peer1_bits);
    int fo = (int)lround(p->probe.freq_off / 0.02);
    if (!p->probe.ok || fo < -511 || fo > 511) fo = -512;
    if (p->v90 && !p->v34_info1a) {
        info1av_t a = { 0, p->uinfo, best_rate(d.r, 3, 5), fo };  /* upstream 3000/3200/3429 */
        p->info1_n = info1av_pack(&a, p->info1_bits);
    } else {
        info1c_t mine;
        info0_t peer;
        memset(&mine, 0, sizeof mine);
        info0_unpack(&peer, p->peer_bits);
        probe_fill_info1_le(&p->probe, &peer, &mine);
        info1a_t a;
        memset(&a, 0, sizeof a);
        a.sr_a2c = best_rate(d.r, 0, 5);
        a.sr_c2a = best_rate(mine.r, 0, 5);
        info0_t me;
        info0_unpack(&me, p->my_bits);
        limit_sr_diff(d.r, mine.r, peer.max_sr_diff < me.max_sr_diff ? peer.max_sr_diff : me.max_sr_diff,
                      &a.sr_a2c, &a.sr_c2a);
        a.r = mine.r[a.sr_c2a];
        if (p->v34_info1a == 2) a.sr_c2a = 7;  /* test only: bits 37:39 = 7, a mode nobody can run */
        a.freq_offset = fo;
        p->info1_n = info1a_pack(&a, p->info1_bits);
    }
}

static void tone_on(phase2 *p)
{
    tone_tx_set(&p->tone, 1);
    p->tone_on_at = p->n;
    p->state = p->role == P2_CALL ? ST_TONE_C : ST_TONE_A;
    p->t_state = p->n;
}

void phase2_init(phase2 *p, int role, int v90, const info0_t *info0, const info0d_t *d0, double amp)
{
    memset(p, 0, sizeof *p);
    p->role = role;
    p->v90 = v90;
    p->amp = amp;
    p->rtd = -1;
    p->first_rev_rx = -1;
    p->my_rev_at = -1;
    p->peer_frame_at = -1000000;
    p->present_since = -1;
    p->prev_rv = -1;
    p->pend_rv = -1;
    p->unst_start = p->unst_end = p->unst_prev_end = -1000000;
    p->uinfo = P2_UINFO_DEFAULT;
    sd_init(&p->sd, role == P2_CALL ? 2400.0 : 1200.0);
    probe_rx_init(&p->prx, 1e4);
    probe_tx_init(&p->ptx, amp);
    if (role == P2_CALL && v90) {
        info0d_t d;
        memset(&d, 0, sizeof d);
        if (d0) d = *d0;
        d.base = *info0;
        p->my_n = info0d_pack(&d, p->my_bits);
    } else {
        p->my_n = info0_pack(info0, p->my_bits);
    }
    if (role == P2_CALL) {
        tone_tx_init(&p->tone, 1200.0, amp, 0.0, 0.0);
        info_rx_init(&p->irx, 2400.0, 200.0);
        tone_rx_init(&p->trx, 2400.0, 200.0);
    } else {
        tone_tx_init(&p->tone, 2400.0, amp * LVL_M1DB, 1800.0, amp * LVL_M7DB);
        info_rx_init(&p->irx, 1200.0, 200.0);
        tone_rx_init(&p->trx, 1200.0, 200.0);
    }
    /* 11.2.1.x.1: the 75 ms silence ending phase 1 is done by V.8; send INFO0 (bit 28 = 0) now */
    start_info(p, 0);
}

void phase2_retrain(phase2 *p)
{
    phase2 *k = malloc(sizeof *k);           /* what survives a retrain */
    if (!k) return;
    *k = *p;
    info0d_t d;
    memset(&d, 0, sizeof d);
    if (k->role == P2_CALL && k->v90) info0d_unpack(&d, k->my_bits);
    else info0_unpack(&d.base, k->my_bits);
    phase2_init(p, k->role, k->v90, &d.base, &d, k->amp);
    memcpy(p->my_bits, k->my_bits, sizeof p->my_bits); p->my_n = k->my_n;
    memcpy(p->peer_bits, k->peer_bits, sizeof p->peer_bits); p->peer_n = k->peer_n;
    p->peer_frames = k->peer_frames; p->peer_ack = k->peer_ack;
    memcpy(p->info1_cap, k->info1_cap, sizeof p->info1_cap);
    p->info1_pwr_red = k->info1_pwr_red;
    p->info1_add_pwr_red = k->info1_add_pwr_red;
    memcpy(p->info1_carrier, k->info1_carrier, sizeof p->info1_carrier);
    p->uinfo = k->uinfo;
    p->v34_info1a = k->v34_info1a;
    p->recoveries = k->recoveries;
    p->retrains = k->retrains + 1;
    free(k);
    p->itx_active = 0;                       /* no INFO0 this time */
    tone_tx_set(&p->tone, 0);
    p->state = ST_RT_SIL;
    p->t_state = 0;
    p->rt_mode = 1;
}

void phase2_infomarks(phase2 *p)
{
    p->status = P2_RANGED;
    p->itx_active = 0;
    p->info1_mode = p->marks_mode = 0;
    p->ptx_on = 0;
    tone_tx_set(&p->tone, 0);
    p->rev_tx_at = p->stop_at = -1;
    p->marks++;
    p->marks_toneb = 0;
    p->state = p->role == P2_ANSWER ? ST_A_MARKS : ST_C_MARKS;
    p->t_state = p->n;
    sd_init(&p->m1, 2100.0);
    sd_init(&p->m2, 2700.0);
    p->marks_from = p->n;              /* the overall 15 s guard counts from here now */
}

void phase2_run(phase2 *p, const double *rx, double *tx, int n)
{
    int peer_len_ok0 = INFO0_BITS;
    int peer_len_ok1 = (p->role == P2_ANSWER && p->v90) ? INFO0D_BITS : INFO0_BITS;

    for (int i = 0; i < n; i++) {
        info_rx_push(&p->irx, rx[i]);
        tone_rx_push(&p->trx, rx[i]);
        sd_push(&p->sd, rx[i]);
        if (p->state == ST_C_MARKS) { sd_push(&p->m1, rx[i]); sd_push(&p->m2, rx[i]); }
        if (p->state == ST_C_PROBE || p->state == ST_A_PROBE) probe_rx_push(&p->prx, rx[i]);
        long now = p->n;
        int need_repeat = 0, new_info1 = 0;

        /* ---- receive events ---- */
        if (p->irx.frames != p->seen_frames) {
            p->seen_frames = p->irx.frames;
            int L = p->irx.frame_n;
            if (L == peer_len_ok0 || L == peer_len_ok1) {
                memcpy(p->peer_bits, p->irx.frame, (size_t)L);
                p->peer_n = L;
                p->peer_frames++;
                p->peer_ack = p->irx.frame[28];
                p->peer_frame_at = now;
                /* "receives repeated INFO0 sequences" without our ack -> peer missed ours */
                if (p->peer_frames >= 2 && !p->peer_ack) need_repeat = 1;
            } else if ((p->role == P2_CALL && L == INFO1A_BITS) || (p->role == P2_ANSWER && L == INFO1C_BITS)) {
                memcpy(p->peer1_bits, p->irx.frame, (size_t)L);
                p->peer1_n = L;
                p->peer1_frames++;
                new_info1 = 1;
            }
        }
        int  newrev = p->trx.nrev != p->seen_revs;
        long rv = p->trx.last_rev - 1;  /* tone_rx counts samples from 1 */
        p->seen_revs = p->trx.nrev;
        /* presence with hold-over, so the dip at a phase reversal does not reset it */
        if (p->trx.present) {
            p->absent_run = 0;
            if (p->present_since < 0) p->present_since = now;
        } else if (++p->absent_run > P2_STEADY) {
            p->present_since = -1;
        }
        /* DPSK signature: energy over 2.5 ms persists while the 8 ms coherent average collapses
         * (phase keeps flipping). Plain tone, a single reversal's aftermath excepted, never does.
         * The reversal detector alone misses most DPSK flips, so steadiness uses this too. */
        {
            double fa = hypot(p->trx.sfr, p->trx.sfi) / TONE_L;
            double ra = hypot(p->trx.srr, p->trx.sri) / TONE_LR;
            if (2.0 * fa > p->trx.min_amp && ra < 0.5 * fa) {
                if (now - p->unst_end > 8) { p->unst_prev_end = p->unst_end; p->unst_start = now; }
                p->unst_end = now;
                if (p->pend_rv >= 0 && now >= p->pend_rv + P2_CHECK_FROM && ++p->pend_bad > 8)
                    p->pend_rv = -1;
            }
        }
        /* steady tone before this reversal: real reversals follow >= 50 ms of plain tone */
        long pre_quiet = 0;
        if (newrev) {
            long base = p->present_since;
            if (p->prev_rv > base) base = p->prev_rv;
            /* ignore the unsteady episode the reversal itself causes */
            long u = p->unst_start >= rv - 8 ? p->unst_prev_end : p->unst_end;
            if (u > base) base = u;
            pre_quiet = p->present_since < 0 ? 0 : rv - base;
            p->prev_rv = rv;
        }
        /* the peer's reversal is followed by only 10 ms of tone before L1 or silence */
        long verify = (p->state == ST_C_WAIT2 || p->state == ST_C_TONEB2 || p->state == ST_A_WAITREVB)
                      ? P2_VERIFY_L1 : P2_VERIFY;
        /* A candidate reversal stays pending for P2_VERIFY samples and is cancelled by another
         * flip or by the DPSK signature above (an INFO burst starting after plain tone looks like
         * one reversal at first). Real reversals are followed by plain tone or silence.
         * Confirmation at rv + 35 ms still leaves time to place our reply at rv + 40 ms. */
        if (newrev) {
            if (p->pend_rv >= 0 && rv - p->pend_rv < verify) p->pend_rv = -1;
            else if (pre_quiet >= (p->state == ST_C_TONEB2 ? P2_PRE_REV_SHORT : P2_PRE_REV)) {
                p->pend_rv = rv; p->pend_bad = 0;
            }
        }
        int  confirmed = 0;
        long crv = -1;
        if (p->pend_rv >= 0 && now >= p->pend_rv + verify) {
            confirmed = 1;
            crv = p->pend_rv;
            p->pend_rv = -1;
        }
        /* time the tone has been present without a phase reversal */
        long since = p->present_since;
        if (p->prev_rv > since) since = p->prev_rv;
        if (p->unst_end > since) since = p->unst_end;
        long quiet = p->present_since < 0 ? 0 : now - since;
        int  steady = p->trx.present && quiet > P2_STEADY &&
                      p->peer_frames > 0 && now > p->peer_frame_at + P2_GUARD_AFTER_INFO;
        int  steady_noinfo = p->trx.present && quiet > P2_STEADY_NOINFO && p->peer_frames == 0;
        int  rev_ok = confirmed && p->peer_frames > 0 && crv > p->peer_frame_at + P2_GUARD_AFTER_INFO &&
                      crv > p->t_state;

        if (now - p->marks_from > P2_FAIL_TMO && (p->status == P2_RUNNING || p->status == P2_RANGED)) {
            p->status = P2_FAILED;
            p->state = ST_DONE;
            p->itx_active = 0;
            p->ptx_on = 0;
            tone_tx_set(&p->tone, 0);
        }

        /* ---- state machine ---- */
        switch (p->state) {
        case ST_RT_SIL:
            /* 9.5.1: after 70 ms of silence, Tone B; the Tone A reversal is then handled as in 9.2.1.1.3 */
            if (now - p->t_state >= P2_RT_SIL) tone_on(p);
            break;
        case ST_INFO:
            if (p->repeat_info) {
                /* 11.2.2.x.1: stop repeating once the peer acked ours, or its tone follows its INFO0 */
                if (p->peer_frames > 0 && (p->peer_ack || steady)) p->repeat_info = 0;
            } else if (need_repeat || steady_noinfo) {
                p->repeat_info = 1;
                p->recoveries++;
            }
            break;

        case ST_TONE_C:
            if (need_repeat || steady_noinfo) {
                p->recoveries++;
                start_info(p, 1);
            } else if (p->rt_mode && !rev_ok && now - p->t_state > P2_RT_STUCK) {
                /* Retrain stuck: the Dreamcast (2026-11-29) kept Tone A up for 30 s against our Tone B
                 * without reversing it after a retrain we started. Fall back alternately to (a) INFO0d,
                 * as at the start of the call (V.34 11.5.1.1 lets the peer of a retrain answer with
                 * INFO0; a modem that restarted phase 2 waits for it), and (b) a fresh 70 ms silence +
                 * Tone B onset. */
                p->recoveries++;
                if (p->rt_fallbacks++ % 2 == 0) start_info(p, 0);   /* one INFO0d (ack set), then Tone B */
                else { tone_tx_set(&p->tone, 0); p->state = ST_RT_SIL; p->t_state = now; }
            } else if (rev_ok) {
                p->rt_mode = 0;
                /* 11.2.1.1.3: Tone B reversal 40 ms after the Tone A reversal, then 10 ms of B */
                p->first_rev_rx = crv;
                p->rev_tx_at = crv + P2_TURN;
                p->stop_at = p->rev_tx_at + P2_TAIL;
                p->state = ST_C_REV;
                p->t_state = now;
            }
            break;
        case ST_C_REV:
            if (need_repeat) {
                p->recoveries++;
                start_info(p, 1);
            } else if (now >= p->stop_at) {
                p->state = ST_C_WAIT2;
                p->t_state = now;
            }
            break;
        case ST_C_WAIT2:
            if (need_repeat) {
                p->recoveries++;
                start_info(p, 1);
            } else if (confirmed && crv > p->my_rev_at) {
                /* 11.2.1.1.4: RTDEc = (second Tone A reversal) - (our Tone B reversal) - 40 ms */
                p->rtd = crv - p->my_rev_at - P2_TURN;
                p->status = P2_RANGED;
                /* 9.2.1.1.4/5: receive L1 and L2 */
                probe_rx_begin(p);
                p->state = ST_C_PROBE;
                p->t_state = now;
            } else if (now - p->first_rev_rx > P2_REV_TMO) {
                /* 11.2.2.1.3: silence, wait for Tone A, then Tone B again */
                p->recoveries++;
                p->state = ST_C_WAITA;
                p->t_state = now;
            }
            break;
        case ST_C_WAITA:
            if (p->trx.present && quiet > P2_STEADY) tone_on(p);
            break;

        case ST_TONE_A:
            if (need_repeat || steady_noinfo) {
                p->recoveries++;
                start_info(p, 1);
            } else if (steady && now - p->tone_on_at >= P2_MIN_A) {
                /* 11.2.1.2.3: Tone A reversal */
                p->rev_tx_at = now;
                p->state = ST_A_WAITB;
                p->t_state = now;
            }
            break;
        case ST_A_WAITB:
            if (need_repeat) {
                p->recoveries++;
                p->rtd = -1;
                start_info(p, 1);
            } else if (confirmed && crv > p->my_rev_at) {
                /* 11.2.1.2.4/5 */
                p->rtd = crv - p->my_rev_at - P2_TURN;
                p->rev_tx_at = crv + P2_TURN;
                p->stop_at = p->rev_tx_at + P2_TAIL;
                p->state = ST_A_REV2;
                p->t_state = now;
            } else if (now - p->my_rev_at > P2_REV_TMO) {
                /* 11.2.2.2.2: look for Tone B again, then redo 11.2.1.2.3 */
                p->recoveries++;
                p->rtd = -1;
                p->state = ST_TONE_A;
                p->t_state = now;
            }
            break;
        case ST_A_REV2:
            if (now >= p->stop_at) {
                /* 9.2.2.1.5: L1 then L2 right after the 10 ms of Tone A */
                p->status = P2_RANGED;
                probe_tx_begin(p);
                p->state = ST_A_L1L2;
                p->t_state = now;
            }
            break;

        /* ---------------- call / digital modem after ranging ---------------- */
        case ST_C_PROBE:
            if (probe_rx_done(p)) {
                probe_analyse(&p->prx, PROBE_GAP_DB, &p->probe);
                /* 9.2.1.1.5: Tone B, then wait for Tone A and its reversal */
                tone_tx_set(&p->tone, 1);
                p->tone_on_at = now;
                p->rev_tx_at = p->stop_at = -1;
                p->state = ST_C_TONEB2;
                p->t_state = now;
            }
            break;
        case ST_C_TONEB2:
            /* Tone A present for >= 10 ms before its reversal (sliding DFT, blind to L1/L2) */
            if (confirmed && crv > p->t_state && p->sd.on_from > p->t_state &&
                p->sd.on_from <= crv - 80 && p->sd.on_to >= crv - 80) {
                /* 9.2.1.1.6 */
                p->rev_tx_at = crv + P2_TURN;
                p->stop_at = p->rev_tx_at + P2_TAIL;
                p->state = ST_C_REV3;
                p->t_state = now;
            } else if (now - p->t_state > 7200 + p->rtd) {
                /* 9.2.1.2.4: no reversal within 900 ms + RTD: wait 40 ms, reverse anyway */
                p->recoveries++;
                p->rev_tx_at = now + P2_TURN;
                p->stop_at = p->rev_tx_at + P2_TAIL;
                p->state = ST_C_REV3;
                p->t_state = now;
            }
            break;
        case ST_C_REV3:
            if (now >= p->stop_at) {
                probe_tx_begin(p);
                p->state = ST_C_L1L2;
                p->t_state = now;
            }
            break;
        case ST_C_L1L2:
            if (now >= p->l1_from + PROBE_L1_SAMPLES && sd_held(&p->sd, now)) {
                /* 9.2.1.1.7: Tone A while our L2 runs -> INFO1d */
                p->ptx_on = 0;
                build_info1c(p);
                p->info1_tries = 1;
                start_info1(p);
                p->state = ST_C_INFO1;
            } else if (now - (p->l1_from + PROBE_L1_SAMPLES) > 5200 + p->rtd) {
                /* 9.2.1.2.5: retrain (done by the session on P2_FAILED) */
                p->status = P2_FAILED;
                p->ptx_on = 0;
                p->state = ST_DONE;
            }
            break;
        case ST_C_INFO1:
            break;   /* left from the transmit section when the frame is out */
        case ST_C_WAIT1A:
            if (new_info1) {
                p->status = P2_DONE;   /* 9.2.1.1.8: phase 3 next (bits 37:39 = 6) */
                p->state = ST_DONE;
            } else if (now - p->t_state > 5600 + p->rtd) {
                /* 9.2.1.2.6 (simplified): send INFO1d again */
                p->recoveries++;
                if (++p->info1_tries > P2_INFO1_TRIES) {
                    p->status = P2_FAILED;
                    p->state = ST_DONE;
                } else {
                    start_info1(p);
                    p->state = ST_C_INFO1;
                }
            }
            break;

        /* ---------------- answer / analogue modem after ranging ---------------- */
        case ST_A_L1L2: {
            long l2_t = now - (p->l1_from + PROBE_L1_SAMPLES);
            if (l2_t >= 0 && sd_held(&p->sd, now)) {
                /* 9.2.2.1.6: Tone B heard: Tone A 50 ms, reversal, 10 ms, silence */
                p->ptx_on = 0;
                tone_tx_set(&p->tone, 1);
                p->tone_on_at = now;
                p->rev_tx_at = now + P2_TONEA_PRE;
                p->stop_at = p->rev_tx_at + P2_TAIL;
                p->state = ST_A_TONEA2;
                p->t_state = now;
            } else if (l2_t > 4400 + p->rtd + 4800) {
                /* 9.2.2.2.3: no Tone B: back to 9.2.2.1.3 */
                p->recoveries++;
                p->ptx_on = 0;
                p->rtd = -1;
                tone_on(p);
            } else if (l2_t > 4400 + p->rtd) {
                p->ptx_on = 0;     /* L2 lasts at most 550 ms + RTD */
            }
            break;
        }
        case ST_A_TONEA2:
            if (now >= p->stop_at) {
                p->state = ST_A_WAITREVB;
                p->t_state = now;
            }
            break;
        case ST_A_WAITREVB:
            if (confirmed && crv > p->my_rev_at) {
                /* 9.2.2.1.7/8: receive L1 and L2 */
                probe_rx_begin(p);
                p->state = ST_A_PROBE;
                p->t_state = now;
            } else if (now - p->t_state > P2_REV_TMO) {
                p->recoveries++;
                tone_on(p);
            }
            break;
        case ST_A_PROBE:
            if (probe_rx_done(p)) {
                probe_analyse(&p->prx, PROBE_GAP_DB, &p->probe);
                /* 9.2.2.1.8: Tone A, wait for INFO1d */
                tone_tx_set(&p->tone, 1);
                p->tone_on_at = now;
                p->rev_tx_at = p->stop_at = -1;
                p->state = ST_A_WAIT1;
                p->t_state = now;
            }
            break;
        case ST_A_WAIT1:
            if (new_info1) {
                /* 9.2.2.1.9 */
                build_info1a(p);
                p->info1_tries = 1;
                start_info1(p);
                p->state = ST_A_INFO1A;
            } else if (now - p->t_state > 16000 + 2 * (p->rtd > 0 ? p->rtd : 0)) {
                p->status = P2_FAILED;
                tone_tx_set(&p->tone, 0);
                p->state = ST_DONE;
            }
            break;
        case ST_A_INFO1A:
            break;
        case ST_A_MARKS: {
            long tmo = P2_MARKS_TMO + 2 * (p->rtd > 0 ? p->rtd : 0);
            if (!p->itx_active && now - p->t_state >= P2_RT_SIL) {
                /* 11.3.2.2.1: after 70 ms of silence, INFOMARKSa until INFO1c or Tone B */
                start_info(p, 0);
                p->marks_mode = 1;
                p->state = ST_A_MARKS;
            }
            if (new_info1) {
                /* 11.2.1.2.9 again: INFO1a for the (new) INFO1c, then phase 3 */
                p->marks_mode = 0;
                build_info1a(p);
                p->info1_tries = 1;
                start_info1(p);
                p->state = ST_A_INFO1A;
            } else if (p->trx.present && quiet > P2_STEADY) {
                p->marks_toneb = 1;            /* 11.5.2.2: the call modem retrains */
                p->marks_mode = p->itx_active = 0;
                p->status = P2_FAILED;
                p->state = ST_DONE;
            } else if (now - p->t_state > tmo) {
                p->marks_mode = p->itx_active = 0;
                p->status = P2_FAILED;
                p->state = ST_DONE;
            }
            break;
        }
        case ST_C_MARKS:
            if (sd_held(&p->m1, now) && sd_held(&p->m2, now) && !sd_held(&p->sd, now)) {
                /* 11.3.2.1.1: INFOMARKSa -> INFO1c again (as last sent), then 11.2.1.1.8 */
                start_info1(p);
                p->state = ST_C_INFO1;
            } else if (sd_held(&p->sd, now) && now - p->sd.since > P2_STEADY) {
                p->status = P2_FAILED;         /* steady Tone A: the answer modem retrains */
                p->state = ST_DONE;
            } else if (now - p->t_state > P2_MARKS_TMO + 2 * (p->rtd > 0 ? p->rtd : 0)) {
                p->status = P2_FAILED;
                p->state = ST_DONE;
            }
            break;
        default:
            break;
        }

        /* ---- transmit ---- */
        double y = 0.0;
        if (p->itx_active) {
            y = info_tx_sample(&p->itx);
            if (info_tx_done(&p->itx)) {
                p->itx_active = 0;
                p->info1_mode = 0;
                if (p->state == ST_INFO) tone_on(p);
                else if (p->state == ST_C_INFO1) { p->state = ST_C_WAIT1A; p->t_state = now; }
                else if (p->state == ST_A_INFO1A) { p->status = P2_DONE; p->state = ST_DONE; }
            }
        } else if (p->tone.on) {
            if (p->rev_tx_at == now) {
                tone_tx_reverse(&p->tone);
                p->my_rev_at = now;
            }
            if (p->stop_at >= 0 && now >= p->stop_at) {
                tone_tx_set(&p->tone, 0);
                p->stop_at = -1;
            }
            y = tone_tx_sample(&p->tone);
        }
        if (!p->itx_active && !p->tone.on && p->ptx_on)
            y = probe_tx_sample(&p->ptx, now - p->l1_from < PROBE_L1_SAMPLES);
        if (p->state == ST_DONE) { tone_tx_set(&p->tone, 0); p->ptx_on = 0; }
        tx[i] = y;
        p->n++;
    }
}
