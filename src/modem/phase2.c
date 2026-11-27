#include "modem/phase2.h"
#include <math.h>
#include <string.h>

/* Levels (V.34 10.1.2.1, 10.1.2.3.1; V.90 8.2.3.1):
 *   call/digital INFO and Tone B: nominal power.
 *   answer/analogue INFO and Tone A: 1 dB below nominal, plus 1800 Hz guard tone 7 dB below nominal.
 *   (10.1.2.1 as transcribed says the Tone A guard is "at the nominal transmit power"; the INFO
 *   text says -7 dB. We use -7 dB for both; revisit with a real capture.) */
#define LVL_M1DB 0.8913
#define LVL_M7DB 0.4467

enum { ST_INFO, ST_TONE_C, ST_C_REV, ST_C_WAIT2, ST_C_WAITA,
       ST_TONE_A, ST_A_WAITB, ST_A_REV2, ST_DONE };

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
    p->itx_active = 1;
    p->itx_pos = 0;
    p->burst_frames = 0;
    p->repeat_info = repeat;
    tone_tx_set(&p->tone, 0);
    p->rev_tx_at = p->stop_at = -1;
    p->state = ST_INFO;
    p->t_state = p->n;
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

void phase2_run(phase2 *p, const double *rx, double *tx, int n)
{
    int peer_len_ok0 = INFO0_BITS;
    int peer_len_ok1 = (p->role == P2_ANSWER && p->v90) ? INFO0D_BITS : INFO0_BITS;

    for (int i = 0; i < n; i++) {
        info_rx_push(&p->irx, rx[i]);
        tone_rx_push(&p->trx, rx[i]);
        long now = p->n;
        int need_repeat = 0;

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
        /* A candidate reversal stays pending for P2_VERIFY samples and is cancelled by another
         * flip or by the DPSK signature above (an INFO burst starting after plain tone looks like
         * one reversal at first). Real reversals are followed by plain tone or silence.
         * Confirmation at rv + 35 ms still leaves time to place our reply at rv + 40 ms. */
        if (newrev) {
            if (p->pend_rv >= 0 && rv - p->pend_rv < (p->state == ST_C_WAIT2 ? P2_VERIFY_L1 : P2_VERIFY)) p->pend_rv = -1;
            else if (pre_quiet >= P2_PRE_REV) { p->pend_rv = rv; p->pend_bad = 0; }
        }
        int  confirmed = 0;
        long crv = -1;
        long verify = p->state == ST_C_WAIT2 ? P2_VERIFY_L1 : P2_VERIFY;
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

        if (now > P2_FAIL_TMO && p->status == P2_RUNNING) {
            p->status = P2_FAILED;
            p->state = ST_DONE;
            p->itx_active = 0;
            tone_tx_set(&p->tone, 0);
        }

        /* ---- state machine ---- */
        switch (p->state) {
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
            } else if (rev_ok) {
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
                p->state = ST_DONE;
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
                p->status = P2_RANGED; /* next: L1/L2 (11.2.1.2.5) */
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
                if (p->state == ST_INFO) tone_on(p);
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
        if (p->state == ST_DONE) tone_tx_set(&p->tone, 0);
        tx[i] = y;
        p->n++;
    }
}
