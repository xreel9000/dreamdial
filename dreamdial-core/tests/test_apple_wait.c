/* SPDX-License-Identifier: MPL-2.0 */
/* Run the real Ready -> dial tone -> digits loop on a simulated line. */
#include <assert.h>
#define DPC_APPLE
#include "../src/modem/apple.c"

enum scenario { DIAL, LOST, STOP, START_FAIL, SILENT, NO_REPLY, BUSY };
static enum scenario test;
static int listening, streaming, opens, starts, polls, blocks, stale, ready, tone;
static long sequence;
static uint64_t ms;
static const short *line;     /* the call test: what the modem delivers */
static long line_n, line_at;

uint64_t plat_now_ms(void) { return ms; }
int plat_stop_requested(void) { return test == STOP && polls >= 20; }
void dpc_log(int level, const char *fmt, ...) {}
void softcall_spk_mix(softcall_spk_level *l, const double *rx, const double *tx, int16_t *out, int last)
{
    assert(0);
}

static void state(void *ctx, const char *key, const char *value)
{
    assert(!strcmp(key, "state"));
    if (!strcmp(value, "hangup_wait")) stale++;
    if (!strcmp(value, "listening")) ready++;
}

int rt_listen(const char *path, int reg, int interval, int packets, int transfers, int target)
{
    assert(!listening && !streaming);
    assert(interval == 200 && packets == 1 && transfers == 3 && target == 32);
    if (test == NO_REPLY) return -5;
    if (test == BUSY) return -4;
    listening = 1;
    opens++;
    polls = blocks = 0;
    return 0;
}

int rt_idle_lc(void)
{
    assert(listening && !streaming);
    ms += 200;
    polls++;
    assert(polls <= 9005);
    if (test == LOST) return -1;
    if (test != DIAL) return polls > 20 ? 4 : 0;
    if (polls <= 15) return opens == 1 ? 4 : 0;  /* previous call still off-hook */
    if (polls <= 9000) return 0;                 /* half an hour */
    if (polls == 9002) return -1;               /* missed check breaks the pair */
    return 4;
}

int rt_start_audio(void)
{
    assert(listening && !streaming && polls == (test == DIAL ? 9004 : 22));
    starts++;
    if (test == START_FAIL) return -5;
    streaming = 1;
    listening = 0;
    return 0;
}

int rt_read(short *buf, int n, int timeout)
{
    if (line) {
        for (int i = 0; i < n; ++i) buf[i] = line_at < line_n ? line[line_at++] : 0;
        return n;
    }
    assert(streaming && n == BLOCK && blocks < 350);
    ms += 10;
    blocks++;
    if (test == SILENT) return 0;
    if (blocks % 20 == 0) sequence++;
    for (int i = 0; i < n; ++i) {
        double t = (blocks * n + i) / (double)FS;
        buf[i] = starts == 2 && blocks >= 30 && blocks < 40
            ? (short)(5000 * (sin(2 * PI * 770 * t) + sin(2 * PI * 1336 * t))) : 0;
    }
    return n;
}

void rt_lc(int *lc, long *seq)
{
    *seq = sequence;
    *lc = starts == 1 ? 0 : 4;                  /* abandon first dial attempt */
}

int rt_write(const short *buf, int n)
{
    assert(streaming);
    if (starts == 2 && blocks < 30 && buf[1]) tone++;
    return n;
}

void rt_close(void) { listening = streaming = 0; }
int rt_rx_backlog(void) { return 0; }
int rt_rx_skip(int n) { return 0; }
void rt_answer(void) {}
void rt_lc_pause(int on) {}
void rt_stats(long *out) { assert(line); memset(out, 0, ST_N * sizeof *out); }

static void run(enum scenario which, int expected)
{
    apple_cfg cfg = {.dial_tone = 1, .f1 = 350, .f2 = 440, .tone_dbm0 = -13, .status = state};
    char err[200], number[40];
    test = which;
    opens = starts = stale = ready = tone = 0;
    if (test == NO_REPLY || test == BUSY) {
        assert(apple_open(&cfg, err, sizeof err) == expected);
        assert(err[0] && !ready && !listening && !streaming);
        return;
    }
    assert(!apple_open(&cfg, err, sizeof err));
    assert(apple_wait_call(number, sizeof number) == expected);
    if (which == DIAL) {
        assert(opens == 2 && starts == 2 && stale == 1 && ready == 2);
        assert(tone && !strcmp(number, "5"));
    } else if (which == LOST || which == STOP) {
        assert(!starts && polls == (which == LOST ? 2 : 20));
    } else {
        assert(starts == 1 && blocks == (which == SILENT ? 5 : 0));
    }
    apple_close();
    assert(!listening && !streaming);
}

/* samples read before the line reports the hang-up, -1 = it never does */
static long call_end(const short *x, long n)
{
    softline l;
    double rx[8];
    line = x;
    line_n = n;
    line_at = 0;
    softline_apple(&l);
    l.calm(l.ctx, 1);                           /* loop current checks paused */
    while (line_at < n)
        if (l.read(l.ctx, rx, 8, 40) < 0) {
            assert(!strcmp(l.ended(l.ctx), "Dreamcast hung up (no loop current)"));
            return line_at;
        }
    assert(!l.ended(l.ctx));
    return -1;
}

/* hang-up heard in the audio: one full-scale value without end */
static void hang_up(void)
{
    static short x[4 * FS];
    long i, n = 4 * FS;
    for (i = 0; i < n; ++i) x[i] = (short)(8000 * sin(i * 1.4));
    assert(call_end(x, n) == -1);
    for (i = FS; i < FS + 1380; ++i) x[i] = -31703;     /* 0.17 s break, seen in a real call */
    assert(call_end(x, n) == -1);
    for (i = 2 * FS; i < n; ++i) x[i] = -31703;
    i = call_end(x, n);
    assert(i >= 3 * FS && i <= 3 * FS + 8);
    memset(x, 0, sizeof x);                             /* silence is not a hang-up */
    assert(call_end(x, n) == -1);
    for (i = 0; i < n; ++i) x[i] = i & 1 ? 32767 : -32768;      /* loud is not either */
    assert(call_end(x, n) == -1);
    line = NULL;
}

int main(int argc, char **argv)
{
    if (argc > 1) {                             /* received audio, raw s16 at 8 kHz */
        FILE *f = fopen(argv[1], "rb");
        static short x[FS * 60 * 200];
        long n, e;
        assert(f);
        n = (long)fread(x, sizeof *x, sizeof x / sizeof *x, f);
        fclose(f);
        e = call_end(x, n);
        printf("%.2f s of audio, hang-up at %.2f s\n", n / (double)FS, e < 0 ? -1.0 : e / (double)FS);
        return 0;
    }
    hang_up();
    run(NO_REPLY, -3);
    run(BUSY, -1);
    run(DIAL, 0);
    run(LOST, -3);
    run(STOP, -1);
    run(START_FAIL, -3);
    run(SILENT, -2);
    puts("test_apple_wait: OK");
    return 0;
}
