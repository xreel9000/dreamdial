/* SPDX-License-Identifier: MPL-2.0 */
/* modem.c - see modem.h. */
#include "modem.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../app/log.h"

#define DLE 0x10
#define ETX 0x03

/* dBm0 -> 8-bit PCM assumes the modem's full scale equals G.711's, where a
 * 0 dBm0 sine peaks at 0.6134 of full scale. */
#define DBM0_FULL_SCALE 0.6134
#define TONE_CHUNK_MS 50
#define TONE_AHEAD_MS 500   /* keep this much audio queued in the modem */
/* Motorola's SM56 driver (the Apple USB Modem on Windows) freezes in the next voice
 * command or write when it was closed with sound still queued: 3 of 3 times, against
 * none with a short queue (tone-test on Windows XP, 2026-12-24) */
#define TONE_AHEAD_SM56_MS 150

static const char *const FINAL[] = {
    "OK", "ERROR", "CONNECT", "VCON", "NO CARRIER", "BUSY", "NO DIALTONE", "NO DIAL TONE", "NO ANSWER",
};

const modem_tone_region MODEM_TONE_REGIONS[] = {
    { "north-america", "North America (350 + 440 Hz)", 350.0, 440.0 },
    { "uk", "United Kingdom (350 + 450 Hz)", 350.0, 450.0 },
    { "europe", "Europe (425 Hz)", 425.0, 0.0 },
    { "france", "France (440 Hz)", 440.0, 0.0 },
    { "japan", "Japan (400 Hz)", 400.0, 0.0 },
    { NULL, NULL, 0.0, 0.0 },
};

const modem_tone_region *modem_find_tone_region(const char *name)
{
    size_t i;
    if (!strcmp(name, "standard"))
        name = "north-america";
    for (i = 0; MODEM_TONE_REGIONS[i].name; i++)
        if (!strcmp(name, MODEM_TONE_REGIONS[i].name))
            return &MODEM_TONE_REGIONS[i];
    return NULL;
}

void modem_make_tone(uint8_t *out, size_t n, double f1, double f2, double dbm0)
{
    const double pi = 3.14159265358979323846;
    double amp = 127.5 * DBM0_FULL_SCALE * pow(10.0, dbm0 / 20.0);
    size_t i;
    for (i = 0; i < n; i++) {
        double t = (double)i / 8000.0;
        double v = 128.0 + amp * (sin(2 * pi * f1 * t) + (f2 > 0 ? sin(2 * pi * f2 * t) : 0.0));
        long r = lround(v);
        if (r < 0)
            r = 0;
        if (r > 255)
            r = 255;
        /* a DLE byte would start a voice-mode command; nudge it */
        out[i] = (uint8_t)(r == DLE ? DLE + 1 : r);
    }
}

void modem_make_dial_tone(uint8_t *out, size_t n, double dbm0)
{
    modem_make_tone(out, n, 350.0, 440.0, dbm0);
}

/* G.711 */
static uint8_t to_ulaw(int v)
{
    int sign = 0, seg = 7, mask = 0x4000;
    if (v < 0) {
        v = -v;
        sign = 0x80;
    }
    if (v > 32635)
        v = 32635;
    v += 132;
    while (seg > 0 && !(v & mask)) {
        seg--;
        mask >>= 1;
    }
    return (uint8_t)~(sign | seg << 4 | (v >> (seg + 3) & 15));
}

static uint8_t to_alaw(int v)
{
    int sign = 0x80, seg = 7, mask = 0x4000, r;
    if (v < 0) {
        v = -v - 1;
        sign = 0;
    }
    while (seg > 0 && !(v & mask)) {
        seg--;
        mask >>= 1;
    }
    r = seg ? seg << 4 | (v >> (seg + 3) & 15) : v >> 4 & 15;
    return (uint8_t)((sign | r) ^ 0x55);
}

size_t modem_render_tone(uint8_t *out, size_t cap, const modem_sound *snd, double f1, double f2, double dbm0, int on)
{
    const double pi = 3.14159265358979323846;
    double amp = on ? 32767.0 * DBM0_FULL_SCALE * pow(10.0, dbm0 / 20.0) : 0.0;
    size_t width = snd->enc == MODEM_SND_S16 ? 2 : 1, i;
    if (cap < snd->rate * width)
        return 0;
    if (snd->enc == MODEM_SND_U8 && snd->rate == 8000) {
        if (on)
            modem_make_tone(out, 8000, f1, f2, dbm0);
        else
            memset(out, 128, 8000);
        return 8000;
    }
    for (i = 0; i < snd->rate; i++) {
        double t = (double)i / snd->rate;
        double x = amp * (sin(2 * pi * f1 * t) + (f2 > 0 ? sin(2 * pi * f2 * t) : 0.0));
        long v = lround(x < -32767 ? -32767 : x > 32767 ? 32767 : x), b;
        /* no DLE bytes: they would start a voice-mode command */
        if (snd->enc == MODEM_SND_S16) {
            if ((v & 0xFF) == DLE)
                v++;
            if ((v >> 8 & 0xFF) == DLE)
                v = (v & 0xFF) < 128 ? DLE * 256 - 1 : (DLE + 1) * 256;
            out[2 * i] = (uint8_t)(v & 0xFF);
            out[2 * i + 1] = (uint8_t)(v >> 8 & 0xFF);
            continue;
        }
        if (snd->enc == MODEM_SND_ULAW) {
            b = to_ulaw((int)v);
        } else if (snd->enc == MODEM_SND_ALAW) {
            b = to_alaw((int)v);
        } else {
            b = lround((double)v / 256.0);
            if (b > 127)
                b = 127;
            b = snd->enc == MODEM_SND_U8 ? b + 128 : b & 0xFF;
        }
        out[i] = (uint8_t)(b == DLE ? DLE + 1 : b);
    }
    return snd->rate * width;
}

static void build_tone(modem_t *m)
{
    m->tone_len = modem_render_tone(m->tone, sizeof m->tone, &m->snd, m->tone_f1, m->tone_f2, m->tone_dbm0, m->tone_on);
    m->tone_pos = 0;
}

void modem_set_tone_region(modem_t *m, const modem_tone_region *r, double dbm0)
{
    m->tone_f1 = r->f1;
    m->tone_f2 = r->f2;
    m->tone_dbm0 = dbm0;
    build_tone(m);
}

/* What DreamPi always asks for: 8-bit unsigned PCM at 8 kHz. */
static const modem_sound USUAL_SOUND = { 1, MODEM_SND_U8, 8000, 0 };

void modem_init(modem_t *m, const char *path, int dial_tone, double dbm0)
{
    memset(m, 0, sizeof *m);
    snprintf(m->path, sizeof m->path, "%s", path);
    m->tone_f1 = 350.0;
    m->tone_f2 = 440.0;
    m->tone_dbm0 = dbm0;
    m->tone_on = dial_tone;
    m->snd = USUAL_SOUND;
    m->snd_params = 2;
    build_tone(m);
    m->digit_timeout = 2000;
    m->blind_window_s = 20;
    m->guard = 1200;
    m->atz_settle = 1000;
    m->tone_ahead = TONE_AHEAD_MS;
    m->speaker = MODEM_SPK_CONNECT;
    m->speaker_volume = 2;
}

int modem_open(modem_t *m)
{
    char err[160];
    modem_close(m);
    dpc_log(LOG_INFO, "Opening modem %s", m->path);
    m->ser = plat_serial_open(m->path, MODEM_SERIAL_SPEED, err, sizeof err);
    if (!m->ser) {
        /* the caller tells the user (advice.c): it knows whether this is the start or a reopen */
        snprintf(m->open_err, sizeof m->open_err, "%s", err);
        m->open_why = plat_serial_open_why();
        return MODEM_FAIL;
    }
    m->rxn = 0;
    return MODEM_OK;
}

void modem_close(modem_t *m)
{
    if (m->ser) {
        plat_serial_close(m->ser);
        m->ser = NULL;
    }
}

static int stopped(const modem_t *m)
{
    return !m->ignore_stop && plat_stop_requested();
}

static int wait_m(const modem_t *m, unsigned ms)
{
    uint64_t end = plat_now_ms() + ms;
    for (;;) {
        uint64_t now;
        if (stopped(m))
            return MODEM_STOPPED;
        now = plat_now_ms();
        if (now >= end)
            return MODEM_OK;
        plat_sleep_ms(end - now > 50 ? 50 : (unsigned)(end - now));
    }
}

int modem_wait(unsigned ms)
{
    uint64_t end = plat_now_ms() + ms;
    for (;;) {
        uint64_t now;
        if (plat_stop_requested())
            return MODEM_STOPPED;
        now = plat_now_ms();
        if (now >= end)
            return MODEM_OK;
        plat_sleep_ms(end - now > 50 ? 50 : (unsigned)(end - now));
    }
}

/* Write everything, waiting up to 5 s for the port. */
static int write_all(modem_t *m, const void *p, size_t n)
{
    const uint8_t *b = p;
    uint64_t deadline = plat_now_ms() + 5000;
    while (n) {
        long w = plat_serial_write_wait(m->ser, b, n);
        if (w > 0) {
            b += w;
            n -= (size_t)w;
            continue;
        }
        if (w != PLAT_AGAIN && w != 0) {
            dpc_log(LOG_WARN, "Write to the modem failed");
            return MODEM_FAIL;
        }
        if (plat_now_ms() > deadline) {
            char why[128];
            dpc_log(LOG_WARN, "Write to the modem timed out (%s)", plat_serial_detail(m->ser, why, sizeof why));
            return MODEM_FAIL;
        }
        if (stopped(m))
            return MODEM_STOPPED;
        {
            int got;
            plat_poll_serial(NULL, 0, m->ser, PLAT_WRITE, &got, 50);
        }
    }
    return MODEM_OK;
}

/* Read whatever is there into rx (dropping the oldest bytes if full),
 * waiting up to wait_ms for something to arrive. */
static void fill(modem_t *m, int wait_ms)
{
    int got = 0;
    long r;
    if (wait_ms > 0)
        plat_poll_serial(NULL, 0, m->ser, PLAT_READ, &got, wait_ms);
    if (m->rxn == sizeof m->rx) {
        memmove(m->rx, m->rx + sizeof m->rx / 2, sizeof m->rx / 2);
        m->rxn = sizeof m->rx / 2;
    }
    r = plat_serial_read(m->ser, m->rx + m->rxn, sizeof m->rx - m->rxn);
    if (r > 0)
        m->rxn += (size_t)r;
    else if (r == PLAT_ERR && wait_ms > 0)
        plat_sleep_ms((unsigned)wait_ms);       /* unplugged: the wait above ends at once */
}

static void drain(modem_t *m)
{
    uint8_t junk[256];
    while (plat_serial_read(m->ser, junk, sizeof junk) > 0)
        ;
    m->rxn = 0;
}

/* Take one complete, non-empty line out of rx. 1 = got one. */
static int take_line(modem_t *m, char *line, size_t cap)
{
    size_t i, start = 0;
    while (start < m->rxn && (m->rx[start] == '\r' || m->rx[start] == '\n'))
        start++;
    for (i = start; i < m->rxn; i++) {
        if (m->rx[i] == '\r' || m->rx[i] == '\n') {
            size_t len = i - start, k, o = 0;
            for (k = 0; k < len && o + 1 < cap; k++) {
                uint8_t c = m->rx[start + k];
                line[o++] = (char)(c >= 0x20 && c < 0x7f ? c : '?');
            }
            if (cap)
                line[o] = 0;
            memmove(m->rx, m->rx + i, m->rxn - i);
            m->rxn -= i;
            return 1;
        }
    }
    if (start) {
        memmove(m->rx, m->rx + start, m->rxn - start);
        m->rxn -= start;
    }
    return 0;
}

static int final_word(const char *line)
{
    size_t i;
    for (i = 0; i < sizeof FINAL / sizeof FINAL[0]; i++)
        if (strncmp(line, FINAL[i], strlen(FINAL[i])) == 0)
            return (int)i;
    return -1;
}

int modem_command(modem_t *m, const char *cmd, unsigned timeout_ms, int ignore_ok,
                  char *out, size_t cap)
{
    char line[160];
    uint64_t deadline;
    int r;
    if (!m->ser)
        return MODEM_FAIL;
    dpc_log(LOG_DEBUG, ">> %s", cmd);
    drain(m);
    if ((r = write_all(m, cmd, strlen(cmd))) != MODEM_OK || (r = write_all(m, "\r", 1)) != MODEM_OK)
        return r;
    deadline = plat_now_ms() + timeout_ms;
    for (;;) {
        while (take_line(m, line, sizeof line)) {
            int w = final_word(line);
            if (w < 0) {
                if (!strncmp(line, "+MCR:", 5)) {   /* the carrier, from AT+MR=2 */
                    const char *v = line + 5;
                    while (*v == ' ')
                        v++;
                    snprintf(m->carrier, sizeof m->carrier, "%.15s", v);
                    dpc_log(LOG_DEBUG, "<< %s", line);
                }
                continue;
            }
            if (ignore_ok && w == 0)
                continue;
            dpc_log(LOG_DEBUG, "<< %s", line);
            if (out && cap)
                snprintf(out, cap, "%s", line);
            if (w == 0 || w == 2 || w == 3)
                return MODEM_OK;
            dpc_log(LOG_DEBUG, "%s -> %s", cmd, line);
            return MODEM_FAIL;
        }
        if (stopped(m))
            return MODEM_STOPPED;
        if (plat_now_ms() >= deadline) {
            dpc_log(LOG_DEBUG, "%s -> timeout", cmd);
            if (out && cap)
                snprintf(out, cap, "timeout");
            return MODEM_FAIL;
        }
        fill(m, 50);
    }
}

static int escape_to_command_mode(modem_t *m)
{
    int r;
    if ((r = wait_m(m, m->guard)) != MODEM_OK)
        return r;
    if ((r = write_all(m, "+++", 3)) != MODEM_OK)
        return r;
    if ((r = wait_m(m, m->guard)) != MODEM_OK)
        return r;
    fill(m, 200);
    drain(m);
    return MODEM_OK;
}

/* A command some modems only know in a shorter form: that one after an ERROR
 * (not after silence, when the modem isn't listening at all). */
static int command_or(modem_t *m, const char *cmd, const char *other, unsigned timeout_ms)
{
    char line[32] = "";
    int r = modem_command(m, cmd, timeout_ms, 0, line, sizeof line);
    if (r == MODEM_FAIL && !strncmp(line, "ERROR", 5))
        r = modem_command(m, other, timeout_ms, 0, NULL, 0);
    return r;
}

/* After a reset, which puts the modem's own defaults back. Modems without a
 * speaker accept these or say ERROR: both are fine. */
static int set_speaker(modem_t *m)
{
    char cmd[16], other[8];
    snprintf(cmd, sizeof cmd, "ATM%dL%d", m->speaker, m->speaker_volume);
    snprintf(other, sizeof other, "ATM%d", m->speaker);
    return command_or(m, cmd, other, 2000);
}

int modem_reset(modem_t *m)
{
    int attempt, r;
    for (attempt = 0; attempt < 3; attempt++) {
        r = command_or(m, "ATZ0", "ATZ", 3000);
        if (r == MODEM_OK) {
            if ((r = wait_m(m, m->atz_settle)) != MODEM_OK)
                return r;
            r = command_or(m, "AT&F0", "AT&F", 10000);
            if (r == MODEM_OK)
                r = command_or(m, "ATE0W2", "ATE0", 10000);
            if (r == MODEM_OK) {
                /* ask for the "+MCR: V90" line at CONNECT (V.250), to show the
                 * standard; modems without it say ERROR, which is fine */
                if (modem_command(m, "AT+MR=2", 2000, 0, NULL, 0) == MODEM_STOPPED ||
                    set_speaker(m) == MODEM_STOPPED)
                    return MODEM_STOPPED;
                return MODEM_OK;
            }
        }
        if (r == MODEM_STOPPED)
            return r;
        dpc_log(LOG_DEBUG, "reset attempt %d failed", attempt + 1);
        {   /* still in voice mode from before (sending sound): leave it */
            static const uint8_t end_tx[2] = { DLE, ETX };
            if (write_all(m, end_tx, 2) == MODEM_STOPPED || wait_m(m, 500) == MODEM_STOPPED)
                return MODEM_STOPPED;
            drain(m);
        }
        if (escape_to_command_mode(m) == MODEM_STOPPED)
            return MODEM_STOPPED;
        if (modem_command(m, "ATH0", 3000, 0, NULL, 0) == MODEM_STOPPED)
            return MODEM_STOPPED;
    }
    dpc_log(LOG_WARN, "The modem is not responding to AT commands");
    return MODEM_FAIL;
}

void modem_hang_up(modem_t *m)
{
    int r = modem_command(m, "ATH0", 3000, 0, NULL, 0);
    if (r != MODEM_FAIL)
        return;
    if (escape_to_command_mode(m) != MODEM_OK)
        return;
    if (modem_command(m, "ATH0", 3000, 0, NULL, 0) == MODEM_FAIL)
        dpc_log(LOG_WARN, "Modem did not acknowledge hang-up");
}

int modem_classes_have_voice(const char *s)
{
    size_t i, n = strlen(s);
    for (i = 0; i < n; i++) {
        if (s[i] != '8')
            continue;
        if (i > 0 && (isdigit((unsigned char)s[i - 1]) || s[i - 1] == '.'))
            continue;
        if (i + 2 < n && s[i + 1] == '.' && s[i + 2] == '0')
            i += 2;             /* "8.0": Motorola's way to write it */
        if (i + 1 < n && (isdigit((unsigned char)s[i + 1]) || s[i + 1] == '.'))
            continue;
        return 1;
    }
    return 0;
}

/* does s contain word (s is upper case) */
static int has(const char *s, const char *word)
{
    return strstr(s, word) != NULL;
}

/* '128,"8-BIT LINEAR",8,0,(7200,8000),(0),(0)', with or without "+VSM:" and
 * quotes: number, name, bits per sample, timing marks, sample rates ... */
int modem_parse_sound(const char *line, modem_sound *out)
{
    char name[48];
    const char *p = line;
    char *end;
    unsigned long bits = 0, last = 0;
    size_t n = 0;
    int quoted, r8000 = 0, r7200 = 0, r11025 = 0, range = 0;

    while (*p == ' ')
        p++;
    if (!strncmp(p, "+VSM:", 5))
        p += 5;
    while (*p == ' ')
        p++;
    if (!isdigit((unsigned char)*p))
        return 0;
    out->id = (int)strtoul(p, &end, 10);
    p = end;
    while (*p == ' ')
        p++;
    if (*p++ != ',')
        return 0;
    while (*p == ' ')
        p++;
    quoted = *p == '"';
    if (quoted)
        p++;
    while (*p && *p != (quoted ? '"' : ',')) {
        if (n + 1 < sizeof name)
            name[n++] = (char)toupper((unsigned char)*p);
        p++;
    }
    name[n] = 0;
    if (*p == '"')
        p++;
    if (*p == ',')
        p++;
    while (*p == ' ')
        p++;
    if (isdigit((unsigned char)*p)) {
        bits = strtoul(p, &end, 10);
        if (bits > 16)
            bits = 0;      /* no bits given: that was the sample rate */
        else
            p = end;
    }
    if (!bits)
        bits = has(name, "16") ? 16 : 8;
    while (*p) {
        unsigned long v;
        if (!isdigit((unsigned char)*p)) {
            range = *p == '-' || (range && *p == ' ');
            p++;
            continue;
        }
        v = strtoul(p, &end, 10);
        p = end;
#define SUPPORTS(hz) (v == (hz) || (range && last < (hz) && v > (hz)))
        r8000 |= SUPPORTS(8000);
        r7200 |= SUPPORTS(7200);
        r11025 |= SUPPORTS(11025);
#undef SUPPORTS
        last = v;
        range = 0;
    }
    if (r8000)
        out->rate = 8000;
    else if (r7200)
        out->rate = 7200;
    else if (r11025)
        out->rate = 11025;
    else
        return 0;

    if (has(name, "DPCM"))                        /* compressed: ADPCM, DPCM */
        return 0;
    if (bits == 8 && (has(name, "ULAW") || has(name, "U-LAW") || has(name, "U-LOG"))) {
        out->enc = MODEM_SND_ULAW;
        out->rank = 3;
    } else if (bits == 8 && (has(name, "ALAW") || has(name, "A-LAW") || has(name, "A-LOG"))) {
        out->enc = MODEM_SND_ALAW;
        out->rank = 4;
    } else if (bits == 8 && has(name, "UNSIGNED")) {
        out->enc = MODEM_SND_U8;
        out->rank = out->id == 1 ? 0 : 1;
    } else if (bits == 8 && has(name, "SIGNED")) {
        out->enc = MODEM_SND_S8;
        out->rank = 2;
    } else if (bits == 16 && !has(name, "UNSIGNED") && (has(name, "SIGNED") || has(name, "LINEAR") || has(name, "PCM"))) {
        out->enc = MODEM_SND_S16;                 /* twice the data: after the 8-bit ones */
        out->rank = 5;
    } else if (bits == 8 && (has(name, "LINEAR") || has(name, "PCM"))) {
        out->enc = MODEM_SND_S8;                  /* doesn't say signed or not: a guess, so last */
        out->rank = 6;
    } else {
        return 0;
    }
    if (out->rate != 8000)
        out->rank += 10;
    return 1;
}

/* AT+VSM=? -> the formats we can send, best first. */
static int list_sounds(modem_t *m, modem_sound *out, int max)
{
    static const char ask[] = "AT+VSM=?\r";
    char line[1024];
    uint64_t deadline;
    int n = 0, seen = 0, r;
    drain(m);
    if ((r = write_all(m, ask, sizeof ask - 1)) != MODEM_OK)
        return r == MODEM_STOPPED ? r : 0;
    deadline = plat_now_ms() + 3000;
    while (plat_now_ms() < deadline) {
        while (take_line(m, line, sizeof line)) {
            char *part = line;
            if (!strcmp(line, "OK") || !strcmp(line, "ERROR")) {
                if (!seen)
                    dpc_log(LOG_INFO, "Dial tone formats (AT+VSM=?): none reported");
                return n;
            }
            if (!strncmp(line, "AT", 2))
                continue;
            while (part) {      /* Motorola's driver keeps its list in one line, with ^ between */
                char *next = strchr(part, '^');
                modem_sound s;
                if (next) {
                    *next++ = 0;
                    m->tone_ahead = TONE_AHEAD_SM56_MS;
                }
                if (*part) {
                    seen = 1;
                    dpc_log(LOG_DEBUG, "Dial tone format the modem accepts: %s", part);
                }
                if (modem_parse_sound(part, &s)) {
                    int i = n < max ? n++ : max;
                    if (i < max || s.rank < out[max - 1].rank) {
                        if (i == max)
                            i--;
                        for (; i > 0 && out[i - 1].rank > s.rank; i--)
                            out[i] = out[i - 1];
                        out[i] = s;
                    }
                }
                part = next;
            }
        }
        if (stopped(m))
            return MODEM_STOPPED;
        fill(m, 50);
    }
    dpc_log(LOG_INFO, "Dial tone formats (AT+VSM=?): no answer");
    return n;
}

static int set_sound(modem_t *m, const modem_sound *s, int params)
{
    char cmd[48];
    snprintf(cmd, sizeof cmd, "AT+VSM=%d,%u%s", s->id, s->rate, params == 4 ? ",0,0" : "");
    return modem_command(m, cmd, 10000, 0, NULL, 0);
}

/* In voice mode, still on-hook: settle on a format the modem takes. listed:
 * the modem says it has voice mode; if it doesn't, it must show a format.
 * 1 = done, 0 = it takes none, MODEM_STOPPED */
static int pick_sound(modem_t *m, int listed)
{
    static const char *const NAMES[] = { "8-bit unsigned", "8-bit signed", "u-law", "A-law", "16-bit" };
    modem_sound s[MODEM_MAX_SOUNDS + 1];
    int n, i, r, params, usual = 0;
    r = modem_command(m, "AT+FCLASS=8", 10000, 0, NULL, 0);
    if (r != MODEM_OK)
        return r == MODEM_STOPPED ? r : 0;
    n = list_sounds(m, s, MODEM_MAX_SOUNDS);
    if (n < 0 || (!n && !listed))
        return n;
    for (i = 0; i < n; i++)
        usual |= s[i].id == USUAL_SOUND.id;
    if (!usual)
        s[n++] = USUAL_SOUND;       /* also when it gave no list we understand */
    for (i = 0; i < n; i++) {
        for (params = 2; params <= 4; params += 2) {
            r = set_sound(m, &s[i], params);
            if (r == MODEM_STOPPED)
                return r;
            if (r == MODEM_OK) {
                m->snd = s[i];
                m->snd_params = params;
                build_tone(m);
                dpc_log(LOG_TECH, "Dial tone sent as %s, %u Hz (format %d)", NAMES[s[i].enc], s[i].rate, s[i].id);
                return 1;
            }
        }
    }
    dpc_log(LOG_WARN, "The modem has voice mode, but took none of the sound formats DreamDial can send");
    return 0;
}

int modem_supports_voice(modem_t *m)
{
    char classes[160] = "", line[160];
    uint64_t deadline;
    int r = modem_reset(m);
    if (r != MODEM_OK)
        return r == MODEM_STOPPED ? r : MODEM_FAIL;
    drain(m);
    if ((r = write_all(m, "AT+FCLASS=?\r", 12)) != MODEM_OK)
        return r == MODEM_STOPPED ? r : 0;
    deadline = plat_now_ms() + 3000;
    while (plat_now_ms() < deadline) {
        while (take_line(m, line, sizeof line)) {
            if (!strcmp(line, "OK") || !strcmp(line, "ERROR")) {
                dpc_log(classes[0] ? LOG_DEBUG : LOG_INFO, "Modem classes (AT+FCLASS=?): %s", classes[0] ? classes : "none reported");
                return pick_sound(m, modem_classes_have_voice(classes));
            }
            if (strncmp(line, "AT", 2) != 0 && strlen(classes) + strlen(line) + 2 < sizeof classes) {
                if (classes[0])
                    strcat(classes, " ");
                strcat(classes, line);
            }
        }
        if (stopped(m))
            return MODEM_STOPPED;
        fill(m, 50);
    }
    dpc_log(LOG_INFO, "Modem classes (AT+FCLASS=?): no answer");
    return 0;
}

/* ---- voice mode: dial tone + DTMF ---- */

static int start_dial_tone(modem_t *m)
{
    int r = modem_reset(m);
    if (r != MODEM_OK)
        return r;
    if ((r = modem_command(m, "AT+FCLASS=8", 10000, 0, NULL, 0)) != MODEM_OK ||      /* voice mode */
        (r = modem_command(m, "AT+VLS=1", 10000, 0, NULL, 0)) != MODEM_OK ||         /* off-hook, line to the phone jack */
        (r = set_sound(m, &m->snd, m->snd_params)) != MODEM_OK ||
        (r = modem_command(m, "AT+VTX", 10000, 0, NULL, 0)) != MODEM_OK)             /* start sending audio */
        return r;
    m->in_voice_tx = 1;
    m->voice_worked = 1;
    m->tone_until = plat_now_ms();
    return MODEM_OK;
}

static int feed_dial_tone(modem_t *m)
{
    uint64_t now = plat_now_ms();
    size_t chunk = m->tone_len / 20;    /* 50 ms */
    if (m->snd.enc == MODEM_SND_S16)
        chunk &= ~(size_t)1;
    if (m->tone_until < now)
        m->tone_until = now;
    while (m->tone_until < now + m->tone_ahead) {
        size_t left = m->tone_len - m->tone_pos;
        size_t n = left < 2 * chunk ? left : chunk;     /* the last one takes the odd samples too */
        int r = write_all(m, m->tone + m->tone_pos, n);
        if (r != MODEM_OK)
            return r;
        m->tone_pos = (m->tone_pos + n) % m->tone_len;
        m->tone_until += TONE_CHUNK_MS;
    }
    return MODEM_OK;
}

static const char *dle_event(int c)
{
    switch (c) {
    case 'b': return "busy tone";
    case 'c': return "fax calling tone";
    case 'd': return "dial tone detected";
    case 'e': return "data calling tone";
    case 'h': return "line went on-hook";
    case 'H': return "line went off-hook";
    case 'l': return "loop current interrupted";
    case 'L': return "loop current restored";
    case 'o': return "receive buffer overrun";
    case 'q': return "quiet/silence";
    case 's': return "silence";
    case 'u': return "transmit buffer underrun (dial tone stuttered)";
    case '/': return "start of DTMF tone";
    case '~': return "end of DTMF tone";
    default: return NULL;
    }
}

/* A modem may report the same thing over and over. The first one is logged at
 * once; the rest are counted, and the line comes again with "(x12)" now and
 * then (2 s later, 4 s, 8 s ... at most once a minute). The windows put that
 * line in place of the one before. */
typedef struct {
    unsigned n, shown;
    uint64_t at, gap;
} event_count;

static void say_event(event_count *e, int c, uint64_t now)
{
    const char *what = dle_event(c);
    char s[80], times[24] = "";
    if (what)
        snprintf(s, sizeof s, "%s", what);
    else
        snprintf(s, sizeof s, "event <DLE>0x%02x", c);
    if (e->n > 1)
        snprintf(times, sizeof times, " (x%u)", e->n);
    /* "restored" goes with every "interrupted": no need to say both */
    dpc_log(c == 'L' ? LOG_DEBUG : LOG_INFO, "Modem reports: %s%s", s, times);
    e->shown = e->n;
    e->at = now;
    e->gap = !e->gap ? 2000 : e->gap >= 30000 ? 60000 : e->gap * 2;
}

/* repeats that are due, or all that are left */
static void say_events(event_count *ev, uint64_t now, int all)
{
    int c;
    for (c = 0; c < 256; c++)
        if (ev[c].n > ev[c].shown && (all || now - ev[c].at >= ev[c].gap))
            say_event(&ev[c], c, now);
}

static int is_digit_char(int c)
{
    return (c >= '0' && c <= '9') || c == '*' || c == '#';
}

int modem_listen_for_dial(modem_t *m, char *digits, size_t cap)
{
    size_t nd = 0;
    int pending_dle = 0, r;
    event_count ev[256];
    uint64_t last_digit = 0, last_status;

    if (cap == 0)
        return MODEM_FAIL;
    digits[0] = 0;
    m->star69 = 0;
    memset(ev, 0, sizeof ev);
    if ((r = start_dial_tone(m)) != MODEM_OK)
        return r;
    dpc_log(LOG_INFO, "Waiting for the Dreamcast to dial (dial tone playing)");
    last_status = plat_now_ms();
    for (;;) {
        uint8_t buf[256];
        long n, i;
        int got = 0;
        uint64_t now;

        if (stopped(m))
            return MODEM_STOPPED;
        if ((r = feed_dial_tone(m)) != MODEM_OK)
            return r;
        plat_poll_serial(NULL, 0, m->ser, PLAT_READ, &got, 20);
        n = plat_serial_read(m->ser, buf, sizeof buf);
        if (n == PLAT_ERR)
            plat_sleep_ms(20);      /* unplugged: the wait above ends at once */
        for (i = 0; i < n; i++) {
            int c = buf[i];
            if (pending_dle) {
                pending_dle = 0;
                if (is_digit_char(c)) {
                    if (!nd) {
                        say_events(ev, plat_now_ms(), 1);
                        dpc_log(LOG_INFO, "Hearing digits...");
                    }
                    if (nd + 1 < cap) {
                        digits[nd++] = (char)c;
                        digits[nd] = 0;
                    }
                    last_digit = plat_now_ms();
                } else if (c != DLE) {
                    if (!ev[c].n++)
                        say_event(&ev[c], c, plat_now_ms());
                }
            } else if (c == DLE) {
                pending_dle = 1;
            } else if (nd && is_digit_char(c)) {
                /* some modems send further digits without a DLE */
                if (nd + 1 < cap) {
                    digits[nd++] = (char)c;
                    digits[nd] = 0;
                }
                last_digit = plat_now_ms();
            }
        }
        now = plat_now_ms();
        if (!nd)
            say_events(ev, now, 0);
        if (now - last_status > 30000) {   /* the display says "Waiting for call": verbose log only */
            last_status = now;
            dpc_log(LOG_DEBUG, "still waiting for the Dreamcast to dial (no digits heard yet)");
        }
        if (nd && now - last_digit > m->digit_timeout) {
            if (!strcmp(digits, "*70") || !strcmp(digits, "*69")) {
                m->star69 |= digits[2] == '9';
                dpc_log(LOG_INFO, "Heard prefix %s, still listening", digits);
                nd = 0;
                digits[0] = 0;
                continue;
            }
            return MODEM_OK;
        }
    }
}

void modem_stop_dial_tone(modem_t *m)
{
    static const uint8_t end_tx[2] = { DLE, ETX };
    if (!m->in_voice_tx || !m->ser)
        return;
    m->in_voice_tx = 0;
    if (write_all(m, end_tx, 2) == MODEM_OK && wait_m(m, 500) == MODEM_OK) {
        fill(m, 200);
        drain(m);
    }
    if (stopped(m))
        return;
    modem_hang_up(m);
    modem_reset(m);
}

int modem_answer(modem_t *m, char *line, size_t cap)
{
    int r = modem_reset(m);
    if (r != MODEM_OK)
        return r;
    if (m->plain_line) {
        /* no compression, no retraining on its own: delay is what hurts these games.
         * As DreamPi does; a modem without one of them says ERROR, which is fine */
        static const char *const PLAIN[] = { "AT%E0\\V1", "AT%C0\\N3", "AT&C1&D2" };
        size_t i;
        for (i = 0; i < sizeof PLAIN / sizeof PLAIN[0]; i++)
            if (modem_command(m, PLAIN[i], 3000, 0, NULL, 0) == MODEM_STOPPED)
                return MODEM_STOPPED;
    }
    /* some modems say OK before CONNECT; only CONNECT means success */
    m->carrier[0] = 0;
    r = modem_command(m, "ATA", 60000, 1, line, cap);
    if (r == MODEM_OK)
        dpc_log(LOG_INFO, "Modem: %s", line);
    return r;
}

int modem_answer_blind(modem_t *m, char *line, size_t cap)
{
    char s7[32];
    unsigned tries = 0;
    dpc_log(LOG_INFO, "Data-only mode: answering every %u s until the Dreamcast calls "
            "(it must be set to blind dial)", m->blind_window_s);
    snprintf(s7, sizeof s7, "ATS7=%u", m->blind_window_s);
    for (;;) {
        int r = modem_reset(m);
        if (r != MODEM_OK)
            return r;
        if ((r = modem_command(m, s7, 10000, 0, NULL, 0)) == MODEM_STOPPED)
            return r;
        m->carrier[0] = 0;
        r = modem_command(m, "ATA", (m->blind_window_s + 15) * 1000u, 1, line, cap);
        if (r == MODEM_OK) {
            dpc_log(LOG_INFO, "Modem: %s", line);
            return r;
        }
        if (r == MODEM_STOPPED)
            return r;
        tries++;
        dpc_log(tries % 6 == 0 ? LOG_INFO : LOG_DEBUG, "No caller yet (%s), answering again", line);
        modem_hang_up(m);
        if ((r = wait_m(m, 300)) != MODEM_OK)
            return r;
    }
}

/* Microsoft Unimodem diagnostic keys (AT#UD on Conexant/Rockwell); values are hex. */
/* unit: "-" prefix = negative dBm, "x" = hex */
static const struct { unsigned key; const char *name, *unit; } DIAG[] = {
    { 0x10, "Receive level", "-dBm" },
    { 0x11, "Transmit level", "-dBm" },
    { 0x12, "Noise level", "-dBm" },
    { 0x16, "Round trip delay", "ms" },
    { 0x26, "Initial TX rate", "bps" },
    { 0x27, "Initial RX rate", "bps" },
    { 0x30, "Carrier losses", "" },
    { 0x31, "Rate renegotiations", "" },
    { 0x32, "Retrains requested", "" },
    { 0x33, "Retrains granted", "" },
    { 0x34, "Final TX rate", "bps" },
    { 0x35, "Final RX rate", "bps" },
    { 0x42, "EC link timeouts", "" },
    { 0x43, "EC link NAKs", "" },
    { 0x60, "Termination cause", "x" },
};

/* Pick the well-known 'key=val' fields (hex) out of a DIAG line. */
static void decode_diag(const char *s)
{
    const char *p = s;
    while (*p) {
        const char *k = p, *e;
        char *end;
        unsigned long key, val;
        size_t i;
        if (!isxdigit((unsigned char)*k) || (k > s && isalnum((unsigned char)k[-1]))) {
            p++;
            continue;
        }
        e = k;
        while (isxdigit((unsigned char)*e))
            e++;
        if (e - k > 2 || *e != '=' || !isxdigit((unsigned char)e[1])) {
            p = e > k ? e : k + 1;
            continue;
        }
        key = strtoul(k, NULL, 16);
        val = strtoul(e + 1, &end, 16);
        p = end;
        if (isalnum((unsigned char)*end))
            continue;
        for (i = 0; i < sizeof DIAG / sizeof DIAG[0]; i++) {
            if (DIAG[i].key == key) {
                const char *u = DIAG[i].unit;
                if (u[0] == 'x')
                    dpc_log(LOG_INFO, "  %s: 0x%lX", DIAG[i].name, val);
                else if (u[0] == '-')
                    dpc_log(LOG_INFO, "  %s: -%lu dBm", DIAG[i].name, val);
                else
                    dpc_log(LOG_INFO, "  %s: %lu%s%s", DIAG[i].name, val, u[0] ? " " : "", u);
            }
        }
    }
}

void modem_log_diagnostics(modem_t *m)
{
    static const char *const cmds[] = { "AT#UD", "ATI11" };
    size_t c;
    if (!m->ser)
        return;
    for (c = 0; c < 2; c++) {
        char lines[8][160], line[160];
        size_t n = 0, i;
        uint64_t deadline = plat_now_ms() + 5000;
        int done = 0;
        drain(m);
        if (write_all(m, cmds[c], strlen(cmds[c])) != MODEM_OK || write_all(m, "\r", 1) != MODEM_OK)
            return;
        while (!done && plat_now_ms() < deadline && !stopped(m)) {
            while (take_line(m, line, sizeof line)) {
                if (!strcmp(line, "OK")) {
                    done = 1;
                    break;
                }
                if (!strcmp(line, "ERROR")) {
                    done = -1;
                    break;
                }
                if (n < 8 && strncmp(line, "AT", 2) != 0)
                    snprintf(lines[n++], sizeof lines[0], "%s", line);
            }
            if (!done)
                fill(m, 50);
        }
        if (done != 1 || n == 0)
            continue;
        dpc_log(LOG_INFO, "Modem diagnostics (%s):", cmds[c]);
        for (i = 0; i < n; i++)
            dpc_log(LOG_INFO, "  %s", lines[i]);
        for (i = 0; i < n; i++)
            decode_diag(lines[i]);
        return;
    }
    dpc_log(LOG_INFO, "Modem gave no call diagnostics");
}

int modem_probe_why(const char *path, int tries, char *why, size_t cap, int *gone)
{
    /* ATV1: answers in words, in case a program left it on numbers */
    static const char *const cmds[] = { "AT\r", "ATV1\r", "AT\r" };
    char err[160] = "";
    uint8_t buf[256];
    char line[16];          /* the line so far, without control characters and noise */
    size_t ll = 0;
    int t;
    plat_serial *s = plat_serial_open(path, MODEM_SERIAL_SPEED, err, sizeof err);
    *gone = 0;
    if (!s) {
        *gone = plat_serial_open_why() == PLAT_OPEN_GONE;
        snprintf(why, cap, "can't open it: %s", err);
        return 0;
    }
    snprintf(why, cap, "no answer to AT");
    for (t = 0; t < tries && !plat_stop_requested(); t++) {
        const char *cmd = cmds[t % 3];
        uint64_t deadline = plat_now_ms() + 2000;
        if (plat_serial_write(s, cmd, strlen(cmd)) == PLAT_ERR) {
            snprintf(why, cap, "it doesn't take data");
            break;
        }
        while (plat_now_ms() < deadline && !plat_stop_requested()) {
            int got;
            long r;
            plat_poll_serial(NULL, 0, s, PLAT_READ, &got, 100);
            r = plat_serial_read(s, buf, sizeof buf);
            if (r > 0) {
                long i;
                snprintf(why, cap, "it answers, but not with OK");
                for (i = 0; i < r; i++) {
                    if (buf[i] == '\r' || buf[i] == '\n') {
                        while (ll && line[ll - 1] == ' ')
                            ll--;
                        if (ll == 2 && !memcmp(line, "OK", 2)) {    /* the whole line: not "NOT OK" */
                            plat_serial_close(s);
                            return 1;
                        }
                        ll = 0;
                    } else if (buf[i] > ' ' && buf[i] < 0x7F ? ll < sizeof line : buf[i] == ' ' && ll && ll < sizeof line) {
                        line[ll++] = (char)buf[i];
                    }
                }
            }
        }
    }
    plat_serial_close(s);
    return 0;
}

int modem_probe(const char *path)
{
    char why[200];
    int gone;
    return modem_probe_why(path, 1, why, sizeof why, &gone);
}

unsigned modem_connect_rate(const char *line)
{
    unsigned long rate;
    char *end;
    while (*line == ' ')
        line++;
    if (strncmp(line, "CONNECT", 7) != 0)
        return 0;
    line += 7;
    while (*line == ' ')
        line++;
    if (!isdigit((unsigned char)*line))
        return 0;
    rate = strtoul(line, &end, 10);
    return rate >= 1200 && rate <= 33600 ? (unsigned)rate : 0;
}

const char *modem_standard(const modem_t *m)
{
    /* V.250 carrier names -> how people write them */
    static const struct { const char *mcr, *name; } NAMES[] = {
        { "V92", "V.92" }, { "V90", "V.90" }, { "V34", "V.34" }, { "V32B", "V.32bis" }, { "V32", "V.32" },
        { "V22B", "V.22bis" }, { "V22", "V.22" }, { "V23C", "V.23" }, { "V23", "V.23" }, { "V21", "V.21" },
        { "B212", "Bell 212A" }, { "B103", "Bell 103" }, { "K56", "K56flex" }, { "X2", "X2" },
    };
    size_t i;
    for (i = 0; i < sizeof NAMES / sizeof NAMES[0]; i++)
        if (!strcmp(m->carrier, NAMES[i].mcr))
            return NAMES[i].name;
    return "";
}
