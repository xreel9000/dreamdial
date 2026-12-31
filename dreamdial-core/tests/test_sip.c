/* SPDX-License-Identifier: MPL-2.0 */
/* test_sip.c - sip.c against a fake phone adapter (ATA) on loopback: real
 * UDP sockets, the SIP messages an SPA112 sends, and RTP audio both ways. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/app/log.h"
#include "../src/modem/sip.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define LO 0x7F000001u

static sip_t S;
static plat_sock ata_sip, ata_rtp;
static uint16_t ata_sip_port, ata_rtp_port;
static char last[8][SIP_MAX_MSG + 1];   /* what the fake ATA received, newest last */
static int nlast;

static void quiet(void *ctx, int level, const char *msg)
{
    (void)ctx;
    if (getenv("SIP_TEST_LOG"))
        fprintf(stderr, "  [%d] %s\n", level, msg);
}

/* run our server and collect what reaches the fake ATA's SIP port, for ms */
static void pump(int ms)
{
    uint64_t end = plat_now_ms() + (uint64_t)ms;
    for (;;) {
        plat_pollent e[4];
        int t = 5;
        size_t n = sip_poll_fill(&S, e, 3, &t);
        uint64_t now = plat_now_ms();
        e[n].s = ata_sip;
        e[n].want = PLAT_READ;
        e[n].got = 0;
        plat_poll(e, n + 1, t < 0 ? 0 : t);
        sip_poll_done(&S, e, n, plat_now_ms());
        if (e[n].got & PLAT_READ) {
            char buf[SIP_MAX_MSG + 1];
            long r;
            uint32_t ip;
            uint16_t port;
            while ((r = plat_recvfrom(ata_sip, buf, SIP_MAX_MSG, &ip, &port)) > 0) {
                buf[r] = 0;
                if (nlast == 8) {
                    memmove(last, last + 1, sizeof last[0] * 7);
                    nlast = 7;
                }
                memcpy(last[nlast++], buf, (size_t)r + 1);
            }
        }
        if (now >= end)
            break;
    }
}

static void ata_send(const char *msg)
{
    plat_sendto(ata_sip, msg, strlen(msg), LO, S.port);
}

/* the newest message that starts with prefix, or NULL */
static const char *got(const char *prefix)
{
    int i;
    for (i = nlast - 1; i >= 0; i--)
        if (!strncmp(last[i], prefix, strlen(prefix)))
            return last[i];
    return NULL;
}

static int count(const char *prefix)
{
    int i, c = 0;
    for (i = 0; i < nlast; i++)
        c += !strncmp(last[i], prefix, strlen(prefix));
    return c;
}

static void clear(void)
{
    nlast = 0;
}

static char *invite_msg(const char *callid, const char *codecs, int with_to_tag)
{
    static char m[2048];
    char body[512];
    snprintf(body, sizeof body,
             "v=0\r\no=- 5 5 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
             "m=audio %u RTP/AVP %s\r\na=rtpmap:0 PCMU/8000\r\na=ptime:20\r\n", (unsigned)ata_rtp_port, codecs);
    snprintf(m, sizeof m,
             "INVITE sip:1234@127.0.0.1:%u SIP/2.0\r\n"
             "Via: SIP/2.0/UDP 127.0.0.1:%u;branch=z9hG4bK-%s;rport\r\n"
             "From: \"Dreamcast\" <sip:dc@127.0.0.1>;tag=atatag1\r\n"
             "To: <sip:1234@127.0.0.1>%s\r\n"
             "Call-ID: %s\r\nCSeq: 101 INVITE\r\nMax-Forwards: 70\r\n"
             "Contact: <sip:dc@127.0.0.1:%u>\r\nContent-Type: application/sdp\r\n"
             "User-Agent: Cisco/SPA112-1.4.1\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)S.port, (unsigned)ata_sip_port, callid, with_to_tag ? ";tag=ours" : "", callid,
             (unsigned)ata_sip_port, (unsigned)strlen(body), body);
    return m;
}

static void simple(const char *method, const char *callid, const char *to_tag)
{
    char m[1024];
    snprintf(m, sizeof m,
             "%s sip:1234@127.0.0.1 SIP/2.0\r\nVia: SIP/2.0/UDP 127.0.0.1:%u;branch=z9hG4bK-%s-%s\r\n"
             "From: <sip:dc@127.0.0.1>;tag=atatag1\r\nTo: <sip:1234@127.0.0.1>%s%s\r\n"
             "Call-ID: %s\r\nCSeq: 101 %s\r\nContent-Length: 0\r\n\r\n",
             method, (unsigned)ata_sip_port, method, callid, to_tag ? ";tag=" : "", to_tag ? to_tag : "", callid,
             method);
    ata_send(m);
}

static void rtp_pkt(uint16_t seq, uint32_t ts, const uint8_t *payload, size_t n, int pt)
{
    uint8_t p[12 + 400];
    p[0] = 0x80;
    p[1] = (uint8_t)pt;
    p[2] = (uint8_t)(seq >> 8);
    p[3] = (uint8_t)seq;
    p[4] = (uint8_t)(ts >> 24);
    p[5] = (uint8_t)(ts >> 16);
    p[6] = (uint8_t)(ts >> 8);
    p[7] = (uint8_t)ts;
    memset(p + 8, 0x42, 4);
    memcpy(p + 12, payload, n);
    plat_sendto(ata_rtp, p, 12 + n, LO, S.rtp_port);
}

static void test_register_options(void)
{
    char m[512];
    clear();
    snprintf(m, sizeof m,
             "REGISTER sip:127.0.0.1 SIP/2.0\r\nv: SIP/2.0/UDP 127.0.0.1:%u;branch=z9hG4bK-r1\r\n"
             "f: <sip:dc@127.0.0.1>;tag=r1\r\nt: <sip:dc@127.0.0.1>\r\ni: reg-1\r\nCSeq: 1 REGISTER\r\n"
             "m: <sip:dc@127.0.0.1:%u>\r\nExpires: 3600\r\nl: 0\r\n\r\n",
             (unsigned)ata_sip_port, (unsigned)ata_sip_port);
    ata_send(m);
    simple("OPTIONS", "opt-1", NULL);
    ata_send("\r\n\r\n");                               /* keep-alive: no answer */
    pump(100);
    CHECK(count("SIP/2.0 200 OK") == 2);
    CHECK(got("SIP/2.0 200") && strstr(got("SIP/2.0 200"), "Call-ID: "));
    {
        int i, reg = 0;
        for (i = 0; i < nlast; i++)
            if (strstr(last[i], "Call-ID: reg-1") && strstr(last[i], "Expires: 3600") &&
                strstr(last[i], "Via: SIP/2.0/UDP 127.0.0.1"))   /* compact headers understood */
                reg = 1;
        CHECK(reg);
    }
    simple("SUBSCRIBE", "sub-1", NULL);
    pump(50);
    CHECK(got("SIP/2.0 501"));
}

static void test_no_pcmu(void)
{
    clear();
    ata_send(invite_msg("c-alaw", "8 101", 0));
    pump(100);
    CHECK(got("SIP/2.0 488"));
    CHECK(S.state == SIP_IDLE && !S.ev_call);
}

static void test_call(void)
{
    uint8_t audio[50][160], back[160 * 50];
    size_t k, i;
    const char *ok;
    clear();
    ata_send(invite_msg("c-1", "0 101", 0));
    pump(80);
    ok = got("SIP/2.0 200 OK");
    CHECK(got("SIP/2.0 100 Trying") != NULL);
    CHECK(ok != NULL);
    CHECK(S.ev_call && S.state == SIP_ANSWERED && !strcmp(S.number, "1234"));
    if (ok) {
        char want[64];
        snprintf(want, sizeof want, "m=audio %u RTP/AVP 0", (unsigned)S.rtp_port);
        CHECK(strstr(ok, want) && strstr(ok, "c=IN IP4 127.0.0.1") && strstr(ok, "a=rtpmap:0 PCMU/8000"));
        CHECK(strstr(ok, "To: <sip:1234@127.0.0.1>;tag=") && strstr(ok, "Call-ID: c-1") &&
              strstr(ok, "CSeq: 101 INVITE") && strstr(ok, "branch=z9hG4bK-c-1"));
    }
    S.ev_call = 0;
    /* no ACK yet: the 200 OK is sent again after T1 (500 ms) */
    clear();
    pump(700);
    CHECK(count("SIP/2.0 200 OK") >= 1);
    /* the INVITE retransmitted (no To tag) gets the same answer, no second call */
    clear();
    ata_send(invite_msg("c-1", "0 101", 0));
    pump(60);
    CHECK(count("SIP/2.0 200 OK") == 1 && !S.ev_call);
    simple("ACK", "c-1", S.tag);
    pump(30);
    CHECK(S.state == SIP_UP);
    clear();
    pump(1200);
    CHECK(count("SIP/2.0 200 OK") == 0);            /* ACKed: no more retransmits */

    /* a second call while busy */
    clear();
    ata_send(invite_msg("c-2", "0", 0));
    pump(60);
    CHECK(got("SIP/2.0 486") && S.state == SIP_UP);

    /* audio from the ATA: 50 packets, number 10 lost on the way */
    for (k = 0; k < 50; k++)
        for (i = 0; i < 160; i++)
            audio[k][i] = (uint8_t)(k * 5 + i);
    for (k = 0; k < 50; k++) {
        if (k != 10)
            rtp_pkt((uint16_t)(65530 + k), (uint32_t)(4294967000u + k * 160), audio[k], 160, 0);   /* seq + ts wrap */
        if (k == 20)
            rtp_pkt(1, 0, audio[0], 160, 13);       /* a comfort-noise packet: ignored */
    }
    pump(80);
    CHECK(rtp_backlog(&S.rtp) == 50 * 160);
    CHECK(rtp_read(&S.rtp, back, 50 * 160 + 1) == 0);      /* not that many: nothing taken */
    CHECK(rtp_read(&S.rtp, back, 50 * 160) == 50 * 160);
    {
        int same = 1;
        for (k = 0; k < 50; k++)
            for (i = 0; i < 160; i++)
                if (back[k * 160 + i] != (k == 10 ? SIP_SILENCE : audio[k][i]))
                    same = 0;
        CHECK(same);
    }
    CHECK(S.rtp.lost == 1 && S.rtp.late == 0 && S.rtp.cn == 1 && S.rtp.pkts == 49);
    rtp_pkt((uint16_t)(65530 + 30), 0, audio[0], 160, 0);   /* old packet again: late, dropped */
    pump(30);
    CHECK(S.rtp.late == 1 && rtp_backlog(&S.rtp) == 0);

    /* our audio to the ATA: 400 bytes = 2 whole packets, 80 kept for the next */
    {
        uint8_t mine[400], pk[600];
        long r;
        int pkts = 0, okp = 1;
        uint16_t seq0 = 0;
        uint32_t ip;
        uint16_t port;
        for (i = 0; i < 400; i++)
            mine[i] = (uint8_t)(i * 7);
        rtp_write(&S.rtp, mine, 400);
        pump(30);
        while ((r = plat_recvfrom(ata_rtp, pk, sizeof pk, &ip, &port)) > 0) {
            uint16_t seq = (uint16_t)((pk[2] << 8) | pk[3]);
            if (r != 172 || pk[0] != 0x80 || (pk[1] & 0x7F) != 0 || port != S.rtp_port)
                okp = 0;
            if (pkts == 0) {
                seq0 = seq;
                okp &= (pk[1] & 0x80) != 0;          /* marker on the first */
            } else {
                okp &= seq == (uint16_t)(seq0 + pkts) && !(pk[1] & 0x80);
            }
            okp &= !memcmp(pk + 12, mine + 160 * pkts, 160);
            pkts++;
        }
        CHECK(pkts == 2 && okp);
        CHECK(S.rtp.tx_len == 80);
    }

    /* the adapter's own report on our audio (RTCP): a sender report about us, then somebody else's */
    {
        uint8_t p[52 + 32];
        int j;
        memset(p, 0, sizeof p);
        p[0] = 0x81, p[1] = 200, p[3] = 12;
        for (j = 0; j < 4; j++)
            p[28 + j] = (uint8_t)(S.rtp.ssrc >> (24 - 8 * j));
        p[35] = 7;
        p[52] = 0x81, p[53] = 201, p[55] = 7;
        p[60] = (uint8_t)~p[28], p[67] = 99;
        plat_sendto(ata_rtp, p, sizeof p, LO, (uint16_t)(S.rtp_port + 1));
        pump(40);
        CHECK(S.rtp.reports == 1 && S.rtp.peer_lost == 7);
        rtcp_input(&S.rtp, p, 51);                  /* cut off: ignored */
        CHECK(S.rtp.reports == 1);
        p[33] = p[34] = p[35] = 0xFF;               /* -1 */
        rtcp_input(&S.rtp, p, 52);
        CHECK(S.rtp.reports == 2 && S.rtp.peer_lost == -1);
        p[0] = 0x9F;                                /* claims 31 reports, holds one */
        rtcp_input(&S.rtp, p, 52);
        CHECK(S.rtp.reports == 3);
    }

    /* the Dreamcast hangs up */
    clear();
    simple("BYE", "c-1", S.tag);
    pump(60);
    CHECK(got("SIP/2.0 200 OK") != NULL);
    CHECK(S.ev_end && S.state == SIP_IDLE && !strcmp(S.ended_why, "caller hung up"));
    S.ev_end = 0;
}

static void test_we_hang_up(void)
{
    const char *bye;
    clear();
    ata_send(invite_msg("c-3", "0", 0));
    pump(60);
    simple("ACK", "c-3", S.tag);
    pump(30);
    CHECK(S.state == SIP_UP);
    clear();
    sip_hang_up(&S, "we hung up");
    pump(60);
    bye = got("BYE ");
    CHECK(bye != NULL);
    if (bye) {
        char want[96];
        snprintf(want, sizeof want, "BYE sip:dc@127.0.0.1:%u SIP/2.0", (unsigned)ata_sip_port);   /* to its Contact */
        CHECK(!strncmp(bye, want, strlen(want)));
        CHECK(strstr(bye, "Call-ID: c-3") && strstr(bye, "To: \"Dreamcast\" <sip:dc@127.0.0.1>;tag=atatag1"));
        snprintf(want, sizeof want, "From: <sip:1234@127.0.0.1>;tag=%s", S.tag);
        CHECK(strstr(bye, want) != NULL);
        CHECK(strstr(bye, " BYE\r\n") && strstr(bye, "Content-Length: 0"));
    }
    CHECK(S.state == SIP_IDLE && !strcmp(S.ended_why, "we hung up"));
    S.ev_end = S.ev_call = 0;
}

static void test_cancel_and_no_ack(void)
{
    clear();
    ata_send(invite_msg("c-4", "0", 0));
    pump(60);
    simple("CANCEL", "c-4", NULL);
    pump(60);
    CHECK(got("SIP/2.0 487") != NULL);
    CHECK(S.state == SIP_IDLE && !strcmp(S.ended_why, "caller cancelled"));
    S.ev_end = S.ev_call = 0;

    ata_send(invite_msg("c-5", "0", 0));
    pump(60);
    CHECK(S.state == SIP_ANSWERED);
    sip_tick(&S, plat_now_ms() + 40000);           /* 64 x T1 without an ACK */
    CHECK(S.state == SIP_IDLE && !strcmp(S.ended_why, "no ACK from the ATA"));
    S.ev_end = S.ev_call = 0;
}

static void test_reinvite(void)
{
    clear();
    ata_send(invite_msg("c-6", "0", 0));
    pump(60);
    simple("ACK", "c-6", S.tag);
    pump(30);
    clear();
    ata_send(invite_msg("c-6", "18", 1));          /* switch to G.729 (or fax): refused, call stays */
    pump(60);
    CHECK(got("SIP/2.0 488") && S.state == SIP_UP);
    clear();
    ata_send(invite_msg("c-6", "0", 1));           /* same codec, new SDP: accepted */
    pump(60);
    CHECK(got("SIP/2.0 200 OK") && S.state == SIP_UP);
    sip_hang_up(&S, "we hung up");
    S.ev_end = S.ev_call = 0;
}

static void test_parsers(void)
{
    uint32_t ip;
    uint16_t port;
    int pcmu;
    CHECK(sip_parse_ipv4("192.0.2.241", 11, &ip) == 0 && ip == 0xC00002F1u);
    CHECK(sip_parse_ipv4("10.0.0.256", 10, &ip) < 0);
    CHECK(sip_parse_ipv4("10.0.0", 6, &ip) < 0);
    CHECK(sip_parse_ipv4("1.2.3.4.5", 9, &ip) < 0);
    CHECK(sip_parse_ipv4("0001.2.3.4", 10, &ip) < 0);
    CHECK(sip_parse_sdp("v=0\r\nc=IN IP4 192.0.2.241\r\nm=audio 16384 RTP/AVP 18 0 101\r\n", &ip, &port, &pcmu) == 0 &&
          ip == 0xC00002F1u && port == 16384 && pcmu);
    CHECK(sip_parse_sdp("c=IN IP4 1.1.1.1\nm=audio 4000 RTP/AVP 8 100\n", &ip, &port, &pcmu) == 0 && !pcmu);
    /* media-level c= overrides; a second stream is ignored */
    CHECK(sip_parse_sdp("c=IN IP4 1.1.1.1\r\nm=audio 4000 RTP/AVP 0\r\nc=IN IP4 2.2.2.2\r\n"
                        "m=video 5000 RTP/AVP 0\r\nc=IN IP4 3.3.3.3\r\n", &ip, &port, &pcmu) == 0 &&
          ip == 0x02020202u && port == 4000);
    CHECK(sip_parse_sdp("m=audio 4000 RTP/AVP 0\r\n", &ip, &port, &pcmu) < 0);     /* no address */
    CHECK(sip_parse_sdp("c=IN IP4 1.1.1.1\r\nm=audio 99999 RTP/AVP 0\r\n", &ip, &port, &pcmu) < 0);
    CHECK(sip_parse_sdp("", &ip, &port, &pcmu) < 0);
}

/* random and mangled input never crashes (sanitizer builds catch overruns) */
static void test_garbage(void)
{
    uint8_t buf[SIP_MAX_MSG + 100];
    char *base = invite_msg("g-1", "0", 0);
    size_t blen = strlen(base), i;
    uint32_t r = 7;
    int round;
    for (round = 0; round < 3000; round++) {
        size_t n = blen;
        memcpy(buf, base, blen);
        for (i = 0; i < 12; i++) {
            r = r * 1103515245u + 12345u;
            buf[(r >> 8) % blen] = (uint8_t)(r >> 20);
        }
        r = r * 1103515245u + 12345u;
        if (round % 3 == 0)
            n = (r >> 8) % blen;
        sip_input(&S, buf, n, LO, ata_sip_port, plat_now_ms());
        if (S.state != SIP_IDLE)
            sip_hang_up(&S, "garbage test");
        rtp_input(&S.rtp, buf, n % 300, plat_now_ms());
    }
    sip_input(&S, buf, sizeof buf, LO, ata_sip_port, plat_now_ms());   /* too big: dropped */
    CHECK(S.state == SIP_IDLE);
    S.ev_end = S.ev_call = 0;
    rtp_flush(&S.rtp);
}

/* the receive timeline, packet by packet: follows the timestamps and the size of the
 * packet before, not only sequence gaps */
static void feed(rtp_t *r, uint16_t seq, uint32_t ts, uint32_t ssrc, size_t n)
{
    uint8_t p[12 + 400];
    memset(p, 0x55, sizeof p);
    p[0] = 0x80; p[1] = SIP_PCMU;
    p[2] = (uint8_t)(seq >> 8); p[3] = (uint8_t)seq;
    p[4] = (uint8_t)(ts >> 24); p[5] = (uint8_t)(ts >> 16); p[6] = (uint8_t)(ts >> 8); p[7] = (uint8_t)ts;
    p[8] = (uint8_t)(ssrc >> 24); p[9] = (uint8_t)(ssrc >> 16); p[10] = (uint8_t)(ssrc >> 8); p[11] = (uint8_t)ssrc;
    rtp_input(r, p, 12 + n, 1000);
}

static void test_rtp_timeline(void)
{
    static rtp_t r;
    char rep[512];
    memset(&r, 0, sizeof r);
    feed(&r, 1, 1000, 7, 160);
    feed(&r, 2, 1160, 7, 80);                   /* size changes: still on time */
    feed(&r, 3, 1240, 7, 160);                  /* follows the 80-sample packet: no gap */
    CHECK(r.appended == 400 && r.concealed == 0 && r.ts_jumps == 0);
    feed(&r, 5, 1560, 7, 160);                  /* one packet lost: 160 filled */
    CHECK(r.lost == 1 && r.concealed == 160 && r.appended == 720 && r.ts_jumps == 0);
    feed(&r, 6, 1800, 7, 160);                  /* next seq, but 80 samples missing */
    CHECK(r.concealed == 240 && r.ts_jumps == 1 && r.appended == 960);
    feed(&r, 7, 1900, 7, 160);                  /* overlaps the one before: nothing filled */
    CHECK(r.ts_jumps == 2 && r.concealed == 240);
    feed(&r, 8, 1900 + 160 + 4000, 7, 160);     /* 500 ms missing (a jump too): 200 ms filled, the rest skipped */
    CHECK(r.concealed == 240 + 1600 && r.skipped == 2400);
    feed(&r, 8, 9999, 7, 160);                  /* duplicate: dropped, counted */
    CHECK(r.late == 1 && r.discarded == 160);
    {
        unsigned long before = r.concealed;
        feed(&r, 500, 123456789, 99, 160);      /* a new stream (SSRC): no gap filled */
        CHECK(r.restarts == 1 && r.concealed == before);
        feed(&r, 501, 123456789 + 160 + 80000, 99, 160);   /* 10 s jump, same stream: a restart */
        CHECK(r.restarts == 2 && r.concealed == before);
        feed(&r, 502, 123456789 + 320 + 80000, 99, 160);
        CHECK(r.concealed == before && r.ts_jumps == 3);
    }
    r.tx_err = 3;
    rtp_report(&r, rep, sizeof rep);
    CHECK(strstr(rep, "tx 0 pkts, 3 failed") != NULL && strstr(rep, "stream restarts 2") != NULL);
}

int main(void)
{
    plat_init();
    dpc_log_set_sink(quiet, NULL);
    ata_sip = plat_udp_open(0, &ata_sip_port);
    ata_rtp = plat_udp_open(0, &ata_rtp_port);
    {
        uint16_t rp;
        plat_sock t = plat_udp_open(0, &rp);       /* a free port for our audio */
        plat_close(t);
        CHECK(sip_open(&S, 0, rp, LO) == 0);
    }
    test_parsers();
    test_rtp_timeline();
    test_register_options();
    test_no_pcmu();
    test_call();
    test_we_hang_up();
    test_cancel_and_no_ack();
    test_reinvite();
    test_garbage();
    sip_close(&S);
    printf("test_sip: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
