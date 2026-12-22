/* SPDX-License-Identifier: MPL-2.0 */
/* test_http.c - http.c on its own: URLs, request building, and the response
 * reader fed whole, byte by byte, and with hostile input. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/net/http.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void test_urls(void)
{
    http_url u;
    CHECK(http_parse_url("https://dcnow-2016.appspot.com/api/update/AB/", &u) == 0);
    CHECK(u.tls == 1 && u.port == 443 && !strcmp(u.host, "dcnow-2016.appspot.com"));
    CHECK(!strcmp(u.path, "/api/update/AB/"));
    CHECK(http_parse_url("http://10.0.0.1:8080", &u) == 0);
    CHECK(u.tls == 0 && u.port == 8080 && !strcmp(u.path, "/"));
    CHECK(http_parse_url("HTTPS://Example.com?q=1#frag", &u) == 0);
    CHECK(!strcmp(u.path, "/?q=1") && !strcmp(u.host, "Example.com"));
    CHECK(http_parse_url("https://h/p#x y", &u) == 0 && !strcmp(u.path, "/p"));

    CHECK(http_parse_url("ftp://h/", &u) < 0);
    CHECK(http_parse_url("https://user:pw@h/", &u) < 0);
    CHECK(http_parse_url("https://[::1]/", &u) < 0);
    CHECK(http_parse_url("https:///p", &u) < 0);
    CHECK(http_parse_url("https://h:0/", &u) < 0);
    CHECK(http_parse_url("https://h:65536/", &u) < 0);
    CHECK(http_parse_url("https://h:/", &u) < 0);
    CHECK(http_parse_url("https://h/a b", &u) < 0);
    CHECK(http_parse_url("https://h/a\r\nX: y", &u) < 0);
    CHECK(http_parse_url("https://-h/", &u) < 0);
    {
        char big[2000];
        memset(big, 'a', sizeof big);
        memcpy(big, "https://h/", 10);
        big[sizeof big - 1] = 0;
        CHECK(http_parse_url(big, &u) < 0);
    }
}

static void test_requests(void)
{
    http_url u;
    char buf[1024];
    size_t n;
    http_parse_url("https://dcnow.example/api/x/", &u);
    n = http_build_request(buf, sizeof buf, "GET", &u, NULL, NULL, 0);
    CHECK(n == strlen(buf));
    CHECK(!strcmp(buf, "GET /api/x/ HTTP/1.1\r\nHost: dcnow.example\r\nUser-Agent: dreamdial-core\r\n"
                       "Accept: */*\r\nConnection: close\r\n\r\n"));
    http_parse_url("http://h:81/p", &u);
    n = http_build_request(buf, sizeof buf, "POST", &u, "UA/1", "application/x-www-form-urlencoded", 12);
    CHECK(n > 0 && strstr(buf, "Host: h:81\r\n") && strstr(buf, "Content-Length: 12\r\n") &&
          strstr(buf, "Content-Type: application/x-www-form-urlencoded\r\n") && strstr(buf, "User-Agent: UA/1\r\n"));
    n = http_build_request(buf, sizeof buf, "POST", &u, NULL, NULL, 0);
    CHECK(n > 0 && strstr(buf, "Content-Length: 0\r\n") && !strstr(buf, "Content-Type"));
    /* header injection and bad methods refused */
    CHECK(http_build_request(buf, sizeof buf, "GET", &u, "a\r\nX-Evil: 1", NULL, 0) == 0);
    CHECK(http_build_request(buf, sizeof buf, "GET", &u, NULL, "text/plain\n", 0) == 0);
    CHECK(http_build_request(buf, sizeof buf, "G T", &u, NULL, NULL, 0) == 0);
    CHECK(http_build_request(buf, sizeof buf, "", &u, NULL, NULL, 0) == 0);
    /* too small */
    CHECK(http_build_request(buf, 40, "GET", &u, NULL, NULL, 0) == 0);
    /* extra headers */
    {
        static const char *const good[] = {"Cookie", "csrftoken=abc; x=1", "X-Requested-With", "XMLHttpRequest", NULL};
        static const char *const inject[] = {"Referer", "http://a\r\nX-Evil: 1", NULL};
        static const char *const badname[] = {"X Evil", "1", NULL};
        static const char *const ours[] = {"content-length", "5", NULL};
        static const char *const novalue[] = {"Origin", NULL};
        n = http_build_request_h(buf, sizeof buf, "POST", &u, NULL, "text/plain", 3, good);
        CHECK(n > 0 && strstr(buf, "Cookie: csrftoken=abc; x=1\r\nX-Requested-With: XMLHttpRequest\r\n\r\n"));
        CHECK(http_headers_ok(good) && http_headers_ok(NULL));
        CHECK(http_build_request_h(buf, sizeof buf, "GET", &u, NULL, NULL, 0, inject) == 0);
        CHECK(http_build_request_h(buf, sizeof buf, "GET", &u, NULL, NULL, 0, badname) == 0);
        CHECK(http_build_request_h(buf, sizeof buf, "GET", &u, NULL, NULL, 0, ours) == 0);
        CHECK(!http_headers_ok(novalue));
    }
}

static void test_cookies(void)
{
    static const char msg[] = "HTTP/1.1 200 OK\r\nSet-Cookie: csrftoken=AbC123; expires=Thu, 16 Dec 2027 10:00:00 GMT; Path=/\r\n"
                              "Set-Cookie: sessionid=s1; HttpOnly\r\nSet-Cookie: bad cookie=1\r\n"
                              "Set-Cookie: =nameless\r\nSet-Cookie: noequals\r\nSet-Cookie: csrftoken=new\r\n"
                              "Set-Cookie: evil=a\\b\r\nContent-Length: 0\r\n\r\n";
    http_resp r;
    size_t used;
    http_resp_init(&r, 100, 0);
    CHECK(http_resp_feed(&r, (const uint8_t *)msg, sizeof msg - 1, &used) == HTTP_DONE);
    CHECK(!strcmp(r.cookies, "sessionid=s1; csrftoken=new"));
    http_resp_free(&r);
}

/* Feed whole, then byte by byte; both must agree. */
static int parse(const char *msg, size_t len, size_t max, int head, http_resp *out, int eof)
{
    http_resp a, b;
    size_t i, used;
    int ra, rb = HTTP_MORE;
    http_resp_init(&a, max, head);
    ra = http_resp_feed(&a, (const uint8_t *)msg, len, &used);
    if (ra == HTTP_MORE && eof)
        ra = http_resp_eof(&a);
    http_resp_init(&b, max, head);
    for (i = 0; i < len && rb == HTTP_MORE; i++)
        rb = http_resp_feed(&b, (const uint8_t *)msg + i, 1, NULL);
    if (rb == HTTP_MORE && eof)
        rb = http_resp_eof(&b);
    CHECK(ra == rb);
    if (ra == HTTP_DONE && rb == HTTP_DONE)
        CHECK(a.len == b.len && a.status == b.status && !memcmp(a.body, b.body, a.len));
    http_resp_free(&b);
    *out = a;
    return ra;
}

#define P(s, max, head, eof, r) parse(s, sizeof(s) - 1, max, head, r, eof)

static void test_responses(void)
{
    http_resp r;

    CHECK(P("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello", 100, 0, 0, &r) == HTTP_DONE);
    CHECK(r.status == 200 && r.len == 5 && !strcmp((char *)r.body, "hello"));
    http_resp_free(&r);

    /* LF-only lines, lower-case header, junk after the body ignored */
    CHECK(P("HTTP/1.0 404 Not Found\ncontent-length: 2\n\nnoEXTRA", 100, 0, 0, &r) == HTTP_DONE);
    CHECK(r.status == 404 && r.len == 2 && !memcmp(r.body, "no", 2));
    http_resp_free(&r);

    CHECK(P("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
            "3;x=y\r\nabc\r\nA\r\n0123456789\r\n0\r\nTrailer: t\r\n\r\n", 100, 0, 0, &r) == HTTP_DONE);
    CHECK(r.len == 13 && !strcmp((char *)r.body, "abc0123456789"));
    http_resp_free(&r);

    /* body till EOF */
    CHECK(P("HTTP/1.0 200 OK\r\n\r\nstream", 100, 0, 1, &r) == HTTP_DONE);
    CHECK(r.len == 6 && !strcmp((char *)r.body, "stream"));
    http_resp_free(&r);

    /* 100 Continue, then the real reply */
    CHECK(P("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 201 Created\r\nContent-Length: 1\r\n\r\nk", 100, 0, 0, &r) == HTTP_DONE);
    CHECK(r.status == 201 && r.len == 1);
    http_resp_free(&r);

    /* no body: 204, 304, HEAD; empty body still NUL-terminated */
    CHECK(P("HTTP/1.1 204 No Content\r\nContent-Length: 50\r\n\r\n", 100, 0, 0, &r) == HTTP_DONE);
    CHECK(r.len == 0 && r.body && r.body[0] == 0);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 OK\r\nContent-Length: 12345\r\n\r\n", 100, 1, 0, &r) == HTTP_DONE);
    http_resp_free(&r);

    CHECK(P("HTTP/1.1 302 Found\r\nLocation:   /next  \r\nContent-Length: 0\r\n\r\n", 100, 0, 0, &r) == HTTP_DONE);
    CHECK(r.status == 302 && !strcmp(r.location, "/next"));
    http_resp_free(&r);

    /* a 3000-byte header we don't use is skipped */
    {
        static char msg[4000];
        size_t n;
        strcpy(msg, "HTTP/1.1 200 OK\r\nX-Big: ");
        n = strlen(msg);
        memset(msg + n, 'q', 3000);
        strcpy(msg + n + 3000, "\r\nContent-Length: 2\r\n\r\nok");
        CHECK(parse(msg, strlen(msg), 100, 0, &r, 0) == HTTP_DONE && r.len == 2);
        http_resp_free(&r);
    }

    /* ---- refused ---- */
    CHECK(P("HTTP/1.1 200 OK\r\nContent-Length: 101\r\n\r\n", 100, 0, 0, &r) == HTTP_ERR);   /* too big */
    http_resp_free(&r);
    CHECK(P("HTTP/1.0 200 OK\r\n\r\n", 4, 0, 0, &r) == HTTP_MORE);
    http_resp_free(&r);
    CHECK(P("HTTP/1.0 200 OK\r\n\r\n12345", 4, 0, 1, &r) == HTTP_ERR);          /* EOF body too big */
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n65\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffffffff\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nabX\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 3\r\n\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999\r\n\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 OK\r\nno colon here\r\n\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("SSH-2.0-OpenSSH\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 2000 OK\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 101 Switching\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhel", 100, 0, 1, &r) == HTTP_ERR);  /* cut short */
    http_resp_free(&r);
    CHECK(P("HTTP/1.1 200 O\0K\r\n", 100, 0, 0, &r) == HTTP_ERR);
    http_resp_free(&r);
    {
        /* endless headers */
        static char msg[70000];
        size_t n;
        strcpy(msg, "HTTP/1.1 200 OK\r\n");
        n = strlen(msg);
        while (n + 10 < sizeof msg) {
            memcpy(msg + n, "X-A: b\r\n", 8);
            n += 8;
        }
        msg[n] = 0;
        CHECK(parse(msg, n, 100, 0, &r, 0) == HTTP_ERR);
        http_resp_free(&r);
    }
}

int main(void)
{
    test_urls();
    test_requests();
    test_cookies();
    test_responses();
    printf("test_http: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
