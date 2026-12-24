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

enum { MODEM_SPK_OFF, MODEM_SPK_CONNECT, MODEM_SPK_ALWAYS };   /* ATM0; ATM1 = until connected; ATM2 */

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

/* How a modem wants the sound we send in voice mode. Modem families number
 * their formats differently, so we read their own list (AT+VSM=?). */
enum { MODEM_SND_U8, MODEM_SND_S8, MODEM_SND_ULAW, MODEM_SND_ALAW, MODEM_SND_S16 };
typedef struct {
    int id;               /* the number for AT+VSM= */
    int enc;              /* MODEM_SND_* */
    unsigned rate;        /* samples per second */
    int rank;             /* lower = better */
} modem_sound;
#define MODEM_TONE_MAX (11025 * 2)   /* one second at the highest rate, 16-bit */
#define MODEM_MAX_SOUNDS 8

typedef struct {
    plat_serial *ser;
    char path[256];
    uint8_t rx[1024];
    size_t rxn;

    double tone_f1, tone_f2, tone_dbm0;
    int tone_on;                     /* 0 = silence */
    modem_sound snd;                 /* the format the modem took */
    int snd_params;                  /* parameters its AT+VSM= wants: 2 or 4 */
    uint8_t tone[MODEM_TONE_MAX];    /* one second in that format */
    size_t tone_len, tone_pos;
    int voice_worked;                /* the dial tone has started at least once */
    uint64_t tone_until;             /* audio queued in the modem up to this time */
    int in_voice_tx;
    unsigned tone_ahead;             /* ms of dial tone kept queued in the modem */
    int ignore_stop;                 /* cleanup: keep going after a stop request */

    /* timings, in ms (tests shorten them) */
    unsigned digit_timeout;          /* silence that ends the number: 2000 */
    unsigned blind_window_s;         /* data-only: each ATA waits this long: 20 */
    unsigned guard;                  /* +++ guard time: 1200 */
    unsigned atz_settle;             /* after ATZ: 1000 */
    /* the modem's own speaker, or the maker's driver playing it on the PC (ATM / ATL) */
    int speaker;                     /* MODEM_SPK_* */
    int speaker_volume;              /* 1 to 3 */
    int plain_line;                  /* answer without data compression (Saturn games) */
    int star69;                      /* *69 was dialled before the number (DCNet, as on DreamPi) */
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

int modem_reset(modem_t *m);          /* ATZ0, AT&F0, ATE0W2 (or the short forms) */
void modem_hang_up(modem_t *m);
/* 1 if the modem has voice mode (class 8) with a sound format we can send
 * (it is picked here), 0 if not, MODEM_STOPPED */
/* 1 = yes, 0 = no, MODEM_FAIL = it doesn't answer at all, MODEM_STOPPED */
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
/* The same with more patience (a software modem can miss the first commands
 * while it starts): tries times 2 s. why: what went wrong; *gone = no such port. */
int modem_probe_why(const char *path, int tries, char *why, size_t cap, int *gone);

/* Sleep that wakes up for a stop request. */
int modem_wait(unsigned ms);

/* 'CONNECT 31200/ARQ/V34/LAPM' -> 31200. 0 when absent, or when it is a
 * serial port speed (57600, 115200) rather than a line speed. */
unsigned modem_connect_rate(const char *line);

/* Exposed for tests. */
void modem_make_dial_tone(uint8_t *out, size_t n, double dbm0);
void modem_make_tone(uint8_t *out, size_t n, double f1, double f2, double dbm0);
int modem_classes_have_voice(const char *text);
/* One line of the AT+VSM=? answer; 1 = a format we can send. */
int modem_parse_sound(const char *line, modem_sound *out);
/* One second of the tone in a format; returns the bytes written (0: no room). */
size_t modem_render_tone(uint8_t *out, size_t cap, const modem_sound *snd, double f1, double f2, double dbm0, int on);

#endif
