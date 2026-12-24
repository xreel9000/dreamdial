/* SPDX-License-Identifier: MPL-2.0 */
/* test_dcnet.c - dcnet.c against a pretend DCNet on 127.0.0.x. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/app/log.h"
#include "../src/net/dcnet.h"
#include "../src/net/hdlc.h"

static plat_sock test_udp_on(uint32_t ip, uint16_t port);
static plat_sock test_udp_fix(plat_sock old, uint32_t ip, uint16_t *port);

static int checks, failed;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static char LOGS[16384];
void dpc_log(int level, const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(LOGS);
    (void)level;
    va_start(ap, fmt);
    vsnprintf(LOGS + n, sizeof LOGS - n, fmt, ap);
    va_end(ap);
    n = strlen(LOGS);
    snprintf(LOGS + n, sizeof LOGS - n, "\n");
}
void dpc_fix(const char *fmt, ...) { dpc_log(0, "-> %s", fmt); }
void link_log_end(link_end_t why, uint64_t up_at) { dpc_log(0, "end %d up %d", (int)why, up_at != 0); }

#define IP1 0x7F000001u
#define IP2 0x7F000002u
static struct {
    uint16_t info, ppp;
    int no_tcp, close_early, refuse;
    volatile int quit, on2, conns;
    size_t got;
    int bad;
} F;

/* 127.0.0.1 lists itself (slow) and 127.0.0.2 (fast); PPP is an echo + an IPCP ack */
static size_t frame(uint8_t *out, const uint8_t *p, size_t n) { return hdlc_encode(p, n, 0xFFFFFFFFu, out, 4096); }

static void server(void *ctx)
{
    plat_sock ls = PLAT_BADSOCK, c = PLAT_BADSOCK, u1 = *(plat_sock *)ctx, u2 = ((plat_sock *)ctx)[1];
    plat_sock us[2];
    uint64_t late_at = 0;
    uint8_t late[13];
    uint32_t late_ip = 0;
    uint16_t late_port = 0;
    us[0] = u1;
    us[1] = u2;
    ls = ((plat_sock *)ctx)[2];
    while (!F.quit) {
        uint8_t m[2048];
        uint32_t ip;
        uint16_t port;
        int i;
        long r;
        for (i = 0; i < 2; i++)
            while ((r = plat_recvfrom(us[i], m, sizeof m, &ip, &port)) >= 0) {
                static const uint8_t list[] = { 1, 0xC0, 0x15, 0xDC, 3, 127, 0, 0, 1, 4, 'S', 'l', 'o', 'w',
                                                127, 0, 0, 2, 4, 'F', 'a', 's', 't' };
                if (r == 5 && m[4] == 3)
                    plat_sendto(us[i], list, sizeof list, ip, port);
                else if (r == 13 && m[4] == 1) {
                    m[4] = 2;
                    if (i == 0) {               /* 60 ms away */
                        memcpy(late, m, 13);
                        late_ip = ip;
                        late_port = port;
                        late_at = plat_now_ms() + 60;
                    } else
                        plat_sendto(us[i], m, 13, ip, port);
                }
            }
        if (late_at && plat_now_ms() >= late_at) {
            late_at = 0;
            plat_sendto(u1, late, 13, late_ip, late_port);
        }
        if (ls != PLAT_BADSOCK && c == PLAT_BADSOCK && (c = plat_tcp_accept(ls, &ip, &port)) != PLAT_BADSOCK) {
            uint8_t o[4096];
            static const uint8_t ack[] = { 0xFF, 3, 0x80, 0x21, 2, 1, 0, 4 };
            static const uint8_t nak[] = { 0xFF, 3, 0xC2, 0x23, 4, 1, 0, 4 };
            size_t n = F.refuse ? frame(o, nak, sizeof nak) : frame(o, ack, sizeof ack);
            F.conns++;
            F.on2 = plat_sock_local_ip(c) == IP2;
            plat_send(c, o, n);
        }
        if (c != PLAT_BADSOCK) {
            while ((r = plat_recv(c, m, sizeof m)) > 0) {
                long off = 0, w;
                F.got += (size_t)r;
                while (off < r && !F.quit && !F.refuse)
                    if ((w = plat_send(c, m + off, (size_t)(r - off))) > 0)
                        off += w;
                    else
                        plat_sleep_ms(1);
            }
            if (F.close_early && F.got) {
                plat_close(c);
                c = PLAT_BADSOCK;
                ls = PLAT_BADSOCK;
            }
        }
        plat_sleep_ms(1);
    }
    if (c != PLAT_BADSOCK)
        plat_close(c);
}

/* the Dreamcast: an IPCP ack, 60 KB of data (checked when it comes back), then goodbye */
static int carrier = 1, ups, downs;
static int dc_carrier(void *ctx) { (void)ctx; return carrier; }
static void up(void *ctx) { (void)ctx; ups++; }
static void down(void *ctx) { (void)ctx; downs++; }
static char NAMES[256];
static void looked_up(void *ctx, const char *name)
{
    (void)ctx;
    snprintf(NAMES + strlen(NAMES), sizeof NAMES - strlen(NAMES), "%s;", name);
}

/* a DNS message for a.bc in UDP and IPv4, after pre (the PPP protocol) */
static size_t lookup(uint8_t *p, const uint8_t *pre, size_t npre, int port, int answer)
{
    static const uint8_t q[] = { 0, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 'a', 2, 'b', 'c', 0, 0, 1, 0, 1 };
    memset(p, 0, npre + 28);
    memcpy(p, pre, npre);
    p[npre] = 0x45;
    p[npre + 9] = 17;
    p[npre + 23] = (uint8_t)port;
    memcpy(p + npre + 28, q, sizeof q);
    if (answer)
        p[npre + 30] |= 0x80;
    return npre + 28 + sizeof q;
}

typedef struct { plat_sock s; int bye, drop; size_t back; } dc_t;
static void dreamcast(void *ctx)
{
    dc_t *d = ctx;
    static const uint8_t ack[] = { 0x80, 0x21, 2, 1, 0, 4 }, term[] = { 0xFF, 3, 0xC0, 0x21, 5, 1, 0, 4 };
    uint8_t o[4096], in[2048];
    size_t n = frame(o, ack, sizeof ack), sent = 0, skip = 0;
    uint64_t until = plat_now_ms() + 8000;
    static const uint8_t sack[] = { 0xFF, 3, 0x80, 0x21, 2, 1, 0, 4 };
    skip = n + frame(in, sack, sizeof sack);
    plat_send(d->s, o, n);
    {
        static const uint8_t pre[] = { 0x21 };
        n = lookup(in, pre, 1, 53, 0);
        n = frame(o, in, n);
        skip += n;
        plat_send(d->s, o, n);
    }
    while (plat_now_ms() < until && d->back < skip + 60000) {
        long r, i;
        if (sent < 60000) {
            uint8_t b[500];
            for (i = 0; i < 500; i++)
                b[i] = (uint8_t)((sent + (size_t)i) % 125);        /* never 0x7D / 0x7E */
            r = plat_send(d->s, b, sent + 500 > 60000 ? 60000 - sent : 500);
            if (r > 0)
                sent += (size_t)r;
        }
        while ((r = plat_recv(d->s, in, sizeof in)) > 0)
            for (i = 0; i < r; i++, d->back++)
                if (d->back >= skip && in[i] != (d->back - skip) % 125)
                    F.bad++;
        if (r == 0 || r == PLAT_ERR)
            return;
        plat_sleep_ms(1);
    }
    if (d->bye) {
        uint8_t flag = 0x7E;
        plat_send(d->s, &flag, 1);
        n = frame(o, term, sizeof term);
        plat_send(d->s, o, n);
    } else if (d->drop)
        carrier = 0;
}

static link_end_t call(int bye, const char *number)
{
    link_config_t lc;
    plat_sock sp[2], socks[3] = { PLAT_BADSOCK, PLAT_BADSOCK, PLAT_BADSOCK };
    plat_serial *ser;
    plat_thread *a, *b;
    dc_t d;
    link_end_t why;
    memset(&lc, 0, sizeof lc);
    LOGS[0] = 0;
    F.quit = F.on2 = F.conns = F.bad = 0;
    F.got = 0;
    ups = downs = 0;
    carrier = 1;
    socks[0] = plat_udp_open(0, &F.info);
    socks[1] = PLAT_BADSOCK;
    {
        socks[0] = test_udp_fix(socks[0], IP1, &F.info);
        socks[1] = test_udp_on(IP2, F.info);
    }
    socks[2] = F.no_tcp ? PLAT_BADSOCK : plat_tcp_listen_on(0, 0, &F.ppp);
    if (F.no_tcp)
        F.ppp = 1;                                  /* nobody there */
    CHECK(plat_sockpair(sp) == 0);
    ser = plat_serial_from_sock(sp[1], dc_carrier, NULL);
    memset(&d, 0, sizeof d);
    d.s = sp[0];
    d.bye = bye;
    d.drop = !bye;
    lc.dcnet = 1;
    lc.dialled = number;
    lc.dcnet_host = "127.0.0.1";
    lc.dcnet_info_port = F.info;
    lc.dcnet_ppp_port = F.ppp;
    lc.nat.dns_query = looked_up;
    NAMES[0] = 0;
    lc.on_up = up;
    lc.on_down = down;
    a = plat_thread_start(server, socks);
    b = plat_thread_start(dreamcast, &d);
    why = dcnet_run(ser, &lc);
    F.quit = 1;
    plat_serial_close(ser);
    plat_thread_join(b);
    plat_thread_join(a);
    plat_close(sp[0]);
    plat_close(socks[0]);
    plat_close(socks[1]);
    if (socks[2] != PLAT_BADSOCK)
        plat_close(socks[2]);
    if (!F.no_tcp && !F.close_early)
        CHECK(d.back >= 60000);
    return why;
}

int main(void)
{
    static const uint8_t good[] = { 1, 0xC0, 0x15, 0xDC, 3, 10, 1, 2, 3, 3, 'a', 7, 'c', 9, 9, 9, 9, 200, 'x' };
    dcnet_ap ap[4];
    size_t n;
    plat_init();
    CHECK(dcnet_parse_aps(good, sizeof good, ap, 4) == 1);      /* the 2nd one is cut short */
    CHECK(ap[0].ip == 0x0A010203u && !strcmp(ap[0].name, "a?c"));
    CHECK(dcnet_parse_aps(good, sizeof good, ap, 0) == 0);
    for (n = 0; n < sizeof good; n++) {
        int r = dcnet_parse_aps(good, n, ap, 4);
        CHECK(n < 5 ? r == -1 : r == (n >= 13));
    }
    CHECK(dcnet_port_for(NULL) == 7654 && dcnet_port_for("") == 7654 && dcnet_port_for("5551234") == 7654);
    CHECK(dcnet_port_for("005360010001") == 7656 && dcnet_port_for("005360010010") == 7656 && dcnet_port_for("005360010016") == 7656);
    CHECK(dcnet_port_for("005360010000") == 7654 && dcnet_port_for("005360010011") == 7654 &&
          dcnet_port_for("005360010012") == 7654 && dcnet_port_for("005360010017") == 7654 && dcnet_port_for("0053600100011") == 7654);

    {
        static const uint8_t full[] = { 0xFF, 3, 0, 0x21 }, shorter[] = { 0x21 }, ipcp[] = { 0xFF, 3, 0x80, 0x21 };
        uint8_t p[80];
        char name[64];
        size_t len = lookup(p, full, 4, 53, 0);
        CHECK(dcnet_lookup_name(p, len, name, sizeof name) && !strcmp(name, "a.bc"));
        CHECK(!dcnet_lookup_name(p, len, name, 4));                 /* no room */
        for (n = 0; n < len - 4; n++) {                             /* cut before the name ends */
            uint8_t *q = malloc(n + 1);                             /* its own block: the sanitizer sees a read past it */
            memcpy(q, p, n);
            CHECK(!dcnet_lookup_name(q, n, name, sizeof name));
            free(q);
        }
        len = lookup(p, shorter, 1, 53, 0);
        CHECK(dcnet_lookup_name(p, len, name, sizeof name) && !strcmp(name, "a.bc"));
        len = lookup(p, full, 4, 80, 0);
        CHECK(!dcnet_lookup_name(p, len, name, sizeof name));
        len = lookup(p, full, 4, 53, 1);
        CHECK(!dcnet_lookup_name(p, len, name, sizeof name));
        len = lookup(p, ipcp, 4, 53, 0);
        CHECK(!dcnet_lookup_name(p, len, name, sizeof name));
    }

    CHECK(call(1, "5551234") == LINK_END_HANGUP);
    CHECK(F.on2 && F.conns == 1);                               /* the nearer one */
    CHECK(strstr(LOGS, "DCNet server: Fast") != NULL);
    CHECK(ups == 1 && downs == 1 && !F.bad);
    CHECK(!strcmp(NAMES, "a.bc;"));                             /* Dreamcast Now hears of it */
    CHECK(call(0, NULL) == LINK_END_CARRIER && ups == 1 && downs == 1 && !F.bad);      /* the line dropped */
    F.close_early = 1;
    CHECK(call(1, "") == LINK_END_DCNET);
    F.refuse = 1;
    CHECK(call(1, "") == LINK_END_DCNET_LOGIN && !ups && strstr(LOGS, "refused the login") != NULL);
    F.refuse = 0;
    F.close_early = 0;
    F.no_tcp = 1;
    CHECK(call(0, "") == LINK_END_NO_DCNET && !ups && !downs);
    CHECK(strstr(LOGS, "DCNet doesn't answer") != NULL);
    if (failed)
        printf("%s", LOGS);
    printf("test_dcnet: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}

/* UDP on one loopback address (plat_udp_open takes them all) */
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
static plat_sock test_udp_on(uint32_t ip, uint16_t port)
{
    struct sockaddr_in a;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(ip);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) != 0)
        return PLAT_BADSOCK;
    fcntl(s, F_SETFL, O_NONBLOCK);
    return s;
}
static plat_sock test_udp_fix(plat_sock old, uint32_t ip, uint16_t *port)
{
    plat_close(old);
    return test_udp_on(ip, *port);
}
