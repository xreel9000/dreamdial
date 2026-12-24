/* SPDX-License-Identifier: MPL-2.0 */
/* test_plat.c - checks for the platform layer, the same file for
 * plat_posix.c (Linux) and plat_win32.c (Windows, or Wine on Linux).
 * Everything stays on 127.0.0.1. */
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
typedef SOCKET native_sock;
#define close_native closesocket
#else
#define _XOPEN_SOURCE 700
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int native_sock;
#define close_native close
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/platform/plat.h"

static int checks, failures, skipped;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define LO 0x7F000001u

/* a plain listener of the test's own (the far end for plat_tcp_connect) */
static native_sock listener(uint16_t *port)
{
    struct sockaddr_in sa;
#ifdef _WIN32
    int len = sizeof sa;
#else
    socklen_t len = sizeof sa;
#endif
    native_sock s = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(LO);
    bind(s, (struct sockaddr *)&sa, sizeof sa);
    listen(s, 4);
    getsockname(s, (struct sockaddr *)&sa, &len);
    *port = ntohs(sa.sin_port);
    return s;
}

static int wait_for(plat_sock s, int want, int ms)
{
    plat_pollent e;
    e.s = s;
    e.want = want;
    e.got = 0;
    if (plat_poll(&e, 1, ms) <= 0)
        return 0;
    return e.got;
}

static void test_clock(void)
{
    uint64_t a = plat_now_ms(), b;
    plat_sleep_ms(50);
    b = plat_now_ms();
    CHECK(b - a >= 45 && b - a < 500);
    CHECK(plat_random32() != plat_random32() || plat_random32() != plat_random32());
}

/* several threads asking the time at once: it never jumps, forwards or back */
static void clock_reader(void *ctx)
{
    uint64_t first = plat_now_ms(), last = first, now;
    int *bad = ctx;
    do {
        now = plat_now_ms();
        if (now + 5 < last || now > last + 5000)
            ++*bad;
        last = now;
    } while (now < first + 1500);
}

static void test_clock_threads(void)
{
    plat_thread *t[4];
    int bad[4] = {0, 0, 0, 0}, i;
    for (i = 0; i < 4; i++)
        t[i] = plat_thread_start(clock_reader, &bad[i]);
    for (i = 0; i < 4; i++)
        plat_thread_join(t[i]);
    CHECK(bad[0] + bad[1] + bad[2] + bad[3] == 0);
}

static void test_udp(void)
{
    uint16_t pa = 0, pb = 0, fport = 0;
    uint32_t fip = 0;
    char buf[64];
    long n;
    plat_sock a = plat_udp_open(0, &pa), b = plat_udp_open(0, &pb), c;
    CHECK(a != PLAT_BADSOCK && b != PLAT_BADSOCK && pa && pb && pa != pb);
    CHECK(plat_recvfrom(b, buf, sizeof buf, &fip, &fport) == PLAT_AGAIN);   /* non-blocking */
    CHECK(plat_sendto(a, "ping", 4, LO, pb) == 4);
    CHECK(wait_for(b, PLAT_READ, 1000) & PLAT_READ);
    n = plat_recvfrom(b, buf, sizeof buf, &fip, &fport);
    CHECK(n == 4 && !memcmp(buf, "ping", 4) && fip == LO && fport == pa);
    /* the same port twice: the second bind must fail (games need the port) */
    c = plat_udp_open(pb, NULL);
    CHECK(c == PLAT_BADSOCK);
    if (c != PLAT_BADSOCK)
        plat_close(c);
    /* send to a closed port, then make sure the socket still works */
    plat_close(b);
    CHECK(plat_sendto(a, "x", 1, LO, pb) >= PLAT_AGAIN);
    plat_sleep_ms(50);
    CHECK(plat_recvfrom(a, buf, sizeof buf, &fip, &fport) == PLAT_AGAIN);
    b = plat_udp_open(0, &pb);
    CHECK(plat_sendto(b, "ok", 2, LO, pa) == 2);
    CHECK(wait_for(a, PLAT_READ, 1000) & PLAT_READ);
    CHECK(plat_recvfrom(a, buf, sizeof buf, &fip, &fport) == 2);
    plat_close(a);
    plat_close(b);
}

static void test_tcp(void)
{
    uint16_t port;
    native_sock l = listener(&port), acc;
    plat_sock c = plat_tcp_connect(LO, port);
    char buf[16384];
    static char big[16384];
    long n, total;
    int i;

    CHECK(c != PLAT_BADSOCK);
    CHECK(wait_for(c, PLAT_WRITE, 2000) & PLAT_WRITE);
    CHECK(plat_connect_error(c) == 0);
    acc = accept(l, NULL, NULL);
    CHECK(plat_recv(c, buf, sizeof buf) == PLAT_AGAIN);
    /* both ways, more than one segment */
    for (i = 0; i < (int)sizeof big; i++)
        big[i] = (char)(i * 7);
    total = 0;
    while (total < (long)sizeof big) {
        n = plat_send(c, big + total, sizeof big - (size_t)total);
        if (n > 0)
            total += n;
        else if (!(wait_for(c, PLAT_WRITE, 1000) & PLAT_WRITE))
            break;
    }
    CHECK(total == (long)sizeof big);
    total = 0;
    while (total < (long)sizeof big) {
        int r = recv(acc, buf + total, (int)(sizeof buf - (size_t)total), 0);
        if (r <= 0)
            break;
        total += r;
    }
    CHECK(total == (long)sizeof big && !memcmp(buf, big, sizeof big));
    send(acc, "back", 4, 0);
    CHECK(wait_for(c, PLAT_READ, 1000) & PLAT_READ);
    CHECK(plat_recv(c, buf, sizeof buf) == 4);
    /* half close: the far end sees end of stream, and can still send */
    plat_shutdown_wr(c);
    CHECK(recv(acc, buf, sizeof buf, 0) == 0);
    send(acc, "late", 4, 0);
    CHECK(wait_for(c, PLAT_READ, 1000) & PLAT_READ);
    CHECK(plat_recv(c, buf, sizeof buf) == 4);
    close_native(acc);
    CHECK(wait_for(c, PLAT_READ, 1000) & PLAT_READ);
    CHECK(plat_recv(c, buf, sizeof buf) == 0);
    plat_close(c);

    /* refused: the poll wakes up and the error is reported */
    close_native(l);
    c = plat_tcp_connect(LO, port);
    if (c != PLAT_BADSOCK) {
        int got = wait_for(c, PLAT_WRITE, 3000);
        CHECK(got != 0);
        CHECK(plat_connect_error(c) != 0);
        plat_close(c);
    }
}

/* the server side the inbound game ports use */
static void test_tcp_listen(void)
{
    uint16_t port, cport = 0;
    uint32_t cip = 0;
    native_sock tmp = listener(&port);
    plat_sock l, c, a;
    char buf[8];
    close_native(tmp);                       /* a port nobody holds */
    l = plat_tcp_listen(port);
    CHECK(l != PLAT_BADSOCK);
    CHECK(plat_tcp_listen(port) == PLAT_BADSOCK);   /* busy */
    CHECK(plat_tcp_accept(l, NULL, NULL) == PLAT_BADSOCK);   /* nobody waiting, no block */
    c = plat_tcp_connect(LO, port);
    CHECK(wait_for(l, PLAT_READ, 2000) & PLAT_READ);
    a = plat_tcp_accept(l, &cip, &cport);
    CHECK(a != PLAT_BADSOCK);
    CHECK(cip == LO && cport != 0);
    CHECK(wait_for(c, PLAT_WRITE, 2000) & PLAT_WRITE);
    CHECK(plat_send(c, "game", 4) == 4);
    CHECK(wait_for(a, PLAT_READ, 1000) & PLAT_READ);
    CHECK(plat_recv(a, buf, sizeof buf) == 4 && !memcmp(buf, "game", 4));
    CHECK(plat_recv(a, buf, sizeof buf) == PLAT_AGAIN);   /* non-blocking */
    plat_close(c);
    plat_close(a);
    plat_close(l);
}

static void test_icmp(void)
{
    plat_sock s = plat_icmp_open();
    uint8_t req[16] = { 8, 0, 0, 0, 0x12, 0x34, 0, 7, 'd', 'r', 'e', 'a', 'm', 'c', 'a', 's' };
    uint8_t buf[256];
    uint32_t ip = 0;
    uint16_t port;
    long n = -1;
    uint64_t end;
    if (s == PLAT_BADSOCK) {
        printf("  ping: not available here (Linux: net.ipv4.ping_group_range), skipped\n");
        skipped++;
        return;
    }
    {
        /* a ping socket wants the checksum filled in on some systems */
        uint32_t sum = 0;
        int i;
        for (i = 0; i < 16; i += 2)
            sum += (uint32_t)(req[i] << 8 | req[i + 1]);
        while (sum >> 16)
            sum = (sum & 0xFFFF) + (sum >> 16);
        req[2] = (uint8_t)(~sum >> 8);
        req[3] = (uint8_t)~sum;
    }
    CHECK(plat_sendto(s, req, sizeof req, LO, 0) == (long)sizeof req);
    end = plat_now_ms() + 3000;
    while (plat_now_ms() < end) {
        if (!(wait_for(s, PLAT_READ, 200) & PLAT_READ))
            continue;
        n = plat_recvfrom(s, buf, sizeof buf, &ip, &port);
        if (n >= 8 && buf[0] == 0)
            break;
    }
    CHECK(n == (long)sizeof req && buf[0] == 0 && ip == LO);
    CHECK(n >= 16 && buf[6] == 0 && buf[7] == 7 && !memcmp(buf + 8, "dreamcas", 8));
    plat_close(s);
}

static void test_serial_and_stop(void)
{
    char err[160] = "";
#ifdef _WIN32
    plat_serial *s = plat_serial_open("COM199", 57600, err, sizeof err);
#else
    plat_serial *s = plat_serial_open("/dev/does-not-exist", 57600, err, sizeof err);
#endif
    CHECK(s == NULL && err[0]);
    if (s)
        plat_serial_close(s);

    plat_stop_watch(0);
    CHECK(!plat_stop_requested());
    plat_request_stop();
    CHECK(plat_stop_requested());
    plat_stop_clear();
    CHECK(!plat_stop_requested());
}

static int carrier_val;
static int fake_carrier(void *ctx)
{
    return *(int *)ctx;
}

/* the softmodem's byte path: a socket pair, one end seen as a serial port */
static void test_sockpair_serial(void)
{
    plat_sock sp[2];
    plat_serial *ser;
    uint8_t big[100000], buf[4096];
    long n, total;
    int got = 0;
    size_t i;
    if (plat_sockpair(sp) != 0) {
        CHECK(!"plat_sockpair failed");   /* (sandbox?) nothing below can work */
        return;
    }
    ser = plat_serial_from_sock(sp[0], fake_carrier, &carrier_val);
    CHECK(ser != NULL);
    if (!ser)
        return;
    CHECK(plat_serial_read(ser, buf, sizeof buf) == PLAT_AGAIN);     /* non-blocking, nothing yet */
    carrier_val = 1;
    CHECK(plat_serial_carrier(ser) == 1);
    carrier_val = 0;
    CHECK(plat_serial_carrier(ser) == 0);
    /* softmodem -> link */
    CHECK(plat_send(sp[1], "\x7e\xff\x03", 3) == 3);
    CHECK(plat_poll_serial(NULL, 0, ser, PLAT_READ, &got, 1000) >= 1 && (got & PLAT_READ));
    CHECK(plat_serial_read(ser, buf, sizeof buf) == 3 && !memcmp(buf, "\x7e\xff\x03", 3));
    /* link -> softmodem: a lot, in non-blocking pieces, nothing lost or reordered */
    for (i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)(i * 7 + i / 251);
    total = 0;
    {
        long recvd = 0;
        static uint8_t back[sizeof big];
        uint64_t deadline = plat_now_ms() + 10000;    /* stuck both ways: fail, don't hang */
        while (recvd < (long)sizeof big && plat_now_ms() < deadline) {
            if (total < (long)sizeof big) {
                n = plat_serial_write(ser, big + total, sizeof big - (size_t)total);
                CHECK(n > 0 || n == PLAT_AGAIN);
                if (n > 0)
                    total += n;
            }
            n = plat_recv(sp[1], back + recvd, sizeof big - (size_t)recvd);
            if (n > 0)
                recvd += n;
            else if (n != PLAT_AGAIN)
                break;
        }
        CHECK(recvd == (long)sizeof big && !memcmp(back, big, sizeof big));
    }
    /* the softmodem's end closing reads as an error, not as "no data" */
    plat_close(sp[1]);
    CHECK(plat_poll_serial(NULL, 0, ser, PLAT_READ, &got, 1000) >= 1 && (got & PLAT_READ));
    CHECK(plat_serial_read(ser, buf, sizeof buf) == PLAT_ERR);
    plat_serial_close(ser);
    /* no carrier callback: unknown */
    CHECK(plat_sockpair(sp) == 0);
    ser = plat_serial_from_sock(sp[0], NULL, NULL);
    CHECK(plat_serial_carrier(ser) == -1);
    plat_serial_close(ser);
    plat_close(sp[1]);
}

#ifdef _WIN32
static void test_firewall(void)
{
    static const char me[] = "C:\\Dream Dial\\dreamdial-core.exe";
#define APP "App=C:\\dream dial\\DREAMDIAL-CORE.EXE|Name=x|"
    CHECK(plat_firewall_rule("v2.30|Action=Allow|Active=TRUE|Dir=In|" APP, me, 17) == PLAT_FW_FINE);
    CHECK(plat_firewall_rule("v2.30|Action=Allow|Active=TRUE|Dir=In|Protocol=17|Profile=Private|" APP, me, 17) ==
          PLAT_FW_PRIVATE);
    CHECK(plat_firewall_rule("v2.30|Action=Allow|Active=TRUE|Dir=In|Protocol=17|Profile=Private|Profile=Public|" APP, me,
                             17) == PLAT_FW_FINE);
    CHECK(plat_firewall_rule("v2.30|Action=Allow|Active=TRUE|Dir=In|Protocol=6|" APP, me, 17) == PLAT_FW_ASK);
    CHECK(plat_firewall_rule("v2.30|Action=Block|Active=TRUE|Dir=In|Protocol=17|Profile=Public|" APP, me, 17) ==
          PLAT_FW_BLOCKED);
    CHECK(plat_firewall_rule("v2.30|Action=Block|Active=FALSE|Dir=In|" APP, me, 17) == PLAT_FW_ASK);
    CHECK(plat_firewall_rule("v2.30|Action=Allow|Active=TRUE|Dir=Out|" APP, me, 17) == PLAT_FW_ASK);
    CHECK(plat_firewall_rule("v2.30|Action=Allow|Active=TRUE|Dir=In|LPort=5060|Protocol=17|" APP, me, 17) == PLAT_FW_ASK);
    CHECK(plat_firewall_rule("v2.30|Action=Allow|Active=TRUE|Dir=In|App=C:\\other.exe|", me, 17) == PLAT_FW_ASK);
    CHECK(plat_firewall_rule("", me, 17) == PLAT_FW_ASK);
}
#endif

#ifndef _WIN32
/* a USB modem that is unplugged: the read says so instead of "nothing yet" */
static void test_unplugged(void)
{
    char err[200], b[8];
    int fd = posix_openpt(O_RDWR | O_NOCTTY), got = 0;
    plat_serial *s;
    CHECK(fd >= 0 && grantpt(fd) == 0 && unlockpt(fd) == 0);
    s = plat_serial_open(ptsname(fd), 57600, err, sizeof err);
    CHECK(s != NULL);
    if (!s)
        return;
    CHECK(plat_serial_read(s, b, sizeof b) == PLAT_AGAIN || plat_serial_read(s, b, sizeof b) == 0);
    CHECK(write(fd, "OK", 2) == 2);
    plat_poll_serial(NULL, 0, s, PLAT_READ, &got, 1000);
    CHECK((got & PLAT_READ) && plat_serial_read(s, b, sizeof b) == 2);
    close(fd);
    got = 0;
    plat_poll_serial(NULL, 0, s, PLAT_READ, &got, 1000);
    CHECK((got & PLAT_READ) && plat_serial_read(s, b, sizeof b) == PLAT_ERR);
    plat_serial_close(s);
}
#endif

int main(void)
{
    CHECK(plat_init() == 0);
    test_clock();
    test_clock_threads();
    test_udp();
    test_tcp();
    test_tcp_listen();
    test_sockpair_serial();
    test_icmp();
    test_serial_and_stop();
#ifdef _WIN32
    test_firewall();
#else
    test_unplugged();
#endif
    printf("test_plat: %d checks, %d failed%s\n", checks, failures, skipped ? " (ping skipped)" : "");
    return failures != 0;
}
