/* SPDX-License-Identifier: MPL-2.0 */
/* test_slip.c - V.34 data mode across a dropout of our line device (src/modem/slip.h), at every symbol rate.
 * Two of our own ends talk over a line with an echo; in data mode the server's sound device stalls: it
 * hands over 72 zeros, `lost` samples of the line are never recorded, and `extra` zeros are played.
 * The server must find its place again without a retrain, and data must flow both ways afterwards.
 * The client hears silence until the repair, so its receiver holds still: it then only decodes if our signal
 * is back at the very symbol, carrier phase and superframe position it would have had without the dropout.
 * (Whether a real modem's receiver lasts those 2-3 s of misplaced signal can only be seen on a real call.) */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/modem/softv90.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

#define FS 8000
#define DELAY 100
#define PLAY 240                 /* samples waiting in the playback buffer */

static uint32_t rng;
static double noise(void)
{
    rng = rng * 1664525u + 1013904223u;
    return (double)(rng >> 8) / (double)(1u << 23) - 1.0;
}

typedef struct { double v[1024]; unsigned h, t; } fifo;
static void put(fifo *f, double x) { f->v[f->h++ & 1023] = x; }
static double get(fifo *f) { return f->t == f->h ? 0.0 : f->v[f->t++ & 1023]; }

/* only: the one symbol rate offered, 0-5; repair: the server repairs dropouts */
static void run_call(int only, int lost, int extra, int repair, int want)
{
    static const char *baud[6] = { "2400", "2743", "2800", "3000", "3200", "3429" };
    int ms[SV_V8_N], mc[SV_V8_N], i0[SV_INFO0_N], d0[SV_D0_N];
    fifo cap, play;
    double down[DELAY] = {0}, up[DELAY] = {0}, echo[8] = {0}, rx[80], tx[80], b_in[80], b_out[80] = {0};
    long ia[SV_I_N] = {0}, ib[SV_I_N] = {0}, sl[4] = {0}, n, at = -1, rt0 = 0, heard = 0;
    long a_got = 0, b_got = 0, a_mark = 0, b_mark = 0, a_bad = 0, b_bad = 0;
    int k, stall = 0, zeros = 0, more = 0;
    uint8_t a_next = 0, b_next = 0, a_exp = 0, b_exp = 0, buf[256];
    void *a, *b;

    rng = 777;
    memset(&cap, 0, sizeof cap);
    memset(&play, 0, sizeof play);
    for (k = 0; k < PLAY; k++) put(&play, 0.0);
    sv_menu_v34_server(ms);
    sv_menu_v90_client(mc);
    sv_default_info0(i0);
    i0[0] = only == 1; i0[1] = only == 2; i0[2] = i0[7] = only == 5;       /* 2400 is always allowed */
    i0[3] = i0[4] = only == 3; i0[5] = i0[6] = only == 4;
    sv_default_d0(d0, 12);
    a = sv_sess_new(1, ms, i0, d0, 4000.0, 4000);
    b = sv_sess_new(0, mc, i0, NULL, 4000.0, 4000);
    CHECK(a && b);
    if (!a || !b) return;
    sv_sess_set_ec_track(a, repair);
    sv_sess_set_v42(a, 1);
    sv_sess_set_v42(b, 1);
    for (n = 0; n < 32L * FS; n++) {
        double line = 0.0, r;
        int i = (int)(n % 80);
        if (more > 0) more--;                       /* the device plays nothing new */
        else line = get(&play);
        memmove(echo + 1, echo, 7 * sizeof *echo);
        echo[0] = line;
        if (repair && at >= 0 && !sl[1]) sv_sess_slip_info(a, sl);
        if (repair && at >= 0 && !sl[1]) heard = n + DELAY + PLAY + 80;
        b_in[i] = n >= at + DELAY && n < heard ? 0.0 : down[n % DELAY] * 0.708 + noise() * 3.0;
        down[n % DELAY] = line;
        r = up[n % DELAY] * 0.708 + 0.08 * echo[2] - 0.05 * echo[4] + 0.02 * echo[7] + noise() * 3.0;
        up[n % DELAY] = b_out[i];
        if (stall > 0) {                            /* 72 zeros recorded, the rest lost */
            stall--;
            if (zeros > 0) { zeros--; put(&cap, 0.0); }
        } else put(&cap, r);
        if (i == 79) {
            int w;
            sv_sess_run(b, b_in, b_out, 80);
            for (k = 0; k < 40; k++) buf[k] = (uint8_t)(b_next + k);
            w = sv_sess_write(b, buf, 40);
            b_next = (uint8_t)(b_next + (w > 0 ? w : 0));
            while ((w = sv_sess_read(b, buf, sizeof buf)) > 0)
                for (k = 0; k < w; k++, b_got++) b_bad += buf[k] != b_exp++;
        }
        while (cap.h - cap.t >= 80) {
            int w;
            for (k = 0; k < 80; k++) rx[k] = get(&cap);
            sv_sess_run(a, rx, tx, 80);
            for (k = 0; k < 80; k++) put(&play, tx[k]);
            for (k = 0; k < 40; k++) buf[k] = (uint8_t)(a_next + k);
            w = sv_sess_write(a, buf, 40);
            a_next = (uint8_t)(a_next + (w > 0 ? w : 0));
            while ((w = sv_sess_read(a, buf, sizeof buf)) > 0)
                for (k = 0; k < w; k++, a_got++) a_bad += buf[k] != a_exp++;
        }
        if (at < 0 && a_got > 2000 && b_got > 2000) {
            at = n;
            sv_sess_info(a, ia);
            rt0 = ia[SV_I_RETRAINS];
            zeros = 72; stall = 72 + lost; more = extra;
        }
        if (at >= 0 && n == at + 6L * FS) { a_mark = a_got; b_mark = b_got; }
        if (at >= 0 && n == at + 9L * FS) break;
    }
    sv_sess_info(a, ia);
    sv_sess_info(b, ib);
    sv_sess_slip_info(a, sl);
    printf("  %s baud, lost %d, extra %d, repair %s: stage %ld/%ld, dropout at %.1f s, repaired %ld/%ld (%ld, %ld), "
           "6-9 s later up %ld B, down %ld B, wrong bytes %ld/%ld, retrains %ld\n", baud[only], lost, extra, repair ? "on" : "off",
           ia[SV_I_STAGE], ib[SV_I_STAGE], at / (double)FS, sl[1], sl[0], sl[2], sl[3], a_got - a_mark, b_got - b_mark,
           a_bad, b_bad, ia[SV_I_RETRAINS] - rt0);
    if (want) {
        CHECK(ia[SV_I_STAGE] == 5 && at > 0);
        CHECK(sl[1] == 1 && sl[2] == lost % 2240 && sl[3] == extra % 2240);
        CHECK(ia[SV_I_RETRAINS] == rt0);
        CHECK(a_got - a_mark > 1500 && b_got - b_mark > 1500);
        CHECK(a_bad == 0 && b_bad == 0);
    }
    sv_sess_free(a);
    sv_sess_free(b);
}

int main(int argc, char **argv)
{
    if (argc > 5) {
        run_call(atoi(argv[1]), atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]));
        return failures != 0;
    }
    run_call(0, 320, 321, 1, 1);
    run_call(1, 1074, 1065, 1, 1);
    run_call(2, 57, 60, 1, 1);
    run_call(3, 911, 913, 1, 1);
    run_call(4, 320, 321, 1, 1);
    run_call(5, 1074, 1065, 1, 1);
    run_call(4, 1500, 1460, 1, 1);
    run_call(5, 0, 1, 1, 1);
    printf("test_slip: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
