/* SPDX-License-Identifier: MPL-2.0 */
/* test_https.c - https.c with real TLS against local servers
 * (tests/https_server.py, certificates in tests/tls): good certificates
 * (EC, RSA, TLS 1.2 only), bad ones (expired, wrong name, self-signed),
 * the fake DNS, redirects, size and time limits, POST, two requests at once
 * in one event loop, and the system's root store.
 *
 *   test_https            the local tests
 *   test_https URL...     fetch these real URLs instead (manual check)
 *
 * On Windows (Wine) only the parts without the Python servers run: set-up
 * errors and the ROOT store. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <signal.h>
#include <sys/types.h>
#endif

#include "../src/net/https.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

#ifndef _WIN32
static int port(const char *json, const char *key)
{
    char k[32];
    const char *p;
    snprintf(k, sizeof k, "\"%s\": ", key);
    p = strstr(json, k);
    return p ? atoi(p + strlen(k)) : 0;
}

static char url[256];
static const char *U(const char *scheme, const char *host, int p, const char *path)
{
    snprintf(url, sizeof url, "%s://%s:%d%s", scheme, host, p, path);
    return url;
}

/* GET (or as set up in o) and return status; body/err copied out */
static char last_body[400 * 1024], last_err[256];
static size_t last_len;
static int run(https_opts *o)
{
    char *b = NULL;
    size_t n = 0;
    int st = https_fetch(o, &b, &n, last_err, sizeof last_err);
    last_body[0] = 0;
    last_len = 0;
    if (st > 0 && b) {
        if (n < sizeof last_body) {
            memcpy(last_body, b, n + 1);
            last_len = n;
        }
    } else if (st < 0) {
        fprintf(stderr, "  (expected or not) %s -> %s\n", o->url, last_err);
    }
    free(b);
    return st;
}

static int get(const char *u)
{
    https_opts o;
    memset(&o, 0, sizeof o);
    o.url = u;
    o.timeout_ms = 5000;
    return run(&o);
}

#endif

static void live(int argc, char **argv)
{
    char err[256];
    int i, n = https_init(NULL, err, sizeof err);
    printf("system roots: %d\n", n);
    https_set_dns(NULL, 0, 0, 1);
    for (i = 1; i < argc; i++) {
        https_opts o;
        char *b = NULL;
        size_t len = 0;
        int st;
        memset(&o, 0, sizeof o);
        o.url = argv[i];
        o.max_redirects = 3;
        o.max_body = 4u << 20;
        st = https_fetch(&o, &b, &len, err, sizeof err);
        if (st > 0)
            printf("%s -> %d, %lu bytes: %.80s\n", argv[i], st, (unsigned long)len, b);
        else
            printf("%s -> FAILED: %s\n", argv[i], err);
        free(b);
    }
}

#ifndef _WIN32
static void local_tests(void)
{
    char json[512], err[256];
    FILE *srv;
    int ec, rsa, expired, wrong, self, tls12, plain, dns, pid, n;
    uint32_t lo = 0x7F000001;
    https_opts o;
    uint64_t t0;

    srv = popen("python3 -I tests/https_server.py", "r");
    if (!srv || !fgets(json, sizeof json, srv)) {
        fprintf(stderr, "test_https: could not start tests/https_server.py\n");
        failures++;
        return;
    }
    ec = port(json, "ec");
    rsa = port(json, "rsa");
    expired = port(json, "expired");
    wrong = port(json, "wrongname");
    self = port(json, "self");
    tls12 = port(json, "tls12");
    plain = port(json, "plain");
    dns = port(json, "dns");
    pid = port(json, "pid");
    CHECK(ec && rsa && expired && wrong && self && tls12 && plain && dns && pid);

    CHECK(https_init("tests/tls/no-such-file.crt", err, sizeof err) < 0);
    n = https_init("tests/tls/ca.crt", err, sizeof err);
    CHECK(n == 1);
    https_set_dns(&lo, 1, (uint16_t)dns, 0);

    /* ---- good servers ---- */
    CHECK(get(U("https", "localhost", ec, "/hello")) == 200 && !strcmp(last_body, "hello"));
    CHECK(get(U("https", "localhost", rsa, "/hello")) == 200 && !strcmp(last_body, "hello"));
    CHECK(get(U("https", "dpc.test", ec, "/hello")) == 200 && !strcmp(last_body, "hello"));   /* fake DNS */
    CHECK(get(U("https", "127.0.0.1", ec, "/hello")) == 200);                                 /* IP in the cert */
    CHECK(get(U("https", "localhost", tls12, "/hello")) == 200);
    CHECK(get(U("http", "localhost", plain, "/hello")) == 200 && !strcmp(last_body, "hello"));
    CHECK(get(U("https", "localhost", ec, "/chunked")) == 200 && last_len == 5007 &&
          !strncmp(last_body, "abcdefgxxx", 10));
    CHECK(get(U("https", "localhost", ec, "/eof")) == 200 && !strcmp(last_body, "until-close"));
    CHECK(get(U("https", "localhost", ec, "/headers-long")) == 200 && !strcmp(last_body, "ok"));
    CHECK(get(U("https", "localhost", ec, "/nothing")) == 404);

    /* ---- redirects ---- */
    CHECK(get(U("https", "localhost", ec, "/redirect")) == 302);      /* not followed by default */
    memset(&o, 0, sizeof o);
    o.max_redirects = 2;
    o.url = U("https", "localhost", ec, "/redirect");
    CHECK(run(&o) == 200 && !strcmp(last_body, "hello"));
    o.url = U("https", "localhost", rsa, "/redirect-abs");
    CHECK(run(&o) == 200 && !strcmp(last_body, "hello"));
    o.url = U("https", "localhost", ec, "/redirect-http");             /* https -> http refused */
    CHECK(run(&o) < 0 && strstr(last_err, "plain http"));

    /* ---- limits ---- */
    CHECK(get(U("https", "localhost", ec, "/big")) < 0 && strstr(last_err, "too big"));
    memset(&o, 0, sizeof o);
    o.url = U("https", "localhost", ec, "/big");
    o.max_body = 400 * 1024;
    CHECK(run(&o) == 200 && last_len == 300 * 1024);
    o.url = U("https", "localhost", ec, "/slow");
    o.timeout_ms = 1000;
    t0 = plat_now_ms();
    CHECK(run(&o) < 0 && strstr(last_err, "in time"));
    CHECK(plat_now_ms() - t0 < 1600);

    /* ---- POST / HEAD ---- */
    memset(&o, 0, sizeof o);
    o.url = U("https", "localhost", ec, "/echo");
    o.content_type = "application/x-www-form-urlencoded";
    o.body = "dns_query=abc";
    o.body_len = 13;
    o.user_agent = "Mozilla/4.0 (compatible; MSIE 5.5; Windows NT), Dreamcast Now";
    snprintf(err, sizeof err, "application/x-www-form-urlencoded|%s|localhost:%d|dns_query=abc", o.user_agent, ec);
    CHECK(run(&o) == 200 && !strcmp(last_body, err));
    memset(&o, 0, sizeof o);
    o.url = U("https", "localhost", ec, "/hello");
    o.method = "HEAD";
    CHECK(run(&o) == 200 && last_len == 0);

    /* ---- refused ---- */
    CHECK(get(U("https", "localhost", expired, "/hello")) < 0 && strstr(last_err, "expired"));
    CHECK(get(U("https", "localhost", wrong, "/hello")) < 0 && strstr(last_err, "not trusted"));
    CHECK(get(U("https", "localhost", self, "/hello")) < 0 && strstr(last_err, "not trusted"));
    CHECK(get(U("https", "localhost", plain, "/hello")) < 0);         /* TLS to a plain server */
    CHECK(get(U("https", "nowhere.test", ec, "/hello")) < 0 && strstr(last_err, "look up"));
    CHECK(get(U("https", "localhost", 1, "/hello")) < 0);             /* nothing listening */
    CHECK(get("https://user@localhost/") < 0 && strstr(last_err, "bad URL"));

    /* ---- two at once in one event loop ---- */
    {
        https_opts o1, o2;
        https_req *a, *b;
        int rounds = 0;
        memset(&o1, 0, sizeof o1);
        memset(&o2, 0, sizeof o2);
        snprintf(json, sizeof json, "https://dpc.test:%d/chunked", rsa);
        o1.url = json;
        snprintf(err, sizeof err, "https://localhost:%d/hello", ec);
        o2.url = err;
        a = https_start(&o1);
        b = https_start(&o2);
        while ((https_state(a) == HTTPS_BUSY || https_state(b) == HTTPS_BUSY) && rounds++ < 10000) {
            plat_pollent e[2];
            int timeout = 1000;
            size_t na = https_poll_fill(a, e, 2, &timeout);
            size_t nb = https_poll_fill(b, e + na, 2 - na, &timeout);
            plat_poll(e, na + nb, timeout);
            https_poll_done(a, e, na);
            https_poll_done(b, e + na, nb);
        }
        CHECK(https_status(a) == 200 && https_status(b) == 200);
        CHECK(https_body(a, NULL) && strlen(https_body(a, NULL)) == 5007);
        CHECK(https_body(b, NULL) && !strcmp(https_body(b, NULL), "hello"));
        https_free(a);
        https_free(b);
    }

    /* abort while busy */
    memset(&o, 0, sizeof o);
    o.url = U("https", "localhost", ec, "/slow");
    https_free(https_start(&o));

    kill((pid_t)pid, SIGTERM);
    pclose(srv);
}
#endif

int main(int argc, char **argv)
{
    char err[256];
    https_opts o;
    int n;

    plat_init();
    if (argc > 1) {
        live(argc, argv);
        return 0;
    }

    /* not set up yet */
    memset(&o, 0, sizeof o);
    o.url = "https://localhost/";
    CHECK(https_fetch(&o, NULL, NULL, err, sizeof err) < 0 && strstr(err, "not set up"));

#ifndef _WIN32
    local_tests();
#endif

    /* ---- the system's roots load (Linux bundle / Windows ROOT store) ---- */
    n = https_init(NULL, err, sizeof err);
    printf("  system root certificates: %d\n", n);
    CHECK(n > 20);
    https_cleanup();

    printf("test_https: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
