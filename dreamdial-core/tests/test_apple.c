/* SPDX-License-Identifier: MPL-2.0 */
/* test_apple.c - the Apple modem line's DTMF detector (apple.c, a port of
 * src/hw/line.py Dtmf): line.py's dtmf_selftest (8 digits in noise, dial
 * tone echo before them must not count), plus quiet, loud and too-short
 * digits and a held key counted once. The USB side needs the real modem. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../src/modem/apple.h"
#include "../src/modem/apple_timing.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define FS 8000
#define BLOCK 80
#define PI 3.14159265358979323846
#define MAXS (FS * 6)

static const double ROWS[4] = { 697.0, 770.0, 852.0, 941.0 }, COLS[4] = { 1209.0, 1336.0, 1477.0, 1633.0 };
static const char *const KEYS[4] = { "123A", "456B", "789C", "*0#D" };

static unsigned long rng = 1;
static double gauss(void)           /* Box-Muller on a small LCG: same noise every run */
{
    double u1, u2;
    rng = rng * 1103515245UL + 12345UL;
    u1 = ((rng >> 8) & 0xFFFFFF) / 16777216.0 + 1e-9;
    rng = rng * 1103515245UL + 12345UL;
    u2 = ((rng >> 8) & 0xFFFFFF) / 16777216.0;
    return sqrt(-2 * log(u1)) * cos(2 * PI * u2);
}

/* digits of on_ms tone + off_ms gap after 0.5 s of silence (or dial tone), plus noise */
static int make(double *x, const char *seq, double row_amp, double col_amp, int on_ms, int off_ms, int dial_tone,
                double noise)
{
    int n = 0, i;
    const char *k;
    for (i = 0; i < FS / 2; i++, n++) {
        double amp = 32767 * 0.6134 * pow(10.0, -13.0 / 20), t = (double)n / FS;
        x[n] = dial_tone ? amp * (sin(2 * PI * 350 * t) + sin(2 * PI * 440 * t)) : 0.0;
    }
    for (k = seq; *k; k++) {
        int r, c = 0;
        for (r = 0; r < 4 && !strchr(KEYS[r], *k); r++)
            ;
        c = (int)(strchr(KEYS[r], *k) - KEYS[r]);
        for (i = 0; i < on_ms * FS / 1000; i++, n++) {
            double t = (double)i / FS;
            x[n] = row_amp * sin(2 * PI * ROWS[r] * t) + col_amp * sin(2 * PI * COLS[c] * t);
        }
        for (i = 0; i < off_ms * FS / 1000; i++, n++)
            x[n] = 0.0;
    }
    for (i = 0; i < FS / 2; i++, n++)
        x[n] = 0.0;
    for (i = 0; i < n; i++)
        x[i] += noise * gauss();
    return n;
}

static void detect(const double *x, int n, char *got, size_t cap)
{
    apple_dtmf d;
    size_t len = 0;
    int i;
    apple_dtmf_init(&d);
    got[0] = 0;
    for (i = 0; i + BLOCK <= n; i += BLOCK) {
        char k = apple_dtmf_feed(&d, x + i);
        if (k && len + 1 < cap) {
            got[len++] = k;
            got[len] = 0;
        }
    }
}

static void test_timing(void)
{
    apple_timing t = {0};
    apple_hit h;
    int i;
    h = apple_timing_hit(&t, 200.0, 0, 0);
    CHECK(h.gap[AT_RX] == 0 && h.gap[AT_TX] == 0);
    /* Wrap the history, then leave an old long delay outside the 100 ms window. */
    for (i = 0; i < 600; ++i) {
        double now = 200.0 + i * 0.001 + (i >= 450 ? 0.030 : 0);
        apple_timing_add(&t, AT_RX, now - 0.0001, now);
        apple_timing_add(&t, AT_TX, now, now + 0.0002);
    }
    apple_timing_add(&t, AT_POLL, 200.630, 200.632);
    apple_timing_add(&t, AT_LOG, 200.632, 200.637);
    apple_timing_add(&t, AT_TX, 200.637, 200.6372);
    h = apple_timing_hit(&t, 200.638, 12345, 1);
    CHECK(h.sample == 12345 && h.polling);
    CHECK(fabs(h.gap[AT_RX] - 9) < 1e-6 && h.age[AT_RX] == 0);
    CHECK(fabs(h.gap[AT_TX] - 8) < 1e-6 && fabs(h.age[AT_TX] - 0.8) < 1e-6);
    CHECK(fabs(h.duration[AT_RX] - 0.1) < 1e-6 && fabs(h.duration[AT_TX] - 0.2) < 1e-6);
    CHECK(fabs(h.duration[AT_POLL] - 2) < 1e-6 && fabs(h.duration[AT_LOG] - 5) < 1e-6);
}

int main(void)
{
    static double x[MAXS];
    char got[64];
    int n;

    test_timing();
    /* line.py dtmf_selftest: 80 ms digits, 70 ms gaps, noise 300, dial tone echo first */
    n = make(x, "5551234#", 6000, 4500, 80, 70, 1, 300);
    detect(x, n, got, sizeof got);
    printf("  selftest: sent \"5551234#\", detected \"%s\"\n", got);
    CHECK(!strcmp(got, "5551234#"));

    /* every key, the Dreamcast's usual timing */
    n = make(x, "123A456B789C*0#D", 5000, 5000, 100, 100, 0, 200);
    detect(x, n, got, sizeof got);
    printf("  all 16 keys: \"%s\"\n", got);
    CHECK(!strcmp(got, "123A456B789C*0#D"));

    /* quiet (~ -30 dBFS) but clean */
    n = make(x, "911", 700, 700, 100, 100, 0, 20);
    detect(x, n, got, sizeof got);
    CHECK(!strcmp(got, "911"));

    /* under min_rms: nothing */
    n = make(x, "911", 60, 60, 100, 100, 0, 5);
    detect(x, n, got, sizeof got);
    CHECK(got[0] == 0);

    /* 20 ms blips are too short (3 hits ~ 45 ms needed) */
    n = make(x, "1234", 6000, 6000, 20, 100, 0, 100);
    detect(x, n, got, sizeof got);
    CHECK(got[0] == 0);

    /* a key held for 1 s counts once */
    n = make(x, "7", 6000, 6000, 1000, 100, 0, 100);
    detect(x, n, got, sizeof got);
    CHECK(!strcmp(got, "7"));

    /* twist over 9 dB (row 12 dB under column): not a digit */
    n = make(x, "5", 1500, 6000, 200, 100, 0, 50);
    detect(x, n, got, sizeof got);
    CHECK(got[0] == 0);

    /* dial tone alone: nothing */
    n = make(x, "", 0, 0, 0, 0, 1, 300);
    detect(x, n, got, sizeof got);
    CHECK(got[0] == 0);

    printf("test_apple: %d checks, %d failed (Apple USB Modem support %s)\n", checks, failures,
           apple_supported() ? "built in" : "not built in");
    return failures != 0;
}
