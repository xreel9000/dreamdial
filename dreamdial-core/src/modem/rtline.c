/* SPDX-License-Identifier: MPL-2.0 */
/*
 * librtline: the live call loop in C. The Apple USB Modem (applemodem.c, compiled in) and a SoftV90
 * session run in one process with no pipe and no Python in the audio or data path:
 *
 *   USB thread   captured samples -> rx ring, playback ring -> iso OUT transfers.
 *                Also polls DAA register 12 asynchronously every lc_poll_ms. Serialise all USB work
 *                here: DAA reads from a second thread during streaming froze the modem's
 *                firmware 75 s into a Dreamcast call (2026-11-29); the old applemodem loop, which read
 *                them on its event thread, never hung.
 *   Log thread   writes USB diagnostics, with no access to the device
 *   DSP thread   (after rt_attach) every captured chunk (~1 ms): sv_sess_run, gain, playback ring;
 *                upstream bytes -> pppd's pty, pty -> downstream queue; status snapshot every 10 ms
 *
 * Before rt_attach (dial tone, DTMF) Python reads the rx ring (rt_read) and fills the playback ring
 * (rt_write) itself, as it did through applemodem --pipe. After rt_attach Python only drains copies
 * (rt_rec: rx/tx for the recording, rt_up / rt_down: the PPP bytes for its sniffers) and reads the
 * snapshot (rt_snap); the session itself belongs to the DSP thread until rt_detach.
 *
 * Why: the Python loop worked in 10 ms blocks behind a 10 ms cushion and two 4 ms transfers each way
 * (local audio loop 43 ms). Here the chunk is one 1 ms iso packet and the cushion only has to cover
 * the DSP thread's worst chunk, not Python / pipe / GC stalls.
 *
 * Build: make rtline   (build/librtline.so, links build/libsoftv90.so through $ORIGIN)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <sys/time.h>

static FILE *g_amlog;          /* applemodem's messages go to the call's -applemodem.log */
#undef stderr
#define stderr (g_amlog ? g_amlog : stderr)
static void usb_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define AM_LOG usb_log
#define AM_NO_MAIN
#include "applemodem.c"
#include "apple_timing.h"

#include "softv90.h"     /* libsoftv90 (src/api/api.c) */

#define LD(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define ST(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)

/* The line log can be on a slow disk. Only the event thread writes the
 * nonblocking pipe. A full pipe costs diagnostics, never an audio wait. */
static int g_logpipe[2] = {-1, -1};
static pthread_t g_log_th;
static unsigned long g_log_lost;

static void usb_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (!g_on_ev) {
        vfprintf(stderr, fmt, ap);
    } else {
        char line[768];   /* one write, smaller than Linux PIPE_BUF */
        int n = vsnprintf(line, sizeof line, fmt, ap);
        if (n < 0 || (size_t)n >= sizeof line || g_logpipe[1] < 0 ||
            write(g_logpipe[1], line, (size_t)n) != n) g_log_lost++;
    }
    va_end(ap);
}

static void *log_main(void *unused)
{
    (void)unused;
    char buf[4096];
    for (;;) {
        ssize_t n = read(g_logpipe[0], buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        fwrite(buf, 1, (size_t)n, stderr);
    }
    return NULL;
}

static void start_log(void)
{
    g_log_lost = 0;
#ifdef __linux__
    if (pipe2(g_logpipe, O_CLOEXEC) < 0) return;
#else
    if (pipe(g_logpipe) < 0) return;
    fcntl(g_logpipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(g_logpipe[1], F_SETFD, FD_CLOEXEC);
#endif
    if (fcntl(g_logpipe[1], F_SETFL, O_NONBLOCK) < 0 ||
        pthread_create(&g_log_th, NULL, log_main, NULL)) {
        close(g_logpipe[0]); close(g_logpipe[1]);
        g_logpipe[0] = g_logpipe[1] = -1;
    }
}

static void stop_log(void)
{
    if (g_logpipe[1] >= 0) {
        close(g_logpipe[1]);
        pthread_join(g_log_th, NULL);
        close(g_logpipe[0]);
        g_logpipe[0] = g_logpipe[1] = -1;
    }
    if (g_log_lost) fprintf(stderr, "rtline: dropped %lu USB log messages\n", g_log_lost);
    g_log_lost = 0;
}

/* ---- rings: single writer, single reader, free-running unsigned indices ---- */
#define RX_RING (1 << 16)                    /* captured samples (8 s) */
static int16_t g_rx[RX_RING]; static unsigned g_rx_w, g_rx_r; static unsigned long g_rx_over;
#define REC_RING (1 << 20)                   /* recording copies, attached mode (131 s) */
static int16_t g_rec_rx[REC_RING], g_rec_tx[REC_RING]; static unsigned g_rec_w, g_rec_r;
#define BY_RING (1 << 20)                    /* PPP byte copies for Python's sniffers */
static uint8_t g_up[BY_RING], g_dn[BY_RING]; static unsigned g_up_w, g_up_r, g_dn_w, g_dn_r;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv_rx = PTHREAD_COND_INITIALIZER;   /* new captured samples */
static pthread_cond_t g_cv_rec = PTHREAD_COND_INITIALIZER;  /* new recording copies */

static pthread_t g_usb_th, g_dsp_th;
static struct libusb_transfer *g_tr[NXFER_MAX], *g_tp[NXFER_MAX], *g_tn;
static int g_usb_on, g_dsp_on, g_open, g_offhook, g_rec_alt, g_play_alt;
static volatile int g_dsp_quit;
static int g_lc_quit;  /* 1 requests shutdown, 2 acknowledges no pending control transfer */
static int g_lc_ms;
static int g_lc_pause;     /* no loop current reads for now (rt_lc_pause) */
static int g_lc_val = -1; static long g_lc_seq;

/* attached session */
static void *g_sess; static double g_gain = 1.0;
static int g_pty = -1, g_max_queue = 512;
static uint8_t g_pend[4096]; static int g_pend_len, g_pend_off;
static unsigned long g_pty_drop;
static long g_trim_out;                      /* DSP output samples still to drop (level -> target) */
/* test (rt_slip): > 0 = insert that many zero samples into the playback (the downstream arrives that much
 * later from then on, like the modem's 9 x 9-sample zero packets would cause); < 0 = drop that many */
static long g_slip;
/* glitch compensation (rt_glitch_comp): at the start of each absorbed modem glitch shift the playback by
 * g_comp_play samples (rt_slip semantics) and drop g_comp_cap more capture samples (> 0) */
static long g_comp_play, g_comp_cap, g_cap_skip, g_comp_events;
static void glitch_hook(void)
{
    if (g_comp_play) __atomic_add_fetch(&g_slip, g_comp_play, __ATOMIC_ACQ_REL);
    if (g_comp_cap > 0) g_cap_skip += g_comp_cap;
    g_comp_events++;
    usb_log("glitch compensation #%ld: playback %+ld, capture -%ld\n", g_comp_events, g_comp_play, g_comp_cap > 0 ? g_comp_cap : 0);
}

/* stats */
static double g_dsp_max_ms, g_dsp_sum_ms; static unsigned long g_dsp_chunks, g_dsp_over1, g_dsp_over4;
static unsigned g_level_min = ~0u, g_level_max;

/* ---- status snapshot (seqlock: the DSP thread never waits) ---- */
typedef struct {
    long info[11], p3[9]; double p3d[1];
    long p4[19]; int cp_ok, cp[21]; uint8_t masks[12 * 128];
    double up[18]; long v42[32], txq[2], n;
    long v34[48];                            /* stage 5: sv_v34p_info */
} snap_t;
static snap_t g_snap; static unsigned g_snap_seq; static long g_n, g_snap_n;

static void set_prio(int prio)
{
    struct sched_param sp = { .sched_priority = prio };
    int error = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (error) usb_log("rtline: no SCHED_FIFO %d (%s), normal priority\n", prio, strerror(error));
}

/* capture dropouts: runs of >= 16 exact-zero samples (a live line never gives that). Each one is
 * counted and logged with the last packets the modem sent (size, status, z = all zeros). */
static unsigned long g_cap_n, g_zrun, g_zero_runs, g_zero_last_at, g_zero_last_len;
static void zero_run_end(void)
{
    if (g_zrun >= 16) {
        g_zero_runs++; g_zero_last_at = g_cap_n - g_zrun; g_zero_last_len = g_zrun;
        char h[64 * 8], *p = h;
        for (unsigned i = g_pkt_hist_w - 32; i != g_pkt_hist_w; i++) {
            unsigned v = g_pkt_hist[i & 63];
            p += sprintf(p, " %u%s%s", (v & 0xff) / 2, (v >> 15) ? "z" : "", ((v >> 8) & 0x7f) ? "!" : "");
        }
        usb_log("dropout: %lu zero samples at capture sample %lu (%.3f s); last packets (samples, z = all zero, ! = error):%s; "
                "totals: empty %llu, odd size %llu, zero %llu, bad %llu, rec xfer err %llu, play xfer err %llu, play pkt err %llu\n",
                g_zrun, g_zero_last_at, g_zero_last_at / 8000.0, h,
                (unsigned long long)g_rec_empty, (unsigned long long)g_rec_odd, (unsigned long long)g_rec_zero_pkts,
                (unsigned long long)g_rec_bad, (unsigned long long)g_rec_xfer_err, (unsigned long long)g_play_xfer_err,
                (unsigned long long)g_play_pkt_err);
    }
    g_zrun = 0;
}

static void rec_hook(const int16_t *s, unsigned n)
{
    while (g_cap_skip > 0 && n > 0) { s++; n--; g_cap_skip--; }   /* glitch compensation (capture) */
    for (unsigned k = 0; k < n; k++, g_cap_n++) {
        if (s[k] == 0) g_zrun++;
        else if (g_zrun) zero_run_end();
    }
    unsigned w = g_rx_w, r = LD(g_rx_r);
    for (unsigned k = 0; k < n; k++) {
        if (w - r >= RX_RING) { g_rx_over++; break; }
        g_rx[w++ & (RX_RING - 1)] = s[k];
    }
    ST(g_rx_w, w);
    pthread_mutex_lock(&g_mu); pthread_cond_broadcast(&g_cv_rx); pthread_mutex_unlock(&g_mu);
}

/* No extra writes on the USB thread. Save the lead-up to the first
 * oversized zero packet of each hit and report it once streaming stops. */
static apple_timing g_timing;
static apple_hit g_hits[32];
static unsigned g_hits_n;
static int g_polling;

static void timed_audio(struct libusb_transfer *t)
{
    int kind = t->endpoint == EP_REC ? AT_RX : AT_TX;
    uint64_t before = g_clamp_events;
    unsigned long sample = g_cap_n;
    double start = now_s();
    if (kind == AT_RX) cb_rec(t);
    else cb_play(t);
    if (g_clamp_events != before && g_hits_n < sizeof g_hits / sizeof *g_hits)
        g_hits[g_hits_n++] = apple_timing_hit(&g_timing, start, sample, g_polling);
    apple_timing_add(&g_timing, kind, start, now_s());
}

/* Exactly one command in progress, always on the same thread as the
 * audio. During the wait for a1 02 we continue servicing all endpoints.
 * An early notification can arrive before the SEND completion. */
enum lc_phase { LC_IDLE, LC_SEND, LC_WAIT, LC_GET };
static struct {
    struct libusb_transfer *transfer;
    uint8_t buf[LIBUSB_CONTROL_SETUP_SIZE + 3];
    enum lc_phase phase;
    double start, due;
} lc;

static void lc_finish(void)
{
    double end = now_s();
    apple_timing_add(&g_timing, AT_POLL, lc.start, end);
    lc.phase = LC_IDLE;
    g_polling = 0;
    lc.due = end + g_lc_ms / 1000.0;
}

static void lc_complete(struct libusb_transfer *t)
{
    if (t->status != LIBUSB_TRANSFER_COMPLETED ||
        (lc.phase == LC_SEND ? t->actual_length != 3 : t->actual_length < 1)) {
        usb_log("lc: %s failed (status %d, length %d)\n",
                lc.phase == LC_SEND ? "send" : "read", t->status, t->actual_length);
        lc_finish();
    } else if (lc.phase == LC_SEND) {
        lc.phase = LC_WAIT;
        lc.due = now_s() + 0.5;
    } else {
        int v = libusb_control_transfer_get_data(t)[0];
        ST(g_lc_val, v & 0x1f);
        __atomic_add_fetch(&g_lc_seq, 1, __ATOMIC_RELEASE);
        lc_finish();
        double start = now_s();
        usb_log("lc %d fdt %d\n", v & 0x1f, (v >> 6) & 1);
        apple_timing_add(&g_timing, AT_LOG, start, now_s());
    }
}

static void lc_step(double now)
{
    if (lc.phase == LC_IDLE) {
        if (now < lc.due || LD(g_lc_pause) || LD(g_lc_quit) || g_stop) return;
        g_polling = 1;
        lc.start = now;
        g_resp_ready = 0;
        lc.phase = LC_SEND;
        libusb_fill_control_setup(lc.buf, 0x21, CDC_SEND_ENCAP, 0, IF_VENDOR, 3);
        uint8_t *d = lc.buf + LIBUSB_CONTROL_SETUP_SIZE;
        d[0] = 0x80; d[1] = 12; d[2] = 0;
    } else if (lc.phase == LC_WAIT) {
        if (!g_resp_ready && now < lc.due) return;
        if (!g_resp_ready) usb_log("lc: no a1 02 notification, reading anyway\n");
        g_resp_ready = 0;
        lc.phase = LC_GET;
        libusb_fill_control_setup(lc.buf, 0xa1, CDC_GET_ENCAP, 0, IF_VENDOR, 2);
    } else return;

    libusb_fill_control_transfer(lc.transfer, g_h, lc.buf, lc_complete, NULL, 1000);
    int r = libusb_submit_transfer(lc.transfer);
    if (r != 0) {
        usb_log("lc: submit failed (%s)\n", libusb_error_name(r));
        lc_finish();
    }
}

static void *usb_main(void *a)
{
    (void)a;
    g_on_ev = 1;
    set_prio(60);
    lc.due = now_s() + g_lc_ms / 1000.0;
    while (g_inflight > 0 || lc.phase != LC_IDLE) {
        struct timeval tv = { 0, 10000 };
        libusb_handle_events_timeout_completed(NULL, &tv, NULL);
        if (lc.transfer) lc_step(now_s());
        if (LD(g_lc_quit) == 1 && lc.phase == LC_IDLE) ST(g_lc_quit, 2);
    }
    ST(g_lc_quit, 2);
    return NULL;
}

static void take_snapshot(void)
{
    snap_t *s = &g_snap;
    ST(g_snap_seq, g_snap_seq + 1);                      /* odd: writing */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    sv_sess_info(g_sess, s->info);
    if (s->info[0] == 3 || s->info[0] == 4) sv_p3d_info(sv_sess_p3(g_sess), s->p3, s->p3d);
    if (s->info[0] == 5) {
        sv_v34p_info(sv_sess_v34(g_sess), s->v34);
        sv_sess_v42_info(g_sess, s->v42);
        sv_sess_txq(g_sess, s->txq);
        s->cp_ok = 0;
    } else if (s->info[0] == 4) {
        void *p4 = sv_sess_p4(g_sess);
        sv_p4d_info(p4, s->p4);
        s->cp_ok = sv_p4d_cp(p4, 1, s->cp, s->masks);
        sv_p4d_up_info(p4, s->up);
        sv_sess_v42_info(g_sess, s->v42);
        sv_sess_txq(g_sess, s->txq);
    } else {
        s->cp_ok = 0; s->v42[0] = -1; s->txq[0] = s->txq[1] = 0;
    }
    s->n = g_n;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    ST(g_snap_seq, g_snap_seq + 1);
}

static void by_put(uint8_t *ring, unsigned *w, unsigned r, const uint8_t *b, int n)
{
    unsigned ww = *w;
    for (int i = 0; i < n && ww - r < BY_RING; i++) ring[ww++ & (BY_RING - 1)] = b[i];
    ST(*w, ww);
}

static void data_io(void)
{
    long info[11];
    sv_sess_info(g_sess, info);
    if (info[0] != 4 && info[0] != 5) return;
    uint8_t b[2048];
    int k;
    while ((k = sv_sess_read(g_sess, b, sizeof b)) > 0) {
        by_put(g_up, &g_up_w, LD(g_up_r), b, k);
        int fd = LD(g_pty);
        if (fd >= 0) {
            ssize_t w = write(fd, b, (size_t)k);
            if (w < k) g_pty_drop += (unsigned long)(k - (w > 0 ? w : 0));
        }
    }
    int fd = LD(g_pty);
    if (fd < 0) return;
    if (g_pend_len == 0) {
        long q[2]; sv_sess_txq(g_sess, q);
        long room = g_max_queue - q[0];
        if (room <= 0) return;
        ssize_t r = read(fd, g_pend, room < (long)sizeof g_pend ? (size_t)room : sizeof g_pend);
        if (r <= 0) return;
        g_pend_len = (int)r; g_pend_off = 0;
    }
    int w = sv_sess_write(g_sess, g_pend + g_pend_off, g_pend_len - g_pend_off);
    if (w > 0) { by_put(g_dn, &g_dn_w, LD(g_dn_r), g_pend + g_pend_off, w); g_pend_off += w; }
    if (g_pend_off >= g_pend_len) g_pend_len = g_pend_off = 0;
}

static void *dsp_main(void *a)
{
    (void)a;
    set_prio(50);
    enum { CH = 256 };
    double rx[CH], tx[CH]; int16_t q[CH], r16[CH];
    while (!g_dsp_quit) {
        unsigned w = LD(g_rx_w), r = g_rx_r;
        if (w == r) {
            pthread_mutex_lock(&g_mu);
            while (!g_dsp_quit && LD(g_rx_w) == g_rx_r) {
                struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 50000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
                pthread_cond_timedwait(&g_cv_rx, &g_mu, &ts);
            }
            pthread_mutex_unlock(&g_mu);
            continue;
        }
        int n = (int)(w - r); if (n > CH) n = CH;
        for (int i = 0; i < n; i++) { r16[i] = g_rx[(r + i) & (RX_RING - 1)]; rx[i] = r16[i]; }
        ST(g_rx_r, r + n);
        double t0 = now_s();
        sv_sess_run(g_sess, rx, tx, n);
        for (int i = 0; i < n; i++) {
            double v = tx[i] * g_gain;
            q[i] = (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : lrint(v));
        }
        /* playback ring: one sample out per sample in, so the level (= our added latency) stays put */
        unsigned pw = g_pr_w, pr = PR_R();
        unsigned level = pw - pr;
        if (g_pipe_armed) {
            if (level < g_level_min) g_level_min = level;
            if (level > g_level_max) g_level_max = level;
        }
        long sl = __atomic_exchange_n(&g_slip, 0, __ATOMIC_ACQ_REL);
        if (sl) fprintf(stderr, "slip test: %+ld playback samples at DSP sample %ld\n", sl, g_n);
        for (; sl > 0 && pw - pr < PIPE_RING; sl--) g_pring[pw++ & (PIPE_RING - 1)] = 0;
        long drop = sl < 0 ? -sl : 0;
        for (int i = 0; i < n; i++) {
            if (drop > 0) { drop--; continue; }
            if (g_trim_out > 0) { g_trim_out--; continue; }
            if (pw - pr >= PIPE_RING) break;
            g_pring[pw++ & (PIPE_RING - 1)] = q[i];
        }
        PR_SET_W(pw);
        /* recording copies */
        unsigned rw = g_rec_w, rr = LD(g_rec_r);
        for (int i = 0; i < n && rw - rr < REC_RING; i++, rw++) {
            g_rec_rx[rw & (REC_RING - 1)] = r16[i]; g_rec_tx[rw & (REC_RING - 1)] = q[i];
        }
        ST(g_rec_w, rw);
        g_n += n;
        data_io();
        double ms = (now_s() - t0) * 1e3;
        g_dsp_chunks++; g_dsp_sum_ms += ms;
        if (ms > g_dsp_max_ms) g_dsp_max_ms = ms;
        if (ms > 1.0) g_dsp_over1++;
        if (ms > 4.0) g_dsp_over4++;
        if (g_n - g_snap_n >= 80) { take_snapshot(); g_snap_n = g_n; }
        pthread_mutex_lock(&g_mu); pthread_cond_broadcast(&g_cv_rec); pthread_mutex_unlock(&g_mu);
    }
    return NULL;
}

/* ================= API ================= */

/* Claim the modem and configure the DAA. The C engine can wait for pickup before starting audio.
 * reg26 < 0: leave register 26. lc_ms 0: no loop-current polling. target: playback samples queued
 * ahead before the timeline locks. Returns 0 on success. */
void rt_close(void);

static int prepare(const char *logpath, int reg26, int lc_ms, int npkt, int nxfer, int target)
{
    if (g_open) return -1;
    g_amlog = logpath && *logpath ? fopen(logpath, "a") : NULL;   /* the day's, next to the session logs */
    if (g_amlog) setvbuf(g_amlog, NULL, _IOLBF, 0);
    g_npkt = npkt < 1 ? 1 : npkt > 32 ? 32 : npkt;
    g_nxfer = nxfer < 2 ? 2 : nxfer > NXFER_MAX ? NXFER_MAX : nxfer;
    g_pipe_target = (unsigned)(target < 0 ? 0 : target);
    g_pipe_slack = 80;                       /* pass mode: Python writes 10 ms blocks */
    g_src = SRC_PIPE; g_pipe = 0; g_stop = 0; g_inflight = 0;
    /* a fresh playback timeline: dreamdial-core opens the modem again for every call in one process */
    g_pipe_armed = 0; g_pipe_clean = 0; g_pipe_debt = 0; g_pipe_hold = 0; g_clamp_armed = 0;
    g_fb_r = g_fb_w;                         /* no packet sizes from the last stream */
    PR_SET_R(g_pr_w);
    g_rx_r = LD(g_rx_w);
    g_rec_hook = rec_hook;
    memset(&g_timing, 0, sizeof g_timing);
    g_hits_n = 0;
    int r = libusb_init(NULL);
    if (r) { die_usb("libusb_init", r); r = -2; goto failed; }
    g_h = libusb_open_device_with_vid_pid(NULL, VID, PID);
    if (!g_h) {
        fprintf(stderr, "Apple USB Modem %04x:%04x not found or no permission\n", VID, PID);
        libusb_exit(NULL);
        r = -3;
        goto failed;
    }
    libusb_set_auto_detach_kernel_driver(g_h, 1);
    int want[] = { IF_CTRL, IF_VENDOR, IF_AC, IF_REC, IF_PLAY };
    for (unsigned i = 0; i < sizeof want / sizeof *want; i++)
        if ((r = libusb_claim_interface(g_h, want[i]))) {
            fprintf(stderr, "claim if %d: %s\n", want[i], libusb_error_name(r));
            for (unsigned j = 0; j < i; j++) libusb_release_interface(g_h, want[j]);
            libusb_close(g_h); g_h = NULL;
            libusb_exit(NULL);
            r = -4;
            goto failed;
        }
    g_open = 1;
    g_lc_ms = lc_ms < 0 ? 0 : lc_ms;
    g_lc_quit = 0;
    ST(g_lc_pause, 0);
    static uint8_t nbuf[64];
    g_tn = libusb_alloc_transfer(0);
    lc.transfer = g_lc_ms ? libusb_alloc_transfer(0) : NULL;
    if (!g_tn || (g_lc_ms && !lc.transfer)) {
        fprintf(stderr, "rtline: cannot allocate USB control transfers\n");
        rt_close();
        return -6;
    }
    libusb_fill_interrupt_transfer(g_tn, g_h, EP_NOTIFY, nbuf, sizeof nbuf, cb_notify, NULL, 0);
    if ((r = libusb_submit_transfer(g_tn))) {
        die_usb("submit notify", r);
        rt_close();
        return -5;
    }
    g_inflight++; g_notify_running = 1;
    int r11 = daa_read(11), r13 = daa_read(13);
    fprintf(stderr, "daa: reg 11 = 0x%02x, reg 13 = 0x%02x\n", r11 & 0xff, r13 & 0xff);
    if (r11 < 0 || r13 < 0 || (reg26 >= 0 && daa_write(26, (uint8_t)reg26) < 0)) {
        rt_close();
        return -5;
    }
    return 0;

failed:
    if (g_amlog) { fclose(g_amlog); g_amlog = NULL; }
    return r;
}

static int offhook(void)
{
    if (set_hook(HOOK_OFF) < 0) {
        /* The modem refuses (stalls) a hook command for the state it is already in: a program that was killed
         * left it off-hook, or it missed a hang-up right after a pickup. It isn't gone: hang up, then again. */
        int v = daa_read(5);
        if (v < 0) return -5;
        fprintf(stderr, "daa: off-hook refused, reg 5 = 0x%02x: hanging up first\n", v & 255);
        set_hook(HOOK_ON);
        pump(0.5);
        if (set_hook(HOOK_OFF) < 0) return -5;
    }
    g_offhook = 1;
    pump(0.3);
    int v = daa_read(12);
    fprintf(stderr, "daa: after off-hook: reg 12 = 0x%02x, loop current %d\n", v & 255, v & 31);
    return v < 0 ? -5 : 0;
}

/* Ready needs only the DAA and its interrupt endpoint. Leave both audio
 * interfaces at alt 0 until the console closes the loop. The caller owns
 * all USB events until rt_start_audio hands them to the streaming thread. */
int rt_listen(const char *logpath, int reg26, int lc_ms, int npkt, int nxfer, int target)
{
    int r = prepare(logpath, reg26, lc_ms, npkt, nxfer, target);
    if (r) return r;
    r = offhook();
    if (r) rt_close();
    else fprintf(stderr, "rtline: waiting for loop current, audio idle\n");
    return r;
}

int rt_idle_lc(void)
{
    if (!g_open || g_usb_on || !g_offhook) return -1;
    pump(g_lc_ms / 1000.0);
    if (!g_inflight) return -1;
    int v = daa_read(12);
    if (v < 0) return -1;
    fprintf(stderr, "lc %d fdt %d\n", v & 31, (v >> 6) & 1);
    return v & 31;
}

int rt_start_audio(void)
{
    if (!g_open || g_usb_on) return -1;
    int r = libusb_set_interface_alt_setting(g_h, IF_REC, 1);
    if (!r) {
        g_rec_alt = 1;
        r = libusb_set_interface_alt_setting(g_h, IF_PLAY, 1);
    }
    if (r) {
        die_usb("alt setting", r);
        return -5;
    }
    g_play_alt = 1;
    if (set_rate(EP_REC, g_rate) < 0 || set_rate(EP_PLAY, g_rate) < 0) return -5;
    if (!g_offhook && offhook()) return -5;
    start_log();
    for (int play = 0; play <= 1; play++) {
        for (int i = 0; i < g_nxfer; i++) {
            struct libusb_transfer *t = libusb_alloc_transfer(g_npkt);
            if (!t) return -6;
            unsigned char *buf = malloc(g_npkt * MAXPKT);
            if (!buf) { libusb_free_transfer(t); return -6; }
            (play ? g_tp : g_tr)[i] = t;
            libusb_fill_iso_transfer(t, g_h, play ? EP_PLAY : EP_REC, buf, g_npkt * MAXPKT,
                                     g_npkt, timed_audio, NULL, 1000);
            if (play) fill_play(t);
            else libusb_set_iso_packet_lengths(t, MAXPKT);
            if ((r = libusb_submit_transfer(t))) {
                die_usb("submit audio", r);
                return -5;
            }
            g_inflight++;
        }
    }
    g_ev_thread = 1;
    r = pthread_create(&g_usb_th, NULL, usb_main, NULL);
    if (r) {
        fprintf(stderr, "rtline: cannot start USB thread (%s)\n", strerror(r));
        return -7;
    }
    g_usb_on = 1;
    fprintf(stderr, "rtline: streaming, %d x %d ms transfers, target %u samples\n", g_nxfer, g_npkt, g_pipe_target);
    return 0;
}

/* The Python / measurement API always streams immediately. */
int rt_open(const char *logpath, int reg26, int lc_ms, int npkt, int nxfer, int target)
{
    int r = prepare(logpath, reg26, lc_ms, npkt, nxfer, target);
    if (r) return r;
    r = rt_start_audio();
    if (r) rt_close();
    return r;
}

/* before rt_attach: captured samples (blocks up to timeout_ms for n); returns n, 0 on timeout, -1 if
 * the USB side stopped */
int rt_read(int16_t *buf, int n, int timeout_ms)
{
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    long ns = ts.tv_nsec + (long)timeout_ms * 1000000L; ts.tv_sec += ns / 1000000000L; ts.tv_nsec = ns % 1000000000L;
    pthread_mutex_lock(&g_mu);
    while (LD(g_rx_w) - g_rx_r < (unsigned)n && g_inflight > 0)
        if (pthread_cond_timedwait(&g_cv_rx, &g_mu, &ts) == ETIMEDOUT) break;
    pthread_mutex_unlock(&g_mu);
    unsigned r = g_rx_r;
    if (LD(g_rx_w) - r < (unsigned)n) return g_inflight > 0 ? 0 : -1;
    for (int i = 0; i < n; i++) buf[i] = g_rx[(r + i) & (RX_RING - 1)];
    ST(g_rx_r, r + n);
    return n;
}

/* before rt_attach: samples to play */
int rt_write(const int16_t *buf, int n)
{
    unsigned w = g_pr_w, r = PR_R(); int k = 0;
    for (; k < n && w - r < PIPE_RING; k++) g_pring[w++ & (PIPE_RING - 1)] = buf[k];
    PR_SET_W(w);
    return k;
}

/* ---- dreamdial-core: the session stays on softcall's DSP thread, which reads and writes 1 ms chunks
 * through rt_read / rt_write (pass mode). These three do what rt_attach does for its own DSP thread. */

/* captured samples not read yet */
int rt_rx_backlog(void) { return (int)(LD(g_rx_w) - g_rx_r); }

/* drop the oldest n captured samples (they would only be delay); returns how many */
int rt_rx_skip(int n)
{
    unsigned have = LD(g_rx_w) - g_rx_r;
    if (n < 0) n = 0;
    if ((unsigned)n > have) n = (int)have;
    ST(g_rx_r, g_rx_r + (unsigned)n);
    return n;
}

/* the session answers now: small trim slack for 1 ms writes, a new timeline that arms on the session's
 * own stream, and the guard against the modem's 9 x 9-zero-sample glitch (see g_clamp_armed) */
void rt_answer(void)
{
    g_pipe_slack = 8 * (unsigned)g_npkt + 8;
    g_pipe_armed = 0; g_pipe_clean = 0; g_pipe_debt = 0;
    g_clamp_armed = 1;
    fprintf(stderr, "rtline: answering in pass mode (ring %u, capture backlog %u)\n",
            g_pr_w - PR_R(), LD(g_rx_w) - g_rx_r);
}

/* hand the session to the DSP thread from the next captured sample on */
int rt_attach(void *sess, double gain)
{
    if (g_dsp_on || !g_open) return -1;
    g_sess = sess; g_gain = gain;
    g_rec_w = g_rec_r = 0; g_n = g_snap_n = 0;
    g_snap_seq = 0;
    /* The playback latency is what is queued now plus the captured samples Python has not read yet
     * (up to a 10 ms block): the DSP thread runs those at once and its output for them lands on top.
     * (First live run: ring 16 + backlog 79 -> locked at 95 samples instead of 32.) Drop that much of
     * the session's first output (silence before ANSam) so the latency starts at the target, and from
     * now on trim any excess before arming with only a few samples of slack. */
    unsigned level = g_pr_w - PR_R(), backlog = LD(g_rx_w) - g_rx_r;
    g_trim_out = level + backlog > g_pipe_target ? (long)(level + backlog - g_pipe_target) : 0;
    g_pipe_slack = 8 * (unsigned)g_npkt + 8;
    g_pipe_armed = 0; g_pipe_clean = 0; g_pipe_debt = 0;   /* re-arm on the session's own stream */
    g_level_min = ~0u; g_level_max = 0;
    g_dsp_max_ms = g_dsp_sum_ms = 0; g_dsp_chunks = g_dsp_over1 = g_dsp_over4 = 0;
    g_dsp_quit = 0;
    take_snapshot();
    if (pthread_create(&g_dsp_th, NULL, dsp_main, NULL)) return -2;
    g_dsp_on = 1;
    fprintf(stderr, "rtline: session attached (gain %.2f, ring %u + capture backlog %u, trimming %ld)\n", gain, level, backlog, g_trim_out);
    g_clamp_armed = 1;
    return 0;
}

/* stop the DSP thread; the session is the caller's again */
void rt_detach(void)
{
    if (!g_dsp_on) return;
    g_dsp_quit = 1;
    pthread_mutex_lock(&g_mu); pthread_cond_broadcast(&g_cv_rx); pthread_mutex_unlock(&g_mu);
    pthread_join(g_dsp_th, NULL);
    g_dsp_on = 0;
    ST(g_pty, -1);
    g_clamp_armed = 0;
    fprintf(stderr, "rtline: session detached after %ld samples\n", g_n);
}

/* attached: n samples of the recording (rx captured, tx played); blocks up to timeout_ms;
 * returns n, 0 on timeout, -1 when the DSP thread / USB side stopped */
int rt_rec(int16_t *rx, int16_t *tx, int n, int timeout_ms)
{
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    long ns = ts.tv_nsec + (long)timeout_ms * 1000000L; ts.tv_sec += ns / 1000000000L; ts.tv_nsec = ns % 1000000000L;
    pthread_mutex_lock(&g_mu);
    while (LD(g_rec_w) - g_rec_r < (unsigned)n && g_dsp_on && g_inflight > 0)
        if (pthread_cond_timedwait(&g_cv_rec, &g_mu, &ts) == ETIMEDOUT) break;
    pthread_mutex_unlock(&g_mu);
    unsigned r = g_rec_r;
    if (LD(g_rec_w) - r < (unsigned)n) return (g_dsp_on && g_inflight > 0) ? 0 : -1;
    for (int i = 0; i < n; i++) { rx[i] = g_rec_rx[(r + i) & (REC_RING - 1)]; tx[i] = g_rec_tx[(r + i) & (REC_RING - 1)]; }
    ST(g_rec_r, r + n);
    return n;
}

static int by_get(uint8_t *ring, unsigned w_, unsigned *r, uint8_t *buf, int max)
{
    unsigned w = w_, rr = *r; int k = 0;
    while (rr != w && k < max) buf[k++] = ring[rr++ & (BY_RING - 1)];
    ST(*r, rr);
    return k;
}
int rt_up(uint8_t *buf, int max) { return by_get(g_up, LD(g_up_w), &g_up_r, buf, max); }
int rt_down(uint8_t *buf, int max) { return by_get(g_dn, LD(g_dn_w), &g_dn_r, buf, max); }

/* the DSP thread exchanges data with this (non-blocking) pty from now on; fd < 0 = stop */
void rt_set_pty(int fd, int max_queue)
{
    g_max_queue = max_queue;
    if (fd >= 0) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    ST(g_pty, fd);
}

/* V.34 part of the latest snapshot (48 longs, sv_v34p_info; valid in stage 5); returns 0, -1 if none yet */
int rt_snap_v34(long *out)
{
    static snap_t s;
    for (int tries = 0; tries < 1000; tries++) {
        unsigned a = LD(g_snap_seq);
        if (a & 1) { sched_yield(); continue; }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        memcpy(&s, &g_snap, sizeof s);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (LD(g_snap_seq) == a) {
            if (a == 0) return -1;
            memcpy(out, s.v34, sizeof s.v34);
            return 0;
        }
    }
    return -1;
}

/* latest status snapshot (any pointer may be NULL); returns cp_ok, or -1 if none yet */
int rt_snap(long *info, long *p3, double *p3d, long *p4, int *cp, uint8_t *masks, double *up, long *v42, long *txq, long *n)
{
    static snap_t s;
    for (int tries = 0; tries < 1000; tries++) {
        unsigned a = LD(g_snap_seq);
        if (a & 1) { sched_yield(); continue; }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        memcpy(&s, &g_snap, sizeof s);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (LD(g_snap_seq) == a) {
            if (a == 0) return -1;
            if (info) memcpy(info, s.info, sizeof s.info);
            if (p3) memcpy(p3, s.p3, sizeof s.p3);
            if (p3d) memcpy(p3d, s.p3d, sizeof s.p3d);
            if (p4) memcpy(p4, s.p4, sizeof s.p4);
            if (cp) memcpy(cp, s.cp, sizeof s.cp);
            if (masks) memcpy(masks, s.masks, sizeof s.masks);
            if (up) memcpy(up, s.up, sizeof s.up);
            if (v42) memcpy(v42, s.v42, sizeof s.v42);
            if (txq) memcpy(txq, s.txq, sizeof s.txq);
            if (n) *n = s.n;
            return s.cp_ok;
        }
    }
    return -1;
}

void rt_slip(long n) { __atomic_add_fetch(&g_slip, n, __ATOMIC_ACQ_REL); }
/* test: replace the next n capture packets by 9 zero samples each (the modem's glitch) */
void rt_fake_glitch(int n) { __atomic_store_n(&g_fake_glitch, n, __ATOMIC_RELEASE); }
/* 1 (default) = all-zero capture packets longer than nominal count as nominal (keeps the timeline) */
void rt_clamp_zero(int on) { g_clamp_zero = on; }
void rt_glitch_comp(long play, long cap) { g_comp_play = play; g_comp_cap = cap; g_glitch_hook = glitch_hook; }

/* 1 = stop the loop current reads (one under way is finished), 0 = go on */
void rt_lc_pause(int on) { ST(g_lc_pause, on); }
void rt_lc(int *current, long *seq) { *seq = LD(g_lc_seq); *current = LD(g_lc_val); }

/* [underrun samples, late samples dropped, trimmed, held, armed, ring level now, level min / max
 *  while armed, DSP chunks, DSP worst ms x1000, DSP mean us, chunks > 1 ms, chunks > 4 ms,
 *  rx overflow, pty bytes dropped, USB alive, zero runs, last zero run at (capture sample) / length,
 *  empty capture packets, odd-size packets, bad packets, failed transfers (both ways + play packets),
 *  capture packets, extra zero samples ignored (glitch fix), glitches absorbed] (26 values) */
void rt_stats(long *o)
{
    o[0] = (long)g_pipe_underruns; o[1] = (long)g_pipe_dropped; o[2] = (long)g_pipe_trimmed; o[3] = (long)g_pipe_held;
    o[4] = g_pipe_armed; o[5] = (long)(g_pr_w - PR_R());
    o[6] = g_level_min == ~0u ? -1 : (long)g_level_min; o[7] = (long)g_level_max;
    o[8] = (long)g_dsp_chunks; o[9] = (long)(g_dsp_max_ms * 1000); o[10] = g_dsp_chunks ? (long)(g_dsp_sum_ms * 1000 / g_dsp_chunks) : 0;
    o[11] = (long)g_dsp_over1; o[12] = (long)g_dsp_over4; o[13] = (long)g_rx_over; o[14] = (long)g_pty_drop;
    o[15] = g_inflight > 0 && !g_stop;
    o[16] = (long)g_zero_runs; o[17] = (long)g_zero_last_at; o[18] = (long)g_zero_last_len;
    o[19] = (long)g_rec_empty; o[20] = (long)g_rec_odd; o[21] = (long)g_rec_bad;
    o[22] = (long)(g_rec_xfer_err + g_play_xfer_err + g_play_pkt_err); o[23] = (long)g_rec_pkts;
    o[24] = (long)g_clamped; o[25] = (long)g_clamp_events;
}

/* stop everything, go on-hook, release the modem */
void rt_close(void)
{
    if (!g_open) return;
    rt_detach();
    g_clamp_armed = 0;
    /* Finish the outstanding register read before cancelling notifications. */
    ST(g_lc_quit, 1);
    if (g_usb_on && lc.transfer)
        for (double t = now_s(); LD(g_lc_quit) == 1 && now_s() - t < 0.55;) usleep(1000);
    g_stop = 1;                                   /* callbacks stop resubmitting */
    for (int i = 0; i < g_nxfer; i++) {
        if (g_tr[i]) libusb_cancel_transfer(g_tr[i]);
        if (g_tp[i]) libusb_cancel_transfer(g_tp[i]);
    }
    if (g_notify_running) libusb_cancel_transfer(g_tn);
    if (g_usb_on) {
        for (double t1 = now_s(); g_inflight > 0 && now_s() - t1 < 2.0;) usleep(10000);
        pthread_join(g_usb_th, NULL); g_usb_on = 0;
    } else {
        /* Still listening, or startup failed before the thread took over. */
        for (double t1 = now_s(); g_inflight > 0 && now_s() - t1 < 2.0;) {
            struct timeval tv = { 0, 10000 };
            libusb_handle_events_timeout_completed(NULL, &tv, NULL);
        }
    }
    stop_log();
    if (lc.transfer) { libusb_free_transfer(lc.transfer); lc.transfer = NULL; }
    g_ev_thread = 0; g_notify_running = 0;
    if (g_inflight == 0) {
        for (int i = 0; i < g_nxfer; i++) {
            if (g_tr[i]) { free(g_tr[i]->buffer); libusb_free_transfer(g_tr[i]); g_tr[i] = NULL; }
            if (g_tp[i]) { free(g_tp[i]->buffer); libusb_free_transfer(g_tp[i]); g_tp[i] = NULL; }
        }
        if (g_tn) { libusb_free_transfer(g_tn); g_tn = NULL; }
    }
    if (g_offhook) set_hook(HOOK_ON);
    if (g_rec_alt) libusb_set_interface_alt_setting(g_h, IF_REC, 0);
    if (g_play_alt) libusb_set_interface_alt_setting(g_h, IF_PLAY, 0);
    g_offhook = g_rec_alt = g_play_alt = 0;
    fprintf(stderr, "pipe: %llu playback underrun samples, %llu late samples dropped\n",
            (unsigned long long)g_pipe_underruns, (unsigned long long)g_pipe_dropped);
    int want[] = { IF_CTRL, IF_VENDOR, IF_AC, IF_REC, IF_PLAY };
    for (int i = 4; i >= 0; i--) libusb_release_interface(g_h, want[i]);
    libusb_close(g_h); g_h = NULL;
    libusb_exit(NULL);
    for (unsigned i = 0; i < g_hits_n; ++i) {
        const apple_hit *h = &g_hits[i];
        fprintf(stderr, "USB timing at capture block %lu (%.3f s), prior 100 ms: "
                "max RX gap %.2f ms (%.2f ms before), TX gap %.2f ms (%.2f ms before), "
                "longest callbacks RX %.2f TX %.2f ms, LC read %.2f ms log %.2f ms, in poll %d\n",
                h->sample, h->sample / 8000.0, h->gap[AT_RX], h->age[AT_RX], h->gap[AT_TX], h->age[AT_TX],
                h->duration[AT_RX], h->duration[AT_TX], h->duration[AT_POLL], h->duration[AT_LOG], h->polling);
    }
    if (g_amlog) { fclose(g_amlog); g_amlog = NULL; }
    g_open = 0;
}
