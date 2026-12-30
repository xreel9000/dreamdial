/* SPDX-License-Identifier: MPL-2.0 */
/* test_softv90_loop.c - SoftV90 built into the core: our answerer (V.34
 * server menu, like the GUI's 33.6k setting) and a V.90-capable caller talk
 * through a simple line (delay, loss, a little noise) in one process, reach
 * V.34 data mode and pass bytes both ways. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/modem/softv90.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define FS 8000
#define BLOCK 80
#define DELAY 100            /* samples each way (12.5 ms) */

static uint32_t rng = 12345;
static double noise(void)    /* uniform, +-1 */
{
    rng = rng * 1664525u + 1013904223u;
    return (double)(rng >> 8) / (double)(1u << 23) - 1.0;
}

typedef struct {
    double buf[DELAY + BLOCK];
} path_t;

/* x -> delayed, 3 dB down, noise ~ -65 dB re the signal */
static void path_run(path_t *p, const double *x, double *y)
{
    int i;
    for (i = 0; i < BLOCK; i++) {
        p->buf[DELAY + i] = x[i];
        y[i] = p->buf[i] * 0.708 + noise() * 3.0;
    }
    memmove(p->buf, p->buf + BLOCK, DELAY * sizeof *p->buf);
}

static void run_call(int server_v90, int track, int trellis_a, int trellis_b)
{
    int ms[SV_V8_N], mc[SV_V8_N], i0[SV_INFO0_N], d0[SV_D0_N];
    double a_rx[BLOCK] = {0}, b_rx[BLOCK] = {0}, a_tx[BLOCK], b_tx[BLOCK];
    static path_t down, up;
    long ia[SV_I_N] = {0}, ib[SV_I_N] = {0};
    void *a, *b;
    long n, data_at = -1;
    int sent_a = 0, sent_b = 0, got_a = 0, got_b = 0;
    uint8_t msg_a[200], msg_b[200], in_a[400], in_b[400];
    int k;

    memset(&down, 0, sizeof down);
    memset(&up, 0, sizeof up);
    for (k = 0; k < 200; k++) {
        msg_a[k] = (uint8_t)(k * 3 + 1);
        msg_b[k] = (uint8_t)(255 - k);
    }
    if (server_v90)
        sv_menu_v90_server(ms);
    else
        sv_menu_v34_server(ms);
    sv_menu_v90_client(mc);
    sv_default_info0(i0);
    sv_default_d0(d0, 12);
    a = sv_sess_new(1, ms, i0, d0, 4000.0, 4000);
    b = sv_sess_new(0, mc, i0, NULL, 4000.0, 4000);
    CHECK(a && b);
    if (!a || !b)
        return;
    sv_sess_set_ec_track(a, track);
    sv_sess_set_ec_track(b, track);
    sv_sess_set_up_trellis(a, trellis_a);
    sv_sess_set_up_trellis(b, trellis_b);
    for (n = 0; n < 40L * FS; n += BLOCK) {
        sv_sess_run(a, a_rx, a_tx, BLOCK);
        sv_sess_run(b, b_rx, b_tx, BLOCK);
        path_run(&down, a_tx, b_rx);
        path_run(&up, b_tx, a_rx);
        sv_sess_info(a, ia);
        sv_sess_info(b, ib);
        if (sent_a < 200) {
            int w = sv_sess_write(a, msg_a + sent_a, 200 - sent_a);
            if (w > 0 && data_at < 0)
                data_at = n;
            sent_a += w > 0 ? w : 0;
        }
        if (sent_b < 200) {
            int w = sv_sess_write(b, msg_b + sent_b, 200 - sent_b);
            sent_b += w > 0 ? w : 0;
        }
        got_b += sv_sess_read(b, in_b + got_b, (int)sizeof in_b - got_b);
        got_a += sv_sess_read(a, in_a + got_a, (int)sizeof in_a - got_a);
        if (got_a >= 200 && got_b >= 200)
            break;
    }
    printf("  %s server: stage %ld/%ld, data after %.1f s, a->b %d/%d bytes, b->a %d/%d bytes, retrains %ld\n",
           server_v90 ? "V.90" : "V.34", ia[SV_I_STAGE], ib[SV_I_STAGE], data_at / (double)FS,
           got_b, sent_a, got_a, sent_b, ia[SV_I_RETRAINS]);
    CHECK(ia[SV_I_STAGE] == 5);              /* an analogue caller on our line: V.34 */
    CHECK(data_at > 0 && data_at < 20L * FS);
    CHECK(got_b == 200 && !memcmp(in_b, msg_a, 200));
    CHECK(got_a == 200 && !memcmp(in_a, msg_b, 200));
    CHECK(ia[SV_I_RETRAINS] == 0);
    sv_sess_free(a);
    sv_sess_free(b);
}

int main(void)
{
    run_call(0, 0, 16, 16);
    run_call(0, 0, 64, 32); /* each end asks the other for another trellis code */
    run_call(0, 1, 16, 16);         /* echo tracking on: nothing to follow here, must not disturb the call */
    printf("test_softv90_loop: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
