/* SPDX-License-Identifier: MPL-2.0 */
/* test_ec.c - the echo canceller's tracking (src/modem/ec.h) on a made-up line:
 * our PCM comes back 197 samples later through a short echo path, under a
 * peer signal 16 dB stronger. Trained once while the peer is silent, then: the
 * path drifts, stays put, jumps, and the peer gets loud for a while. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "modem/ec.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define FS 8000
#define PEAK 0.02

static unsigned rng;
static double uni(void)             /* +-1 */
{
    rng = rng * 1664525u + 1013904223u;
    return (rng >> 8) / 8388608.0 - 1.0;
}

typedef struct {
    echo_c e;
    double tx[256];
    long n;
    double peer, change;            /* the peer's level; how much of the main echo has moved to its neighbour */
    int zeros, shift;               /* samples of dropout to come; the echo is this much later */
    double left;                    /* echo that is still there, mean square over the last run() */
} line;

/* the line has no high-pass of its own: what ec_process's one leaves is compared with the same peer signal
 * through a second canceller that never trains */
static echo_c ref;

static void run(line *l, double secs, int train, double change_per_s)
{
    long i, n = (long)(secs * FS);
    double acc = 0.0;
    for (i = 0; i < n; i++) {
        double t = uni() * 9000.0, p = l->peer * uni(), echo;
#define TX(k) l->tx[(l->n - (k)) & 255]
#define ECHO(k) TX((k) + l->shift)
        l->change += change_per_s / FS;
        echo = PEAK * ((1.0 - l->change) * ECHO(197) + l->change * ECHO(196) - 0.3 * ECHO(199) + 0.2 * ECHO(203));
        {
            double out = ec_process(&l->e, l->zeros > 0 ? 0.0 : echo + p, train), clean = ec_process(&ref, p, 0);
            if (l->zeros > 0) l->zeros--;
            acc += (out - clean) * (out - clean);
        }
        l->n++;
        TX(1) = t;                  /* heard from the next sample on */
        ec_tx(&l->e, t);
    }
    l->left = acc / (double)n;
}

static void start(line *l, int on)
{
    memset(l, 0, sizeof *l);
    rng = 1;
    ec_init(&l->e);
    ec_init(&ref);
    run(l, 3, 1, 0);
    l->peer = 1100.0;               /* ~16 dB over the echo */
    l->e.trk.on = on;
}

int main(void)
{
    static line a, b;
    double off, first;
    /* drift: 10 % in 400 s, then 200 s at rest */
    start(&a, 0);
    run(&a, 10, 0, 0);
    first = a.left;
    run(&a, 400, 0, 0.1 / 400);
    run(&a, 200, 0, 0);
    off = a.left;
    CHECK(a.e.trk.first == -1 && a.e.trk.blocks == 0);
    start(&b, 1);
    run(&b, 400, 0, 0.1 / 400);
    run(&b, 200, 0, 0);
    printf("  drift: echo left %.2f fresh, %.2f untracked, %.2f tracked\n", sqrt(first), sqrt(off), sqrt(b.left));
    CHECK(off > 4.0 * first);
    CHECK(b.left < off / 10.0);
    /* a loud peer for 3 s: thrown away, the correction stays good */
    b.peer *= 4.0;
    run(&b, 3, 0, 0);
    b.peer /= 4.0;
    CHECK(b.e.trk.dropped >= 29);
    run(&b, 60, 0, 0);
    printf("  after a noise burst: %.2f (%ld blocks thrown away)\n", sqrt(b.left), b.e.trk.dropped);
    CHECK(b.left < off / 10.0);
    /* the change jumps back: worse than no correction for a moment, then right again */
    b.change = 0.0;
    run(&b, 300, 0, 0);
    run(&b, 30, 0, 0);
    printf("  back to the start at once: %.2f after 5 min, %ld resets\n", sqrt(b.left), b.e.trk.resets);
    CHECK(b.left < off / 10.0);
    /* switched off for a renegotiation: the correction stays in use */
    b.change = 0.0;
    b.e.trk.on = 0;
    run(&b, 5, 0, 0);
    CHECK(b.left < off / 10.0);
    /* the first minute: nothing can have drifted, so nothing to add */
    start(&a, 0);
    run(&a, 60, 0, 0);
    start(&b, 1);
    run(&b, 60, 0, 0);
    printf("  first minute: %.2f untracked, %.2f tracked\n", sqrt(a.left), sqrt(b.left));
    CHECK(sqrt(b.left) < sqrt(a.left) + 1.0);
    /* nothing changes: tracking must not add much of its own noise */
    start(&b, 1);
    run(&b, 300, 0, 0);
    printf("  steady line: %.2f tracked\n", sqrt(b.left));
    CHECK(b.left < off / 10.0);
    /* a dropout, then the line comes back early / late: found again; no shift or no zeros: left alone */
    {
        static const int by[] = { 1, -1, 9, -9, 40, 0 };
        size_t k;
        for (k = 0; k < sizeof by / sizeof by[0]; k++) {
            double before;
            int d0;
            start(&a, 0);
            a.e.relock_on = 1;
            run(&a, 5, 0, 0);
            before = a.left;
            d0 = a.e.d0;
            a.zeros = 72;
            a.shift = by[k];
            run(&a, 2, 0, 0);
            run(&a, 5, 0, 0);
            printf("  dropout, shift %+d: moved %+d, echo left %.2f (%.2f before)\n", by[k], a.e.d0 - d0,
                   sqrt(a.left), sqrt(before));
            CHECK(a.e.d0 - d0 == by[k]);
            CHECK(a.e.rl_tries == 1 && a.e.relocks == (by[k] != 0));
            CHECK(a.left < 2.0 * before + 1.0);
        }
        start(&a, 0);
        run(&a, 5, 0, 0);
        a.zeros = 72;
        a.shift = 9;
        run(&a, 7, 0, 0);
        run(&a, 5, 0, 0);
        printf("  the same with the re-lock off: %.2f\n", sqrt(a.left));
        CHECK(a.e.rl_tries == 0 && a.left > 100.0);
    }
    printf("test_ec: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
