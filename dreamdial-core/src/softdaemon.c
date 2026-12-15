/* softdaemon.c - see softdaemon.h. */
#define _POSIX_C_SOURCE 200809L

#include "softdaemon.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "log.h"
#include "shaper.h"
#include "sip.h"

static const softdaemon_config_t *C;
static softcall *g_sc;              /* the call in progress (link_run's task hooks drain it) */
static unsigned g_rate;             /* latest downstream rate the softmodem reported */
static int g_in_link;               /* link_run is running (its shaper can be re-rated) */

static void status(const char *key, const char *value)
{
    if (C->status)
        C->status(C->ctx, key, value);
}

/* softcall's status, from softcall_drain (this thread) */
static void call_status(void *ctx, const char *key, const char *value)
{
    (void)ctx;
    if (!strcmp(key, "speed")) {
        unsigned r = (unsigned)strtoul(value, NULL, 10);
        if (g_in_link && r && r != g_rate && C->shape > 0) {   /* renegotiation / retrain: follow it */
            unsigned bps = shaper_rate_upto(r, C->shape, 56000);
            link_shaper_set_rate(bps);
            dpc_log(LOG_INFO, "Download shaper: %u bit/s (%.2f x line %u)", bps, C->shape, r);
        }
        g_rate = r;
    }
    status(key, value);
}

/* link.c: the carrier is gone - did the Dreamcast hang up? */
static int hung_up(void *ctx)
{
    (void)ctx;
    return g_sc && !strncmp(softcall_why(g_sc), "Dreamcast hung up", 17);
}

/* link.c: the softmodem is retraining (no echo reply can come through) */
static int line_stopped(void *ctx)
{
    (void)ctx;
    return g_sc && softcall_stopped(g_sc);
}

/* softcall's end reason -> what to tell the player (dreamdial_engine.py
 * SOFTV90_DROP_HINTS); the reason itself when no hint fits */
static const char *drop_hint(const char *why)
{
    static const char *const hints[][2] = {
        { "renegotiation timeout", "the line got noisy and the modems could not retrain" },
        { "phase 2 failed", "the line got noisy and the modems could not retrain" },
        { "cleardown", "the Dreamcast's modem ended the connection" },
        { "timeout", "the modems stopped hearing each other" },
    };
    size_t i;
    for (i = 0; i < sizeof hints / sizeof hints[0]; i++)
        if (strstr(why, hints[i][0]))
            return hints[i][1];
    return why;
}

static long log_size(void)
{
    FILE *f;
    long n = -1;
    if (!C->log_path || !(f = fopen(C->log_path, "rb")))
        return -1;
    if (fseek(f, 0, SEEK_END) == 0)
        n = ftell(f);
    fclose(f);
    return n;
}

/* the call's audio + log lines in a new captures_dir/<date>/<time>-dreamdial-core/
 * (src/hw/captures.py's layout, so the analysis tools read it) */
static void save_call(softcall *sc, long log_from, int dropped)
{
    char dir[900], prefix[1000], date[16], hms[16];
    time_t t = time(NULL);
    struct tm tmv;
    double secs;
    int k;
    if (!C->captures_dir || !C->captures_dir[0])
        return;
#ifdef _WIN32
    if (localtime_s(&tmv, &t) != 0)
        return;
#else
    if (!localtime_r(&t, &tmv))
        return;
#endif
    strftime(date, sizeof date, "%Y-%m-%d", &tmv);
    strftime(hms, sizeof hms, "%H%M%S", &tmv);
    plat_mkdir(C->captures_dir);
    snprintf(dir, sizeof dir, "%s/%s", C->captures_dir, date);
    plat_mkdir(dir);
    for (k = 1; k < 100; k++) {
        FILE *probe;
        if (k == 1)
            snprintf(dir, sizeof dir, "%s/%s/%s-dreamdial-core", C->captures_dir, date, hms);
        else
            snprintf(dir, sizeof dir, "%s/%s/%s-dreamdial-core-%d", C->captures_dir, date, hms, k);
        snprintf(prefix, sizeof prefix, "%s/call.log", dir);
        if (!(probe = fopen(prefix, "rb")))
            break;
        fclose(probe);
    }
    if (plat_mkdir(dir) != 0) {
        dpc_log(LOG_WARN, "Could not make %s for the call recording", dir);
        return;
    }
    snprintf(prefix, sizeof prefix, "%s/call", dir);
    secs = softcall_save(sc, prefix);
    if (log_from >= 0 && C->log_path) {
        FILE *in = fopen(C->log_path, "rb"), *out;
        char lp[1010], buf[4096];
        size_t n;
        snprintf(lp, sizeof lp, "%s.log", prefix);
        if (in && fseek(in, log_from, SEEK_SET) == 0 && (out = fopen(lp, "wb"))) {
            while ((n = fread(buf, 1, sizeof buf, in)) > 0)
                fwrite(buf, 1, n, out);
            fclose(out);
        }
        if (in)
            fclose(in);
    }
    if (secs > 0)
        dpc_log(LOG_INFO, "%s: saved its last %.0f s of line audio in %s", dropped ? "Call dropped" : "Call recording",
                secs, dir);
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
    lc.hung_up = hung_up;
    lc.line_stopped = line_stopped;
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
        int ran_ppp = 0, normal;
        long log_from;
        char end[160] = "";

        status("state", "listening");
        if (wait_for_call(&sip) != 0)
            break;
        log_from = log_size();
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
                lc.shape_bps = shaper_rate_upto(g_rate, cfg->shape, 56000);   /* V.90 rates are real here */
                if (lc.shape_bps)
                    dpc_log(LOG_INFO, "Download shaper: %u bit/s (%.2f x line %u)", lc.shape_bps, cfg->shape,
                            g_rate ? g_rate : SHAPER_FALLBACK_RATE);
                dpc_log(LOG_INFO, "Starting PPP");
                ran_ppp = 1;
                g_in_link = 1;
                why = link_run(ser, &lc);
                g_in_link = 0;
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
        while (!softcall_done(g_sc)) {      /* the DSP thread ends the call (cleardown) */
            softcall_drain(g_sc);
            plat_sleep_ms(20);
        }
        softcall_drain(g_sc);
        snprintf(end, sizeof end, "%s", softcall_why(g_sc));
        /* the Dreamcast hangs up after we ended PPP (it stopped answering, an error):
         * that is a drop, whoever put the phone down last */
        normal = (!strncmp(end, "Dreamcast hung up", 17) || !strcmp(end, "stopped") ||
                  (ran_ppp && why == LINK_END_HANGUP) || why == LINK_END_STOP || plat_stop_requested()) &&
                 !(ran_ppp && (why == LINK_END_SILENT || why == LINK_END_ERROR));
        if (softcall_answered(g_sc) && (!normal || C->record_all))
            save_call(g_sc, log_from, !normal);
        softcall_finish(g_sc, end, sizeof end);
        g_sc = NULL;
        plat_close(sp[0]);
        sip.ev_call = sip.ev_end = 0;   /* sip is ours again */
        calls++;
        if (why == LINK_END_STOP || plat_stop_requested())
            break;
        if (normal) {
            if (ran_ppp)
                dpc_log(LOG_INFO, "Call ended, ready for the next one");
            status("state", "ended");
        } else {
            /* "PPP ended": we hung up because PPP did - the link knows why */
            const char *hint = ran_ppp && (!end[0] || !strcmp(end, "PPP ended") || why == LINK_END_SILENT ||
                                           why == LINK_END_ERROR) ? link_end_text(why) : drop_hint(end);
            char msg[240];
            snprintf(msg, sizeof msg, "%s: %s.", ran_ppp ? "Call dropped" : "Couldn't connect", hint);
            dpc_log(LOG_WARN, "%s (%s) Ready for the next one.", msg, end);
            status("dropped", msg);
        }
        if (cfg->max_calls && calls >= cfg->max_calls)
            break;
    }
    dpc_log(LOG_INFO, "Stopping...");
    sip_close(&sip);
    return ret;
}
