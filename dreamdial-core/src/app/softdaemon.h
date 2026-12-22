/* SPDX-License-Identifier: MPL-2.0 */
/* softdaemon.h - the softmodem call loop: wait for the Dreamcast's call,
 * answer with SoftV90 (softcall.h), run PPP + NAT over it, hang up, repeat
 * until asked to stop. Two lines: a phone adapter (ATA: its SIP call; it
 * plays the dial tone and collects the number) or the Apple USB Modem
 * (apple.h: off-hook, our dial tone, the digits). The counterpart of
 * daemon.c for hardware modems; same status keys for the GUI. */
#ifndef DPC_SOFTDAEMON_H
#define DPC_SOFTDAEMON_H

#include <stdint.h>

#include "../modem/apple.h"
#include "../net/link.h"
#include "../modem/softcall.h"

typedef struct {
    uint16_t sip_port;          /* 0 = 5060 */
    uint16_t rtp_port;          /* 0 = 40000 */
    const char *ata_host;       /* shown in the log only (the adapter's address) */
    int apple;                  /* the Apple USB Modem instead of an adapter */
    apple_cfg apple_line;       /* its dial tone; ctx / status are set by softdaemon_run */
    softcall_cfg call;          /* status / ctx are set by softdaemon_run */
    link_config_t link;
    double shape;               /* download shaper: fraction of the line speed; 0 = off */
    unsigned max_calls;         /* tests: return after this many calls; 0 = forever */
    int gui;                    /* run by the GUI: no "press Ctrl+C" hint */
    /* call recordings (call.ring_secs of line audio + this call's log) go to
     * captures_dir/<date>/call-<HH-MM-SS>/: after a dropped call, or
     * after every answered call with record_all. NULL = none */
    const char *captures_dir;
    int record_all;
    const char *log_path;       /* the run's log file: its lines for the call go in call.log; may be NULL */

    void *ctx;
    /* machine-readable status for the GUI: state, modem, speed, dropped, error */
    void (*status)(void *ctx, const char *key, const char *value);
} softdaemon_config_t;

/* 0 = stopped normally, 1 = could not run (SIP port busy, no Apple modem etc.) */
int softdaemon_run(const softdaemon_config_t *cfg);

#endif
