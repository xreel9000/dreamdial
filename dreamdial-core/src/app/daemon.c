/* SPDX-License-Identifier: MPL-2.0 */
/* daemon.c - see daemon.h. */
#include "daemon.h"

#include <stdio.h>
#include <string.h>

#include "advice.h"
#include "log.h"
#include "../net/shaper.h"

static const daemon_config_t *C;

static void status(const char *key, const char *value)
{
    if (C->status)
        C->status(C->ctx, key, value);
}

static void on_up(void *ctx)
{
    dpc_log(LOG_INFO, "Dreamcast connected - have fun!");
    status("state", "connected");
    if (C->link.on_up)
        C->link.on_up(ctx);
}

/* Hang up and leave the modem idle, even after a stop request. */
static void cleanup(modem_t *m)
{
    static const unsigned char end_tx[2] = { 0x10, 0x03 };
    if (!m->ser)
        return;
    m->ignore_stop = 1;
    if (m->in_voice_tx) {
        /* out for sure (a dial tone write may still be going), then let the
         * modem play what it has and leave voice mode */
        uint64_t until = plat_now_ms() + 2000;
        m->in_voice_tx = 0;
        while (plat_serial_write(m->ser, end_tx, 2) != 2 && plat_now_ms() < until)
            plat_sleep_ms(10);
        plat_sleep_ms(500);
    }
    modem_hang_up(m);
    m->ignore_stop = 0;
    modem_close(m);
}

int daemon_run(const daemon_config_t *cfg)
{
    static modem_t m;
    link_config_t lc;
    char line[160], digits[32];
    unsigned calls = 0, no_voice = 0;
    int data_only = cfg->data_only, r, ret = 0;
    unsigned answer_delay = cfg->answer_delay_ms ? cfg->answer_delay_ms : 8000;
    unsigned post_connect = cfg->post_connect_ms ? cfg->post_connect_ms : 5000;

    C = cfg;
    lc = cfg->link;
    lc.on_up = on_up;
    modem_init(&m, cfg->device, cfg->dial_tone, cfg->tone_dbm0);
    if (cfg->dial_tone && cfg->tone_region)
        modem_set_tone_region(&m, cfg->tone_region, cfg->tone_dbm0);
    if (cfg->tune_modem)
        cfg->tune_modem(&m);
    if (modem_open(&m) != MODEM_OK) {
        status("error", advice_modem_open(m.path, m.open_err, m.open_why));
        return 1;
    }
    status("modem", cfg->device_name ? cfg->device_name : cfg->device);
    if (!data_only) {
        r = modem_supports_voice(&m);
        if (r == MODEM_STOPPED)
            goto out;
        if (!r) {
            dpc_log(LOG_WARN, "This modem has no voice mode DreamDial can use: it can't play a dial tone or hear the number. "
                    "Using data-only mode (set the Dreamcast to blind dial)");
            data_only = 1;
        }
    }
    if (!cfg->gui)
        dpc_log(LOG_INFO, "Press Ctrl+C to stop.");

    while (!plat_stop_requested()) {
        link_end_t why;
        unsigned rate;
        dpc_log(LOG_INFO, "Ready.");
        status("state", "listening");
        if (data_only) {
            r = modem_answer_blind(&m, line, sizeof line);
        } else {
            r = modem_listen_for_dial(&m, digits, sizeof digits);
            if (r == MODEM_FAIL && !m.voice_worked && ++no_voice >= 2) {
                dpc_log(LOG_WARN, "This modem lists a voice mode, but the dial tone won't start. "
                        "Using data-only mode (set the Dreamcast to blind dial)");
                data_only = 1;
            }
            if (r != MODEM_OK)
                goto failed;
            dpc_log(LOG_INFO, "Dreamcast dialled %s", digits);
            status("state", "answering");
            modem_stop_dial_tone(&m);
            if ((r = modem_wait(answer_delay)) != MODEM_OK)
                goto failed;
            r = modem_answer(&m, line, sizeof line);
            if (r == MODEM_FAIL) {
                char msg[200];
                dpc_log(LOG_WARN, "Could not answer (%s), back to listening", line);
                snprintf(msg, sizeof msg, "Couldn't answer the call (%s).", line);
                status("dropped", msg);
                modem_hang_up(&m);
                continue;
            }
        }
    failed:
        if (r == MODEM_STOPPED)
            break;
        if (r != MODEM_OK) {
            /* the modem stopped responding: try a fresh open once */
            dpc_log(LOG_WARN, "The modem stopped answering: opening it again");
            if (modem_wait(1000) != MODEM_OK)
                break;
            if (modem_open(&m) != MODEM_OK) {
                status("error", advice_modem_lost(m.path, m.open_err));
                ret = 1;
                break;
            }
            continue;
        }
        rate = modem_connect_rate(line);
        if (rate) {
            char sp[48];
            const char *std = modem_standard(&m);
            if (std[0])
                snprintf(sp, sizeof sp, "%u bit/s (%s)", rate, std);
            else
                snprintf(sp, sizeof sp, "%u bit/s", rate);
            status("speed", sp);
        }
        lc.shape_bps = shaper_rate_for(rate, cfg->shape);
        if (lc.shape_bps) {
            unsigned line_rate = rate ? rate : SHAPER_FALLBACK_RATE;
            if (!rate)
                dpc_log(LOG_INFO, "Modem didn't report the line speed, shaping as if %u bit/s", line_rate);
            dpc_log(LOG_INFO, "Download shaper: %u bit/s (%.2f x line %u)", lc.shape_bps, cfg->shape, line_rate);
        }
        if (modem_wait(post_connect) != MODEM_OK)
            break;
        dpc_log(LOG_DEBUG, "Starting PPP");
        why = link_run(m.ser, &lc);
        calls++;
        if (why == LINK_END_STOP)
            break;
        status("state", "ended");
        dpc_log(LOG_INFO, "Resetting the modem");
        m.rxn = 0;
        if (plat_serial_carrier(m.ser) != 1) {
            /* back in command mode: ask for the call report before ATH0,
             * which may clear it */
            modem_log_diagnostics(&m);
        }
        m.ignore_stop = 1;
        modem_hang_up(&m);
        m.ignore_stop = 0;
        if (cfg->max_calls && calls >= cfg->max_calls)
            break;
        if (modem_wait(1000) != MODEM_OK)
            break;
    }
out:
    dpc_log(LOG_INFO, "Stopping...");
    cleanup(&m);
    return ret;
}
