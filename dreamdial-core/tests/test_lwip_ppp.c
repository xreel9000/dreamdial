/* SPDX-License-Identifier: MPL-2.0 */
/* test_lwip_ppp.c - lwIP's PPP server against a scripted Dreamcast.
 *
 * Checks what dreamdial_engine.py needed from pppd: LCP, PAP with any login,
 * the Dreamcast's address + DNS servers through IPCP, IP both ways, and TCP
 * to an arbitrary internet address ending in our code (the NAT's job). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lwip/init.h"
#include "lwip/ip4_addr.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "netif/ppp/pppos.h"
#include "netif/ppp/vj.h"

#include "../src/util/buf.h"
#include "../src/net/hdlc.h"

static int failures, checks, verbose;
#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ------------------------------------------------------------ lwIP glue */

static u32_t g_now = 1000;
u32_t sys_now(void) { return g_now; }
u32_t sys_jiffies(void) { return g_now; }

void dpc_lwip_assert(const char *msg, const char *file, int line)
{
    fprintf(stderr, "lwIP assert: %s (%s:%d)\n", msg, file, line);
    abort();
}

static int pap_logins;
static char pap_user[64];
static int udp_taken;

static err_t on_accept(void *arg, struct tcp_pcb *newpcb, err_t err);

int dpc_hook_ip4_input(struct pbuf *p, struct netif *inp)
{
    const u8_t *h = (const u8_t *)p->payload;
    (void)inp;
    if (p->len >= 20 && h[9] == 17) {        /* UDP: the NAT code's job, not lwIP's */
        udp_taken++;
        pbuf_free(p);
        return 1;
    }
    /* TCP SYN: lwIP has no "listen on every port", so open a listener for
     * this destination just before lwIP looks for one */
    if (p->len >= 40 && h[9] == 6 && (h[0] >> 4) == 4) {
        size_t ihl = (size_t)(h[0] & 15) * 4;
        if (p->len >= ihl + 14 && (h[ihl + 13] & 0x12) == 0x02) {
            ip4_addr_t dst;
            u16_t port = (u16_t)(h[ihl + 2] << 8 | h[ihl + 3]);
            struct tcp_pcb *t = tcp_new();
            memcpy(&dst, h + 16, 4);
            if (t && tcp_bind(t, &dst, port) == ERR_OK) {
                struct tcp_pcb *lp = tcp_listen(t);
                if (lp)
                    tcp_accept(lp, on_accept);
            } else if (t) {
                tcp_abort(t);   /* already listening there */
            }
        }
    }
    return 0;
}

int dpc_hook_accept_any(struct netif *inp) { (void)inp; return 1; }

int dpc_hook_pap_login(struct ppp_pcb_s *pcb, const char *user, unsigned int len)
{
    (void)pcb;
    pap_logins++;
    if (len >= sizeof pap_user)
        len = sizeof pap_user - 1;
    memcpy(pap_user, user, len);
    pap_user[len] = 0;
    return 1;
}

uint32_t dpc_rand(void) { return (uint32_t)rand() * 2654435761u; }

/* ------------------------------------------- what the server sent (sink) */

typedef struct {
    uint16_t proto;
    uint8_t code, id;
    uint8_t data[HDLC_MAX_FRAME];
    size_t len;
} frame_t;

static frame_t sent[256];
static int nsent;
static hdlc_rx_t srv_rx;
static int link_up, link_down;
static ppp_pcb *pcb;
static struct netif ppp_netif;

static void sink_frame(void *ctx, const uint8_t *f, size_t n)
{
    rd_t r = rd_init(f, n);
    frame_t *fr;
    (void)ctx;
    if (nsent >= 256)
        return;
    fr = &sent[nsent++];
    memset(fr, 0, sizeof *fr);
    if (n >= 2 && f[0] == 0xFF)
        (void)rd_bytes(&r, 2);
    fr->proto = rd_u8(&r);
    if (!(fr->proto & 1))
        fr->proto = (uint16_t)((fr->proto << 8) | rd_u8(&r));
    if (fr->proto == 0x0021 || fr->proto == 0x002D || fr->proto == 0x002F) {
        fr->len = rd_left(&r);
        memcpy(fr->data, r.p + r.pos, fr->len);
        return;
    }
    fr->code = rd_u8(&r);
    fr->id = rd_u8(&r);
    fr->len = (size_t)rd_u16(&r) - 4;
    if (!r.err && fr->len <= rd_left(&r))
        memcpy(fr->data, r.p + r.pos, fr->len);
    if (verbose)
        fprintf(stderr, "  server -> %04x code %u id %u len %u\n", fr->proto, fr->code, fr->id, (unsigned)fr->len);
}

static u32_t out_cb(ppp_pcb *p, const void *data, u32_t len, void *ctx)
{
    (void)p; (void)ctx;
    hdlc_rx_feed(&srv_rx, (const uint8_t *)data, len, sink_frame, NULL);
    return len;
}

static void status_cb(ppp_pcb *p, int err, void *ctx)
{
    (void)p; (void)ctx;
    if (verbose)
        fprintf(stderr, "  status %d\n", err);
    if (err == PPPERR_NONE)
        link_up++;
    else
        link_down++;
}

/* ------------------------------------------------ the scripted Dreamcast */

static void dc_raw(uint16_t proto, const uint8_t *info, size_t n)
{
    uint8_t frame[HDLC_MAX_FRAME + 4], out[HDLC_ENCODED_MAX(HDLC_MAX_FRAME + 4)];
    wr_t w = wr_init(frame, sizeof frame);
    size_t len;
    wr_u8(&w, 0xFF);
    wr_u8(&w, 0x03);
    wr_u16(&w, proto);
    wr_bytes(&w, info, n);
    len = hdlc_encode(frame, w.len, 0xFFFFFFFFu, out, sizeof out);
    pppos_input(pcb, out, (int)len);
}

static void dc_ctl(uint16_t proto, uint8_t code, uint8_t id, const uint8_t *data, size_t n)
{
    uint8_t pkt[HDLC_MAX_FRAME];
    wr_t w = wr_init(pkt, sizeof pkt);
    wr_u8(&w, code);
    wr_u8(&w, id);
    wr_u16(&w, (uint16_t)(n + 4));
    wr_bytes(&w, data, n);
    dc_raw(proto, pkt, w.len);
}

static void advance(u32_t ms)
{
    u32_t i;
    for (i = 0; i < ms; i += 10) {    /* count steps: g_now may wrap around */
        g_now += 10;
        sys_check_timeouts();
    }
}

static frame_t *find(uint16_t proto, uint8_t code, int from)
{
    int i;
    for (i = nsent - 1; i >= from; i--)
        if (sent[i].proto == proto && sent[i].code == code)
            return &sent[i];
    return NULL;
}

static uint16_t csum(const uint8_t *p, size_t n, uint32_t s)
{
    size_t i;
    for (i = 0; i + 1 < n; i += 2)
        s += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (n & 1)
        s += (uint32_t)(p[n - 1] << 8);
    while (s >> 16)
        s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;
}

/* IPv4 header + payload; fills checksum */
static size_t mk_ip(uint8_t *b, uint8_t proto, uint32_t src, uint32_t dst, const uint8_t *pl, size_t n)
{
    wr_t w = wr_init(b, 1500);
    uint16_t c;
    wr_u8(&w, 0x45); wr_u8(&w, 0); wr_u16(&w, (uint16_t)(20 + n));
    wr_u16(&w, 0x1234); wr_u16(&w, 0); wr_u8(&w, 64); wr_u8(&w, proto);
    wr_u16(&w, 0); wr_u32(&w, src); wr_u32(&w, dst);
    c = csum(b, 20, 0);
    b[10] = (uint8_t)(c >> 8); b[11] = (uint8_t)c;
    wr_bytes(&w, pl, n);
    return w.len;
}

static size_t mk_tcp(uint8_t *b, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
                     uint8_t flags, uint32_t seq, uint32_t ack)
{
    uint8_t t[24], ph[12];
    wr_t w = wr_init(t, sizeof t);
    uint32_t s;
    uint16_t c;
    size_t i;
    wr_u16(&w, sport); wr_u16(&w, dport); wr_u32(&w, seq); wr_u32(&w, ack);
    wr_u8(&w, 6 << 4); wr_u8(&w, flags); wr_u16(&w, 8192); wr_u16(&w, 0); wr_u16(&w, 0);
    wr_u8(&w, 2); wr_u8(&w, 4); wr_u16(&w, 536);              /* MSS option */
    w = wr_init(ph, sizeof ph);
    wr_u32(&w, src); wr_u32(&w, dst); wr_u8(&w, 0); wr_u8(&w, 6); wr_u16(&w, sizeof t);
    for (s = 0, i = 0; i < 12; i += 2)
        s += (uint32_t)(ph[i] << 8 | ph[i + 1]);
    c = csum(t, sizeof t, s);
    t[16] = (uint8_t)(c >> 8); t[17] = (uint8_t)c;
    return mk_ip(b, 6, src, dst, t, sizeof t);
}

/* a data segment without options, as VJ wants it */
static size_t mk_data(uint8_t *b, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
                      uint32_t seq, uint32_t ack, const uint8_t *pl, size_t n)
{
    uint8_t t[600], ph[12];
    wr_t w = wr_init(t, sizeof t);
    uint32_t s;
    uint16_t c;
    size_t i;
    wr_u16(&w, sport); wr_u16(&w, dport); wr_u32(&w, seq); wr_u32(&w, ack);
    wr_u8(&w, 5 << 4); wr_u8(&w, 0x10); wr_u16(&w, 8192); wr_u16(&w, 0); wr_u16(&w, 0);
    if (n)
        wr_bytes(&w, pl, n);
    n = w.len;
    w = wr_init(ph, sizeof ph);
    wr_u32(&w, src); wr_u32(&w, dst); wr_u8(&w, 0); wr_u8(&w, 6); wr_u16(&w, (uint16_t)n);
    for (s = 0, i = 0; i < 12; i += 2)
        s += (uint32_t)(ph[i] << 8 | ph[i + 1]);
    c = csum(t, n, s);
    t[16] = (uint8_t)(c >> 8); t[17] = (uint8_t)c;
    return mk_ip(b, 6, src, dst, t, n);
}

/* ------------------------------------------------------------------ test */

#define LOCAL 0x0AFAFA01u
#define PEER 0x0AFAFA02u

static int accepted;
static u32_t accepted_local;
static struct tcp_pcb *conn;
static uint8_t tcp_got[4096];
static size_t tcp_ngot;
static err_t on_recv(void *arg, struct tcp_pcb *t, struct pbuf *p, err_t err)
{
    (void)arg; (void)err;
    if (p) {
        tcp_ngot += pbuf_copy_partial(p, tcp_got + tcp_ngot, (u16_t)(sizeof tcp_got - tcp_ngot), 0);
        tcp_recved(t, p->tot_len);
        pbuf_free(p);
    }
    return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *newpcb, err_t err)
{
    (void)arg; (void)err;
    conn = newpcb;
    tcp_recv(newpcb, on_recv);
    accepted++;
    accepted_local = lwip_ntohl(ip4_addr_get_u32(&newpcb->local_ip));
    return ERR_OK;
}

int main(int argc, char **argv)
{
    ip4_addr_t a;
    frame_t *f;
    int mark, i;
    uint8_t ipbuf[1500];
    size_t n;

    verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
    hdlc_rx_init(&srv_rx);
    lwip_init();

    pcb = pppos_create(&ppp_netif, out_cb, status_cb, NULL);
    CHECK(pcb != NULL);
    IP4_ADDR(&a, 10, 250, 250, 1); ppp_set_ipcp_ouraddr(pcb, &a);
    IP4_ADDR(&a, 10, 250, 250, 2); ppp_set_ipcp_hisaddr(pcb, &a);
    IP4_ADDR(&a, 46, 101, 91, 123); ppp_set_ipcp_dnsaddr(pcb, 0, &a);
    IP4_ADDR(&a, 209, 50, 50, 129); ppp_set_ipcp_dnsaddr(pcb, 1, &a);
    ppp_set_auth(pcb, PPPAUTHTYPE_PAP, "", "");
    ppp_set_auth_required(pcb, 1);
    netif_set_default(&ppp_netif);
    CHECK(ppp_listen(pcb) == ERR_OK);


    advance(100);
    printf("after listen, server sent %d frame(s)\n", nsent);

    /* --- LCP: the Dreamcast asks first */
    {
        static const uint8_t opts[] = { 0x01, 0x04, 0x05, 0xDC, 0x02, 0x06, 0, 0, 0, 0,
                                        0x05, 0x06, 0xCA, 0xFE, 0xBA, 0xBE, 0x07, 0x02, 0x08, 0x02 };
        mark = nsent;
        dc_ctl(0xC021, 1, 1, opts, sizeof opts);
        advance(50);
        f = find(0xC021, 2, mark);
        CHECK(f && f->id == 1);                        /* acked as-is */
        f = find(0xC021, 1, 0);
        CHECK(f != NULL);                              /* server's own request */
        if (f) {
            int has_pap = 0;
            for (i = 0; i + 3 < (int)f->len; i += f->data[i + 1] ? f->data[i + 1] : 1)
                if (f->data[i] == 3 && f->data[i + 2] == 0xC0 && f->data[i + 3] == 0x23)
                    has_pap = 1;
            CHECK(has_pap);
            dc_ctl(0xC021, 2, f->id, f->data, f->len);
        }
        advance(50);
    }

    /* --- PAP with a made-up login */
    {
        static const uint8_t login[] = { 7, 'd', 'r', 'e', 'a', 'm', 'p', 'i', 4, 'x', 'y', 'z', 'w' };
        mark = nsent;
        dc_ctl(0xC023, 1, 5, login, sizeof login);
        advance(50);
        f = find(0xC023, 2, mark);
        CHECK(f && f->id == 5);
        CHECK(pap_logins == 1 && strcmp(pap_user, "dreampi") == 0);
    }

    /* --- IPCP: ask for 0.0.0.0 + DNS, expect a Nak with our values */
    {
        static const uint8_t opts[] = { 2, 6, 0, 0x2D, 15, 1, 3, 6, 0, 0, 0, 0, 129, 6, 0, 0, 0, 0, 131, 6, 0, 0, 0, 0 };
        frame_t *nak, *req;
        advance(50);
        mark = nsent;
        dc_ctl(0x8021, 1, 1, opts, sizeof opts);
        advance(50);
        nak = find(0x8021, 3, mark);
        CHECK(nak != NULL);
        if (nak) {
            CHECK(nak->len == 18);
            CHECK(memcmp(nak->data, "\x03\x06\x0a\xfa\xfa\x02", 6) == 0);
            CHECK(memcmp(nak->data + 6, "\x81\x06\x2e\x65\x5b\x7b", 6) == 0);
            CHECK(memcmp(nak->data + 12, "\x83\x06\xd1\x32\x32\x81", 6) == 0);
            uint8_t again[24] = { 2, 6, 0, 0x2D, 15, 1 };   /* VJ was fine: not in the Nak */
            memcpy(again + 6, nak->data, 18);
            mark = nsent;
            dc_ctl(0x8021, 1, 2, again, sizeof again);
            advance(50);
            CHECK(find(0x8021, 2, mark) != NULL);
        }
        req = find(0x8021, 1, 0);
        CHECK(req != NULL);
        if (req) {
            CHECK(req->len >= 12 && memcmp(req->data, "\x02\x06\x00\x2d\x0f\x01\x03\x06\x0a\xfa\xfa\x01", 12) == 0);
            dc_ctl(0x8021, 2, req->id, req->data, req->len);
        }
        advance(50);
        CHECK(link_up == 1);
    }

    /* --- ICMP echo to the PC's link address: lwIP answers */
    {
        uint8_t icmp[12] = { 8, 0, 0, 0, 0x12, 0x34, 0, 1, 'p', 'i', 'n', 'g' };
        uint16_t c = csum(icmp, sizeof icmp, 0);
        icmp[2] = (uint8_t)(c >> 8); icmp[3] = (uint8_t)c;
        n = mk_ip(ipbuf, 1, PEER, LOCAL, icmp, sizeof icmp);
        mark = nsent;
        dc_raw(0x0021, ipbuf, n);
        advance(20);
        f = NULL;
        for (i = mark; i < nsent; i++)
            if (sent[i].proto == 0x0021 && sent[i].len >= 28 && sent[i].data[9] == 1 && sent[i].data[20] == 0)
                f = &sent[i];
        CHECK(f != NULL);
    }

    /* --- UDP goes to our hook, not lwIP */
    {
        uint8_t udp[12] = { 0x04, 0x00, 0x00, 0x35, 0, 12, 0, 0, 'd', 'n', 's', '?' };
        n = mk_ip(ipbuf, 17, PEER, 0x08080808u, udp, sizeof udp);
        dc_raw(0x0021, ipbuf, n);
        advance(20);
        CHECK(udp_taken == 1);
    }

    /* --- TCP SYN to some internet address: accepted locally, SYN-ACK comes
     *     back from that address (this is what the NAT builds on) */
    {
        n = mk_tcp(ipbuf, PEER, 0x5DB8D822u /* 93.184.216.34 */, 1025, 80, 0x02, 1000, 0);
        mark = nsent;
        dc_raw(0x0021, ipbuf, n);
        advance(20);
        f = NULL;
        for (i = mark; i < nsent; i++)
            if (sent[i].proto == 0x0021 && sent[i].len >= 40 && sent[i].data[9] == 6)
                f = &sent[i];
        CHECK(f != NULL);
        if (f) {
            CHECK(memcmp(f->data + 12, "\x5d\xb8\xd8\x22", 4) == 0);   /* from 93.184.216.34 */
            CHECK(memcmp(f->data + 16, "\x0a\xfa\xfa\x02", 4) == 0);   /* to the Dreamcast */
            CHECK((f->data[33] & 0x12) == 0x12);                       /* SYN+ACK */
            if ((f->data[33] & 0x12) == 0x12) {
                rd_t r = rd_init(f->data + 24, 4);
                uint32_t srv_seq = rd_u32(&r);
                n = mk_tcp(ipbuf, PEER, 0x5DB8D822u, 1025, 80, 0x10, 1001, srv_seq + 1);
                dc_raw(0x0021, ipbuf, n);
                advance(20);
            }
        }
    }

    /* --- Van Jacobson header compression on that connection, both ways: the Dreamcast's end is a
     *     second compressor / decompressor of our own */
    if (conn && f) {
        static struct vjcompress vj;
        rd_t r = rd_init(f->data + 24, 4);
        uint32_t srv = rd_u32(&r) + 1, seq = 1001;
        uint8_t msg[40], down[600];
        int comp_up = 0, comp_dn = 0, k;
        size_t ndown = 0;
        vj_compress_init(&vj);
        mark = nsent;                       /* its ACKs carry VJ headers too: decompress them all below */
        for (k = 0; k < 40; k++)
            msg[k] = (uint8_t)(k * 5 + 1);
        for (k = 0; k < 600; k++)
            down[k] = (uint8_t)(k * 11);
        for (k = 0; k < 6; k++) {           /* upstream: 6 packets of 40 bytes */
            struct pbuf *p, *q;
            uint8_t vb[128];
            int type, m;
            n = mk_data(ipbuf, PEER, 0x5DB8D822u, 1025, 80, seq, srv, msg, sizeof msg);
            seq += sizeof msg;
            p = q = pbuf_alloc(PBUF_RAW, (u16_t)n, PBUF_RAM);
            CHECK(p && pbuf_take(p, ipbuf, (u16_t)n) == ERR_OK);
            type = vj_compress_tcp(&vj, &q);
            m = pbuf_copy_partial(q, vb, sizeof vb, 0);
            CHECK(type == TYPE_COMPRESSED_TCP || type == TYPE_UNCOMPRESSED_TCP);
            comp_up += type == TYPE_COMPRESSED_TCP && m <= 40 + 9;
            if (k == 3) {                   /* a damaged frame: ours must drop VJ frames until a full header */
                static const uint8_t junk[] = { 0x7E, 0xFF, 0x03, 0x00, 0x2D, 1, 2, 3, 4, 5, 6, 0x7E };
                pppos_input(pcb, junk, sizeof junk);
                seq -= sizeof msg;
                if (q != p) pbuf_free(q);
                pbuf_free(p);
                continue;
            }
            dc_raw(type == TYPE_COMPRESSED_TCP ? 0x002D : 0x002F, vb, (size_t)m);
            if (q != p)
                pbuf_free(q);
            pbuf_free(p);
            advance(20);
        }
        CHECK(tcp_ngot == 5 * sizeof msg);
        for (k = 0; k < 5; k++)
            CHECK(!memcmp(tcp_got + 40 * k, msg, 40));
        CHECK(comp_up >= 3);
        for (k = 0; k < 3; k++) {           /* downstream: 3 packets of 200 bytes */
            CHECK(tcp_write(conn, down + 200 * k, 200, TCP_WRITE_FLAG_COPY) == ERR_OK);
            tcp_output(conn);
            advance(20);
            for (; mark < nsent; mark++) {
                struct pbuf *p;
                uint8_t vb[700];
                int l = -1;
                f = &sent[mark];
                if (f->proto != 0x002D && f->proto != 0x002F)
                    continue;
                p = pbuf_alloc(PBUF_RAW, (u16_t)f->len, PBUF_POOL);
                CHECK(p && pbuf_take(p, f->data, (u16_t)f->len) == ERR_OK);
                if (f->proto == 0x002D) {
                    comp_dn++;
                    CHECK(f->len < 200 + 10);
                    l = vj_uncompress_tcp(&p, &vj);
                } else {
                    l = vj_uncompress_uncomp(p, &vj);
                }
                CHECK(l >= 0);
                l = pbuf_copy_partial(p, vb, sizeof vb, 0);
                pbuf_free(p);
                CHECK(l >= 40 && csum(vb, 20, 0) == 0);
                if (l > 40 && ndown + (size_t)l - 40 <= sizeof down) {
                    CHECK(!memcmp(vb + 40, down + ndown, (size_t)l - 40));
                    ndown += (size_t)l - 40;
                }
            }
            n = mk_data(ipbuf, PEER, 0x5DB8D822u, 1025, 80, seq, srv + (uint32_t)ndown, NULL, 0);
            dc_raw(0x0021, ipbuf, n);       /* the ACK, plain */
            advance(20);
        }
        CHECK(ndown == 600 && comp_dn >= 1);
        printf("VJ: %d of 5 packets compressed up, %d down\n", comp_up, comp_dn);
    }

    /* --- the Dreamcast hangs up */
    dc_ctl(0xC021, 5, 9, NULL, 0);
    advance(15000);
    CHECK(link_down >= 1);

    CHECK(accepted == 1 && accepted_local == 0x5DB8D822u);
    printf("test_lwip_ppp: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
