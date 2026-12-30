/* SPDX-License-Identifier: MPL-2.0 */
/* apple.h - the Apple USB Modem (05ac:1401) as a softmodem line: off-hook,
 * dial tone, the Dreamcast's digits, then a softline for softcall (1 ms
 * chunks). A port of src/hw/line.py (DreamcastAnswer, Dtmf); the USB side is
 * rtline.c / applemodem.c (libusb), as the Python engine used them.
 *
 * Built with libusb-1.0 (Linux) when DPC_APPLE is defined; otherwise
 * apple_open() says so and fails. One modem at a time. */
#ifndef DPC_APPLE_H
#define DPC_APPLE_H

#include <stddef.h>

#include "softcall.h"

typedef struct {
    int dial_tone;              /* 0 = silence (the Dreamcast set to blind dial) */
    double f1, f2;              /* dial tone, Hz; f2 = 0 for one tone */
    double tone_dbm0;           /* level per tone */
    const char *log_path;       /* applemodem's own messages (USB, DAA, dropouts); NULL = none */
    const char *listen;         /* modem speaker FIFO (softcall_cfg.listen): the dial tone and digits; NULL = none */
    void *ctx;
    void (*status)(void *ctx, const char *key, const char *value);   /* state: listening, hangup_wait */
} apple_cfg;

/* built with Apple USB Modem support? */
int apple_supported(void);

/* Off-hook, ready to check loop current. Audio starts at pickup.
 * 0 = ok, -3 = claimed but unresponsive, -1 = other error. Details in err. */
int apple_open(const apple_cfg *cfg, char *err, size_t errcap);

/* Wait for the Dreamcast: dial tone when it picks up, then its digits.
 * 0 = it dialled (number, may be empty: answered blind), -1 = stop asked,
 * -2 = the modem sent no sound for 5 s, -3 = a USB line check or audio
 * startup failed, or transfers ended. */
int apple_wait_call(char *number, size_t cap);

/* The answered call's line for softcall_start (1 ms chunks). Call right
 * before softcall_start: it also arms rtline's answer mode. */
void softline_apple(softline *out);

/* The speaker FIFO is open (the dial tone was heard): the call carries on
 * the same stream (softcall_cfg.listen_continues). */
int apple_speaker_on(void);

/* PPP is up: playback gaps from here on are heard by the Dreamcast in data mode
 * (apple_close's summary turns into a warning if there were any). */
void apple_connected(void);

/* On-hook, release the modem. */
void apple_close(void);

/* line.py's DTMF detector (Goertzel, 205-sample window, 80-sample steps),
 * exposed for the tests. */
typedef struct {
    double buf[205];
    char cand, current;
    int hits, misses;
    double last_level;          /* dBFS of the last digit */
} apple_dtmf;
void apple_dtmf_init(apple_dtmf *d);
/* one 80-sample block (linear, +-32768); a digit when first confirmed, else 0 */
char apple_dtmf_feed(apple_dtmf *d, const double *block);

#endif
