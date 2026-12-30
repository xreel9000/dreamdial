/* SPDX-License-Identifier: MPL-2.0 */
/* test_nat.c - the NAT relay end to end: scripted Dreamcast <-> lwIP PPP <->
 * nat.c <-> real sockets on this PC (local echo servers stand in for the
 * internet, reached through server redirects). Linux only (uses pthreads). */
#define _DEFAULT_SOURCE 1
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "lwip/init.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "netif/ppp/pppos.h"

#include "../src/util/buf.h"
#include "../src/net/hdlc.h"
#include "../src/net/link.h"
#include "../src/net/nat.h"
#include "../src/platform/plat.h"

static int failures, checks, verbose;
#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define LOCAL 0x0AFAFA01u      /* 10.250.250.1 */
#define DC 0x0AFAFA02u         /* 10.250.250.2 */
#define FAR 0x5DB8D822u        /* 93.184.216.34: "the internet", redirected to 127.0.0.1 */
#define FAR2 0x5DB8D823u       /* redirected to a closed port */
#define LO 0x7F000001u
#define LO2 0x7F000002u     /* 127.0.0.2: the second upstream DNS server */

/* ------------------------------------------------------------ lwIP glue */

static u32_t g_now = 5000;
u32_t sys_now(void) { return g_now; }
u32_t sys_jiffies(void) { return g_now; }
void dpc_lwip_assert(const char *msg, const char *file, int line)
{
    fprintf(stderr, "lwIP assert: %s (%s:%d)\n", msg, file, line);
    abort();
}
int dpc_hook_ip4_input(struct pbuf *p, struct netif *inp) { return nat_ip4_input(p, inp); }
int dpc_hook_accept_any(struct netif *inp) { (void)inp; return 1; }
int dpc_hook_pap_login(struct ppp_pcb_s *pcb, const char *u, unsigned int n) { (void)pcb; (void)u; (void)n; return 1; }
uint32_t dpc_rand(void) { return plat_random32(); }

static char last_dns[256];
static void on_dns(void *ctx, const char *name) { (void)ctx; snprintf(last_dns, sizeof last_dns, "%s", name); }
static char last_log[256];
static void on_log(void *ctx, int level, const char *msg)
{
    (void)ctx; (void)level;
    snprintf(last_log, sizeof last_log, "%s", msg);
    if (verbose) fprintf(stderr, "  [nat] %s\n", msg);
}

/* --------------------------------------------- the Dreamcast's receive side */

typedef struct {
    uint8_t d[1500];
    size_t n;
} pkt_t;

static pkt_t rx[1024];
static int nrx;
static hdlc_rx_t srv_rx;
static ppp_pcb *pcb;
static struct netif nif;
static int link_up;
static uint8_t last_ipcp_req[64];
static size_t last_ipcp_len;
static uint8_t last_ipcp_id;

static void sink_frame(void *ctx, const uint8_t *f, size_t n)
{
    rd_t r = rd_init(f, n);
    uint16_t proto;
    (void)ctx;
    if (n >= 2 && f[0] == 0xFF)
        (void)rd_bytes(&r, 2);
    proto = rd_u8(&r);
    if (!(proto & 1))
        proto = (uint16_t)((proto << 8) | rd_u8(&r));
    if (proto == 0x0021 && nrx < 1024 && rd_left(&r) <= 1500) {
        rx[nrx].n = rd_left(&r);
        memcpy(rx[nrx].d, r.p + r.pos, rx[nrx].n);
        nrx++;
    } else if (proto == 0x8021 && rd_left(&r) >= 4 && r.p[r.pos] == 1) {
        last_ipcp_id = r.p[r.pos + 1];
        last_ipcp_len = rd_left(&r) - 4;
        if (last_ipcp_len <= sizeof last_ipcp_req)
            memcpy(last_ipcp_req, r.p + r.pos + 4, last_ipcp_len);
    }
}

static void status_cb(ppp_pcb *p, int err, void *ctx) { (void)p; (void)ctx; if (err == PPPERR_NONE) link_up = 1; }

static void dc_frame(uint16_t proto, const uint8_t *info, size_t n)
{
    uint8_t frame[1600], out[HDLC_ENCODED_MAX(1600)];
    wr_t w = wr_init(frame, sizeof frame);
    size_t len;
    wr_u8(&w, 0xFF); wr_u8(&w, 0x03); wr_u16(&w, proto); wr_bytes(&w, info, n);
    len = hdlc_encode(frame, w.len, 0xFFFFFFFFu, out, sizeof out);
    pppos_input(pcb, out, (int)len);
}

static void dc_ctl(uint16_t proto, uint8_t code, uint8_t id, const uint8_t *data, size_t n)
{
    uint8_t pkt[256];
    wr_t w = wr_init(pkt, sizeof pkt);
    wr_u8(&w, code); wr_u8(&w, id); wr_u16(&w, (uint16_t)(n + 4)); wr_bytes(&w, data, n);
    dc_frame(proto, pkt, w.len);
}

/* run the whole loop: PC sockets, lwIP timers, NAT housekeeping */
static void pump(int ms)
{
    int i;
    for (i = 0; i < ms; i += 5) {
        plat_pollent e[1024];
        size_t n = nat_poll_fill(e, 1024);
        if (n) {
            plat_poll(e, n, 1);
            nat_poll_done(e, n);
        } else {
            usleep(1000);
        }
        g_now += 5;
        link_shaper_pump(plat_now_ms());   /* real clock: the shaper paces in real time */
        sys_check_timeouts();
        nat_tick(g_now);
    }
}

static uint32_t csum_add(const uint8_t *p, size_t n, uint32_t s)
{
    size_t i;
    for (i = 0; i + 1 < n; i += 2) s += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (n & 1) s += (uint32_t)(p[n - 1] << 8);
    return s;
}
static uint16_t csum_fold(uint32_t s) { while (s >> 16) s = (s & 0xFFFF) + (s >> 16); return (uint16_t)~s; }

static void dc_ip(uint8_t proto, uint32_t src, uint32_t dst, uint8_t *l4, size_t n, int csum_off)
{
    uint8_t b[1500];
    wr_t w = wr_init(b, sizeof b);
    uint16_t c;
    if (csum_off >= 0) {
        uint8_t ph[12];
        wr_t pw = wr_init(ph, sizeof ph);
        uint32_t s = 0;
        l4[csum_off] = l4[csum_off + 1] = 0;
        if (proto != 1) {
            wr_u32(&pw, src); wr_u32(&pw, dst); wr_u8(&pw, 0); wr_u8(&pw, proto); wr_u16(&pw, (uint16_t)n);
            s = csum_add(ph, 12, 0);
        }
        c = csum_fold(csum_add(l4, n, s));
        l4[csum_off] = (uint8_t)(c >> 8); l4[csum_off + 1] = (uint8_t)c;
    }
    wr_u8(&w, 0x45); wr_u8(&w, 0); wr_u16(&w, (uint16_t)(20 + n)); wr_u16(&w, 7); wr_u16(&w, 0);
    wr_u8(&w, 64); wr_u8(&w, proto); wr_u16(&w, 0); wr_u32(&w, src); wr_u32(&w, dst);
    c = csum_fold(csum_add(b, 20, 0));
    b[10] = (uint8_t)(c >> 8); b[11] = (uint8_t)c;
    wr_bytes(&w, l4, n);
    dc_frame(0x0021, b, w.len);
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

/* ----------------------------------------------------- mini TCP client */

typedef struct {
    uint32_t dst;
    uint16_t sport, dport;
    uint32_t snd_nxt, rcv_nxt;
    uint8_t got[48 * 1024];
    size_t ngot;
    int fin, rst, synack;
    int seen;     /* rx[] index already processed */
} dctcp;

static void tcp_send(dctcp *t, uint8_t flags, const void *data, size_t n)
{
    uint8_t seg[1500];
    wr_t w = wr_init(seg, sizeof seg);
    wr_u16(&w, t->sport); wr_u16(&w, t->dport); wr_u32(&w, t->snd_nxt); wr_u32(&w, t->rcv_nxt);
    wr_u8(&w, 5 << 4); wr_u8(&w, flags); wr_u16(&w, 8192); wr_u16(&w, 0); wr_u16(&w, 0);
    wr_bytes(&w, data, n);
    dc_ip(6, DC, t->dst, seg, w.len, 16);
    t->snd_nxt += (uint32_t)n + ((flags & 0x03) ? 1u : 0u);
}

/* read everything the server sent on this connection; ACK data */
static void tcp_take(dctcp *t)
{
    for (; t->seen < nrx; t->seen++) {
        const uint8_t *ip = rx[t->seen].d;
        size_t ihl = (size_t)(ip[0] & 15) * 4, tot = be16(ip + 2), thl, dlen;
        const uint8_t *tcp = ip + ihl;
        uint8_t flags;
        if (ip[9] != 6 || be32(ip + 12) != t->dst || be16(tcp) != t->dport || be16(tcp + 2) != t->sport)
            continue;
        flags = tcp[13];
        thl = (size_t)(tcp[12] >> 4) * 4;
        dlen = tot - ihl - thl;
        if (flags & 0x04) { t->rst = 1; continue; }
        if ((flags & 0x12) == 0x12) {
            t->synack = 1;
            t->rcv_nxt = be32(tcp + 4) + 1;
            continue;
        }
        if (dlen && be32(tcp + 4) == t->rcv_nxt && t->ngot + dlen <= sizeof t->got) {
            memcpy(t->got + t->ngot, tcp + thl, dlen);
            t->ngot += dlen;
            t->rcv_nxt += (uint32_t)dlen;
        }
        if (flags & 0x01) {
            t->fin = 1;
            t->rcv_nxt++;
        }
        if (dlen || (flags & 0x01))
            tcp_send(t, 0x10, NULL, 0);
    }
}

static void tcp_open(dctcp *t, uint32_t dst, uint16_t sport, uint16_t dport)
{
    memset(t, 0, sizeof *t);
    t->dst = dst; t->sport = sport; t->dport = dport;
    t->snd_nxt = 7000; t->seen = nrx;
    tcp_send(t, 0x02, NULL, 0);
    pump(20);
    tcp_take(t);
    if (t->synack)
        tcp_send(t, 0x10, NULL, 0);
}

/* --------------------------------------------- local "internet" servers */

static int tcp_echo_port, udp_echo_port, dns_port;
static uint16_t udp_echo_seen_port;
static uint8_t udp_echo_seen[64];

static int listen_tcp(int *port)
{
    struct sockaddr_in sa;
    socklen_t l = sizeof sa;
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(LO);
    bind(fd, (struct sockaddr *)&sa, sizeof sa);
    listen(fd, 8);
    getsockname(fd, (struct sockaddr *)&sa, &l);
    *port = ntohs(sa.sin_port);
    return fd;
}

static int bind_udp(int *port)
{
    struct sockaddr_in sa;
    socklen_t l = sizeof sa;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(LO); sa.sin_port = htons((uint16_t)*port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0) { close(fd); return -1; }
    getsockname(fd, (struct sockaddr *)&sa, &l);
    *port = ntohs(sa.sin_port);
    return fd;
}

static void *tcp_echo(void *arg)
{
    int lfd = *(int *)arg;
    for (;;) {
        char buf[4096];
        ssize_t n;
        int c = accept(lfd, NULL, NULL);
        if (c < 0)
            return NULL;
        while ((n = read(c, buf, sizeof buf)) > 0)
            if (write(c, buf, (size_t)n) != n)
                break;
        close(c);
    }
}

static void *udp_echo(void *arg)
{
    int fd = *(int *)arg;
    for (;;) {
        uint8_t buf[2048];
        struct sockaddr_in from;
        socklen_t l = sizeof from;
        ssize_t n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &l);
        if (n < 0)
            return NULL;
        udp_echo_seen_port = ntohs(from.sin_port);
        memcpy(udp_echo_seen, buf, n < 64 ? (size_t)n : 64);
        sendto(fd, buf, (size_t)n, 0, (struct sockaddr *)&from, l);
    }
}

/* fake DNS server: answers anything with the query echoed and QR set (the first one can be muted) */
static volatile int dns1_mute;
static int dns1_fd, dns2_fd;
static volatile int dead_on = 1;
static int always_on(void)
{
    return dead_on;
}

static void *dns_srv(void *arg)
{
    int fd = *(int *)arg;
    for (;;) {
        uint8_t buf[512];
        struct sockaddr_in from;
        socklen_t l = sizeof from;
        ssize_t n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &l);
        if (n < 12)
            return NULL;
        if (dns1_mute && arg == &dns1_fd)
            continue;
        buf[2] |= 0x80;
        if (n > 17 && !memcmp(buf + 12, "\004dead", 5))   /* dead.*: NXDOMAIN */
            buf[3] = (uint8_t)((buf[3] & 0xF0) | 3);
        sendto(fd, buf, (size_t)n, 0, (struct sockaddr *)&from, l);
    }
}

static const pkt_t *find_udp(int from, uint32_t src, uint16_t sport, uint16_t dport)
{
    int i;
    for (i = from; i < nrx; i++) {
        const uint8_t *ip = rx[i].d;
        if (ip[9] == 17 && be32(ip + 12) == src && be32(ip + 16) == DC &&
            be16(ip + 20) == sport && be16(ip + 22) == dport)
            return &rx[i];
    }
    return NULL;
}

static void dc_udp(uint32_t dst, uint16_t sport, uint16_t dport, const void *data, size_t n)
{
    uint8_t u[1500];
    wr_t w = wr_init(u, sizeof u);
    wr_u16(&w, sport); wr_u16(&w, dport); wr_u16(&w, (uint16_t)(8 + n)); wr_u16(&w, 0);
    wr_bytes(&w, data, n);
    dc_ip(17, DC, dst, u, w.len, 6);
}

/* ------------------------------------------------------------- the test */

static void dc_handshake(void);

/* an in-process service (like the VMU page): waits for a blank line, answers
 * 5000 bytes (several segments), closes */
static int svc_calls;
static int svc_handle(void *ctx, const uint8_t *req, size_t n, int eof, uint8_t **reply, size_t *reply_len)
{
    size_t i;
    (void)ctx; (void)eof;
    svc_calls++;
    for (i = 0; i + 3 < n; i++)
        if (!memcmp(req + i, "\r\n\r\n", 4)) {
            /* "GET /big": 41000 bytes, a .VMS-sized answer (a 40 KB save once never left) */
            size_t len = n >= 8 && !memcmp(req, "GET /big", 8) ? 41000 : 5000;
            uint8_t *r = malloc(len);
            if (!r)
                return -1;
            for (i = 0; i < len; i++)
                r[i] = (uint8_t)('a' + i % 26);
            *reply = r;
            *reply_len = len;
            return 1;
        }
    return 0;
}

/* a small FTP server that only does PASV: RETR sends 9000 bytes, STOR keeps what it got.
 * Its PASV reply names a private address (as behind a router) and comes in two pieces. */
static int ftp_port, ftp_mode;            /* mode 1: refuses PASV */
static char ftp_seen[256];
static volatile long ftp_stored;
static void *ftp_srv(void *arg)
{
    int lfd = *(int *)arg;
    for (;;) {
        int c = accept(lfd, NULL, NULL), dl = -1, dport = 0;
        char line[128];
        size_t n = 0;
        if (c < 0)
            return NULL;
        while (n < sizeof line - 1 && read(c, line + n, 1) == 1) {
            char out[128];
            if (line[n++] != '\n')
                continue;
            line[n] = 0;
            n = 0;
            strncat(ftp_seen, line, sizeof ftp_seen - strlen(ftp_seen) - 1);
            out[0] = 0;
            if (!strncmp(line, "PASV", 4) && ftp_mode)
                snprintf(out, sizeof out, "502 No PASV here.\r\n");
            else if (!strncmp(line, "PASV", 4)) {
                if (dl >= 0) close(dl);
                dl = listen_tcp(&dport);
                if (write(c, "227 Entering Pas", 16) != 16) break;
                usleep(20000);
                snprintf(out, sizeof out, "sive Mode (10,0,0,5,%d,%d).\r\n", dport >> 8, dport & 255);
            } else if (!strncmp(line, "RETR", 4) || !strncmp(line, "STOR", 4)) {
                static char big[9000];
                int d = accept(dl, NULL, NULL);
                memset(big, 'f', sizeof big);
                if (write(c, "150 Go\r\n", 8) != 8) break;
                if (line[0] == 'R') {
                    if (write(d, big, sizeof big) != (ssize_t)sizeof big) break;
                } else {
                    ssize_t k;
                    while ((k = read(d, big, sizeof big)) > 0) ftp_stored += k;
                }
                close(d);
                snprintf(out, sizeof out, "226 Done\r\n");
            } else
                snprintf(out, sizeof out, "500 What?\r\n");
            if (write(c, out, strlen(out)) != (ssize_t)strlen(out)) break;
        }
        if (dl >= 0) close(dl);
        close(c);
    }
}

/* until n bytes came back, 2 s at most */
static void pump_got(dctcp *t, size_t n)
{
    int i;
    for (i = 0; i < 400 && t->ngot < n; i++) {
        pump(5);
        usleep(4000);
        tcp_take(t);
    }
}

/* the server's side opens a connection to the Dreamcast's port: answer its SYN */
static int dc_answer(dctcp *t, int mark, uint16_t port)
{
    int i;
    for (i = mark; i < nrx; i++) {
        const uint8_t *ip = rx[i].d, *tcp = ip + 20;
        if (ip[9] == 6 && be32(ip + 12) == FAR && be16(tcp + 2) == port && (tcp[13] & 0x12) == 0x02) {
            memset(t, 0, sizeof *t);
            t->dst = FAR; t->sport = port; t->dport = be16(tcp);
            t->snd_nxt = 50000; t->rcv_nxt = be32(tcp + 4) + 1; t->seen = nrx;
            tcp_send(t, 0x12, NULL, 0);
            pump(20);
            return 1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    pthread_t th;
    int tfd, ufd, dfd, closed_port = 0, zfd;
    static nat_redirect_t redirs[4];
    static const nat_portrange_t fwd[] = { { 47000, 47001 } };
    static const nat_portrange_t tfwd[] = { { 47010, 47011 } };
    static nat_config_t cfg;
    uint16_t local_port_allowed;

    verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
    plat_init();

    /* the stand-in internet */
    tfd = listen_tcp(&tcp_echo_port);
    pthread_create(&th, NULL, tcp_echo, &tfd);
    udp_echo_port = 0;
    ufd = bind_udp(&udp_echo_port);
    pthread_create(&th, NULL, udp_echo, &ufd);
    dns_port = 0;
    dns1_fd = dfd = bind_udp(&dns_port);
    pthread_create(&th, NULL, dns_srv, &dns1_fd);
    {                                        /* the second DNS server: same port on 127.0.0.2 */
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(LO2); sa.sin_port = htons((uint16_t)dns_port);
        dns2_fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (bind(dns2_fd, (struct sockaddr *)&sa, sizeof sa) == 0)
            pthread_create(&th, NULL, dns_srv, &dns2_fd);
        else {
            close(dns2_fd);
            dns2_fd = -1;
        }
    }
    {
        static int ffd;
        ffd = listen_tcp(&ftp_port);
        pthread_create(&th, NULL, ftp_srv, &ffd);
    }
    zfd = listen_tcp(&closed_port);
    close(zfd);                              /* nothing listens there now */
    local_port_allowed = (uint16_t)tcp_echo_port;

    redirs[0].from_ip = FAR; redirs[0].to_ip = LO; redirs[0].proto = 6;
    redirs[1].from_ip = FAR; redirs[1].to_ip = LO; redirs[1].proto = 17;
    redirs[2].from_ip = FAR2; redirs[2].to_ip = LO; redirs[2].proto = 6;
    cfg.local_ip = LOCAL;
    cfg.dc_ip = DC;
    cfg.dns[0] = LO;
    cfg.dns[1] = dns2_fd >= 0 ? LO2 : 0;
    cfg.dns_port = (uint16_t)dns_port;
    cfg.ftp_port = (uint16_t)ftp_port;
    cfg.public_ip = 0xC0A80A0Au;             /* 192.168.10.10 */
    cfg.fixes = 1;
    cfg.redirects = redirs;
    cfg.nredirects = 3;
    cfg.udp_fwd = fwd;
    cfg.nudp_fwd = 1;
    cfg.tcp_fwd = tfwd;
    cfg.ntcp_fwd = 1;
    cfg.local_tcp_ports = &local_port_allowed;
    cfg.nlocal_tcp_ports = 1;
    cfg.log = on_log;
    cfg.dns_query = on_dns;
    {
        static nat_service_t svc;
        static const char *const names[] = { "vmu.local", "dreampi.vmu" };
        svc.port = 80;
        svc.max_request = 4096;
        svc.handle = svc_handle;
        cfg.services = &svc;
        cfg.nservices = 1;
        cfg.local_names = names;
        cfg.nlocal_names = 2;
        cfg.dead_names_local = always_on;
    }

    /* PPP up: LCP and IPCP both ways */
    dc_handshake();
    CHECK(link_up);
    nat_init(&cfg, &nif, g_now);

    /* --- TCP through a server redirect: echo comes back from the old address */
    {
        dctcp t;
        const char msg[] = "hello from the dreamcast";
        tcp_open(&t, FAR, 1030, (uint16_t)tcp_echo_port);
        CHECK(t.synack);
        tcp_send(&t, 0x18, msg, sizeof msg - 1);
        pump(100);
        tcp_take(&t);
        CHECK(t.ngot == sizeof msg - 1 && memcmp(t.got, msg, sizeof msg - 1) == 0);
        /* big transfer both ways (more than lwIP's window and our buffers) */
        {
            static uint8_t big[6000];
            size_t i, sent = 0;
            for (i = 0; i < sizeof big; i++)
                big[i] = (uint8_t)(i * 13);
            t.ngot = 0;
            while (sent < sizeof big) {
                size_t c = sizeof big - sent > 1000 ? 1000 : sizeof big - sent;
                tcp_send(&t, 0x18, big + sent, c);
                sent += c;
                pump(10);
                tcp_take(&t);
            }
            pump(200);
            tcp_take(&t);
            CHECK(t.ngot == sizeof big && memcmp(t.got, big, sizeof big) == 0);
        }
        /* Dreamcast closes; echo server closes; FIN comes back */
        tcp_send(&t, 0x11, NULL, 0);
        pump(200);
        tcp_take(&t);
        CHECK(t.fin);
        pump(100);
        {
            nat_stats_t st;
            nat_get_stats(&st);
            CHECK(st.tcp_open == 0);
        }
    }

    /* --- connection refused -> the Dreamcast gets a reset */
    {
        dctcp t;
        tcp_open(&t, FAR2, 1031, (uint16_t)closed_port);
        pump(100);
        tcp_take(&t);
        CHECK(t.rst);
    }

    /* --- PC services: only the allowed port on the link address */
    {
        dctcp t, u;
        tcp_open(&t, LOCAL, 1032, (uint16_t)tcp_echo_port);
        tcp_send(&t, 0x18, "vmu", 3);
        pump(100);
        tcp_take(&t);
        CHECK(t.ngot == 3 && memcmp(t.got, "vmu", 3) == 0);
        tcp_open(&u, LOCAL, 1033, (uint16_t)(tcp_echo_port + 1));
        pump(50);
        tcp_take(&u);
        CHECK(u.rst);
    }

    /* --- in-process service on the link address: request in two parts, long answer, FIN */
    {
        dctcp t;
        int i;
        nat_stats_t st, st0;
        nat_get_stats(&st0);
        tcp_open(&t, LOCAL, 1034, 80);
        CHECK(t.synack);
        tcp_send(&t, 0x18, "GET / HTTP/1.0\r\n", 16);
        pump(20);
        tcp_take(&t);
        CHECK(t.ngot == 0 && svc_calls == 1);
        tcp_send(&t, 0x18, "\r\n", 2);
        for (i = 0; i < 20 && !t.fin; i++) {
            pump(20);
            tcp_take(&t);
        }
        CHECK(t.ngot == 5000 && t.got[0] == 'a' && t.got[4999] == 'a' + 4999 % 26);
        CHECK(t.fin && !t.rst);
        tcp_send(&t, 0x11, NULL, 0);
        pump(50);
        /* a 41000-byte answer (a big VMU save) arrives whole */
        {
            dctcp b;
            int k;
            tcp_open(&b, LOCAL, 1041, 80);
            CHECK(b.synack);
            tcp_send(&b, 0x18, "GET /big HTTP/1.0\r\n\r\n", 22);
            for (k = 0; k < 400 && !b.fin; k++) {
                pump(20);
                tcp_take(&b);
            }
            CHECK(b.ngot == 41000 && b.got[40999] == 'a' + 40999 % 26);
            CHECK(b.fin && !b.rst);
            tcp_send(&b, 0x11, NULL, 0);
            pump(50);
        }
        nat_get_stats(&st);
        CHECK(st.tcp_open == st0.tcp_open && st.tcp_total == st0.tcp_total);   /* never became a relay */
        /* "game website -> VMU page" on: a web page anywhere opens the service too */
        {
            dctcp w;
            int calls = svc_calls;
            tcp_open(&w, FAR2, 1036, 80);
            CHECK(w.synack);
            tcp_send(&w, 0x18, "GET /pso/ HTTP/1.0\r\n\r\n", 22);
            for (i = 0; i < 20 && !w.fin; i++) {
                pump(20);
                tcp_take(&w);
            }
            CHECK(svc_calls == calls + 1 && w.ngot == 5000 && w.fin);
            tcp_send(&w, 0x11, NULL, 0);
            pump(50);
            nat_get_stats(&st);
            CHECK(st.tcp_total == st0.tcp_total);   /* not relayed to the real site */
        }
        /* ...and off: the real site */
        {
            dctcp w;
            int calls = svc_calls;
            nat_stats_t s0, s1;
            dead_on = 0;
            nat_get_stats(&s0);
            tcp_open(&w, FAR2, 1037, 80);
            pump(100);
            nat_get_stats(&s1);
            CHECK(svc_calls == calls && s1.tcp_total == s0.tcp_total + 1);
            dead_on = 1;
        }
        /* too large a request: dropped with a reset */
        {
            static uint8_t junk[1000];
            dctcp u;
            memset(junk, 'x', sizeof junk);
            tcp_open(&u, LOCAL, 1035, 80);
            for (i = 0; i < 6 && !u.rst; i++) {
                tcp_send(&u, 0x18, junk, sizeof junk);
                pump(20);
                tcp_take(&u);
            }
            CHECK(u.rst);
        }
    }

    /* --- our own DNS names: answered here, A = the link address, AAAA = no records */
    {
        static uint8_t q[] = { 0x55, 0x66, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                               3, 'V', 'M', 'U', 5, 'l', 'o', 'c', 'a', 'l', 0, 0, 1, 0, 1 };
        int mark = nrx;
        const pkt_t *r;
        last_dns[0] = 0;
        dc_udp(LOCAL, 40002, 53, q, sizeof q);
        pump(20);
        r = find_udp(mark, LOCAL, 53, 40002);
        CHECK(r != NULL);
        if (r) {
            const uint8_t *d = r->d + 28;
            size_t dn = r->n - 28;
            CHECK(d[0] == 0x55 && d[1] == 0x66 && d[2] == 0x85 && d[3] == 0x80);
            CHECK(d[7] == 1 && dn == sizeof q + 16);
            CHECK(dn >= 4 && be32(d + dn - 4) == LOCAL);
        }
        q[sizeof q - 3] = 28;                    /* AAAA */
        mark = nrx;
        dc_udp(LOCAL, 40003, 53, q, sizeof q);
        pump(20);
        r = find_udp(mark, LOCAL, 53, 40003);
        CHECK(r && r->d[28 + 7] == 0 && r->n == 28 + sizeof q);
    }

    /* --- UDP: same source port on the PC, reply comes from the old address */
    {
        int mark = nrx;
        const pkt_t *r;
        dc_udp(FAR, 40000, (uint16_t)udp_echo_port, "ping?", 5);
        pump(50);
        r = find_udp(mark, FAR, (uint16_t)udp_echo_port, 40000);
        CHECK(r != NULL);
        CHECK(r && r->n == 20 + 8 + 5 && memcmp(r->d + 28, "ping?", 5) == 0);
        CHECK(udp_echo_seen_port == 40000);
    }

    /* --- DNS on the link address: name reported, answer from 10.250.250.1:53 */
    {
        static const uint8_t q[] = { 0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                                     4, 'g', 'a', 'm', 'e', 9, 'd', 'r', 'e', 'a', 'm', 'c', 'a', 's', 't',
                                     3, 'c', 'o', 'm', 0, 0, 1, 0, 1 };
        int mark = nrx;
        const pkt_t *r;
        dc_udp(LOCAL, 40001, 53, q, sizeof q);
        pump(50);
        CHECK(strcmp(last_dns, "game.dreamcast.com") == 0);
        r = find_udp(mark, LOCAL, 53, 40001);
        CHECK(r && (r->d[28 + 2] & 0x80));
    }

    /* --- dead_names_local: a name the real DNS says doesn't exist gets the link address */
    {
        static const uint8_t q[] = { 0x21, 0x43, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                                     4, 'd', 'e', 'a', 'd', 4, 's', 'e', 'g', 'a', 3, 'c', 'o', 'm', 0, 0, 1, 0, 1 };
        int mark = nrx;
        const pkt_t *r;
        dc_udp(LOCAL, 40004, 53, q, sizeof q);
        pump(50);
        r = find_udp(mark, LOCAL, 53, 40004);
        CHECK(r != NULL);
        if (r) {
            const uint8_t *d = r->d + 28;
            size_t dn = r->n - 28;
            CHECK(d[0] == 0x21 && d[1] == 0x43 && (d[2] & 0x80) && (d[3] & 0x0F) == 0);
            CHECK(d[7] == 1 && dn == sizeof q + 16);
            CHECK(dn >= 4 && be32(d + dn - 4) == LOCAL);
        }
    }

    /* --- DNS fallback: the first server stops answering -> the query goes to the second after
     *     2.5 s, and the second is asked first from then on */
    if (dns2_fd < 0) {
        printf("can't bind 127.0.0.2 here; skipping the DNS fallback check\n");
    } else {
        static uint8_t q[] = { 0x43, 0x21, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                               4, 'g', 'a', 'm', 'e', 9, 'd', 'r', 'e', 'a', 'm', 'c', 'a', 's', 't',
                               3, 'c', 'o', 'm', 0, 0, 1, 0, 1 };
        int mark = nrx;
        const pkt_t *r;
        dns1_mute = 1;
        dc_udp(LOCAL, 40011, 53, q, sizeof q);
        pump(1000);
        CHECK(find_udp(mark, LOCAL, 53, 40011) == NULL);     /* still waiting for the first server */
        pump(2000);
        r = find_udp(mark, LOCAL, 53, 40011);
        CHECK(r && r->d[28] == 0x43 && r->d[29] == 0x21 && (r->d[28 + 2] & 0x80));
        CHECK(strstr(last_log, "using 127.0.0.2 first") != NULL);
        q[1] = 0x22;
        mark = nrx;
        dc_udp(LOCAL, 40012, 53, q, sizeof q);
        pump(50);
        r = find_udp(mark, LOCAL, 53, 40012);                /* straight from the second one now */
        CHECK(r && r->d[29] == 0x22);
        dns1_mute = 0;
    }

    /* --- dcvoip (1285 <-> 1285): public address written out, the sender's
     *     address (as the Dreamcast knows it) written in */
    {
        int vport = 1285, vfd = bind_udp(&vport);
        if (vfd < 0) {
            printf("port 1285 busy here; skipping the voice-chat fix check\n");
        } else {
            uint8_t v[24];
            int mark = nrx;
            const pkt_t *r;
            pthread_create(&th, NULL, udp_echo, &vfd);
            memset(v, 0xAA, sizeof v);
            dc_udp(FAR, 1285, 1285, v, sizeof v);
            pump(50);
            CHECK(memcmp(udp_echo_seen + 14, "\xc0\xa8\x0a\x0a", 4) == 0);   /* public IP out */
            r = find_udp(mark, FAR, 1285, 1285);
            CHECK(r != NULL);
            CHECK(r && memcmp(r->d + 28 + 14, "\x5d\xb8\xd8\x22", 4) == 0);  /* FAR in */
            CHECK(r && r->d[28] == 0xAA && r->d[28 + 23] == 0xAA);              /* rest untouched */
        }
    }

    /* --- inbound game port: a stranger sends to PC:47000 -> Dreamcast:47000 */
    {
        int fd = socket(AF_INET, SOCK_DGRAM, 0), mark = nrx, i, found = 0;
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(LO); sa.sin_port = htons(47000);
        sendto(fd, "join", 4, 0, (struct sockaddr *)&sa, sizeof sa);
        pump(50);
        for (i = mark; i < nrx; i++) {
            const uint8_t *ip = rx[i].d;
            if (ip[9] == 17 && be16(ip + 22) == 47000 && be32(ip + 12) == LO && memcmp(ip + 28, "join", 4) == 0)
                found = 1;
        }
        CHECK(found);
        close(fd);
    }

    /* --- active FTP: PORT goes out as PASV, and we open the data connection to the Dreamcast */
    {
        static dctcp c, d;
        nat_stats_t st0, st;
        char cmd[64];
        int k, mark;
        nat_get_stats(&st0);
        tcp_open(&c, FAR, 1050, (uint16_t)ftp_port);
        CHECK(c.synack);
        for (k = 0; k < 2; k++) {            /* 0 = download, 1 = upload */
            uint16_t port = (uint16_t)(1290 + k);
            mark = nrx;
            c.ngot = 0;
            snprintf(cmd, sizeof cmd, "PORT %u,%u,%u,%u,%u,%u\r\n", (unsigned)(DC >> 24), (unsigned)(DC >> 16 & 255),
                     (unsigned)(DC >> 8 & 255), (unsigned)(DC & 255), port >> 8, port & 255);
            tcp_send(&c, 0x18, cmd, strlen(cmd));
            pump_got(&c, 30);
            CHECK(c.ngot == 30 && memcmp(c.got, "200 PORT command successful.\r\n", 30) == 0);
            CHECK(dc_answer(&d, mark, port));
            if (k == 0)
                CHECK(d.dport == 20);
            tcp_send(&c, 0x18, k ? "STOR x\r\n" : "RETR x\r\n", 8);
            pump_got(&c, 38);
            if (k) {
                static char up[1000];
                tcp_send(&d, 0x18, up, sizeof up);
                pump(20);
                tcp_send(&d, 0x18, up, sizeof up);
                pump(20);
            } else {
                int i;
                for (i = 0; i < 20 && !d.fin; i++) {
                    pump(20);
                    usleep(2000);
                    tcp_take(&d);
                }
                CHECK(d.ngot == 9000 && d.got[0] == 'f' && d.got[8999] == 'f' && d.fin);
            }
            tcp_send(&d, 0x11, NULL, 0);
            pump_got(&c, 48);
            pump(50);
            tcp_take(&d);
            CHECK(d.fin && !d.rst);
            CHECK(c.ngot == 30 + 8 + 10 && memcmp(c.got + 38, "226 Done\r\n", 10) == 0);
        }
        CHECK(ftp_stored == 2000);
        /* a refusal reaches the Dreamcast; a PORT naming someone else is not touched */
        ftp_mode = 1;
        c.ngot = 0;
        tcp_send(&c, 0x18, cmd, strlen(cmd));
        pump_got(&c, 19);
        CHECK(c.ngot == 19 && memcmp(c.got, "502 No PASV here.\r\n", 19) == 0);
        c.ngot = 0;
        tcp_send(&c, 0x18, "PORT 1,2,3,4,5,6\r\n", 18);
        pump_got(&c, 11);
        CHECK(strstr(ftp_seen, "PORT 1,2,3,4,5,6") != NULL && c.ngot == 11);
        tcp_send(&c, 0x11, NULL, 0);
        pump(100);
        tcp_take(&c);
        nat_get_stats(&st);
        CHECK(c.fin && st.tcp_open == st0.tcp_open);
    }

    /* --- inbound TCP game port: a caller on this PC connects to :47010; lwIP
     * opens it to the Dreamcast from the PC's link address and the caller's port */
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0), i, mark = nrx;
        struct sockaddr_in sa;
        socklen_t sl = sizeof sa;
        uint16_t cport;
        uint32_t peer_seq = 0;
        int syn = 0;
        dctcp t;
        char buf[64];
        nat_stats_t st0, st;
        nat_get_stats(&st0);
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(LO); sa.sin_port = htons(47010);
        CHECK(connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0);
        getsockname(fd, (struct sockaddr *)&sa, &sl);
        cport = ntohs(sa.sin_port);
        pump(30);
        for (i = mark; i < nrx; i++) {
            const uint8_t *ip = rx[i].d, *tcp = ip + 20;
            if (ip[9] == 6 && be32(ip + 12) == LOCAL && be32(ip + 16) == DC && be16(tcp + 2) == 47010 &&
                (tcp[13] & 0x12) == 0x02) {
                syn = 1;
                CHECK(be16(tcp) == cport);          /* the caller's own port */
                peer_seq = be32(tcp + 4);
            }
        }
        CHECK(syn);
        /* the Dreamcast answers as a server would */
        memset(&t, 0, sizeof t);
        t.dst = LOCAL; t.sport = 47010; t.dport = cport;
        t.snd_nxt = 90000; t.rcv_nxt = peer_seq + 1; t.seen = nrx;
        tcp_send(&t, 0x12, NULL, 0);
        pump(20);
        nat_get_stats(&st);
        CHECK(st.tcp_inbound == st0.tcp_inbound + 1);
        CHECK(send(fd, "hi dc", 5, 0) == 5);
        pump(30);
        tcp_take(&t);
        CHECK(t.ngot == 5 && memcmp(t.got, "hi dc", 5) == 0);
        tcp_send(&t, 0x18, "hi caller", 9);
        pump(30);
        {
            struct timeval tv = { 1, 0 };
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        }
        CHECK(recv(fd, buf, sizeof buf, 0) == 9 && memcmp(buf, "hi caller", 9) == 0);
        /* caller hangs up: FIN reaches the Dreamcast, it closes too, all freed */
        close(fd);
        pump(30);
        tcp_take(&t);
        CHECK(t.fin);
        tcp_send(&t, 0x11, NULL, 0);
        pump(50);
        nat_get_stats(&st);
        CHECK(st.tcp_open == st0.tcp_open);
    }

    /* --- the Dreamcast refuses (RST): the caller's connection is closed */
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0), i, mark = nrx;
        struct sockaddr_in sa;
        uint16_t sport = 0;
        uint32_t seq = 0;
        char c;
        nat_stats_t st0, st;
        nat_get_stats(&st0);
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(LO); sa.sin_port = htons(47011);
        CHECK(connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0);
        pump(30);
        for (i = mark; i < nrx; i++) {
            const uint8_t *ip = rx[i].d, *tcp = ip + 20;
            if (ip[9] == 6 && be16(tcp + 2) == 47011 && (tcp[13] & 0x12) == 0x02) {
                sport = be16(tcp);
                seq = be32(tcp + 4);
            }
        }
        CHECK(sport != 0);
        {
            dctcp t;
            memset(&t, 0, sizeof t);
            t.dst = LOCAL; t.sport = 47011; t.dport = sport; t.rcv_nxt = seq + 1;
            tcp_send(&t, 0x14, NULL, 0);           /* RST + ACK */
        }
        pump(30);
        {
            struct timeval tv = { 1, 0 };
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        }
        CHECK(recv(fd, &c, 1, 0) <= 0);
        nat_get_stats(&st);
        CHECK(st.tcp_open == st0.tcp_open);
        close(fd);
    }

    /* --- spoofed source and loopback destination are dropped */
    {
        nat_stats_t a, b;
        nat_get_stats(&a);
        {
            uint8_t u[12] = { 0, 1, 0, 2, 0, 12, 0, 0, 'x', 'x', 'x', 'x' };
            dc_ip(17, 0x01020304u, FAR, u, sizeof u, 6);
            dc_ip(17, DC, LO, u, sizeof u, 6);
        }
        pump(10);
        nat_get_stats(&b);
        CHECK(b.dropped == a.dropped + 2);
    }

    /* --- download shaper: a 5000-byte answer paced at 19200 bit/s, and a game
     * packet (UDP echo) sent during it comes back before the download ends */
    {
        dctcp t;
        int i, udp_done_at = -1, mark, fin_at = -1;
        uint64_t t0;
        unsigned long sent, dropped;
        const pkt_t *u;
        link_shaper_start(&nif, 19200, DC);
        tcp_open(&t, LOCAL, 1040, 80);
        CHECK(t.synack);
        tcp_send(&t, 0x18, "GET / HTTP/1.0\r\n\r\n", 18);
        t0 = plat_now_ms();
        mark = nrx;
        for (i = 0; i < 1000 && fin_at < 0; i++) {
            if (i == 20)
                dc_udp(FAR, 3000, (uint16_t)udp_echo_port, "game", 4);
            pump(5);
            tcp_take(&t);
            if (udp_done_at < 0 && (u = find_udp(mark, FAR, (uint16_t)udp_echo_port, 3000)) != NULL)
                udp_done_at = (int)(plat_now_ms() - t0);
            if (t.fin)
                fin_at = (int)(plat_now_ms() - t0);
            usleep(5000);
        }
        CHECK(t.ngot == 5000 && t.got[0] == 'a' && t.got[4999] == 'a' + 4999 % 26 && !t.rst);
        CHECK(fin_at >= 1800);                       /* 5000+ bytes at 19200 bit/s: >2 s, not a burst */
        CHECK(udp_done_at >= 0 && udp_done_at < fin_at - 800);
        if (verbose)
            fprintf(stderr, "  shaped: download %d ms, game packet back after %d ms\n", fin_at, udp_done_at);
        tcp_send(&t, 0x11, NULL, 0);
        pump(50);
        link_shaper_stop(&sent, &dropped);
        CHECK(sent > 10 && dropped == 0);
        CHECK(nif.output != NULL);
    }

    nat_shutdown();
    printf("test_nat: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}

/* LCP + IPCP the way a Dreamcast does it, acking lwIP's own requests */
static uint8_t lcp_req[64];
static size_t lcp_req_len;
static uint8_t lcp_req_id;
static int have_lcp_req;

static void ctl_sniff(void *ctx, const uint8_t *f, size_t n)
{
    (void)ctx;
    if (n >= 8 && f[0] == 0xFF && f[2] == 0xC0 && f[3] == 0x21 && f[4] == 1) {
        lcp_req_id = f[5];
        lcp_req_len = (size_t)(f[6] << 8 | f[7]) - 4;
        if (lcp_req_len <= sizeof lcp_req && 8 + lcp_req_len <= n) {
            memcpy(lcp_req, f + 8, lcp_req_len);
            have_lcp_req = 1;
        }
    }
    sink_frame(ctx, f, n);
}

static u32_t out_cb2(ppp_pcb *p, const void *data, u32_t len, void *ctx)
{
    (void)p; (void)ctx;
    hdlc_rx_feed(&srv_rx, (const uint8_t *)data, len, ctl_sniff, NULL);
    return len;
}

static void dc_handshake(void)
{
    static const uint8_t ipcp[] = { 3, 6, 10, 250, 250, 2, 129, 6, 10, 250, 250, 1 };
    hdlc_rx_init(&srv_rx);
    lwip_init();
    pcb = pppos_create(&nif, out_cb2, status_cb, NULL);
    {
        ip4_addr_t a;
        IP4_ADDR(&a, 10, 250, 250, 1); ppp_set_ipcp_ouraddr(pcb, &a);
        IP4_ADDR(&a, 10, 250, 250, 2); ppp_set_ipcp_hisaddr(pcb, &a);
        IP4_ADDR(&a, 10, 250, 250, 1); ppp_set_ipcp_dnsaddr(pcb, 0, &a);
    }
    netif_set_default(&nif);
    ppp_listen(pcb);
    {
        static const uint8_t lcp[] = { 1, 4, 5, 0xDC, 2, 6, 0, 0, 0, 0, 5, 6, 1, 2, 3, 4 };
        dc_ctl(0xC021, 1, 1, lcp, sizeof lcp);
    }
    pump(20);
    if (have_lcp_req)
        dc_ctl(0xC021, 2, lcp_req_id, lcp_req, lcp_req_len);
    pump(20);
    dc_ctl(0x8021, 1, 1, ipcp, sizeof ipcp);
    pump(20);
    if (last_ipcp_len)
        dc_ctl(0x8021, 2, last_ipcp_id, last_ipcp_req, last_ipcp_len);
    pump(20);
}
