/* SPDX-License-Identifier: MPL-2.0 */
/* callsound.h - what a Conexant USB modem (Lenovo, Dell, Zoom ...) hears on the
 * phone line, on Linux. The modem has no speaker; its second USB configuration
 * adds a channel with the sound its speaker would play (ATM / ATL still decide
 * when). On Windows the modem's own driver plays it instead. */
#ifndef DPC_CALLSOUND_H
#define DPC_CALLSOUND_H

#include <stddef.h>
#include <stdint.h>

/* Before the port is opened. port = the modem's tty; its name may change, the
 * new one goes in newport. volume = 1 to 3. listen = the FIFO the GUI plays (8 kHz mono s16),
 * wav_dir = also save it there, as the modem sends it (16 kHz); either may be NULL.
 * 0 = running, -1 = not this modem, or it can't (reason in err). */
int callsound_start(const char *port, int volume, const char *listen, const char *wav_dir, char *newport, size_t cap,
                    char *err, size_t errcap);
void callsound_new_call(void);      /* the next sound goes in a new WAV file */
void callsound_stop(void);

/* ---- the stream (exposed for tests) ----
 * 16 kHz mono, signed 16-bit, high byte first. 0x19 is an escape: 19 19 = one
 * 0x19 of sound, 19 xx = a message. */
typedef struct {
    int esc, have_hi;
    uint8_t hi;
    int level;                      /* the last speaker level message; -1 = none yet */
    unsigned long messages;
} callsound_rx;
/* n bytes -> samples in out (room for n / 2 + 1); returns how many */
size_t callsound_decode(callsound_rx *r, const uint8_t *p, size_t n, int16_t *out);

/* Until phase 2 (the answer tones, V.8) the modem only sends 7 samples of every
 * 21 1/3, so that part crackles. Rebuilding the holes sounded worse: left as it is. */

/* No thump when the modem picks up the line, an even volume (1 to 3). 8 kHz. */
typedef struct { double x, y, gain, power; long n; } callsound_level;
void callsound_even(callsound_level *l, int volume, int16_t *v, size_t n);

#define CALLSOUND_TAPS 31
typedef struct { double z[CALLSOUND_TAPS]; int at, odd; } callsound_half;
/* 16 kHz -> 8 kHz; returns how many (room for n / 2 + 1) */
size_t callsound_halve(callsound_half *h, const int16_t *in, size_t n, int16_t *out);

#endif
