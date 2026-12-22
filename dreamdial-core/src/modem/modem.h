/* SPDX-License-Identifier: MPL-2.0 */
/* modem.h - AT modem control for the hardware path: dial tone, hearing the
 * number the Dreamcast dials, answering. Same steps and timings as
 * DreamPi and dreamdial_engine.py.
 *
 * Every call blocks (with a timeout) and returns early with MODEM_STOPPED
 * when plat_stop_requested() turns true. */
#ifndef DPC_MODEM_H
#define DPC_MODEM_H

#include <stddef.h>
#include <stdint.h>

#include "../platform/plat.h"

#define MODEM_OK 0
#define MODEM_FAIL (-1)
#define MODEM_STOPPED (-3)

#define MODEM_TONE_LEN 8000          /* one second of 8 kHz audio; loops cleanly */
#define MODEM_DIAL_TONE_DBM0 (-13.0) /* North American dial tone level, per tone */

/* Dial tones by region (ITU-T E.180 / E.300 Suppl.), all continuous and made
 * in code. Whole-Hz frequencies, so one second loops seamlessly. A one-tone
 * region plays 3 dB louder by default so the total power matches two tones. */
typedef struct {
    const char *name;     /* --dial-tone value */
    const char *label;
    double f1, f2;        /* Hz; f2 = 0 for a single tone */
} modem_tone_region;
extern const modem_tone_region MODEM_TONE_REGIONS[];
/* by name ("standard" = North America); NULL if unknown */
const modem_tone_region *modem_find_tone_region(const char *name);
#define MODEM_SERIAL_SPEED 57600

typedef struct {
    plat_serial *ser;
    char path[256];
    uint8_t rx[512];
    size_t rxn;

    uint8_t tone[MODEM_TONE_LEN];    /* 8-bit unsigned PCM */
    size_t tone_pos;
    uint64_t tone_until;             /* audio queued in the modem up to this time */
    int in_voice_tx;
    int ignore_stop;                 /* cleanup: keep going after a stop request */

    /* timings, in ms (tests shorten them) */
    unsigned digit_timeout;          /* silence that ends the number: 2000 */
    unsigned blind_window_s;         /* data-only: each ATA waits this long: 20 */
    unsigned guard;                  /* +++ guard time: 1200 */
    unsigned atz_settle;             /* after ATZ: 1000 */
    char carrier[16];                /* last "+MCR: V90" (AT+MR=2), "" if none */
    char open_err[160];              /* why the last modem_open failed (the system's words) */
    int open_why;                    /* ... as PLAT_OPEN_* */
} modem_t;

/* dial_tone = 0 plays silence instead (the Dreamcast must be set to blind dial). */
void modem_init(modem_t *m, const char *path, int dial_tone, double dbm0);
/* Switch the dial tone to another region's (dbm0 per tone). */
void modem_set_tone_region(modem_t *m, const modem_tone_region *r, double dbm0);
int modem_open(modem_t *m);           /* (re)opens the port */
void modem_close(modem_t *m);

/* Send an AT command; returns MODEM_OK when the modem answers OK, CONNECT or
 * VCON (the line goes into line/cap when given), MODEM_FAIL on ERROR, NO
 * CARRIER etc. or timeout. ignore_ok: wait past OK (for ATA). */
int modem_command(modem_t *m, const char *cmd, unsigned timeout_ms, int ignore_ok,
                  char *line, size_t cap);
/* The standard of the last answered call from the modem's own +MCR report
 * ("V.90", "V.34", "V.32bis" ...), "" if the modem didn't say. */
const char *modem_standard(const modem_t *m);

int modem_reset(modem_t *m);          /* ATZ0, AT&F0, ATE0W2 */
void modem_hang_up(modem_t *m);
/* 1 if AT+FCLASS=? lists voice (class 8), 0 if not, MODEM_STOPPED */
int modem_supports_voice(modem_t *m);

/* Plays dial tone until the Dreamcast dials a number; digits gets it.
 * Ignores the *70 / *69 prefixes. */
int modem_listen_for_dial(modem_t *m, char *digits, size_t cap);
void modem_stop_dial_tone(modem_t *m);
int modem_answer(modem_t *m, char *line, size_t cap);
/* Data-only modems: answer again and again until a call connects. */
int modem_answer_blind(modem_t *m, char *line, size_t cap);
void modem_log_diagnostics(modem_t *m);   /* AT#UD / ATI11 after a call */

/* 1 if something at path answers "AT" with OK within 2 s. */
int modem_probe(const char *path);

/* Sleep that wakes up for a stop request. */
int modem_wait(unsigned ms);

/* 'CONNECT 31200/ARQ/V34/LAPM' -> 31200. 0 when absent, or when it is a
 * serial port speed (57600, 115200) rather than a line speed. */
unsigned modem_connect_rate(const char *line);

/* Exposed for tests. */
void modem_make_dial_tone(uint8_t *out, size_t n, double dbm0);
void modem_make_tone(uint8_t *out, size_t n, double f1, double f2, double dbm0);
int modem_classes_have_voice(const char *text);

#endif
