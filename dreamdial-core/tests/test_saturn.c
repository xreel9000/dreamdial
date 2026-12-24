/* SPDX-License-Identifier: MPL-2.0 */
/* test_saturn.c - saturn.c against a pretend match service, STUN server, game
 * server and other player on 127.0.0.1. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "../src/app/log.h"
#include "../src/net/https.h"
#include "../src/net/saturn.h"

static int checks, failed;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static char LOGS[16384];
static void on_log(void *ctx, int level, const char *msg)
{
    size_t n = strlen(LOGS);
    (void)ctx;
    (void)level;
    snprintf(LOGS + n, sizeof LOGS - n, "%s\n", msg);
}

#define LO 0x7F000001u

/* ---- the pretend internet, one thread ---- */
static struct {
    volatile int quit;
    uint16_t stun, http, tcp, peer, game;   /* ports */
    plat_sock us, uh, ut, up, ug;
    int polls_before_match;                 /* "status" answers "not matched" this often */
    int nobody;                             /* "match" finds nobody */
    int login_ok;
    int peer_sends, lossy, mute;            /* the other player: talks, loses packets, says nothing */
    int no_stun;
    char asked[2048];                       /* the match service's requests */
    uint8_t login[64];
    size_t login_n;
    uint8_t heard[8192];                    /* what the other player got */
    size_t heard_n;
    int pings, pongs, opens;
} W;

static void http_reply(plat_sock c, const char *json)
{
    char m[600];
    int n = snprintf(m, sizeof m, "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: %u\r\nConnection: close\r\n\r\n\n%s",
                     (unsigned)strlen(json) + 1, json);
    plat_send(c, m, (size_t)n);
}

static plat_sock take(plat_sock ls)
{
    uint32_t ip;
    uint16_t port;
    return plat_tcp_accept(ls, &ip, &port);
}

static void world(void *ctx)
{
    plat_sock hc = PLAT_BADSOCK, tc = PLAT_BADSOCK, gc = PLAT_BADSOCK;
    char req[1024];
    size_t rn = 0;
    int polls = 0, logged = 0;
    uint32_t pip = 0;
    uint16_t pport = 0;
    unsigned long seq = 0;
    uint64_t next = 0;
    sat_rx rx;
    char last[4][64];
    (void)ctx;
    memset(&rx, 0, sizeof rx);
    memset(last, 0, sizeof last);
    while (!W.quit) {
        uint8_t m[2048];
        uint32_t ip;
        uint16_t port;
        long r;
        while ((r = plat_recvfrom(W.us, m, sizeof m, &ip, &port)) >= 0)
            if (r == 20 && m[1] == 1 && !W.no_stun) {
                uint8_t a[32] = { 1, 1, 0, 12, 0x21, 0x12, 0xA4, 0x42 };
                uint32_t x = ip ^ 0x2112A442u;
                uint16_t p = port ^ 0x2112;
                memcpy(a + 8, m + 8, 12);
                a[21] = 0x20;
                a[23] = 8;
                a[25] = 1;
                a[26] = (uint8_t)(p >> 8);
                a[27] = (uint8_t)p;
                a[28] = (uint8_t)(x >> 24);
                a[29] = (uint8_t)(x >> 16);
                a[30] = (uint8_t)(x >> 8);
                a[31] = (uint8_t)x;
                plat_sendto(W.us, a, 32, ip, port);
            }
        if (hc == PLAT_BADSOCK && (hc = take(W.uh)) != PLAT_BADSOCK)
            rn = 0;
        if (hc != PLAT_BADSOCK) {
            r = plat_recv(hc, req + rn, sizeof req - 1 - rn);
            if (r > 0) {
                rn += (size_t)r;
                req[rn] = 0;
                if (strstr(req, "\r\n\r\n")) {
                    char yes[160], *e = strchr(req, '\r');
                    *e = 0;
                    snprintf(yes, sizeof yes, "{\"status\":\"%s\",\"opponent ip_address\":[\"127000000001\",\"%u\"]}",
                             strstr(req, "action=match") ? "found opponent" : "matched", W.peer);
                    if (strlen(W.asked) + rn < sizeof W.asked) {
                        strcat(W.asked, req);
                        strcat(W.asked, "\n");
                    }
                    if ((strstr(req, "action=status") && polls++ >= W.polls_before_match) ||
                        (strstr(req, "action=match") && !W.nobody))
                        http_reply(hc, yes);
                    else
                        http_reply(hc, "{\"status\":\"match not found\",\"opponent ip_address\":\"None\"}");
                    plat_shutdown_wr(hc);
                    plat_sleep_ms(5);
                    plat_close(hc);
                    hc = PLAT_BADSOCK;
                }
            } else if (r != PLAT_AGAIN) {
                plat_close(hc);
                hc = PLAT_BADSOCK;
            }
        }
        if (tc == PLAT_BADSOCK)
            tc = take(W.ut);
        if (tc != PLAT_BADSOCK && (r = plat_recv(tc, m, sizeof m)) != PLAT_AGAIN) {
            if (r == 7 && !memcmp(m, "readyip", 7))
                plat_send(tc, "g2gip", 5);
            else {
                plat_close(tc);
                tc = PLAT_BADSOCK;
            }
        }
        /* the game's server: login, then an echo */
        if (gc == PLAT_BADSOCK && (gc = take(W.ug)) != PLAT_BADSOCK)
            logged = 0;
        if (gc != PLAT_BADSOCK && (r = plat_recv(gc, m, sizeof m)) != PLAT_AGAIN) {
            if (r <= 0) {
                plat_close(gc);
                gc = PLAT_BADSOCK;
            } else if (!logged) {
                uint8_t ok = (uint8_t)W.login_ok;
                memcpy(W.login, m, (size_t)r < sizeof W.login ? (size_t)r : sizeof W.login);
                W.login_n = (size_t)r;
                logged = 1;
                plat_send(gc, &ok, 1);
            } else
                plat_send(gc, m, (size_t)r);
        }
        /* the other player, written the way the scripts work */
        while ((r = plat_recvfrom(W.up, m, sizeof m, &ip, &port)) >= 0) {
            pip = ip;
            pport = port;
            if (W.mute)
                continue;
            if (r == 10 && !memcmp(m, "PING_SHIRO", 10)) {
                W.pings++;
                plat_sendto(W.up, "PONG_SHIRO", 10, ip, port);
            } else if (r == 10 && !memcmp(m, "PONG_SHIRO", 10))
                W.pongs++;
            else if (r == 10 && !memcmp(m, "OPEN_SHIRO", 10))
                W.opens++;
            else if (sizeof W.heard - W.heard_n > 1024)
                W.heard_n += sat_rx_packet(&rx, m, (size_t)r, W.heard + W.heard_n, sizeof W.heard - W.heard_n);
        }
        if (W.peer_sends && pip && !W.mute && plat_now_ms() >= next && seq < 100) {
            char p[600] = "";
            int k;
            next = plat_now_ms() + 4;
            memmove(last[1], last[0], sizeof last[0] * 3);
            snprintf(last[0], sizeof last[0], "piece%02lu;", seq);
            for (k = 0; k < 4 && k <= (int)seq; k++)
                snprintf(p + strlen(p), sizeof p - strlen(p), "%s%s<dataSplit>%lu", k ? "<packetSplit>" : "", last[k],
                         seq - (unsigned long)k);
            if (!(W.lossy && seq % 5 >= 2 && seq % 5 <= 3)) {       /* two in a row get lost, over and over */
                plat_sendto(W.up, p, strlen(p), pip, pport);
                plat_sendto(W.up, p, strlen(p), pip, pport);
            }
            seq++;
        }
        if (seq == 100 && plat_now_ms() >= next + 20 && W.lossy)
            seq = 101;
        plat_sleep_ms(1);
    }
    if (hc != PLAT_BADSOCK)
        plat_close(hc);
    if (tc != PLAT_BADSOCK)
        plat_close(tc);
    if (gc != PLAT_BADSOCK)
        plat_close(gc);
}

/* ---- the Saturn's end of the line ---- */
static volatile int carrier;
static int ups, downs;
static int get_carrier(void *ctx) { (void)ctx; return carrier; }
static void up(void *ctx) { (void)ctx; ups++; }
static void down(void *ctx) { (void)ctx; downs++; }

typedef struct {
    plat_sock s;
    size_t want;                /* hang up after this many bytes */
    unsigned at_most;           /* or after this long */
    int says_no_carrier;
    char got[8192];
    size_t n;
} saturn_t;

static void saturn(void *ctx)
{
    saturn_t *d = ctx;
    uint64_t until = plat_now_ms() + d->at_most;
    int sent = 0;
    while (plat_now_ms() < until && d->n < d->want) {
        long r = plat_recv(d->s, d->got + d->n, sizeof d->got - 1 - d->n);
        if (r > 0)
            d->n += (size_t)r;
        else if (r != PLAT_AGAIN)
            return;
        if ((ups || d->n) && sent < 40) {       /* 40 x 50 bytes, 0 and 255 included */
            uint8_t b[50];
            int i;
            for (i = 0; i < 50; i++)
                b[i] = (uint8_t)((sent * 50 + i) * 7);
            plat_send(d->s, b, 50);
            sent++;
        }
        plat_sleep_ms(2);
    }
    plat_sleep_ms(100);
    if (d->says_no_carrier)
        plat_send(d->s, "\r\nNO CARRIER\r\n", 14);
    else
        carrier = 0;
}

static saturn_t D;
static link_end_t call(const char *number, size_t want, unsigned at_most)
{
    link_config_t lc;
    saturn_call c;
    plat_sock sp[2];
    plat_serial *ser;
    plat_thread *a, *b;
    link_end_t why;
    memset(&lc, 0, sizeof lc);
    LOGS[0] = 0;
    W.quit = 0;
    W.asked[0] = 0;
    W.heard_n = W.login_n = 0;
    W.pings = W.pongs = W.opens = 0;
    ups = downs = 0;
    carrier = !D.says_no_carrier;
    D.n = 0;
    memset(D.got, 0, sizeof D.got);
    D.want = want;
    D.at_most = at_most;
    CHECK(saturn_parse_number(number, &c) != SAT_NONE);
    CHECK(plat_sockpair(sp) == 0);
    ser = plat_serial_from_sock(sp[1], D.says_no_carrier ? NULL : get_carrier, NULL);
    D.s = sp[0];
    lc.saturn = &c;
    lc.on_up = up;
    lc.on_down = down;
    a = plat_thread_start(world, NULL);
    b = plat_thread_start(saturn, &D);
    why = saturn_run(ser, &lc);
    W.quit = 1;
    plat_serial_close(ser);
    plat_thread_join(b);
    plat_thread_join(a);
    plat_close(sp[0]);
    return why;
}

static int heard_ok(void)
{
    size_t i;
    for (i = 0; i < W.heard_n; i++)
        if (W.heard[i] != (uint8_t)(i * 7))
            return 0;
    return W.heard_n == 2000;
}

static int pieces_ok(const char *got, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        char w[16];
        snprintf(w, sizeof w, "piece%02d;", i);
        if (memcmp(got + i * 8, w, 8))
            return 0;
    }
    return 1;
}

static void test_numbers(void)
{
    static const struct { const char *n; sat_kind k; const char *game; uint32_t ip; } T[] = {
        { "", SAT_NONE, "", 0 }, { "5551234", SAT_NONE, "", 0 }, { "#", SAT_NONE, "", 0 }, { "##", SAT_NONE, "", 0 },
        { "*69", SAT_NONE, "", 0 }, { "#12#", SAT_NONE, "", 0 }, { "0", SAT_WAIT, "", 0 }, { "00", SAT_WAIT, "", 0 },
        { "000", SAT_NONE, "", 0 }, { "#023#", SAT_WAIT, "23", 0 }, { "#123#", SAT_CALL, "23", 0 }, { "#1234#", SAT_NONE, "", 0 },
        { "#1*2*3*4#", SAT_CALL_IP, "", 0x01020304 }, { "#192*168*001*010#", SAT_CALL_IP, "", 0xC0A8010A },
        { "#192168001010#", SAT_CALL_IP, "", 0xC0A8010A }, { "#192168001999#", SAT_NONE, "", 0 },
        { "#1*2*3#", SAT_NONE, "", 0 }, { "#1*2*3*4*5#", SAT_NONE, "", 0 }, { "#1*2*3*256#", SAT_NONE, "", 0 },
        { "#1*2*3*4*1#", SAT_XBAND, "", 0x01020304 }, { "18002071194", SAT_XBAND, "", 0 }, { "#1**3*4#", SAT_NONE, "", 0 },
        { "0352002700", SAT_SERVER, "", 0 }, { "199401", SAT_NONE, "", 0 },
    };
    static const char INI[] = "; words\n[Metadata]\nversion = 5\n[server:199401]\r\nname = Coup\r\nhost = a.example\r\nport = 4821\r\n"
        "shared_secret = S#1;=x\r\n[server:199402]\nname=No port\nhost=b.example\n[server:199407]\nhost = c.example\nport=99\n"
        "shared_secret=q\nhandler = transparent\nppp_fix_delimiters = Yes\n[server:7]\nhost=d\nport=70000\n[server:8]\nhost = e\nport = 8";
    static sat_server sv[8];
    saturn_call c;
    size_t i;
    int n;
    for (i = 0; i < sizeof T / sizeof T[0]; i++) {
        sat_kind k = saturn_parse_number(T[i].n, &c);
        if (k != T[i].k || strcmp(c.game, T[i].game) || (k == SAT_CALL_IP && c.ip != T[i].ip))
            printf("number %s: %d\n", T[i].n, (int)k);
        CHECK(k == T[i].k && !strcmp(c.game, T[i].game) && (k != SAT_CALL_IP || c.ip == T[i].ip));
    }
    CHECK(saturn_parse_number("0352002700", &c) == SAT_SERVER && saturn_is_dreamcast(&c) && c.server->port == 21330);
    CHECK(saturn_parse_number(NULL, &c) == SAT_NONE);
    n = saturn_parse_servers(INI, sizeof INI - 1, sv, 8);
    CHECK(n == 3);
    CHECK(!strcmp(sv[0].code, "199401") && !strcmp(sv[0].host, "a.example") && sv[0].port == 4821 &&
          !strcmp(sv[0].secret, "S#1;=x") && !strcmp(sv[0].magic, "AUTH") && !sv[0].ppp_flags);
    CHECK(!strcmp(sv[1].code, "199407") && !sv[1].magic[0] && sv[1].ppp_flags && sv[1].port == 99);
    CHECK(!strcmp(sv[2].code, "8") && sv[2].port == 8);
    CHECK(saturn_parse_servers(INI, sizeof INI - 1, sv, 1) == 1);
    for (i = 0; i < sizeof INI; i++)
        CHECK(saturn_parse_servers(INI, i, sv, 8) <= 3);
    saturn_set_servers(sv, 3);
    CHECK(saturn_parse_number("199401", &c) == SAT_SERVER && c.server == &sv[0] && !saturn_is_dreamcast(&c));
    saturn_set_servers(NULL, 0);
}

static void test_packets(void)
{
    static const char BAD[] = "aa<dataSplit>7<packetSplit>bb<dataSplit>6x";
    sat_tx t;
    sat_rx r;
    uint8_t p[SAT_PACKET], out[2048], big[SAT_PIECE], sent[4000], got[4000];
    size_t n, i, ns = 0, ng = 0;
    int k;
    memset(&t, 0, sizeof t);
    memset(&r, 0, sizeof r);
    n = sat_tx_add(&t, (const uint8_t *)"ab", 2, p);
    CHECK(n == 14 && !memcmp(p, "ab<dataSplit>0", 14));
    n = sat_tx_add(&t, (const uint8_t *)"c", 1, p);
    CHECK(n == 40 && !memcmp(p, "c<dataSplit>1<packetSplit>ab<dataSplit>0", 40));
    CHECK(sat_rx_packet(&r, p, n, out, sizeof out) == 3 && !memcmp(out, "abc", 3) && r.want == 2 && r.made_up == 1);
    CHECK(sat_rx_packet(&r, p, n, out, sizeof out) == 0);           /* the second copy */
    CHECK(sat_rx_packet(&r, (const uint8_t *)BAD, sizeof BAD - 1, out, sizeof out) == 0);
    CHECK(sat_rx_packet(&r, (const uint8_t *)"zz<dataSplit>9", 14, out, sizeof out) == 2 && r.lost == 7);
    for (i = 0; i <= n; i++)                                        /* cut short anywhere */
        sat_rx_packet(&r, p, i, out, sizeof out);
    /* the biggest packet fits in the scripts' 1024-byte read, with a long number too */
    memset(big, 'x', sizeof big);
    t.seq = 99999999;
    for (i = 0; i < 6; i++)
        n = sat_tx_add(&t, big, sizeof big, p);
    CHECK(n <= SAT_PACKET);
    /* up to 4 of 5 packets lost: nothing missing */
    memset(&t, 0, sizeof t);
    memset(&r, 0, sizeof r);
    for (k = 0; k < 200; k++) {
        uint8_t b[17];
        for (i = 0; i < sizeof b; i++)
            sent[ns++] = b[i] = (uint8_t)plat_random32();
        n = sat_tx_add(&t, b, sizeof b, p);
        if (k % 5 == 4)
            ng += sat_rx_packet(&r, p, n, got + ng, sizeof got - ng);
    }
    CHECK(ng == ns && !memcmp(sent, got, ns) && r.lost == 0);
}

void link_log_end(link_end_t why, uint64_t up_at) { dpc_log(0, "end %d up %d", (int)why, up_at != 0); }

static const char *port_is(uint16_t p)
{
    static char t[20];
    snprintf(t, sizeof t, "&port=%u ", p);
    return t;
}

static uint16_t free_port(void)
{
    uint16_t p = 0;
    plat_sock s = plat_udp_open(0, &p);
    if (s != PLAT_BADSOCK)
        plat_close(s);
    return p;
}

int main(void)
{
    char url[80], err[200];
    saturn_test t;
    static sat_server sv[2];
    link_end_t why;
    uint16_t p2;
    plat_init();
    dpc_log_set_sink(on_log, NULL);
    CHECK(https_init("tests/tls/ca.crt", err, sizeof err) == 1);
    test_numbers();
    test_packets();

    W.us = plat_udp_open(0, &W.stun);
    W.up = plat_udp_open(0, &W.peer);
    W.uh = plat_tcp_listen_local(0, &W.http);
    W.ut = plat_tcp_listen_local(0, &W.tcp);
    W.ug = plat_tcp_listen_local(0, &W.game);
    snprintf(url, sizeof url, "http://127.0.0.1:%u/match_service.php", W.http);
    memset(&t, 0, sizeof t);
    t.match_url = url;
    t.stun_host = "127.0.0.1";
    t.stun_port = W.stun;
    t.tcp_port = W.tcp;
    t.wait_udp = W.peer;                        /* where a direct call's player is */
    t.call_udp = p2 = free_port();
    t.silent_ms = 2500;
    saturn_set_test(&t);

    /* call through the match service */
    W.peer_sends = 1;
    why = call("#123#", 800, 6000);
    CHECK(why == LINK_END_HANGUP && ups == 1 && downs == 1);
    CHECK(D.n == 800 && pieces_ok(D.got, 100) && heard_ok());
    CHECK(strstr(W.asked, "action=match&gameID=23&client_ip=127000000001&key=") && strstr(W.asked, port_is(p2)));
    CHECK(W.opens == 1 && W.pings >= 1);
    CHECK(strstr(LOGS, "Ping to the other player: average"));
    /* packets lost on the way */
    W.lossy = 1;
    why = call("#123#", 800, 3000);
    CHECK(why == LINK_END_HANGUP && D.n >= 776 && pieces_ok(D.got, 97) && strstr(LOGS, " 0 lost"));
    W.lossy = 0;
    /* nobody there */
    W.nobody = 1;
    why = call("#123#", 1, 6000);
    CHECK(why == LINK_END_NO_PLAYER && !ups && !downs && strstr(LOGS, "Nobody is waiting"));
    W.nobody = 0;
    /* a direct call */
    why = call("#127*0*0*1#", 800, 6000);
    CHECK(why == LINK_END_HANGUP && ups == 1 && pieces_ok(D.got, 100) && heard_ok() && !W.asked[0]);
    /* a player that never says anything */
    W.mute = 1;
    why = call("#127*0*0*1#", 1, 8000);
    CHECK(why == LINK_END_NO_PLAYER && !ups && strstr(LOGS, "nothing arrives from them"));
    W.mute = 0;

    /* waiting: the modem's words first, then the game */
    t.wait_udp = p2 = free_port();
    t.tcp_port = free_port();
    saturn_set_test(&t);
    W.polls_before_match = 1;
    why = call("#023#", 815, 9000);
    CHECK(why == LINK_END_HANGUP && ups == 1 && D.n == 815 && !memcmp(D.got, "RING\r\nCONNECT\r\n", 15) && pieces_ok(D.got + 15, 100));
    CHECK(strstr(W.asked, "action=wait&gameID=23") && strstr(W.asked, port_is(p2)) && strstr(W.asked, "action=status"));
    CHECK(!strstr(W.asked, "action=timeout") && heard_ok());
    /* nobody comes: off the list again */
    W.polls_before_match = 1000;
    t.wait_ms = 2500;
    saturn_set_test(&t);
    why = call("#023#", 1, 9000);
    CHECK(why == LINK_END_NO_PLAYER && strstr(W.asked, "action=timeout") && strstr(LOGS, "Nobody called"));
    /* the Saturn hangs up while waiting; its modem only says it in words */
    t.wait_ms = 9000;
    saturn_set_test(&t);
    D.says_no_carrier = 1;
    why = call("#023#", 1, 2200);
    CHECK(why == LINK_END_HANGUP && strstr(W.asked, "action=timeout") && !strstr(LOGS, "Nobody called"));
    D.says_no_carrier = 0;
    /* no internet address, no direct call either */
    W.no_stun = 1;
    t.wait_ms = 1500;
    saturn_set_test(&t);
    CHECK(call("0", 1, 9000) == LINK_END_NO_PLAYER && !W.asked[0]);
    W.no_stun = 0;

    /* a game's server */
    memset(sv, 0, sizeof sv);
    snprintf(sv[0].code, sizeof sv[0].code, "199401");
    snprintf(sv[0].name, sizeof sv[0].name, "Coup");
    snprintf(sv[0].host, sizeof sv[0].host, "127.0.0.1");
    snprintf(sv[0].magic, sizeof sv[0].magic, "AUTH");
    snprintf(sv[0].secret, sizeof sv[0].secret, "s3cret");
    sv[0].port = W.game;
    saturn_set_servers(sv, 1);
    W.login_ok = 1;
    why = call("199401", 2000, 6000);
    CHECK(why == LINK_END_HANGUP && ups == 1 && downs == 1 && D.n == 2000);
    CHECK(W.login_n == 11 && !memcmp(W.login, "AUTH\006s3cret", 11));
    {
        size_t i;
        int ok = 1;
        for (i = 0; i < D.n; i++)
            ok &= (uint8_t)D.got[i] == (uint8_t)(i * 7);
        CHECK(ok);
    }
    W.login_ok = 0;
    CHECK(call("199401", 1, 6000) == LINK_END_NO_SERVER && !ups && strstr(LOGS, "refused the login"));
    sv[0].port = 1;
    CHECK(call("199401", 1, 6000) == LINK_END_NO_SERVER && strstr(LOGS, "doesn't answer"));
    CHECK(call("18002071194", 1, 1000) == LINK_END_NO_PLAYER && strstr(LOGS, "XBAND"));

    if (failed)
        printf("last log:\n%s\nasked:\n%s\n", LOGS, W.asked);
    printf("test_saturn: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
