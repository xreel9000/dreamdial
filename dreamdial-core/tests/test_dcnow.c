/* SPDX-License-Identifier: MPL-2.0 */
/* test_dcnow.c - Dreamcast Now updates (src/services/dcnow.c) against the local test
 * server (tests/https_server.py echoes a POST's Content-Type, User-Agent,
 * Host and body): IDs, the update bodies, shared names, the interval, a dead
 * server, going offline. */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "../src/services/dcnow.h"
#include "../src/net/https.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

static int port(const char *json, const char *key)
{
    char k[32];
    const char *p;
    snprintf(k, sizeof k, "\"%s\": ", key);
    p = strstr(json, k);
    return p ? atoi(p + strlen(k)) : 0;
}

#define MAXR 8
static int nreplies, codes[MAXR];
static char bodies[MAXR][512];
static uint64_t times[MAXR];
static char last_status[32];

static void on_reply(void *ctx, int code, const char *body)
{
    (void)ctx;
    if (nreplies < MAXR) {
        codes[nreplies] = code;
        snprintf(bodies[nreplies], sizeof bodies[0], "%s", body);
        times[nreplies] = plat_now_ms();
    }
    nreplies++;
}

static void on_status(void *ctx, const char *key, const char *v)
{
    (void)ctx;
    if (!strcmp(key, "dcnow"))
        snprintf(last_status, sizeof last_status, "%s", v);
}

/* run the event loop until `want` replies (or ms pass); between replies,
 * hook(i) may feed names */
static void loop(dcnow *d, int want, unsigned ms, void (*hook)(dcnow *, int))
{
    uint64_t end = plat_now_ms() + ms;
    int seen = nreplies;
    while (nreplies < want && plat_now_ms() < end) {
        plat_pollent e[8];
        int to = 100;
        size_t n = dcnow_poll_fill(d, e, 8, &to);
        plat_poll(e, n, to);
        dcnow_poll_done(d, e, n);
        if (hook && nreplies != seen) {
            seen = nreplies;
            hook(d, nreplies);
        }
    }
}

static void feed(dcnow *d, int after)
{
    if (after == 1)
        dcnow_saw_query(d, "master.gameloft.example");     /* shared: once per call */
    if (after == 3) {
        dcnow_saw_query(d, "pso.example");
        dcnow_saw_query(d, "dcnow-2016.appspot.com");      /* ignored */
    }
}

int main(void)
{
    char id[DCNOW_ID_LEN + 1], h[DCNOW_ID_LEN + 1], api[128], want[512], json[512], err[256];
    dcnow_config c;
    dcnow *d;
    FILE *srv, *py;
    int plain, dns, pid;
    uint32_t lo = 0x7F000001;

    plat_init();

    /* ---- IDs ---- */
    CHECK(dcnow_sha256_hex("abc", h) == 0 &&
          !strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK(dcnow_valid_id(h));
    CHECK(dcnow_valid_id("BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD"));
    CHECK(!dcnow_valid_id("ba7816bf"));
    CHECK(!dcnow_valid_id("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015adX"));
    CHECK(!dcnow_valid_id("ga7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    /* same default ID as dreamdial_engine.py (uuid.getnode) */
    py = popen("python3 -I -c \"import uuid,hashlib; m='%012X'%uuid.getnode(); "
               "print(hashlib.sha256(':'.join(m[i:i+2] for i in range(0,12,2)).encode()).hexdigest())\"", "r");
    if (py && fgets(want, sizeof want, py) && dcnow_default_id(id) == 0) {
        want[strcspn(want, "\n")] = 0;
        printf("  default id %.6s... (python %.6s...)\n", id, want);
        CHECK(!strcmp(id, want));
    }
    if (py)
        pclose(py);

    memset(&c, 0, sizeof c);
    c.id = "not-an-id";
    CHECK(dcnow_new(&c) == NULL);

    /* ---- against the local server ---- */
    srv = popen("python3 -I tests/https_server.py", "r");
    if (!srv || !fgets(json, sizeof json, srv)) {
        fprintf(stderr, "test_dcnow: could not start tests/https_server.py\n");
        return 1;
    }
    plain = port(json, "plain");
    dns = port(json, "dns");
    pid = port(json, "pid");
    CHECK(plain && dns && pid);
    CHECK(https_init("tests/tls/ca.crt", err, sizeof err) == 1);
    https_set_dns(&lo, 1, (uint16_t)dns, 0);

    snprintf(api, sizeof api, "http://127.0.0.1:%d/api/update/", plain);
    c.id = "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD";
    c.api = api;
    c.interval_ms = 300;
    c.status = on_status;
    c.on_reply = on_reply;
    CHECK((d = dcnow_new(&c)) != NULL);

    /* offline: nothing happens */
    {
        plat_pollent e[4];
        int to = 1000;
        CHECK(dcnow_poll_fill(d, e, 4, &to) == 0 && to == 1000);
    }

    dcnow_online(d);
    CHECK(!strcmp(last_status, "online"));
    loop(d, 4, 5000, feed);
    CHECK(nreplies == 4);
    /* 1st: nothing looked up yet -> empty body, right headers */
    snprintf(want, sizeof want, "application/x-www-form-urlencoded|%s|127.0.0.1:%d|", DCNOW_USER_AGENT, plain);
    CHECK(codes[0] == 200 && !strcmp(bodies[0], want));
    /* 2nd: the shared name; 3rd: not again */
    dcnow_sha256_hex("master.gameloft.example", h);
    snprintf(want + strlen(want), sizeof want - strlen(want), "dns_query=%s", h);
    CHECK(!strcmp(bodies[1], want));
    CHECK(strstr(bodies[2], "|127.0.0.1:") && bodies[2][strlen(bodies[2]) - 1] == '|');
    /* 4th: the game's name; appspot ignored */
    dcnow_sha256_hex("pso.example", h);
    CHECK(strstr(bodies[3], h) != NULL);
    /* every 300 ms, counted from the end of the previous one */
    CHECK(times[1] - times[0] >= 290 && times[2] - times[1] >= 290);
    CHECK(times[1] - times[0] < 2000);

    dcnow_offline(d);
    CHECK(!strcmp(last_status, "offline"));
    {
        plat_pollent e[4];
        int to = 1000;
        CHECK(dcnow_poll_fill(d, e, 4, &to) == 0);
    }

    /* back online: shared names may be reported again, old name forgotten */
    nreplies = 0;
    dcnow_online(d);
    dcnow_saw_query(d, "master.gameloft.example");
    loop(d, 1, 3000, NULL);
    CHECK(nreplies == 1 && strstr(bodies[0], "dns_query=") != NULL);
    dcnow_offline(d);
    dcnow_free(d);

    /* a dead server: failures are reported, updates keep coming */
    nreplies = 0;
    snprintf(api, sizeof api, "http://127.0.0.1:1/api/update/");
    CHECK((d = dcnow_new(&c)) != NULL);
    dcnow_online(d);
    loop(d, 2, 5000, NULL);
    CHECK(nreplies == 2 && codes[0] == -1 && codes[1] == -1);
    dcnow_free(d);      /* while online: no leak, no crash */

    https_cleanup();
    kill((pid_t)pid, SIGTERM);
    pclose(srv);
    printf("test_dcnow: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
