/* SPDX-License-Identifier: MPL-2.0 */
/* daemon.h - the hardware-modem call loop: wait for the Dreamcast to dial,
 * answer, run PPP + NAT, hang up, repeat until asked to stop. Same steps and
 * timings as DreamPi (8 s before answering, 5 s after CONNECT). */
#ifndef DPC_DAEMON_H
#define DPC_DAEMON_H

#include "../net/link.h"
#include "../modem/modem.h"

typedef struct {
    const char *device;
    const char *device_name;    /* shown on Home: "Lenovo USB Modem (COM3)"; NULL = device */
    int dial_tone;              /* 0 = silence (Dreamcast set to blind dial) */
    double tone_dbm0;
    const modem_tone_region *tone_region;   /* NULL = North America */
    int data_only;              /* force data-only (no voice mode) */
    int speaker, speaker_volume;    /* the modem's speaker: MODEM_SPK_*, 1 to 3; volume 0 = modem_init's defaults */
    link_config_t link;
    unsigned answer_delay_ms;   /* 0 = 8000 */
    unsigned post_connect_ms;   /* 0 = 5000 */
    double shape;               /* download shaper: fraction of the line speed; 0 = off */
    unsigned max_calls;         /* tests: return after this many calls; 0 = forever */
    int gui;                    /* run by the GUI: no "press Ctrl+C" hint */

    void *ctx;
    /* machine-readable status for the GUI: state, modem, speed, dropped, error */
    void (*status)(void *ctx, const char *key, const char *value);
    void (*tune_modem)(modem_t *m);   /* tests shorten the modem timings */
} daemon_config_t;

/* 0 = stopped normally, 1 = could not run (no modem etc.) */
int daemon_run(const daemon_config_t *cfg);

#endif
