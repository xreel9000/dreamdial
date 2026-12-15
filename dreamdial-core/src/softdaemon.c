/* softdaemon.c - see softdaemon.h. */
#include "softdaemon.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "shaper.h"
#include "sip.h"

static const softdaemon_config_t *C;
static softcall *g_sc;              /* the call in progress (link_run's task hooks drain it) */
static unsigned g_rate;             /* latest downstream rate the softmodem reported */

static void status(const char *key, const char *value)
{
    if (C->status)
        C->status(C->ctx, key, value);
}

/* softcall's status, from softcall_drain (this thread) */
static void call_status(void *ctx, const char *key, const char *value)
{
    (void)ctx;
    if (!strcmp(key, "speed"))
        g_rate = (unsigned)strtoul(value, NULL, 10);
    status(key, value);
}

static void on_up(void *ctx)
{
    dpc_log(LOG_INFO, "Dreamcast connected - have fun!");
    status("state", "connected");
    if (C->link.on_up)
        C->link.on_up(ctx);
}

/* link_run's event loop: keep the softmodem's log moving, then the owner's tasks */
static size_t task_fill(void *ctx, plat_pollent *e, size_t max, int *timeout_ms)
{
    int t = softcall_drain(g_sc);
    if (*timeout_ms < 0 || *timeout_ms > t)
        *timeout_ms = t;
    return C->link.task_fill ? C->link.task_fill(ctx, e, max, timeout_ms) : 0;
}

static void task_done(void *ctx, const plat_pollent *e, size_t n)
{
    if (C->link.task_done)
        C->link.task_done(ctx, e, n);
}

/* between calls: answer SIP (REGISTER, OPTIONS) until the adapter calls; 0 = call, -1 = stop */
static int wait_for_call(sip_t *sip)
{
    while (!plat_stop_requested()) {
        plat_pollent e[4];
        int to = 200;
        size_t k = sip_poll_fill(sip, e, 4, &to);
        plat_poll(e, k, to);
        sip_poll_done(sip, e, k, plat_now_ms());
        if (sip->ev_end) {              /* a call that ended before we took it (cancelled) */
            sip->ev_end = 0;
            sip->ev_call = 0;
        }
        if (sip->ev_call && sip->state != SIP_IDLE) {
            sip->ev_call = 0;
            return 0;
        }
    }
    return -1;
}

int softdaemon_run(const softdaemon_config_t *cfg)
{
    static sip_t sip;
    uint16_t sport = cfg->sip_port ? cfg->sip_port : 5060, rport = cfg->rtp_port ? cfg->rtp_port : 40000;
    softcall_cfg sc_cfg = cfg->call;
    link_config_t lc;
    unsigned calls = 0;
    int ret = 0;

    C = cfg;
    lc = cfg->link;
    lc.on_up = on_up;
    lc.task_fill = task_fill;
    lc.task_done = task_done;
    sc_cfg.ctx = NULL;
    sc_cfg.status = call_status;
    if (sip_open(&sip, sport, rport, 0) != 0) {
        dpc_log(LOG_ERROR, "SIP port %u or RTP port %u is in use (another DreamDial or a SIP program running?)",
                sport, rport);
        status("error", "The phone adapter's SIP port is busy - see the log");
        return 1;
    }
    status("modem", "phone adapter (softmodem)");
    dpc_log(LOG_INFO, "Softmodem on a phone adapter%s%s: waiting for its call on SIP port %u",
            cfg->ata_host ? " at " : "", cfg->ata_host ? cfg->ata_host : "", sport);
    dpc_log(LOG_INFO, cfg->gui ? "Ready." : "Ready. Press Ctrl+C to stop.");

    while (!plat_stop_requested()) {
        plat_sock sp[2];
        softline line;
        link_end_t why = LINK_END_ERROR;
        int ran_ppp = 0;
        char end[160] = "";

        status("state", "listening");
        if (wait_for_call(&sip) != 0)
            break;
        dpc_log(LOG_INFO, "Dreamcast dialled %s", sip.number[0] ? sip.number : "(no number)");
        status("state", "answering");
        if (plat_sockpair(sp) != 0) {
            dpc_log(LOG_ERROR, "Could not make the softmodem's data channel");
            sip_hang_up(&sip, "no data channel");
            ret = 1;
            break;
        }
        g_rate = 0;
        softline_ata(&line, &sip);
        /* from here until softcall_finish the DSP thread owns sip */
        g_sc = softcall_start(&sc_cfg, &line, sp[0]);
        if (!g_sc) {
            dpc_log(LOG_ERROR, "Could not start the softmodem thread");
            plat_close(sp[0]);
            plat_close(sp[1]);
            sip_hang_up(&sip, "no softmodem");
            ret = 1;
            break;
        }
        while (!softcall_done(g_sc) && !softcall_carrier(g_sc)) {
            softcall_drain(g_sc);
            if (plat_stop_requested())
                softcall_stop(g_sc, "stopped");
            plat_sleep_ms(20);
        }
        softcall_drain(g_sc);
        if (softcall_carrier(g_sc)) {
            plat_serial *ser = plat_serial_from_sock(sp[1], softcall_carrier, g_sc);
            if (ser) {
                lc.shape_bps = shaper_rate_for(g_rate, cfg->shape);
                if (lc.shape_bps)
                    dpc_log(LOG_INFO, "Download shaper: %u bit/s (%.2f x line %u)", lc.shape_bps, cfg->shape,
                            g_rate ? g_rate : SHAPER_FALLBACK_RATE);
                dpc_log(LOG_INFO, "Starting PPP");
                ran_ppp = 1;
                why = link_run(ser, &lc);
                dpc_log(LOG_INFO, "PPP ended: %s", link_end_text(why));
                softcall_stop(g_sc, why == LINK_END_STOP ? "stopped" : "PPP ended");
                plat_serial_close(ser);    /* closes sp[1]: the DSP thread sees the end too */
                sp[1] = PLAT_BADSOCK;
            } else {
                softcall_stop(g_sc, "no data channel");
            }
        }
        if (sp[1] != PLAT_BADSOCK)
            plat_close(sp[1]);
        softcall_finish(g_sc, end, sizeof end);
        g_sc = NULL;
        plat_close(sp[0]);
        sip.ev_call = sip.ev_end = 0;   /* sip is ours again */
        calls++;
        if (!ran_ppp && strncmp(end, "Dreamcast hung up", 17) && strcmp(end, "stopped")) {
            char msg[200];
            snprintf(msg, sizeof msg, "The call ended before it connected (%s).", end);
            status("dropped", msg);
        }
        if (why == LINK_END_STOP || plat_stop_requested())
            break;
        status("state", "ended");
        if (cfg->max_calls && calls >= cfg->max_calls)
            break;
    }
    dpc_log(LOG_INFO, "Stopping...");
    sip_close(&sip);
    return ret;
}
