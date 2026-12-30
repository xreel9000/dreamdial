/* SPDX-License-Identifier: MPL-2.0 */
/* softdaemon.c - see softdaemon.h. */
#define _POSIX_C_SOURCE 200809L

#include "softdaemon.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "advice.h"
#include "log.h"
#include "../net/saturn.h"
#include "../net/shaper.h"
#include "../modem/sip.h"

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
    return g_sc && (!strncmp(softcall_why(g_sc), "Dreamcast hung up", 17) || softcall_peer_disc(g_sc));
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

/* the call's audio + log lines in a new captures_dir/<date>/call-<HH-MM-SS>/, next to
 * that day's session logs (the time is the call's end) */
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
    strftime(hms, sizeof hms, "%H-%M-%S", &tmv);
    plat_mkdir(C->captures_dir);
    snprintf(dir, sizeof dir, "%s/%s", C->captures_dir, date);
    plat_mkdir(dir);
    for (k = 1; k < 100; k++) {
        FILE *probe;
        if (k == 1)
            snprintf(dir, sizeof dir, "%s/%s/call-%s", C->captures_dir, date, hms);
        else
            snprintf(dir, sizeof dir, "%s/%s/call-%s-%d", C->captures_dir, date, hms, k);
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
    {
        char sp[1100];
        dpc_log(LOG_TECH, "%s: saved its last %.0f s of line audio in %s", dropped ? "Call dropped" : "Call recording",
                secs, dpc_short_path(dir, sp, sizeof sp));
    }
}

/* Testing: is there a file of this name in captures_dir? */
static int marker(const char *name)
{
    char path[1000];
    FILE *f;
    if (!C->captures_dir || !C->captures_dir[0])
        return 0;
    snprintf(path, sizeof path, "%s/%s", C->captures_dir, name);
    if (!(f = fopen(path, "rb")))
        return 0;
    fclose(f);
    return 1;
}

/* Testing: a file named record-full-calls in captures_dir keeps whole calls,
 * not just the last ring_secs, as <date>/full-call-<HH-MM-SS>.wav (the time is
 * the call's start). They stay out of the recordings' size limit (logs.c) and
 * go with their day's folder. No setting shows it. NULL = no */
static const char *full_path(char *path, size_t cap)
{
    char day[900], date[16], hms[16];
    time_t t = time(NULL);
    struct tm tmv;
    if (!C->record_all || !marker("record-full-calls"))
        return NULL;
#ifdef _WIN32
    if (localtime_s(&tmv, &t) != 0)
        return NULL;
#else
    if (!localtime_r(&t, &tmv))
        return NULL;
#endif
    strftime(date, sizeof date, "%Y-%m-%d", &tmv);
    strftime(hms, sizeof hms, "%H-%M-%S", &tmv);
    snprintf(day, sizeof day, "%s/%s", C->captures_dir, date);
    plat_mkdir(day);
    snprintf(path, cap, "%s/full-call-%s.wav", day, hms);
    dpc_log(LOG_TECH, "Recording the whole call: full-call-%s.wav", hms);
    return path;
}

static saturn_call sat;             /* this call's, when a Saturn is calling */

static void on_up(void *ctx)
{
    if (C->apple)
        apple_connected();
    if (sat.kind == SAT_NONE || saturn_is_dreamcast(&sat))
        dpc_log(LOG_INFO, "Dreamcast connected - have fun!");
    status("state", "connected");
    if ((sat.kind == SAT_NONE || saturn_is_dreamcast(&sat)) && C->link.on_up)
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

/* apple.c's status (state: listening, hangup_wait) */
static void apple_status(void *ctx, const char *key, const char *value)
{
    (void)ctx;
    status(key, value);
}

/* 1 if the Apple USB Modem is on the USB bus; denied = this user may not use it
 * (to tell "not plugged in" from "not allowed" and "in use") */
static int apple_present(int *denied)
{
    plat_usb_modem m[16];
    int n = plat_usb_modems(m, 16), i;
    *denied = 0;
    for (i = 0; i < n; i++)
        if (m[i].vid == 0x05ac && m[i].pid == 0x1401) {
            *denied = m[i].denied;
            return 1;
        }
    return 0;
}

/* the Apple modem: off-hook until the Dreamcast dials. 0 = call, -1 = stop, 1 = can't go on */
static int apple_wait(apple_cfg *ac, char *number, size_t cap)
{
    char err[200];
    int r;
    r = apple_open(ac, err, sizeof err);
    if (r == -3) {
        dpc_log(LOG_DEBUG, "%s", err);
        status("error", advice_apple_lost(1));
        return 1;
    }
    if (r != 0) {
        int denied, present = apple_present(&denied);
        status("error", advice_apple_open(present, denied, err));
        return 1;
    }
    r = apple_wait_call(number, cap);
    if (r == -2 || r == -3) {
        /* Report loss before teardown: a sick USB device can take seconds to release. */
        status("error", advice_apple_lost(r == -3));
        apple_close();
        return 1;
    }
    if (r != 0)
        apple_close();
    return r;
}

int softdaemon_run(const softdaemon_config_t *cfg)
{
    static sip_t sip;
    apple_cfg ac = cfg->apple_line;
    char number[sizeof sip.number];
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
    ac.ctx = NULL;
    ac.status = apple_status;
    if (!ac.listen)
        ac.listen = cfg->call.listen;     /* the speaker hears our dial tone too */
    if (cfg->apple) {
        if (!apple_supported()) {
            dpc_log(LOG_ERROR, "This copy of DreamDial was built without Apple USB Modem support.");
            dpc_fix("Install DreamDial from a package, or install libusb-1.0 (its development files) and build it again:");
            dpc_fix("  make -C dreamdial-core");
            dpc_details("dreamdial-core built without libusb");
            status("error", "No Apple modem support: This copy was built without it. See the log below.");
            return 1;
        }
        status("modem", "Apple USB Modem (softmodem)");
        dpc_log(LOG_INFO, "SoftV90 softmodem running on the Apple USB Modem (V.90, up to 56k)");
    } else {
        if (sip_open(&sip, sport, rport, 0) != 0) {
            dpc_log(LOG_ERROR, "Can't listen for the phone adapter (ATA): another program is using its network ports.");
            dpc_fix("Close the other program (another DreamDial, or a phone or SIP program), then press Start.");
            dpc_details("UDP port %u (SIP) or %u-%u (RTP) is in use", sport, rport, rport + 1);
            status("error", "Port in use: Another program is using the phone adapter (ATA) ports. Close it, then press Start.");
            return 1;
        }
        status("modem", "phone adapter (ATA, softmodem)");
        dpc_log(LOG_INFO, "SoftV90 on a phone adapter (ATA)%s%s: waiting for its call on SIP port %u",
                cfg->ata_host ? " at " : "", cfg->ata_host ? cfg->ata_host : "", sport);
    }
    if (cfg->link.dcnet)
        dpc_log(LOG_INFO, "DCNet is on: all calls go to DCNet.");
    if (!cfg->gui)
        dpc_log(LOG_INFO, "Press Ctrl+C to stop.");

    while (!plat_stop_requested()) {
        plat_sock sp[2];
        softline line;
        link_end_t why = LINK_END_ERROR;
        int ran_ppp = 0, normal, disc;
        long log_from;
        char end[160] = "", full[1000];

        if (cfg->apple) {
            int w = apple_wait(&ac, number, sizeof number);
            if (w != 0) {
                ret = w > 0;
                break;
            }
        } else {
            dpc_log(LOG_INFO, "Ready.");            /* the Apple modem says it after going off-hook */
            status("state", "listening");
            if (wait_for_call(&sip) != 0)
                break;
            snprintf(number, sizeof number, "%s", sip.number);
        }
        log_from = log_size();
        saturn_parse_number(number, &sat);
        dpc_log(LOG_INFO, "%s dialled %s", sat.kind == SAT_NONE || saturn_is_dreamcast(&sat) ? "Dreamcast" : "Saturn",
                number[0] ? number : "(no number)");
        status("state", "answering");
        if (plat_sockpair(sp) != 0) {
            dpc_log(LOG_ERROR, "Could not make the softmodem's data channel");
            if (cfg->apple)
                apple_close();
            else
                sip_hang_up(&sip, "no data channel");
            ret = 1;
            break;
        }
        g_rate = 0;
        if (cfg->apple) {
            sc_cfg.listen_continues = apple_speaker_on();
            softline_apple(&line);
        } else
            softline_ata(&line, &sip);
        sc_cfg.full_wav = full_path(full, sizeof full);
        sc_cfg.echo_tracking = cfg->call.echo_tracking || marker("echo-tracking");    /* a test file, like the above */
        /* from here until softcall_finish the DSP thread owns the line */
        g_sc = softcall_start(&sc_cfg, &line, sp[0]);
        if (!g_sc) {
            dpc_log(LOG_ERROR, "Could not start the softmodem thread");
            plat_close(sp[0]);
            plat_close(sp[1]);
            if (cfg->apple)
                apple_close();
            else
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
                lc.dialled = !strncmp(number, "*69", 3) ? number + 3 : number;
                lc.dcnet = cfg->link.dcnet || lc.dialled != number;     /* *69 first: DCNet, as on DreamPi */
                lc.saturn = sat.kind == SAT_NONE ? NULL : &sat;
                lc.require_pap = cfg->link.require_pap || !strcmp(lc.dialled, "0642542154");    /* Capcom's number */
                dpc_log(LOG_DEBUG, "%s", lc.saturn ? "Starting the Saturn call" : "Starting PPP");
                ran_ppp = 1;
                g_in_link = 1;
                why = link_run(ser, &lc);
                g_in_link = 0;
                dpc_log(LOG_DEBUG, "PPP ended: %s", link_end_text(why));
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
        disc = softcall_peer_disc(g_sc);
        /* V.42 DISC from the Dreamcast, then cleardown: its modem hung up properly (over the
         * phone adapter the on-hook itself reaches us later, if at all) */
        normal = (!strncmp(end, "Dreamcast hung up", 17) || !strcmp(end, "stopped") || disc ||
                  (ran_ppp && why == LINK_END_HANGUP) || why == LINK_END_STOP || plat_stop_requested()) &&
                 !(ran_ppp && link_end_is_drop(why));
        if (C->record_all && softcall_answered(g_sc))      /* never without being asked */
            save_call(g_sc, log_from, !normal);
        softcall_finish(g_sc, end, sizeof end);
        g_sc = NULL;
        plat_close(sp[0]);
        if (cfg->apple)
            apple_close();          /* on-hook; the next call opens it again */
        else
            sip.ev_call = sip.ev_end = 0;   /* sip is ours again */
        calls++;
        if (why == LINK_END_STOP || plat_stop_requested())
            break;
        if (normal) {
            /* the link said "Disconnected after ..."; "Ready." comes when we listen again */
            status("state", "ended");
        } else {
            /* "PPP ended": we hung up because PPP did - the link knows why */
            const char *hint = ran_ppp && (!end[0] || !strcmp(end, "PPP ended") || (link_end_is_drop(why) &&
                                           why != LINK_END_DCNET)) ? link_end_text(why) : drop_hint(end);
            char msg[240];
            snprintf(msg, sizeof msg, "%s: %s.", ran_ppp ? "Call dropped" : "Couldn't connect", hint);
            dpc_log(LOG_WARN, "%s (%s)", msg, end);
            status("dropped", msg);
        }
        if (cfg->max_calls && calls >= cfg->max_calls)
            break;
    }
    dpc_log(LOG_INFO, "Stopping...");
    if (cfg->apple)
        apple_close();
    else
        sip_close(&sip);
    return ret;
}
