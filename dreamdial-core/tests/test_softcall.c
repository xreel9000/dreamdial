/* SPDX-License-Identifier: MPL-2.0 */
/* test_softcall.c - softcall's DSP thread on a loop line: the line backend
 * runs a SoftV90 caller in-process through G.711 µ-law both ways, the test
 * plays link.c's part on the other end of the sockpair. V.34 server menu
 * (our caller is analogue: V.34, as in test_softv90_loop).
 *
 * Calls: data both ways + our stop with cleardown; the caller hangs up;
 * stop during the answer delay; PPP side closes. Plus the µ-law quantiser
 * against values from src/sim/mulaw.py. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/app/log.h"
#include "../src/platform/plat.h"
#include "../src/modem/softcall.h"
#include "../src/modem/softv90.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define FS 8000
#define BLOCK 80
#define MSG 300

/* ------------------------------------------------------------------ loop line */

typedef struct {
    void *cli;
    double from_us[BLOCK];          /* what softcall wrote last (the caller hears it next) */
    long n, hangup_at;              /* the caller hangs up at this sample (0 = never) */
    int hung;
    /* the caller's data (DSP thread only until the call ends) */
    uint8_t sent[MSG], got[2 * MSG];
    int nsent, ngot;
    long data_at;
    uint64_t t0;
} loopline;

static double q(double x) { return softcall_ulaw_decode(softcall_ulaw_encode(x)); }

static int ll_read(void *ctx, double *rx, int n, int timeout_ms)
{
    loopline *l = ctx;
    double in[BLOCK], out[BLOCK];
    long info[SV_I_N];
    int i;
    (void)timeout_ms;
    /* 4 x real time: fast, but the test's real-time waits still mean something */
    if (!l->t0)
        l->t0 = plat_now_ms();
    while ((uint64_t)(l->n / (FS / 1000)) > 4 * (plat_now_ms() - l->t0))
        plat_sleep_ms(1);
    if (l->hung)
        return -1;
    if (l->hangup_at && l->n >= l->hangup_at) {
        l->hung = 1;
        return -1;
    }
    for (i = 0; i < n; i++)
        in[i] = q(l->from_us[i]) * 0.708;          /* 3 dB loss, then the caller's ADC */
    sv_sess_run(l->cli, in, out, n);
    for (i = 0; i < n; i++)
        rx[i] = q(out[i] * 1.4 * 0.708);
    l->n += n;
    sv_sess_info(l->cli, info);
    if (info[SV_I_STAGE] == 5) {
        int k;
        if (l->data_at < 0)
            l->data_at = l->n;
        if (l->nsent < MSG && l->n - l->data_at > FS) {
            k = sv_sess_write(l->cli, l->sent + l->nsent, MSG - l->nsent);
            l->nsent += k > 0 ? k : 0;
        }
        k = sv_sess_read(l->cli, l->got + l->ngot, (int)sizeof l->got - l->ngot);
        l->ngot += k > 0 ? k : 0;
    }
    return n;
}

static void ll_write(void *ctx, const double *tx, int n)
{
    loopline *l = ctx;
    memcpy(l->from_us, tx, (size_t)n * sizeof *tx);
}

static const char *ll_ended(void *ctx)
{
    return ((loopline *)ctx)->hung ? "Dreamcast hung up (test)" : NULL;
}

static int hangups;
static void ll_hang_up(void *ctx, const char *why)
{
    (void)ctx;
    (void)why;
    hangups++;
}

static int g_chunk;                 /* softline.chunk for the next calls: 0 = 10 ms, 8 = the Apple modem's 1 ms */

static void loop_init(loopline *l, softline *sl)
{
    int mc[SV_V8_N], i0[SV_INFO0_N];
    int k;
    memset(l, 0, sizeof *l);
    sv_menu_v90_client(mc);
    sv_default_info0(i0);
    l->cli = sv_sess_new(0, mc, i0, NULL, 4000.0, 4000);
    l->data_at = -1;
    for (k = 0; k < MSG; k++)
        l->sent[k] = (uint8_t)(k * 7 + 3);
    memset(sl, 0, sizeof *sl);
    sl->ctx = l;
    sl->read = ll_read;
    sl->write = ll_write;
    sl->ended = ll_ended;
    sl->hang_up = ll_hang_up;
    sl->chunk = g_chunk;
}

/* ------------------------------------------------------------------ calls */

static int statuses_speed;
static void on_status(void *ctx, const char *key, const char *value)
{
    (void)ctx;
    if (!strcmp(key, "speed"))
        statuses_speed++;
    printf("    @@%s %s\n", key, value);
}

static softcall_cfg base_cfg(void)
{
    softcall_cfg c;
    memset(&c, 0, sizeof c);
    c.v34_only = 1;
    c.max_pwr = -4.5;
    c.answer_delay_ms = 300;
    c.status = on_status;
    return c;
}

/* our side of the sockpair (link.c's part): until stop_after s of data mode,
 * then softcall_stop / close */
typedef enum { END_STOP, END_CALLER, END_PPP_CLOSE } how_t;

static void run(how_t how)
{
    softcall_cfg c = base_cfg();
    loopline l;
    softline sl;
    plat_sock sp[2];
    softcall *sc;
    uint8_t dn[MSG], up[2 * MSG];
    int nup = 0, ndn = 0, k, carrier_seen = 0;
    uint64_t t0 = plat_now_ms(), data_t = 0;
    char why[160] = "";

    loop_init(&l, &sl);
    if (how == END_CALLER)
        l.hangup_at = 25L * FS;     /* simulated samples (the loop runs faster than real time) */
    for (k = 0; k < MSG; k++)
        dn[k] = (uint8_t)(255 - k);
    CHECK(plat_sockpair(sp) == 0);
    hangups = 0;
    statuses_speed = 0;
    sc = softcall_start(&c, &sl, sp[0]);
    CHECK(sc != NULL);
    if (!sc)
        return;
    while (!softcall_done(sc) && plat_now_ms() - t0 < 60000) {
        long r;
        softcall_drain(sc);
        if (softcall_carrier(sc)) {
            if (!carrier_seen)
                data_t = plat_now_ms();
            carrier_seen = 1;
            if (ndn < MSG) {
                r = plat_send(sp[1], dn + ndn, (size_t)(MSG - ndn));
                if (r > 0)
                    ndn += (int)r;
            }
        }
        while ((r = plat_recv(sp[1], up + nup, sizeof up - (size_t)nup)) > 0)
            nup += (int)r;
        if (carrier_seen && plat_now_ms() - data_t > 1500 && nup >= MSG) {
            if (how == END_STOP)
                softcall_stop(sc, "test done");
            else if (how == END_PPP_CLOSE && sp[1] != PLAT_BADSOCK) {
                plat_close(sp[1]);
                sp[1] = PLAT_BADSOCK;
                break;
            }
        }
        plat_sleep_ms(5);
    }
    softcall_finish(sc, why, sizeof why);
    printf("  %s%s: ended \"%s\", up %d/%d, down %d/%d bytes, caller data at %.1f s, hang-ups sent %d\n",
           g_chunk ? "1 ms chunks, " : "", how == END_STOP ? "our stop" : how == END_CALLER ? "caller hangs up" : "PPP closes", why,
           nup, l.nsent, l.ngot, ndn, l.data_at / (double)FS, hangups);
    CHECK(carrier_seen);
    CHECK(statuses_speed >= 1);
    /* >= : without V.42 a renegotiation can add a few noise characters after
     * the data (PPP's FCS drops them on a real call) */
    CHECK(nup >= MSG && !memcmp(up, l.sent, MSG));
    CHECK(l.ngot >= MSG && !memcmp(l.got, dn, MSG));
    if (how == END_STOP) {
        CHECK(!strcmp(why, "test done"));
        CHECK(hangups == 1);
    } else if (how == END_CALLER) {
        CHECK(!strcmp(why, "Dreamcast hung up (test)"));
        CHECK(hangups == 0);        /* the far end already went */
    } else {
        CHECK(!strcmp(why, "PPP ended"));
        CHECK(hangups == 1);
    }
    if (sp[1] != PLAT_BADSOCK)
        plat_close(sp[1]);
    plat_close(sp[0]);
    sv_sess_free(l.cli);
}

/* stop while the line is still silent (before the answer) */
static void run_stop_early(void)
{
    softcall_cfg c = base_cfg();
    loopline l;
    softline sl;
    plat_sock sp[2];
    softcall *sc;
    char why[160] = "";
    c.answer_delay_ms = 600000;
    loop_init(&l, &sl);
    CHECK(plat_sockpair(sp) == 0);
    hangups = 0;
    sc = softcall_start(&c, &sl, sp[0]);
    CHECK(sc != NULL);
    if (!sc)
        return;
    plat_sleep_ms(50);
    softcall_stop(sc, "user stopped");
    softcall_finish(sc, why, sizeof why);
    printf("  stop before the answer: ended \"%s\"\n", why);
    CHECK(!strcmp(why, "user stopped"));
    CHECK(hangups == 1);
    plat_close(sp[0]);
    plat_close(sp[1]);
    sv_sess_free(l.cli);
}

static void test_ulaw(void)
{
    static const struct { double x; int c; } ref[] = {   /* src/sim/mulaw.py encode() */
        {0, 0xFF}, {100.5, 0xF2}, {101.5, 0xF2}, {-100.5, 0x72}, {1000, 0xCE}, {-1000, 0x4E},
        {32124, 0x80}, {-32124, 0x00}, {40000, 0x80}, {-40000, 0x00}, {0.4, 0xFF}, {-0.4, 0xFF},
        {5000.49, 0xAB}, {-7777.7, 0x21},
    };
    size_t i;
    int c, bad = 0;
    for (i = 0; i < sizeof ref / sizeof ref[0]; i++)
        if (softcall_ulaw_encode(ref[i].x) != ref[i].c) {
            bad++;
            fprintf(stderr, "  ulaw %g -> 0x%02X, want 0x%02X\n", ref[i].x, softcall_ulaw_encode(ref[i].x), ref[i].c);
        }
    CHECK(bad == 0);
    for (c = 0, bad = 0; c < 256; c++)
        if (softcall_ulaw_encode(softcall_ulaw_decode((uint8_t)c)) != (c == 0x7F ? 0xFF : c))
            bad++;
    CHECK(bad == 0);
    CHECK(softcall_ulaw_decode(0x80) == 32124 && softcall_ulaw_decode(0x00) == -32124);
}

/* ------------------------------------------------------------------ V.8 failures */

int sv_v8_menu_encode(const int *p, uint8_t *oct);              /* api.c, tests only */
int sv_v8_bits(const uint8_t *oct, int n, uint8_t *bits);

typedef struct {
    uint8_t bits[600];
    int nbits;                      /* 0 = silence */
    long n;
    double ph;
} fsk_line;

/* a caller that sends the same V.21 bits for ever, from 2 s on */
static int fsk_read(void *ctx, double *rx, int max, int timeout_ms)
{
    fsk_line *l = ctx;
    int i;
    (void)timeout_ms;
    for (i = 0; i < max; i++, l->n++) {
        rx[i] = 0;
        if (!l->nbits || l->n < 2 * FS)
            continue;
        l->ph += (l->bits[(l->n * 300 / FS) % l->nbits] ? 980.0 : 1180.0) / FS;
        rx[i] = 2000.0 * sin(2 * 3.14159265358979 * l->ph);
    }
    return max;
}

static void fsk_write(void *ctx, const double *tx, int n)
{
    (void)ctx;
    (void)tx;
    (void)n;
}

static const char *fsk_ended(void *ctx)
{
    (void)ctx;
    return NULL;
}

static void v8_fail(const char *name, softline *sl, const char *want)
{
    softcall_cfg c = base_cfg();
    plat_sock sp[2];
    softcall *sc;
    char why[160] = "";
    uint64_t t0 = plat_now_ms();
    CHECK(plat_sockpair(sp) == 0);
    sc = softcall_start(&c, sl, sp[0]);
    CHECK(sc != NULL);
    if (!sc)
        return;
    while (!softcall_done(sc) && plat_now_ms() - t0 < 30000) {
        softcall_drain(sc);
        plat_sleep_ms(2);
    }
    softcall_finish(sc, why, sizeof why);
    printf("  V.8, %s: ended \"%s\"\n", name, why);
    CHECK(!strcmp(why, want));
    plat_close(sp[0]);
    plat_close(sp[1]);
}

static void test_v8_failures(void)
{
    static fsk_line f;
    static loopline l;
    softline sl;
    int m[SV_V8_N], i0[SV_INFO0_N], i;
    uint8_t oct[32];

    memset(&sl, 0, sizeof sl);
    sl.ctx = &f;
    sl.read = fsk_read;
    sl.write = fsk_write;
    sl.ended = fsk_ended;
    sl.hang_up = ll_hang_up;
    v8_fail("silent caller", &sl, "V.8 failed: no reply to our answer tone (no CM)");

    memset(&f, 0, sizeof f);
    f.nbits = 600;
    for (i = 0; i < f.nbits; i++)
        f.bits[i] = (uint8_t)(i / 2 & 1);       /* V.21, but never a CM */
    v8_fail("unreadable caller", &sl, "V.8 failed: heard the client, but its CM was damaged");

    memset(&f, 0, sizeof f);
    sv_menu_v90_client(m);
    f.nbits = sv_v8_bits(oct, sv_v8_menu_encode(m, oct), f.bits);
    v8_fail("CM for ever", &sl, "V.8 failed: the client never confirmed our reply (no CJ)");

    loop_init(&l, &sl);
    sv_sess_free(l.cli);
    memset(m, 0, sizeof m);
    m[SV_V8_CALLF] = SV_CALLF_DATA;
    m[SV_V8_MODN] = 1 << 3 | 1 << 4;
    sv_default_info0(i0);
    l.cli = sv_sess_new(0, m, i0, NULL, 4000.0, 4000);
    v8_fail("V.32bis caller", &sl, "V.8 failed: no common mode, the client offers V.32bis, V.22bis");
    sv_sess_free(l.cli);
}

static int v8_done_lines;           /* the one-line V.8 summary, shown without -v */
static void quiet(void *ctx, int level, const char *msg)
{
    (void)ctx;
    if (level == LOG_TECH && strstr(msg, "V.8 done: the client offers V.90, V.34, V.32bis, V.22bis, V.21. Using V.34"))
        v8_done_lines++;
    if (strstr(msg, "V.8") && getenv("SOFTCALL_VERBOSE"))
        printf("    [%d] %s\n", level, msg);
    if (level >= LOG_INFO && getenv("SOFTCALL_VERBOSE"))
        printf("    %s\n", msg);
    else if (level >= LOG_WARN)
        printf("    %s\n", msg);
}

int main(void)
{
    plat_init();
    dpc_log_set_sink(quiet, NULL);
    test_ulaw();
    run(END_STOP);
    run(END_CALLER);
    run(END_PPP_CLOSE);
    CHECK(v8_done_lines == 3);
    run_stop_early();
    test_v8_failures();
    g_chunk = 8;                    /* the Apple USB modem's line: same calls in 1 ms chunks */
    run(END_STOP);
    run(END_CALLER);
    run_stop_early();
    g_chunk = 0;
    printf("test_softcall: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
