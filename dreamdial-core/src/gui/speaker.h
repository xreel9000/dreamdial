/* SPDX-License-Identifier: MPL-2.0 */
/* speaker.h - the handshake speaker of dreamdial-gui (dreamdial_gui.py
 * HandshakeSpeaker): plays the call audio the engine writes (--listen, 8 kHz
 * mono s16) like an old modem's speaker.
 *
 * The engine always sends the whole call (--listen-always); this side decides
 * what is heard, live: nothing when the sound is off, and from data mode on
 * only with "keep listening" (else it fades out 0.5 s after data mode, like a
 * modem's speaker at CONNECT). Turning either setting on mid-call works. With
 * "Hear retrains" the GUI calls speaker_retrain: heard again until the new CONNECT.
 *
 * Linux/macOS: a FIFO, played through paplay, pw-cat or aplay. Windows: a
 * named pipe, played through waveOut. Never late: audio that doesn't fit the
 * small buffers is dropped instead of queued.
 *
 * Tests: DREAMDIAL_SPEAKER_FILE=path appends what would be played (raw s16)
 * to that file instead of playing it. */
#ifndef DPC_SPEAKER_H
#define DPC_SPEAKER_H

typedef struct speaker speaker;

/* NULL if there is nothing to play with (no player program, no FIFO). */
speaker *speaker_start(void);
void speaker_stop(speaker *s);              /* stops the thread and frees */
const char *speaker_where(const speaker *s);   /* for the engine's --listen */

/* From the GUI's thread, any time. */
void speaker_set(speaker *s, int enabled, int always);
void speaker_new_call(speaker *s);          /* a call is being answered */
void speaker_data_mode(speaker *s);         /* the call reached data mode */
void speaker_retrain(speaker *s);           /* a retrain: heard again until the next speaker_data_mode */

#endif
