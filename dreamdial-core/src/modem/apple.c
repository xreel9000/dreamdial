/* SPDX-License-Identifier: MPL-2.0 */
/* apple.c - see apple.h. The waiting and the digits follow src/hw/line.py
 * (DreamcastAnswer, Dtmf) and keep its log wording. */
#include "apple.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../app/log.h"
#include "../platform/plat.h"

#define FS 8000
#define BLOCK 80                    /* 10 ms steps while waiting, as line.py */
#define CHUNK 8                     /* 1 ms chunks in the call, as librtline */
#define DTMF_N 205
#define PI 3.14159265358979323846

/* ------------------------------------------------------------------ DTMF (line.py Dtmf) */

static const double DTMF_F[8] = { 697.0, 770.0, 852.0, 941.0, 1209.0, 1336.0, 1477.0, 1633.0 };
static const char *const DTMF_KEYS[4] = { "123A", "456B", "789C", "*0#D" };
static double g_cos[8][DTMF_N], g_sin[8][DTMF_N];
static int g_tables;

void apple_dtmf_init(apple_dtmf *d)
{
    int k, n;
    memset(d, 0, sizeof *d);
    if (!g_tables) {
        for (k = 0; k < 8; k++)
            for (n = 0; n < DTMF_N; n++) {
                g_cos[k][n] = cos(2 * PI * DTMF_F[k] * n / FS);
                g_sin[k][n] = sin(2 * PI * DTMF_F[k] * n / FS);
            }
        g_tables = 1;
    }
}

/* the key in the window, or 0: two tones (one row, one column) carry most of the energy */
static char dtmf_classify(apple_dtmf *d)
{
    const double min_rms = 150.0;
    double e[8], tot = 0.0, r1, r2, c1, c2, twist;
    int k, n, ri = 0, ci = 4;
    for (n = 0; n < DTMF_N; n++)
        tot += d->buf[n] * d->buf[n];
    if (tot < DTMF_N * min_rms * min_rms)
        return 0;
    for (k = 0; k < 8; k++) {
        double re = 0.0, im = 0.0;
        for (n = 0; n < DTMF_N; n++) {
            re += d->buf[n] * g_cos[k][n];
            im += d->buf[n] * g_sin[k][n];
        }
        e[k] = 2.0 * (re * re + im * im) / DTMF_N;
    }
    for (k = 1; k < 4; k++)
        if (e[k] > e[ri])
            ri = k;
    for (k = 5; k < 8; k++)
        if (e[k] > e[ci])
            ci = k;
    if (e[ri] + e[ci] < 0.6 * tot)
        return 0;
    r1 = e[ri];
    c1 = e[ci];
    r2 = c2 = 0.0;                  /* the second strongest of each group */
    for (k = 0; k < 4; k++)
        if (k != ri && e[k] > r2)
            r2 = e[k];
    for (k = 4; k < 8; k++)
        if (k != ci && e[k] > c2)
            c2 = e[k];
    if (r2 > r1 / 6 || c2 > c1 / 6)
        return 0;
    twist = r1 / c1;
    if (!(twist > 1.0 / 8 && twist < 8))   /* within ~9 dB of each other */
        return 0;
    d->last_level = 10 * log10(tot / DTMF_N / (32768.0 * 32768.0) + 1e-12);
    return DTMF_KEYS[ri][ci - 4];
}

char apple_dtmf_feed(apple_dtmf *d, const double *block)
{
    char k;
    memmove(d->buf, d->buf + BLOCK, (DTMF_N - BLOCK) * sizeof d->buf[0]);
    memcpy(d->buf + DTMF_N - BLOCK, block, BLOCK * sizeof d->buf[0]);
    k = dtmf_classify(d);
    if (k && k == d->cand) {
        d->hits++;
    } else {
        d->cand = k;
        d->hits = k ? 1 : 0;
    }
    if (!k) {
        if (++d->misses >= 3)
            d->current = 0;
    } else {
        d->misses = 0;
    }
    if (d->cand && d->hits >= 3 && d->current != d->cand) {
        d->current = d->cand;
        return d->cand;
    }
    return 0;
}

#ifdef DPC_APPLE

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

/* rtline.c (with applemodem.c inside): the USB side */
int rt_listen(const char *logpath, int reg26, int lc_ms, int npkt, int nxfer, int target);
int rt_idle_lc(void);
int rt_start_audio(void);
int rt_read(short *buf, int n, int timeout_ms);
int rt_write(const short *buf, int n);
void rt_lc(int *lc, long *seq);
void rt_lc_pause(int on);
int rt_rx_backlog(void);
int rt_rx_skip(int n);
void rt_answer(void);
void rt_close(void);
void rt_stats(long *o);

/* rt_stats: the values the reports use */
enum { ST_UNDERRUN = 0, ST_DROPPED = 1, ST_TRIMMED = 2, ST_HELD = 3, ST_LEVEL_MIN = 6, ST_LEVEL_MAX = 7,
       ST_RX_OVER = 13, ST_ALIVE = 15, ST_ZERO_RUNS = 16, ST_ZERO_AT = 17, ST_ZERO_LEN = 18, ST_REC_EMPTY = 19,
       ST_REC_ODD = 20, ST_REC_BAD = 21, ST_USB_ERR = 22, ST_REC_PKTS = 23, ST_CLAMPED = 24, ST_CLAMP_EVENTS = 25,
       ST_N = 26 };

/* src/hw/rtline.py RtModem: 3 transfers of one 1 ms packet, 4 ms playback cushion,
 * loop current every 200 ms, DAA DC termination 0xC2 before off-hook (line.py reg26) */
#define RT_NPKT 1
#define RT_XFERS 3
#define RT_CUSHION 32
#define RT_LC_MS 200
#define RT_REG26 0xC2

/* The console hanging up leaves the line open, and the modem then delivers one full-scale value
 * (-31703) without end. No signal does that. Needs no USB command, so it works while the loop
 * current checks are paused. Breaks of 0.17 s were seen in a call that went on. */
#define PIN_LEVEL 30000
#define PIN_HUNG FS                 /* 1 s */

typedef enum { W_WAIT, W_STALE, W_DIALTONE, W_DIGITS } wstate;

static struct {
    int open;
    apple_cfg cfg;
    double tone[FS];                /* 1 s of dial tone (whole cycles: loops seamlessly) */
    long tpos;
    /* waiting (line.py DreamcastAnswer) */
    wstate st;
    long n, offhook_n, last_digit_n, break_n;
    long seen_seq;
    int on_count, off_count, pulse_breaks;
    char digits[40];
    apple_dtmf dtmf;
    /* the call (softline) */
    long call_seq;
    int call_off, hung, dead;
    short pin_v;                    /* the last sample received, and how often in a row it came */
    long pin_n;
    /* the call's USB news (softline report, as rtline.py report()): counters at the last report */
    long st_last[ST_N], st_now[ST_N], st_base[ST_N];   /* base: at the answer */
    long st_conn[ST_N];             /* at the connection (apple_connected): what the Dreamcast heard in data mode */
    int st_step, st_call, st_conn_set;
    /* the modem speaker (cfg.listen): the dial tone and the digits, then softcall's handshake */
    int spk_fd;
    long spk_retry;
    softcall_spk_level spk_lv;
} A;

int apple_supported(void) { return 1; }

static void status(const char *key, const char *value)
{
    if (A.cfg.status)
        A.cfg.status(A.cfg.ctx, key, value);
}

static void to_s16(const double *x, short *out, int n);

/* one block onto the line */
static void play(const double *tx, int n)
{
    short out[BLOCK];
    to_s16(tx, out, n);
    rt_write(out, n);
}

static int listen_for_current(void)
{
    return rt_listen(A.cfg.log_path, RT_REG26, RT_LC_MS, RT_NPKT, RT_XFERS, RT_CUSHION);
}

int apple_open(const apple_cfg *cfg, char *err, size_t errcap)
{
    double amp;
    int i, r;
    if (A.open)
        return 0;
    memset(&A, 0, sizeof A);
    A.cfg = *cfg;
    A.spk_fd = -1;
    amp = 32767 * 0.6134 * pow(10.0, cfg->tone_dbm0 / 20);    /* line.py dial_tone */
    for (i = 0; i < FS; i++) {
        double t = (double)i / FS;
        A.tone[i] = cfg->dial_tone ? amp * (sin(2 * PI * cfg->f1 * t) + (cfg->f2 > 0 ? sin(2 * PI * cfg->f2 * t) : 0.0))
                                   : 0.0;
    }
    r = listen_for_current();
    if (r) {
        snprintf(err, errcap, r == -3 ? "Apple USB Modem not found, or no permission to use it"
                                      : "could not start the Apple USB Modem (error %d)", r);
        return r == -5 ? -3 : -1;  /* claimed, but USB setup failed */
    }
    A.open = 1;
    dpc_log(LOG_DEBUG, "hook: off-hook (Apple modem), checking loop current with audio idle");
    return 0;
}

/* ------------------------------------------------------------------ the modem speaker */

/* Like pppbridge.py's HandshakeSpeaker: what is on the line from the dial tone
 * on (our tone, the Dreamcast's digits) goes to the GUI's FIFO, the same mix
 * and level as softcall's. The FIFO stays open into the call, so the GUI hears
 * one stream from the dial tone through the handshake; it is closed on-hook.
 * Never blocks: no reader = try again in a second, full pipe = block dropped. */
static void spk_close(int fade)
{
    if (A.spk_fd < 0)
        return;
    if (fade) {
        double z[BLOCK] = {0};
        int16_t out[BLOCK];
        softcall_spk_mix(&A.spk_lv, z, z, out, 1);
        if (write(A.spk_fd, out, sizeof out) < 0) {
            /* gone or full: nothing to fade */
        }
    }
    close(A.spk_fd);
    A.spk_fd = -1;
}

static void spk_feed(const double *rx, const double *tx)
{
    int16_t out[BLOCK];
    if (!A.cfg.listen || !A.cfg.listen[0])
        return;
    if (A.spk_fd < 0) {
        if (A.n < A.spk_retry)
            return;
        A.spk_retry = A.n + FS;
        A.spk_fd = open(A.cfg.listen, O_WRONLY | O_NONBLOCK);
        if (A.spk_fd < 0)
            return;
        fcntl(A.spk_fd, F_SETFD, FD_CLOEXEC);
        memset(&A.spk_lv, 0, sizeof A.spk_lv);
    }
    softcall_spk_mix(&A.spk_lv, rx, tx, out, 0);
    if (write(A.spk_fd, out, sizeof out) < 0 && errno != EAGAIN)
        spk_close(0);                       /* the player went away: try again later */
}

int apple_speaker_on(void)
{
    return A.spk_fd >= 0;
}

void apple_connected(void)
{
    if (!A.open || !A.st_call)
        return;
    rt_stats(A.st_conn);
    A.st_conn_set = 1;
}

void apple_close(void)
{
    if (!A.open)
        return;
    if (A.st_call) {                        /* rtline.py close(): the call's playback in one line */
        long s[ST_N];
        rt_stats(s);
        const long *b = A.st_base;
        long late = s[ST_DROPPED] - b[ST_DROPPED], over = s[ST_RX_OVER] - b[ST_RX_OVER],
             glitch = s[ST_CLAMP_EVENTS] - b[ST_CLAMP_EVENTS],
             /* gaps the Dreamcast heard while connected; the ones before (the buffer filling
              * during the handshake) are normal */
             under_conn = A.st_conn_set ? s[ST_UNDERRUN] - A.st_conn[ST_UNDERRUN] : 0;
        /* a technical line when all is well, a warning when something was lost or patched */
        int bad = late > 0 || over > 0 || glitch > 0 || under_conn > 0;
        dpc_log(bad ? LOG_WARN : LOG_TECH,
                "rtline: this call's playback: level %ld..%ld, underrun %ld samples (%ld while connected, %ld late "
                "dropped), trimmed %ld, held %ld; capture overflow %ld; glitches absorbed %ld",
                s[ST_LEVEL_MIN], s[ST_LEVEL_MAX], s[ST_UNDERRUN] - b[ST_UNDERRUN], under_conn, late,
                s[ST_TRIMMED] - b[ST_TRIMMED], s[ST_HELD] - b[ST_HELD], over, glitch);
        A.st_call = 0;
    }
    spk_close(0);                           /* softcall faded it out already */
    rt_close();
    A.open = 0;
    dpc_log(LOG_DEBUG, "hook: on-hook (Apple modem)");
}

/* a new loop-current reading (every 200 ms): line.py DreamcastAnswer._poll_lc */
static void line_current(int lc, int early)
{
    if (lc > 0) {
        A.on_count++;
        A.off_count = 0;
    } else {
        A.off_count++;
        A.on_count = 0;
    }
    if (A.st == W_WAIT && early && lc > 0) {
        /* current within 2 s of going off-hook: the Dreamcast is still off-hook from the
         * last call (its modem may still be retraining). Not a new call: wait for it to hang up. */
        A.st = W_STALE;
        dpc_log(LOG_INFO, "Dreamcast still off-hook from the last call (loop current %d); "
                          "waiting for it to hang up", lc);
        status("state", "hangup_wait");
    } else if (A.st == W_STALE) {
        if (A.off_count >= 3) {
            A.st = W_WAIT;
            A.on_count = 0;
            dpc_log(LOG_INFO, "Dreamcast hung up");
            dpc_log(LOG_INFO, "Ready.");
            status("state", "listening");
        }
    } else if (A.st == W_WAIT && A.on_count >= 2) {
        A.offhook_n = A.n;
        A.st = W_DIALTONE;
        A.tpos = 0;
        dpc_log(LOG_INFO, "Dreamcast off-hook (loop current %d): %s", lc,
                A.cfg.dial_tone ? "playing the dial tone" : "sending silence (no dial tone)");
    } else if ((A.st == W_DIALTONE || A.st == W_DIGITS) && A.off_count == 1) {
        A.pulse_breaks++;           /* short breaks could be pulse dialing */
    }
    if (A.st == W_DIALTONE || A.st == W_DIGITS) {
        if (lc == 0 && A.off_count == 1) {
            A.break_n = A.n;
        } else if (lc > 0 && A.on_count == 1 && A.break_n > 0) {
            dpc_log(LOG_INFO, "loop current back after %.1f s without it (line break, not a hang-up)",
                    (A.n - A.break_n) / (double)FS);
            A.break_n = 0;
        }
    }
}

static void to_s16(const double *x, short *out, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        double v = x[i] > 32767 ? 32767 : x[i] < -32767 ? -32767 : x[i];
        out[i] = (short)lrint(v);
    }
}

/* No audio clock while waiting. Only the stale-call guard needs elapsed
 * time here. Dial tone and digits still use sample time. */
static int wait_pickup(uint64_t start)
{
    int lc, r, misses = 0;
    while (!plat_stop_requested()) {
        lc = rt_idle_lc();
        if (plat_stop_requested())
            break;
        if (lc < 0) {
            A.on_count = A.off_count = 0;
            if (++misses < 2)
                continue;
            dpc_log(LOG_DEBUG, "Apple modem: no reply to two idle line checks");
            return -3;
        }
        misses = 0;
        line_current(lc, plat_now_ms() - start < 2000);
        if (A.st != W_DIALTONE)
            continue;
        rt_lc(&lc, &A.seen_seq);
        r = rt_start_audio();
        if (r) {
            dpc_log(LOG_DEBUG, "Apple modem: could not start USB audio (%d)", r);
            return -3;
        }
        dpc_log(LOG_DEBUG, "Apple modem: streaming in 1 ms USB packets");
        return 0;
    }
    return -1;
}

int apple_wait_call(char *number, size_t cap)
{
    const double digit_gap = 2.0, blind_after = 15.0;
    short in[BLOCK];
    double rx[BLOCK], tx[BLOCK];
    int i, misses = 0;
    uint64_t start = plat_now_ms();
    if (!A.open)
        return -2;
    A.st = W_WAIT;
    A.n = 0;
    A.on_count = A.off_count = A.pulse_breaks = 0;
    A.digits[0] = 0;
    A.break_n = 0;
    apple_dtmf_init(&A.dtmf);
    dpc_log(LOG_INFO, "Apple modem off-hook (waiting for call)");
    dpc_log(LOG_INFO, "Ready.");
    status("state", "listening");
    while (!plat_stop_requested()) {
        char d;
        int r, lc;
        long seq;
        if (A.st == W_WAIT) {
            r = wait_pickup(start);
            if (r)
                return r;
        }
        r = rt_read(in, BLOCK, 1000);
        if (r < 0)
            return -3;                      /* no transfers left: the modem went away */
        if (r == 0) {
            if (++misses >= 5) {
                dpc_log(LOG_DEBUG, "Apple modem: no audio for 5 s");
                return -2;
            }
            continue;
        }
        misses = 0;
        for (i = 0; i < BLOCK; i++)
            rx[i] = in[i];
        rt_lc(&lc, &seq);
        if (seq != A.seen_seq && lc >= 0) {
            A.seen_seq = seq;
            line_current(lc, 0);
        }
        if (A.off_count >= 5) {                 /* 1 s without current: hung up before dialling */
            dpc_log(LOG_INFO, "Dreamcast hung up before dialling");
            spk_close(1);
            rt_close();
            if (listen_for_current() != 0)
                return -3;
            A.st = W_WAIT;
            A.on_count = A.off_count = A.pulse_breaks = 0;
            A.break_n = 0;
            A.digits[0] = 0;
            apple_dtmf_init(&A.dtmf);
            continue;
        }
        d = apple_dtmf_feed(&A.dtmf, rx);
        if (d) {
            size_t len = strlen(A.digits);
            if (!len)
                dpc_log(LOG_INFO, "Hearing digits (dial tone stopped)");
            if (len + 1 < sizeof A.digits) {
                A.digits[len] = d;
                A.digits[len + 1] = 0;
            }
            A.last_digit_n = A.n;
            dpc_log(LOG_DEBUG, "  DTMF '%c' at %.1f dBFS -> number so far %s", d, A.dtmf.last_level, A.digits);
            A.st = W_DIGITS;
        }
        memset(tx, 0, sizeof tx);
        if (A.st == W_DIALTONE) {
            if (blind_after > 0 && A.n - A.offhook_n > (long)(blind_after * FS)) {
                dpc_log(LOG_INFO, "No digits after %.0f s off-hook (pulse dialing? %d loop breaks seen); answering anyway",
                        blind_after, A.pulse_breaks);
                if (cap)
                    number[0] = 0;
                return 0;
            }
            for (i = 0; i < BLOCK; i++)
                tx[i] = A.tone[(A.tpos + i) % FS];
            A.tpos = (A.tpos + BLOCK) % FS;
        } else if (A.st == W_DIGITS && A.n - A.last_digit_n > (long)(digit_gap * FS)) {
            if (!strcmp(A.digits, "*70") || !strcmp(A.digits, "*69")) {
                dpc_log(LOG_INFO, "Prefix %s, still listening", A.digits);
                A.digits[0] = 0;
                A.last_digit_n = A.n;
            } else {
                dpc_log(LOG_DEBUG, "Dialed number: %s", A.digits);   /* the call loop logs it */
                snprintf(number, cap, "%s", A.digits);
                return 0;
            }
        }
        spk_feed(rx, tx);
        play(tx, BLOCK);
        A.n += BLOCK;
    }
    return -1;
}

/* ------------------------------------------------------------------ the call's softline */

static int ap_read(void *ctx, double *rx, int n, int timeout_ms)
{
    short buf[BLOCK];
    int lc, k, i;
    long seq;
    (void)ctx;
    if (n > BLOCK)
        n = BLOCK;
    rt_lc(&lc, &seq);
    if (seq != A.call_seq && lc >= 0) {
        A.call_seq = seq;
        A.call_off = lc == 0 ? A.call_off + 1 : 0;
        /* 3 s without loop current (line.py: 15 polls in data mode; retrains can dip it) */
        if (A.call_off >= 15)
            A.hung = 1;
    }
    if (A.hung)
        return -1;
    k = rt_read(buf, n, timeout_ms);
    if (k < 0) {
        A.dead = 1;
        return -1;
    }
    for (i = 0; i < k; i++) {
        rx[i] = buf[i];
        if (buf[i] != A.pin_v || (buf[i] < PIN_LEVEL && buf[i] > -PIN_LEVEL))
            A.pin_n = 0;
        A.pin_v = buf[i];
        if (++A.pin_n >= PIN_HUNG)
            A.hung = 1;             /* the next read ends the call */
    }
    return k;
}

static void ap_write(void *ctx, const double *tx, int n)
{
    (void)ctx;
    if (n > BLOCK)
        n = BLOCK;
    play(tx, n);
}

static const char *ap_ended(void *ctx)
{
    (void)ctx;
    if (A.hung)
        return "Dreamcast hung up (no loop current)";   /* the shared wording for a normal end */
    if (A.dead)
        return "the Apple USB Modem stopped sending audio (unplugged?)";
    return NULL;
}

static void ap_calm(void *ctx, int on)
{
    (void)ctx;
    A.call_off = 0;
    rt_lc_pause(on);
}

static size_t ap_drop_backlog(void *ctx)
{
    int b = rt_rx_backlog();
    (void)ctx;
    return b > 2 * CHUNK ? (size_t)rt_rx_skip(b) : 0;
}

/* softline report: what changed in the USB counters since the last one, one line per kind
 * (rtline.py report(), same wording), as a technical line or a warning when audio was lost
 * or patched. The DSP thread calls it about once a second. */
static int ap_report(void *ctx, char *buf, size_t cap)
{
    const long *s = A.st_now, *l = A.st_last;
    (void)ctx;
    if (A.st_step == 0)
        rt_stats(A.st_now);
    for (;;) {
        switch (A.st_step++) {
        case 0:
            if (s[ST_UNDERRUN] != l[ST_UNDERRUN]) {
                snprintf(buf, cap, "rtline: playback underrun %ld samples (total %ld), %ld late samples dropped "
                                   "to keep the timeline", s[ST_UNDERRUN] - l[ST_UNDERRUN], s[ST_UNDERRUN], s[ST_DROPPED]);
                return A.st_conn_set || s[ST_DROPPED] != l[ST_DROPPED] ? LOG_WARN : LOG_TECH;
            }
            break;
        case 1:
            if (s[ST_TRIMMED] != l[ST_TRIMMED] || s[ST_HELD] != l[ST_HELD]) {
                snprintf(buf, cap, "rtline: playback trimmed %ld samples, held %ld (totals %ld, %ld)",
                         s[ST_TRIMMED] - l[ST_TRIMMED], s[ST_HELD] - l[ST_HELD], s[ST_TRIMMED], s[ST_HELD]);
                return LOG_TECH;            /* deliberate: the playback keeping its latency */
            }
            break;
        case 2:
            if (s[ST_RX_OVER] != l[ST_RX_OVER]) {
                snprintf(buf, cap, "rtline: capture overflow %ld", s[ST_RX_OVER]);
                return LOG_WARN;
            }
            break;
        case 3:
            if (s[ST_CLAMP_EVENTS] != l[ST_CLAMP_EVENTS]) {
                snprintf(buf, cap, "rtline: modem glitch absorbed: ignored %ld extra zero samples so the downstream "
                                   "keeps its timing (#%ld)", s[ST_CLAMPED] - l[ST_CLAMPED], s[ST_CLAMP_EVENTS]);
                return LOG_WARN;
            }
            break;
        case 4:
            if (s[ST_ZERO_RUNS] != l[ST_ZERO_RUNS]) {
                snprintf(buf, cap, "rtline: CAPTURE DROPOUT: %ld zero samples from the modem at %.2f s of the stream "
                                   "(#%ld; packets so far: %ld empty, %ld odd size, %ld bad, %ld USB errors; details "
                                   "in applemodem.log)", s[ST_ZERO_LEN], s[ST_ZERO_AT] / 8000.0, s[ST_ZERO_RUNS],
                         s[ST_REC_EMPTY], s[ST_REC_ODD], s[ST_REC_BAD], s[ST_USB_ERR]);
                return LOG_WARN;
            }
            if (s[ST_REC_EMPTY] != l[ST_REC_EMPTY] || s[ST_REC_ODD] != l[ST_REC_ODD] ||
                s[ST_REC_BAD] != l[ST_REC_BAD] || s[ST_USB_ERR] != l[ST_USB_ERR]) {
                snprintf(buf, cap, "rtline: USB capture packets: %ld empty, %ld odd size, %ld bad, %ld USB errors "
                                   "(of %ld)", s[ST_REC_EMPTY], s[ST_REC_ODD], s[ST_REC_BAD], s[ST_USB_ERR],
                         s[ST_REC_PKTS]);
                return LOG_WARN;
            }
            break;
        case 5:
            if (!s[ST_ALIVE] && l[ST_ALIVE]) {
                snprintf(buf, cap, "rtline: USB streaming stopped");
                return LOG_WARN;
            }
            break;
        default:
            memcpy(A.st_last, A.st_now, sizeof A.st_last);
            A.st_step = 0;
            return 0;
        }
    }
}

static void ap_hang_up(void *ctx, const char *why)
{
    (void)ctx;
    dpc_log(LOG_DEBUG, "hanging up the Apple modem (%s)", why);   /* on-hook in apple_close */
}

void softline_apple(softline *out)
{
    int lc;
    memset(out, 0, sizeof *out);
    out->read = ap_read;
    out->write = ap_write;
    out->ended = ap_ended;
    out->drop_backlog = ap_drop_backlog;
    out->hang_up = ap_hang_up;
    out->report = ap_report;
    out->chunk = CHUNK;
    out->zero_gaps = 1;
    out->calm = ap_calm;
    A.hung = A.dead = A.call_off = 0;
    A.pin_n = A.pin_v = 0;
    rt_stats(A.st_last);                    /* the call's news only (not the wait's dropouts) */
    memcpy(A.st_base, A.st_last, sizeof A.st_base);
    A.st_step = 0;
    A.st_call = 1;
    A.st_conn_set = 0;
    rt_lc(&lc, &A.call_seq);
    rt_answer();
}

#else /* no libusb: the rest says so */

int apple_supported(void) { return 0; }

int apple_open(const apple_cfg *cfg, char *err, size_t errcap)
{
    (void)cfg;
    snprintf(err, errcap, "this build of dreamdial-core has no Apple USB Modem support (built without libusb)");
    return -1;
}

int apple_wait_call(char *number, size_t cap)
{
    (void)number;
    (void)cap;
    return -2;
}

void softline_apple(softline *out) { memset(out, 0, sizeof *out); }

int apple_speaker_on(void) { return 0; }

void apple_connected(void) {}

void apple_close(void) {}

#endif
