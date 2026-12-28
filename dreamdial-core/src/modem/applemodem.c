/* SPDX-License-Identifier: MPL-2.0 */
/*
 * applemodem: drive the Apple USB Modem (05ac:1401, Motorola softmodem) as a
 * raw analog line interface via libusb. No kernel modules, no system config.
 *
 * Interfaces (from lsusb -v):
 *   0  CDC Telephone Control (DLM functional desc), interrupt IN 0x81 (11 B)
 *   1  vendor-specific, no endpoints
 *   2  UAC1 AudioControl
 *   3  alt1: iso IN  0x82, 16-bit mono PCM (line -> PC), implicit feedback
 *   4  alt1: iso OUT 0x03, 16-bit mono PCM (PC -> line)
 *   5  DFU
 *
 * Protocol, from reversing the Windows driver (Boot Camp MotorolaSetup.exe,
 * Motorola SM56 6.12.08: utlamot.sys = USB layer, USmSerial.sys = modem):
 *   - The line side is a Silicon Labs Si3054-family DAA (registers 1..59).
 *   - Hook: CDC SET_HOOK_STATE (0x11) on interface 0, wValue 0 on / 1 off.
 *     For PID 0x1401 the driver does line monitor (caller ID) via DAA
 *     register 5 bit 3 instead of SET_HOOK_STATE(2).
 *   - DAA registers: CDC SEND_ENCAPSULATED_COMMAND (21 00 0000 0001) with
 *     3 bytes [00 reg val] = write, [80 reg 00] = read. A read is answered
 *     by notification a1 02 on EP 0x81, then GET_ENCAPSULATED_RESPONSE
 *     (a1 01 0000 0001, 2 bytes), value in byte 0.
 *   - Notification a1 03: rate feedback, bit 31 set = send fewer samples.
 *   - After going off-hook the driver polls register 12: bit 6 FDT (line
 *     side alive), bits 4..0 loop current (0 = no line, 0x1f = overload).
 *   - At start it reads registers 11 and 13 (revisions) and does a short
 *     digital-loopback delay measurement (register 10 = 1, then 0).
 *
 * Build: make applemodem      Run: sudo build/applemodem --help
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include <libusb-1.0/libusb.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>

/* rtline queues callback diagnostics for a writer outside the USB loop. */
#ifndef AM_LOG
#define AM_LOG(...) fprintf(stderr, __VA_ARGS__)
#endif

#define VID 0x05ac
#define PID 0x1401
#define IF_CTRL 0
#define IF_VENDOR 1
#define IF_AC 2
#define IF_REC 3
#define IF_PLAY 4
#define EP_NOTIFY 0x81
#define EP_REC 0x82
#define EP_PLAY 0x03
#define MAXPKT 24          /* wMaxPacketSize of both iso endpoints */
static int g_npkt = 8;     /* iso packets (1 ms each) per transfer: --npkt */
#define NXFER_MAX 8        /* transfers in flight per direction: --xfers (default 4, 8 ms each) */
static int g_nxfer = 4;

/* CDC PSTN (Direct Line Management) requests */
#define CDC_SET_HOOK_STATE 0x11   /* CDC PSTN; the old 0x24 was wrong */
#define CDC_SEND_ENCAP 0x00
#define CDC_GET_ENCAP 0x01
#define HOOK_ON 0
#define HOOK_OFF 1
#define HOOK_SNOOP 2

static volatile sig_atomic_t g_stop;
static libusb_device_handle *g_h;
static int g_verbose;

/* ---- recording ---- */
static FILE *g_wav;
static uint32_t g_rec_bytes;
static uint64_t g_rec_pkts, g_rec_bad, g_rec_samples;
/* capture health (dropout hunting, 2026-11-29: the modem sometimes delivers ~10 ms of exact zeros):
 * packets with no data, an unusual size (not 7..9 samples at 8 kHz / 1 ms), all-zero content, and
 * failed transfers each way; plus a history of the last packets (bytes | status << 8 | zero << 15) */
static uint64_t g_rec_empty, g_rec_odd, g_rec_zero_pkts, g_rec_xfer_err, g_play_xfer_err, g_play_pkt_err;
static uint16_t g_pkt_hist[64]; static unsigned g_pkt_hist_w;
/* The modem's glitch (2026-11-29): now and then it sends 9 x 9-sample packets of zeros instead of 8 real
 * samples each. Playback mirrors the capture packet sizes, so those 9 extra samples went out too and the
 * downstream stayed 9 samples late for good - V.90 frame sync lost, the client's renegotiation then always
 * failed (reproduced with rt_slip(+9)). Fix: an all-zero packet longer than nominal counts as nominal
 * (g_clamp_zero, default on); the samples it drops are counted in g_clamped.
 * g_fake_glitch (test): the next n packets are replaced by 9 zero samples, like the real glitch. */
static int g_clamp_zero = 1, g_fake_glitch;
/* the clamp acts only while a call is attached (librtline sets this): idle with no loop current the
 * modem streams zeros, its 9-sample packets there are real rate adjustments, and clamping them starved
 * its playback until it froze (twice, 2026-11-29 19:18 / 20:05, ~4000 underrun samples) */
static volatile int g_clamp_armed;
static void (*g_glitch_hook)(void);   /* librtline: called once at the start of each absorbed glitch */
static uint64_t g_clamped, g_clamp_events;
static double g_rms_acc; static uint64_t g_rms_n; static int g_peak;

/* ---- playback ---- */
enum { SRC_SILENCE, SRC_DIALTONE, SRC_SINE, SRC_FILE, SRC_PIPE };
/* --pipe: recorded samples go to stdout, samples to play come from stdin
 * (both raw 16-bit LE mono). Underruns play silence, and as many late samples are dropped once data
 * arrives again: sample k from stdin always goes out in the same time slot, so the round trip and the
 * echo delay never shift (a V.90 link is sample-synchronous; a 4-6 ms slip at the start of data mode
 * left the echo canceller misaligned and the upstream undecodable for the rest of the call). */
static int g_pipe;
#define PIPE_RING (1 << 16)
static int16_t g_pring[PIPE_RING]; static unsigned g_pr_w, g_pr_r;
/* The ring may be filled by another thread (librtline: the DSP thread): the writer publishes g_pr_w
 * with a release store after the samples, the reader (USB callbacks) loads it with acquire. */
#define PR_W() __atomic_load_n(&g_pr_w, __ATOMIC_ACQUIRE)
#define PR_R() __atomic_load_n(&g_pr_r, __ATOMIC_ACQUIRE)
#define PR_SET_W(v) __atomic_store_n(&g_pr_w, (v), __ATOMIC_RELEASE)
#define PR_SET_R(v) __atomic_store_n(&g_pr_r, (v), __ATOMIC_RELEASE)
static uint8_t g_pin_odd[1]; static int g_pin_has_odd;
static uint64_t g_pipe_underruns, g_pipe_debt, g_pipe_dropped, g_pipe_ur_shown;
static long g_pipe_clean;                 /* samples played since the last underrun */
static int g_pipe_armed;                  /* timeline keeping active: after 1 s of clean playback */
#define PIPE_ARM_AFTER 8000
#define PIPE_DEBT_MAX 4000                /* a debt this large means no steady stream: give up, re-arm later */
/* Before arming, the ring is held at g_pipe_target samples (the playback latency we add on top of the
 * USB transfers in flight): excess is dropped, a shortfall is built up by playing silence. Start-up
 * stalls used to leave their silence in the timeline for the whole call (up to +135 ms round trip). */
static unsigned g_pipe_target = 320;
static unsigned g_pipe_slack = 80;      /* before arming, trim only above target + slack (Python writes 10 ms blocks) */
static int g_pipe_hold;                   /* this transfer: silence, ring not consumed (building up) */
static uint64_t g_pipe_trimmed, g_pipe_held, g_pipe_tr_shown;
static void pipe_fill(void)
{
    uint8_t buf[4096];
    for (;;) {
        ssize_t n = read(0, buf, sizeof buf);
        if (n <= 0) return;
        size_t i = 0;
        if (g_pin_has_odd) {
            int16_t v = (int16_t)(g_pin_odd[0] | buf[0] << 8); i = 1; g_pin_has_odd = 0;
            if (g_pr_w - PR_R() < PIPE_RING) { g_pring[g_pr_w & (PIPE_RING - 1)] = v; PR_SET_W(g_pr_w + 1); }
        }
        for (; i + 1 < (size_t)n; i += 2) {
            int16_t v = (int16_t)(buf[i] | buf[i + 1] << 8);
            if (g_pr_w - PR_R() < PIPE_RING) { g_pring[g_pr_w & (PIPE_RING - 1)] = v; PR_SET_W(g_pr_w + 1); }
        }
        if (i < (size_t)n) { g_pin_odd[0] = buf[i]; g_pin_has_odd = 1; }
    }
}
static int g_src = SRC_SILENCE;
static double g_sine_hz = 1000.0, g_amp = 0.25;
static int16_t *g_play_buf; static size_t g_play_len, g_play_pos;
static double g_phase1, g_phase2;
static int g_rate = 8000;
/* implicit feedback: OUT packet sizes follow IN packet sizes */
static unsigned g_fb_ring[256]; static unsigned g_fb_w, g_fb_r;
static uint64_t g_play_pkts;

static void on_sig(int s) { (void)s; g_stop = 1; }

static void die_usb(const char *what, int r)
{
    fprintf(stderr, "%s: %s\n", what, libusb_error_name(r));
}

static void hexdump(const char *pfx, const uint8_t *p, int n)
{
    fprintf(stderr, "%s", pfx);
    for (int i = 0; i < n; i++) fprintf(stderr, " %02x", p[i]);
    fprintf(stderr, "\n");
}

static double now_s(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* ---------------- WAV ---------------- */
static void put32(uint8_t *p, uint32_t v) { p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }
static void put16(uint8_t *p, uint16_t v) { p[0]=v; p[1]=v>>8; }

static void wav_header(FILE *f, int rate, uint32_t data_bytes)
{
    uint8_t h[44];
    memcpy(h, "RIFF", 4); put32(h+4, 36 + data_bytes); memcpy(h+8, "WAVEfmt ", 8);
    put32(h+16, 16); put16(h+20, 1); put16(h+22, 1); put32(h+24, rate);
    put32(h+28, rate * 2); put16(h+32, 2); put16(h+34, 16);
    memcpy(h+36, "data", 4); put32(h+40, data_bytes);
    fseek(f, 0, SEEK_SET); fwrite(h, 1, 44, f);
}

/* Minimal reader: 16-bit mono PCM WAV only. Rate mismatch is warned about. */
static int wav_load(const char *path, int rate)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return -1; }
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr+8, "WAVE", 4)) {
        fprintf(stderr, "%s: not a WAV file\n", path); fclose(f); return -1;
    }
    int fmt_ok = 0;
    for (;;) {
        uint8_t ch[8];
        if (fread(ch, 1, 8, f) != 8) break;
        uint32_t sz = ch[4] | ch[5]<<8 | ch[6]<<16 | (uint32_t)ch[7]<<24;
        if (!memcmp(ch, "fmt ", 4)) {
            uint8_t fm[16];
            if (sz < 16 || fread(fm, 1, 16, f) != 16) break;
            int fmt = fm[0] | fm[1]<<8, chn = fm[2] | fm[3]<<8, bits = fm[14] | fm[15]<<8;
            int r = fm[4] | fm[5]<<8 | fm[6]<<16 | fm[7]<<24;
            if (fmt != 1 || chn != 1 || bits != 16) {
                fprintf(stderr, "%s: need 16-bit mono PCM (got fmt %d, %d ch, %d bit)\n",
                        path, fmt, chn, bits);
                fclose(f); return -1;
            }
            if (r != rate)
                fprintf(stderr, "warning: %s is %d Hz, device runs at %d Hz (no resampling)\n",
                        path, r, rate);
            fseek(f, sz - 16 + (sz & 1), SEEK_CUR); fmt_ok = 1;
        } else if (!memcmp(ch, "data", 4) && fmt_ok) {
            g_play_buf = malloc(sz);
            g_play_len = fread(g_play_buf, 1, sz, f) / 2;  /* host assumed LE */
            fclose(f);
            return g_play_len ? 0 : -1;
        } else {
            fseek(f, sz + (sz & 1), SEEK_CUR);
        }
    }
    fprintf(stderr, "%s: no usable fmt/data chunk\n", path); fclose(f); return -1;
}

/* ---------------- playback source ---------------- */
static int16_t next_sample(void)
{
    double v = 0;
    switch (g_src) {
    case SRC_SILENCE: return 0;
    case SRC_DIALTONE:  /* North American precise dial tone: 350 + 440 Hz */
        v = 0.5 * (sin(g_phase1) + sin(g_phase2));
        g_phase1 += 2*M_PI*350.0/g_rate; g_phase2 += 2*M_PI*440.0/g_rate;
        break;
    case SRC_SINE:
        v = sin(g_phase1); g_phase1 += 2*M_PI*g_sine_hz/g_rate;
        break;
    case SRC_PIPE:
        if (g_pipe_hold) { g_pipe_held++; return 0; }
        unsigned w = PR_W();
        while (g_pipe_debt && g_pr_r != w) { PR_SET_R(g_pr_r + 1); g_pipe_debt--; g_pipe_dropped++; }
        if (g_pr_r == w) {
            g_pipe_underruns++; g_pipe_clean = 0;
            if (g_pipe_armed && ++g_pipe_debt > PIPE_DEBT_MAX) { g_pipe_debt = 0; g_pipe_armed = 0; }
            return 0;
        }
        if (!g_pipe_debt && ++g_pipe_clean >= PIPE_ARM_AFTER) g_pipe_armed = 1;
        { int16_t v = g_pring[g_pr_r & (PIPE_RING - 1)]; PR_SET_R(g_pr_r + 1); return v; }
    case SRC_FILE: {
        int16_t s = g_play_buf[g_play_pos++];
        if (g_play_pos >= g_play_len) g_play_pos = 0;  /* loop */
        return s;
    }
    }
    if (g_phase1 > 2*M_PI) g_phase1 -= 2*M_PI;
    if (g_phase2 > 2*M_PI) g_phase2 -= 2*M_PI;
    return (int16_t)lrint(v * g_amp * 32767.0);
}

/* ---------------- transfer callbacks ---------------- */
static int g_inflight;
static void (*g_rec_hook)(const int16_t *s, unsigned n);   /* librtline: captured samples */
static int g_ev_thread;   /* librtline: a thread runs the libusb events; others only wait for flags */
static _Thread_local int g_on_ev;   /* librtline: this IS the event thread (it pumps events itself) */

static void cb_rec(struct libusb_transfer *t)
{
    if (t->status == LIBUSB_TRANSFER_COMPLETED) {
        for (int i = 0; i < t->num_iso_packets; i++) {
            struct libusb_iso_packet_descriptor *d = &t->iso_packet_desc[i];
            g_rec_pkts++;
            unsigned len = d->status == LIBUSB_TRANSFER_COMPLETED ? d->actual_length : 0;
            if (d->status != LIBUSB_TRANSFER_COMPLETED) g_rec_bad++;
            static const int16_t zeros[MAXPKT / 2];
            const int16_t *pk = len ? (const int16_t *)libusb_get_iso_packet_buffer_simple(t, i) : NULL;
            if (g_fake_glitch > 0 && len) { g_fake_glitch--; pk = zeros; len = 18; }
            int allzero = 0;
            if (len) {
                const int16_t *z = pk;
                allzero = 1;
                for (unsigned k = 0; k < len / 2; k++) if (z[k]) { allzero = 0; break; }
                if (allzero) g_rec_zero_pkts++;
                if (len / 2 < 7 || len / 2 > 9) g_rec_odd++;
            } else g_rec_empty++;
            g_pkt_hist[g_pkt_hist_w++ & 63] = (uint16_t)((len & 0xff) | ((d->status & 0x7f) << 8) | (allzero << 15));
            unsigned nominal = (unsigned)(g_rate / 1000) * 2;
            /* not during the first 2 s: the modem's own start-up zeros (8z 9z 9z ...) stay as they always were */
            if (g_clamp_zero && g_clamp_armed && allzero && len > nominal) {
                static unsigned last_pkt;
                if (g_rec_pkts - last_pkt > 1) { g_clamp_events++; if (g_glitch_hook) g_glitch_hook(); }
                last_pkt = (unsigned)g_rec_pkts;
                g_clamped += (len - nominal) / 2;
                len = nominal;
            }
            g_fb_ring[g_fb_w++ & 255] = len / 2;
            if (!len) continue;
            const int16_t *s = pk;
            for (unsigned k = 0; k < len / 2; k++) {
                int a = abs(s[k]); if (a > g_peak) g_peak = a;
                g_rms_acc += (double)s[k] * s[k]; g_rms_n++;
            }
            g_rec_samples += len / 2;
            if (g_wav) { fwrite(s, 1, len, g_wav); g_rec_bytes += len; }
            if (g_pipe && fwrite(s, 1, len, stdout) != len) g_stop = 1;
            if (g_rec_hook) g_rec_hook(s, len / 2);
        }
    } else if (t->status != LIBUSB_TRANSFER_CANCELLED) {
        g_rec_xfer_err++;
        AM_LOG("rec transfer status %d\n", t->status);
    }
    if (!g_stop && t->status != LIBUSB_TRANSFER_NO_DEVICE &&
        libusb_submit_transfer(t) == 0) return;
    g_inflight--;
}

static void fill_play(struct libusb_transfer *t)
{
    int nominal = g_rate / 1000;  /* used before feedback is available */
    int frac_acc = 0;
    size_t off = 0;
    if (g_src == SRC_PIPE) {
        if (g_pipe) { pipe_fill(); fflush(stdout); }
        g_pipe_hold = 0;
        if (!g_pipe_armed && g_pipe_target > 0) {
            unsigned w = PR_W(), level = w - g_pr_r;
            if (level > g_pipe_target + g_pipe_slack) { PR_SET_R(w - g_pipe_target); g_pipe_trimmed += level - g_pipe_target; }
            else if (level + (unsigned)g_npkt * 8 < g_pipe_target) g_pipe_hold = 1;   /* one transfer short */
        }
    }
    for (int i = 0; i < t->num_iso_packets; i++) {
        int n;
        if (g_fb_r != g_fb_w && g_fb_ring[g_fb_r & 255]) {
            n = g_fb_ring[g_fb_r++ & 255];
        } else {
            if (g_fb_r != g_fb_w) g_fb_r++;
            frac_acc += g_rate % 1000; n = nominal;
            if (frac_acc >= 1000) { frac_acc -= 1000; n++; }
        }
        if (n * 2 > MAXPKT) n = MAXPKT / 2;
        int16_t *s = (int16_t *)(t->buffer + off);
        for (int k = 0; k < n; k++) s[k] = next_sample();
        t->iso_packet_desc[i].length = n * 2;
        off += n * 2;
    }
    t->length = off;
}

static void cb_play(struct libusb_transfer *t)
{
    if (t->status == LIBUSB_TRANSFER_COMPLETED) {
        g_play_pkts += t->num_iso_packets;
        for (int i = 0; i < t->num_iso_packets; i++)
            if (t->iso_packet_desc[i].status != LIBUSB_TRANSFER_COMPLETED) g_play_pkt_err++;
    } else if (t->status != LIBUSB_TRANSFER_CANCELLED) {
        g_play_xfer_err++;
        AM_LOG("play transfer status %d\n", t->status);
    }
    if (!g_stop && t->status != LIBUSB_TRANSFER_NO_DEVICE) {
        fill_play(t);
        if (libusb_submit_transfer(t) == 0) return;
    }
    g_inflight--;
}

static volatile int g_resp_ready;   /* set by notification a1 02 */
static unsigned long g_rate_fb_up, g_rate_fb_down;

static void cb_notify(struct libusb_transfer *t)
{
    if (t->status == LIBUSB_TRANSFER_COMPLETED && t->actual_length >= 2 &&
        t->buffer[0] == 0xa1) {
        if (t->buffer[1] == 0x02) g_resp_ready = 1;
        if (t->buffer[1] == 0x03 && t->actual_length >= 4) {
            /* rate feedback: counted, printed in the status line */
            if (t->buffer[3] & 0x80) g_rate_fb_down++; else g_rate_fb_up++;
            if (!g_verbose) goto resubmit;
        }
    }
    /* The device repeats the same notification every 1 ms, so only print
     * when the content changes (with how many repeats came before). */
    static uint8_t last[64]; static int last_len = -1; static unsigned long reps;
    if (t->status == LIBUSB_TRANSFER_COMPLETED && t->actual_length > 0) {
        if (t->actual_length == last_len && !memcmp(last, t->buffer, last_len)) {
            reps++;
        } else {
            char hex[3 * sizeof last + 1];
            for (int i = 0; i < t->actual_length; ++i)
                sprintf(hex + 3*i, " %02x", t->buffer[i]);
            AM_LOG("[%8.3f] notify (%d B, prev x%lu):%s\n",
                   now_s(), t->actual_length, reps, hex);
            memcpy(last, t->buffer, t->actual_length);
            last_len = t->actual_length; reps = 0;
        }
    } else if (t->status != LIBUSB_TRANSFER_CANCELLED &&
               t->status != LIBUSB_TRANSFER_TIMED_OUT && t->status != LIBUSB_TRANSFER_COMPLETED) {
        AM_LOG("notify transfer status %d\n", t->status);
    }
resubmit:
    if (!g_stop && t->status != LIBUSB_TRANSFER_NO_DEVICE &&
        libusb_submit_transfer(t) == 0) return;
    g_inflight--;
}

/* ---------------- control helpers ---------------- */
static int ctrl(uint8_t rt, uint8_t req, uint16_t val, uint16_t idx,
                uint8_t *data, uint16_t len, const char *what)
{
    int r = libusb_control_transfer(g_h, rt, req, val, idx, data, len, 1000);
    if (g_verbose || r < 0) {
        fprintf(stderr, "ctrl %-22s rt=%02x req=%02x val=%04x idx=%04x len=%u -> ",
                what, rt, req, val, idx, len);
        if (r < 0) fprintf(stderr, "%s\n", libusb_error_name(r));
        else if (rt & 0x80) hexdump("", data, r);
        else fprintf(stderr, "ok\n");
    }
    return r;
}

static int set_hook(int state)
{
    static const char *names[] = { "on-hook", "off-hook", "snoop" };
    int r = ctrl(0x21, CDC_SET_HOOK_STATE, state, IF_CTRL, NULL, 0, names[state]);
    if (r >= 0) fprintf(stderr, "hook: %s\n", names[state]);
    return r;
}

/* ---------------- DAA registers (Si3054 family, via interface 1) ---------------- */
static int g_notify_running;

static void pump(double secs)
{
    if (g_ev_thread && !g_on_ev) { usleep((useconds_t)(secs * 1e6)); return; }
    for (double t0 = now_s(); now_s() - t0 < secs;) {
        struct timeval tv = { 0, 5000 };
        libusb_handle_events_timeout_completed(NULL, &tv, NULL);
    }
}

static int daa_cmd(uint8_t a, uint8_t b, uint8_t c, const char *what)
{
    uint8_t d[3] = { a, b, c };
    return ctrl(0x21, CDC_SEND_ENCAP, 0, IF_VENDOR, d, 3, what);
}

/* Wait for "response available" (a1 02), then fetch 2 bytes. */
static int daa_response(uint8_t out[2])
{
    if (g_ev_thread && !g_on_ev) {
        for (double t0 = now_s(); !g_resp_ready && now_s() - t0 < 0.5;) usleep(500);
        if (!g_resp_ready) fprintf(stderr, "daa: no a1 02 notification, reading anyway\n");
    } else if (g_notify_running) {
        for (double t0 = now_s(); !g_resp_ready && now_s() - t0 < 0.5;) {
            struct timeval tv = { 0, 2000 };
            libusb_handle_events_timeout_completed(NULL, &tv, NULL);
        }
        if (!g_resp_ready) fprintf(stderr, "daa: no a1 02 notification, reading anyway\n");
    } else {
        /* no async listener yet: read EP 0x81 directly */
        uint8_t n[64]; int got;
        for (double t0 = now_s(); now_s() - t0 < 0.5;) {
            if (libusb_interrupt_transfer(g_h, EP_NOTIFY, n, sizeof n, &got, 50) == 0 &&
                got >= 2 && n[0] == 0xa1 && n[1] == 0x02) { g_resp_ready = 1; break; }
        }
        if (!g_resp_ready) fprintf(stderr, "daa: no a1 02 notification, reading anyway\n");
    }
    g_resp_ready = 0;
    out[0] = out[1] = 0xff;
    return ctrl(0xa1, CDC_GET_ENCAP, 0, IF_VENDOR, out, 2, "GET_ENCAPSULATED_RESPONSE");
}

static int daa_read(uint8_t reg)
{
    uint8_t r[2];
    g_resp_ready = 0;
    if (daa_cmd(0x80, reg, 0, "daa read") < 0) return -1;
    if (daa_response(r) < 1) return -1;
    if (g_verbose) fprintf(stderr, "daa: reg %d = 0x%02x (resp %02x %02x)\n", reg, r[0], r[0], r[1]);
    return r[0];
}

static int daa_write(uint8_t reg, uint8_t val)
{
    int r = daa_cmd(0x00, reg, val, "daa write");
    if (r >= 0) fprintf(stderr, "daa: reg %d <- 0x%02x\n", reg, val);
    return r;
}

static void daa_dump(void)
{
    fprintf(stderr, "--- DAA registers 1..59 ---\n");
    for (int reg = 1; reg <= 59; reg++) {
        int v = daa_read(reg);
        if (v < 0) fprintf(stderr, "  %2d: error\n", reg);
        else fprintf(stderr, "  %2d (0x%02x): 0x%02x\n", reg, reg, v);
    }
}

static void daa_line_status(const char *pfx)
{
    int v = daa_read(12);
    if (v < 0) { fprintf(stderr, "%sreg 12: read failed\n", pfx); return; }
    int lcs = v & 0x1f;
    fprintf(stderr, "%sreg 12 = 0x%02x: FDT %s, loop current %d%s\n", pfx, v,
            (v & 0x40) ? "yes (line side up)" : "no", lcs,
            lcs == 0 ? " (no line?)" : lcs == 0x1f ? " (overload)" : "");
}

/* Line monitor on PID 0x1401, as the Windows driver does it. */
static int set_monitor(int on)
{
    int v = daa_read(5);
    if (v < 0) return -1;
    return daa_write(5, on ? (v | 0x08) : (v & ~0x08));
}

static int set_rate(uint8_t ep, int rate)
{
    uint8_t d[3] = { rate & 0xff, (rate >> 8) & 0xff, (rate >> 16) & 0xff };
    int r = ctrl(0x22, 0x01 /*SET_CUR*/, 0x0100 /*SAMPLING_FREQ*/, ep, d, 3, "uac SET_CUR rate");
    uint8_t g[3] = {0};
    if (ctrl(0xa2, 0x81 /*GET_CUR*/, 0x0100, ep, g, 3, "uac GET_CUR rate") == 3)
        fprintf(stderr, "ep %02x rate: %d Hz\n", ep, g[0] | g[1]<<8 | g[2]<<16);
    return r;
}

/* --ctrl RT:REQ:VAL:IDX[:hexbytes | :rLEN]  e.g. 21:24:0001:0000  or a1:35:0:0:r10 */
static int raw_ctrl(const char *spec)
{
    unsigned rt, req, val, idx; char rest[300] = "";
    if (sscanf(spec, "%x:%x:%x:%x:%299s", &rt, &req, &val, &idx, rest) < 4) {
        fprintf(stderr, "bad --ctrl spec: %s\n", spec); return -1;
    }
    uint8_t buf[256]; unsigned len = 0;
    if (rt & 0x80) {
        len = rest[0] == 'r' ? (unsigned)atoi(rest + 1) : 64;
        if (len > sizeof buf) len = sizeof buf;
    } else {
        for (char *p = rest; p[0] && p[1] && len < sizeof buf; p += 2)
            sscanf(p, "%2hhx", &buf[len++]);
    }
    int sv = g_verbose; g_verbose = 1;
    int r = ctrl(rt, req, val, idx, buf, len, "raw");
    g_verbose = sv;
    return r;
}

/* Read-only queries that might reveal how the device reports state. */
static void probe(void)
{
    uint8_t b[64];
    int sv = g_verbose; g_verbose = 1;
    fprintf(stderr, "--- CDC PSTN GETs (interface 0) ---\n");
    ctrl(0xa1, 0x33, 0, IF_CTRL, b, 2, "GET_OPERATION_PARMS");
    ctrl(0xa1, 0x35, 0, IF_CTRL, b, 10, "GET_LINE_PARMS");
    ctrl(0xa1, 0x31, 0, IF_CTRL, b, 4, "GET_RINGER_PARMS");
    ctrl(0xa1, 0x01, 0, IF_CTRL, b, 64, "GET_ENCAPS_RESPONSE");
    ctrl(0xa1, 0x21, 0, IF_CTRL, b, 7, "GET_LINE_CODING");
    fprintf(stderr, "--- UAC1 rate (endpoints) ---\n");
    ctrl(0xa2, 0x81, 0x0100, EP_REC, b, 3, "GET_CUR rate in");
    ctrl(0xa2, 0x81, 0x0100, EP_PLAY, b, 3, "GET_CUR rate out");
    fprintf(stderr, "--- device / interface status ---\n");
    ctrl(0x80, 0x00, 0, 0, b, 2, "GET_STATUS dev");
    for (int i = 0; i <= 5; i++) ctrl(0x81, 0x0a, 0, i, b, 1, "GET_INTERFACE");
    g_verbose = sv;
}

/* ---------------- main ---------------- */
#ifndef AM_NO_MAIN
static void usage(const char *p)
{
    fprintf(stderr,
"usage: sudo %s [options]\n"
"  -t SEC          run time (default 10, 0 = until Ctrl-C)\n"
"  -r HZ           sample rate: 7200 8000 8229 8400 9000 9600 10286 (default 8000)\n"
"  -o FILE.wav     record line audio (EP 0x82)\n"
"  -p FILE.wav     play 16-bit mono WAV to the line, looped (EP 0x03)\n"
"  --dialtone      play 350+440 Hz dial tone\n"
"  --sine HZ       play a sine tone\n"
"  -a AMP          tone amplitude 0..1 (default 0.25)\n"
"  --hook STATE    off|on|monitor|none at start (default off); goes on-hook at exit\n"
"                  (monitor = DAA reg 5 bit 3, on-hook line monitor / caller ID)\n"
"  --ctrl SPEC     raw control transfer before streaming, repeatable:\n"
"                  RT:REQ:VAL:IDX[:hexdata]  or IN: RT:REQ:VAL:IDX:rLEN (hex fields)\n"
"  --probe         run read-only queries and exit\n"
"  --daa-dump      read DAA registers 1..59 (Si3054 family) and continue\n"
"  --reg-read R    read DAA register R (repeatable; dec or 0x hex)\n"
"  --reg-write R=V write DAA register R (repeatable), before hook/streaming\n"
"  --loopback      DAA digital loopback on (reg 10 = 1) while running\n"
"  --dump-at SEC   read DAA registers 1..59 again SEC seconds into the run\n"
"  --pipe          live audio: line -> stdout, stdin -> line (raw s16le mono)\n"
"  --pipe-target N playback samples queued ahead before the timeline locks (default 320 = 40 ms)\n"
"  --xfers N       USB iso transfers in flight per direction (default 4, 2..8)\n"
"  --npkt N        1 ms iso packets per transfer (default 8)\n"
"  --ctl-fifo PATH read commands while running: \"w REG VAL\" / \"r REG\" (one per line)\n"
"  --lc-poll SEC   while off-hook, print \"lc N fdt F\" (reg 12) to stderr every SEC\n"
"  --no-stream     do control work only (with --hook/--ctrl), then wait -t SEC\n"
"  -v              verbose (log control transfers)\n"
"Interrupt notifications from EP 0x81 are always printed.\n", p);
}

int main(int argc, char **argv)
{
    double secs = 10, dump_at = -1, lc_poll = 0; const char *ctl_path = NULL; int ctl_fd = -1; const char *out = NULL, *in = NULL;
    int hook = HOOK_OFF, do_probe = 0, stream = 1;
    const char *ctrls[16]; int nctrl = 0;
    const char *reads[32], *writes[32]; int nreads = 0, nwrites = 0, dump = 0, loopback = 0;
    static struct option lo[] = {
        {"dialtone", 0, 0, 'D'}, {"sine", 1, 0, 'S'}, {"hook", 1, 0, 'H'},
        {"ctrl", 1, 0, 'C'}, {"probe", 0, 0, 'P'}, {"no-stream", 0, 0, 'N'},
        {"daa-dump", 0, 0, 'X'}, {"reg-read", 1, 0, 'R'}, {"reg-write", 1, 0, 'W'},
        {"loopback", 0, 0, 'L'}, {"pipe", 0, 0, 'Q'}, {"dump-at", 1, 0, 'U'}, {"lc-poll", 1, 0, 'K'}, {"ctl-fifo", 1, 0, 'F'}, {"pipe-target", 1, 0, 'T'}, {"xfers", 1, 0, 'Y'}, {"npkt", 1, 0, 'Z'}, {"help", 0, 0, 'h'}, {0}
    };
    int c;
    while ((c = getopt_long(argc, argv, "t:r:o:p:a:vh", lo, NULL)) != -1) {
        switch (c) {
        case 't': secs = atof(optarg); break;
        case 'r': g_rate = atoi(optarg); break;
        case 'o': out = optarg; break;
        case 'p': in = optarg; g_src = SRC_FILE; break;
        case 'a': g_amp = atof(optarg); break;
        case 'v': g_verbose = 1; break;
        case 'D': g_src = SRC_DIALTONE; break;
        case 'S': g_src = SRC_SINE; g_sine_hz = atof(optarg); break;
        case 'H':
            if (!strcmp(optarg, "off")) hook = HOOK_OFF;
            else if (!strcmp(optarg, "on")) hook = HOOK_ON;
            else if (!strcmp(optarg, "monitor") || !strcmp(optarg, "snoop")) hook = HOOK_SNOOP;
            else if (!strcmp(optarg, "none")) hook = -1;
            else { usage(argv[0]); return 2; }
            break;
        case 'C': if (nctrl < 16) ctrls[nctrl++] = optarg; break;
        case 'P': do_probe = 1; break;
        case 'N': stream = 0; break;
        case 'X': dump = 1; break;
        case 'R': if (nreads < 32) reads[nreads++] = optarg; break;
        case 'W': if (nwrites < 32) writes[nwrites++] = optarg; break;
        case 'L': loopback = 1; break;
        case 'U': dump_at = atof(optarg); break;
        case 'K': lc_poll = atof(optarg); break;
        case 'F': ctl_path = optarg; break;
        case 'Q': g_pipe = 1; g_src = SRC_PIPE; break;
        case 'T': g_pipe_target = (unsigned)atoi(optarg); break;
        case 'Z': g_npkt = atoi(optarg); if (g_npkt < 1) g_npkt = 1; if (g_npkt > 32) g_npkt = 32; break;
        case 'Y': g_nxfer = atoi(optarg); if (g_nxfer < 2) g_nxfer = 2; if (g_nxfer > NXFER_MAX) g_nxfer = NXFER_MAX; break;
        default: usage(argv[0]); return c == 'h' ? 0 : 2;
        }
    }
    if (g_rate * 2 / 1000 + 2 > MAXPKT) { fprintf(stderr, "rate too high\n"); return 2; }
    if (in && wav_load(in, g_rate)) return 1;

    if (g_pipe) {
        fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
        static char obuf[1 << 14]; setvbuf(stdout, obuf, _IOFBF, sizeof obuf);
    }
    int r = libusb_init(NULL);
    if (r) { die_usb("libusb_init", r); return 1; }
    g_h = libusb_open_device_with_vid_pid(NULL, VID, PID);
    if (!g_h) {
        fprintf(stderr, "Apple USB Modem %04x:%04x not found or no permission (try sudo)\n", VID, PID);
        libusb_exit(NULL); return 1;
    }
    /* Detaches only this device's interfaces (snd-usb-audio may hold 2-4
     * from an earlier new_id); they are reattached on release. */
    libusb_set_auto_detach_kernel_driver(g_h, 1);

    int claimed[6] = {0}, rc = 1;
    int want[] = { IF_CTRL, IF_VENDOR, IF_AC, IF_REC, IF_PLAY };
    for (unsigned i = 0; i < sizeof want / sizeof *want; i++) {
        r = libusb_claim_interface(g_h, want[i]);
        if (r) { fprintf(stderr, "claim if %d: %s\n", want[i], libusb_error_name(r)); goto out; }
        claimed[want[i]] = 1;
    }

    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);   /* --pipe: a closed reader stops the run cleanly (on-hook) */

    if (do_probe) { probe(); rc = 0; goto out; }

    /* Interrupt endpoint: always listen (DAA reads wait for its a1 02). */
    struct libusb_transfer *tn = libusb_alloc_transfer(0);
    static uint8_t nbuf[64];
    libusb_fill_interrupt_transfer(tn, g_h, EP_NOTIFY, nbuf, sizeof nbuf, cb_notify, NULL, 0);
    if ((r = libusb_submit_transfer(tn)) == 0) { g_inflight++; g_notify_running = 1; }
    else die_usb("submit notify", r);

    for (int i = 0; i < nctrl; i++) raw_ctrl(ctrls[i]);

    /* DAA: revisions first (the Windows driver reads 11 and 13 at start). */
    {
        int r11 = daa_read(11), r13 = daa_read(13);
        if (r11 < 0 || r13 < 0)
            fprintf(stderr, "daa: revision read failed (11=%d 13=%d)\n", r11, r13);
        else
            /* reg 11: LSID[7:4] line-side device (1 = Si3018, 3 = Si3019, 5 = Si3010), REVA[3:0] system-side rev */
            fprintf(stderr, "daa: reg 11 = 0x%02x (line side %s, system-side rev %d), reg 13 = 0x%02x\n",
                    r11, (r11 >> 4) == 1 ? "Si3018" : (r11 >> 4) == 3 ? "Si3019" : (r11 >> 4) == 5 ? "Si3010" : "?",
                    r11 & 0xf, r13);
    }
    if (dump) daa_dump();
    for (int i = 0; i < nreads; i++) {
        long reg = strtol(reads[i], NULL, 0);
        int v = daa_read((uint8_t)reg);
        fprintf(stderr, "daa: reg %ld = %s0x%02x\n", reg, v < 0 ? "error " : "", v < 0 ? 0 : v);
    }
    for (int i = 0; i < nwrites; i++) {
        char *eq = strchr(writes[i], '=');
        if (!eq) { fprintf(stderr, "bad --reg-write %s (want R=V)\n", writes[i]); continue; }
        daa_write((uint8_t)strtol(writes[i], NULL, 0), (uint8_t)strtol(eq + 1, NULL, 0));
    }
    if (loopback) daa_write(10, 1);

    struct libusb_transfer *tr[NXFER_MAX] = {0}, *tp[NXFER_MAX] = {0};
    if (stream) {
        if ((r = libusb_set_interface_alt_setting(g_h, IF_REC, 1))) { die_usb("alt rec", r); goto stop; }
        if ((r = libusb_set_interface_alt_setting(g_h, IF_PLAY, 1))) { die_usb("alt play", r); goto stop; }
        set_rate(EP_REC, g_rate);
        set_rate(EP_PLAY, g_rate);
    }
    if (hook == HOOK_SNOOP) set_monitor(1);
    else if (hook >= 0) set_hook(hook);
    if (hook == HOOK_OFF) {
        pump(0.3); daa_line_status("daa: after off-hook: ");
        int r5 = daa_read(5), r6 = daa_read(6);
        fprintf(stderr, "daa: after off-hook: reg 5 = 0x%02x (OH bit0 = %d), reg 6 = 0x%02x\n",
                r5 & 0xff, r5 >= 0 ? (r5 & 1) : -1, r6 & 0xff);
        /* did our --reg-write values survive going off-hook? (the firmware may re-init the DAA) */
        for (int i = 0; i < nwrites; i++) {
            int reg = (int)strtol(writes[i], NULL, 0), v = daa_read((uint8_t)reg);
            fprintf(stderr, "daa: after off-hook: reg %d = 0x%02x (wrote %s)\n", reg, v & 0xff, writes[i]);
        }
    }

    if (stream) {
        if (out) {
            g_wav = fopen(out, "wb");
            if (!g_wav) { perror(out); goto stop; }
            wav_header(g_wav, g_rate, 0);
        }
        for (int i = 0; i < g_nxfer; i++) {
            tr[i] = libusb_alloc_transfer(g_npkt);
            libusb_fill_iso_transfer(tr[i], g_h, EP_REC, malloc(g_npkt * MAXPKT),
                                     g_npkt * MAXPKT, g_npkt, cb_rec, NULL, 1000);
            libusb_set_iso_packet_lengths(tr[i], MAXPKT);
            if ((r = libusb_submit_transfer(tr[i]))) { die_usb("submit rec", r); g_stop = 1; break; }
            g_inflight++;
        }
        for (int i = 0; i < g_nxfer && !g_stop; i++) {
            tp[i] = libusb_alloc_transfer(g_npkt);
            libusb_fill_iso_transfer(tp[i], g_h, EP_PLAY, malloc(g_npkt * MAXPKT),
                                     g_npkt * MAXPKT, g_npkt, cb_play, NULL, 1000);
            fill_play(tp[i]);
            if ((r = libusb_submit_transfer(tp[i]))) { die_usb("submit play", r); g_stop = 1; break; }
            g_inflight++;
        }
    }

    /* O_RDWR keeps the FIFO open (no EOF) when writers come and go */
    ctl_fd = ctl_path ? open(ctl_path, O_RDWR | O_NONBLOCK) : -1;
    if (ctl_path && ctl_fd < 0) perror(ctl_path);
    char ctl_buf[512]; size_t ctl_len = 0;
    double t0 = now_s(), last = t0, last_lc = t0;
    while (!g_stop) {
        struct timeval tv = { 0, 100000 };
        libusb_handle_events_timeout_completed(NULL, &tv, NULL);
        double t = now_s();
        if (secs > 0 && t - t0 >= secs) break;
        if (dump_at >= 0 && t - t0 >= dump_at) { fprintf(stderr, "--- DAA dump at %.1f s ---\n", t - t0); daa_dump(); dump_at = -1; }
        if (ctl_fd >= 0) {
            ssize_t k = read(ctl_fd, ctl_buf + ctl_len, sizeof ctl_buf - 1 - ctl_len);
            if (k > 0) ctl_len += (size_t)k;
            char *nl;
            while ((nl = memchr(ctl_buf, '\n', ctl_len))) {
                *nl = 0;
                char op; unsigned reg, val;
                int n = sscanf(ctl_buf, " %c %i %i", &op, (int *)&reg, (int *)&val);
                if (n == 3 && op == 'w' && reg < 60 && val < 256) {
                    daa_write((uint8_t)reg, (uint8_t)val);
                    fprintf(stderr, "ctl: w %u 0x%02x t %.2f\n", reg, val, t - t0);
                } else if (n >= 2 && op == 'r' && reg < 60) {
                    int v = daa_read((uint8_t)reg);
                    fprintf(stderr, "ctl: r %u = %d t %.2f\n", reg, v, t - t0);
                } else if (ctl_buf[0]) fprintf(stderr, "ctl: bad command '%s'\n", ctl_buf);
                size_t used = (size_t)(nl - ctl_buf) + 1;
                memmove(ctl_buf, nl + 1, ctl_len - used); ctl_len -= used;
            }
            if (ctl_len == sizeof ctl_buf - 1) ctl_len = 0;
        }
        if (lc_poll > 0 && hook == HOOK_OFF && t - last_lc >= lc_poll) {
            int v = daa_read(12);
            if (v >= 0) fprintf(stderr, "lc %d fdt %d t %.2f\n", v & 0x1f, (v >> 6) & 1, t - t0);
            last_lc = t;
        }
        if (stream && t - last >= 1.0) {
            double rms = g_rms_n ? sqrt(g_rms_acc / g_rms_n) : 0;
            fprintf(stderr, "[%5.1fs] in: %llu samp (%.1f Hz eff), rms %.0f (%.1f dBFS), peak %d, bad pkts %llu | out pkts %llu\n",
                    t - t0, (unsigned long long)g_rec_samples, g_rec_samples / (t - t0),
                    rms, rms > 0 ? 20 * log10(rms / 32768.0) : -999.0, g_peak,
                    (unsigned long long)g_rec_bad, (unsigned long long)g_play_pkts);
            if (g_rate_fb_up || g_rate_fb_down)
                fprintf(stderr, "         rate feedback: %lu x fewer, %lu x more\n", g_rate_fb_down, g_rate_fb_up);
            g_rate_fb_up = g_rate_fb_down = 0;
            if (g_pipe && g_pipe_trimmed + g_pipe_held != g_pipe_tr_shown) {
                fprintf(stderr, "pipe: latency trim: %llu samples dropped, %llu held, target %u (armed %d)\n",
                        (unsigned long long)g_pipe_trimmed, (unsigned long long)g_pipe_held, g_pipe_target, g_pipe_armed);
                g_pipe_tr_shown = g_pipe_trimmed + g_pipe_held;
            }
            if (g_pipe && g_pipe_underruns != g_pipe_ur_shown) {
                fprintf(stderr, "pipe: playback underrun %llu samples (total %llu); %llu late samples dropped to keep the timeline\n",
                        (unsigned long long)(g_pipe_underruns - g_pipe_ur_shown), (unsigned long long)g_pipe_underruns,
                        (unsigned long long)g_pipe_dropped);
                g_pipe_ur_shown = g_pipe_underruns;
            }
            if (hook == HOOK_OFF && lc_poll <= 0) daa_line_status("         ");
            g_rms_acc = 0; g_rms_n = 0; g_peak = 0; last = t;
        }
    }

stop:
    g_stop = 1;
    if (ctl_fd >= 0) close(ctl_fd);
    for (int i = 0; i < g_nxfer; i++) {
        if (tr[i]) libusb_cancel_transfer(tr[i]);
        if (tp[i]) libusb_cancel_transfer(tp[i]);
    }
    libusb_cancel_transfer(tn);
    for (double t1 = now_s(); g_inflight > 0 && now_s() - t1 < 2.0;) {
        struct timeval tv = { 0, 50000 };
        libusb_handle_events_timeout_completed(NULL, &tv, NULL);
    }
    g_notify_running = 0;   /* listener is cancelled; DAA reads poll EP 0x81 directly */
    if (loopback) daa_write(10, 0);
    if (hook == HOOK_SNOOP) set_monitor(0);
    else if (hook >= 0 && hook != HOOK_ON) set_hook(HOOK_ON);
    if (stream) {
        libusb_set_interface_alt_setting(g_h, IF_REC, 0);
        libusb_set_interface_alt_setting(g_h, IF_PLAY, 0);
    }
    if (g_pipe) fprintf(stderr, "pipe: %llu playback underrun samples, %llu late samples dropped\n",
                        (unsigned long long)g_pipe_underruns, (unsigned long long)g_pipe_dropped);
    if (g_wav) {
        wav_header(g_wav, g_rate, g_rec_bytes); fclose(g_wav);
        fprintf(stderr, "wrote %s: %u samples (%.2f s)\n", out, g_rec_bytes / 2,
                g_rec_bytes / 2.0 / g_rate);
    }
    if (g_inflight == 0) {
        for (int i = 0; i < g_nxfer; i++) {
            if (tr[i]) { free(tr[i]->buffer); libusb_free_transfer(tr[i]); }
            if (tp[i]) { free(tp[i]->buffer); libusb_free_transfer(tp[i]); }
        }
        libusb_free_transfer(tn);
    }
    rc = 0;
out:
    for (int i = 5; i >= 0; i--) if (claimed[i]) libusb_release_interface(g_h, i);
    libusb_close(g_h);
    libusb_exit(NULL);
    free(g_play_buf);
    return rc;
}
#endif /* AM_NO_MAIN */
