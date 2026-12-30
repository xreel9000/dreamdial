/* SPDX-License-Identifier: MPL-2.0 */
/* nat.c - user-space NAT between the Dreamcast (lwIP side) and PC sockets. */
#include "nat.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../util/buf.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"

#define MAX_TCP 60          /* below MEMP_NUM_TCP_PCB, which also counts listeners in SYN */
#define MAX_LISTEN 48
#define MAX_UDP 256
#define MAX_PING 32
#define MAX_TCP_FWD 128     /* PC listeners for inbound TCP game ports */
#define MAX_SVC 6
#define SVC_IDLE_MS 60000
/* While a reply is going out, the Dreamcast may stop reading for minutes: its browser
 * shows "which VMU?" and writes the save before it takes the rest of the .VMS. lwIP's
 * own retransmit/persist timers still drop a Dreamcast that is really gone. */
#define SVC_REPLY_IDLE_MS 600000
#define MAX_POLL 1024
#define UDP_MAPS 8
#define DOWN_BUF 4096

#define CONNECT_TIMEOUT_MS 20000
#define LISTEN_IDLE_MS 60000
#define UDP_IDLE_MS 120000
#define PING_TIMEOUT_MS 10000
#define DNS_PEND 16         /* Dreamcast DNS queries waiting for an answer (for the fallback) */
#define DNS_RETRY_MS 2500   /* no answer this long -> ask the other upstream server (as the Python engine) */

#define LOCALHOST 0x7F000001u
#define DCVOIP_PORT 1285
#define DC2K2_PORT 5011

/* ------------------------------------------------------------- state */

typedef struct {
    int used;
    struct tcp_pcb *pcb;          /* NULL once the lwIP side is gone */
    plat_sock s;
    int connecting;               /* PC socket's connect still running */
    int inbound;                  /* a caller reached a game port: lwIP connects to the Dreamcast */
    int dc_connecting;            /* ... and the Dreamcast hasn't answered yet */
    uint64_t started;
    uint32_t vis_ip, real_ip;     /* as the Dreamcast sees it / where we connect */
    uint16_t vis_port, real_port;
    uint16_t dc_port;
    struct pbuf *up;              /* Dreamcast -> host, not sent yet */
    size_t up_off;
    int dc_fin, host_shut;        /* Dreamcast sent FIN / we shut the host side */
    uint8_t down[DOWN_BUF];       /* host -> Dreamcast, not taken by lwIP yet */
    size_t down_len, down_off;
    int host_eof, dc_shut;
    uint16_t ftp_data;            /* FTP: the port of a PORT command sent on as PASV, waiting for the reply */
    char ftp_line[256];           /* ... the reply so far */
    size_t ftp_n;
} tcp_relay;

typedef struct {
    int used;
    struct tcp_pcb *pcb;
    uint32_t ip;
    uint16_t port;
    uint64_t last;
} tcp_listener;

typedef struct {
    plat_sock s;
    uint16_t port;
} tcp_fwd_lis;

typedef struct {
    uint32_t vis_ip, real_ip;
    uint16_t vis_port, real_port;
} udp_map;

typedef struct {
    int used;
    int permanent;                /* an inbound game port */
    uint16_t dc_port;
    plat_sock s;
    udp_map map[UDP_MAPS];
    int nmap, next_map;
    uint64_t last;
} udp_flow;

typedef struct {
    int used;
    uint32_t ip;
    uint16_t dc_id, seq;
    uint64_t sent;
} ping_ent;

typedef struct {
    int used;
    struct tcp_pcb *pcb;
    const nat_service_t *svc;
    uint8_t *req;                 /* the request so far */
    size_t n, cap;
    uint8_t *reply;               /* answer being sent */
    size_t rlen, roff;
    int replying;
    uint64_t last;
    uint64_t last_note;           /* last "reply stalled" log line */
} svc_conn;

typedef struct {
    int used;
    uint16_t dc_port, id;         /* the Dreamcast's source port + DNS message ID */
    int server;                   /* index into cfg.dns asked last */
    int tries;
    uint64_t sent;
    size_t n;
    uint8_t q[512];
} dns_pend;

typedef struct {
    int kind;                     /* 1 tcp, 2 udp, 3 icmp, 4 game-port listener */
    int idx;
} poll_owner;

static struct {
    int ready;
    nat_config_t cfg;
    struct netif *netif;
    tcp_relay tcp[MAX_TCP];
    tcp_listener lis[MAX_LISTEN];
    udp_flow udp[MAX_UDP];
    ping_ent ping[MAX_PING];
    dns_pend dnsp[DNS_PEND];
    int dns_pref;                 /* upstream DNS server tried first (moves to the one that answers) */
    svc_conn svc[MAX_SVC];
    tcp_fwd_lis fwd[MAX_TCP_FWD];
    int nfwd;
    plat_sock icmp;
    int icmp_warned;
    uint16_t ip_id;
    uint64_t now;
    nat_stats_t st;
    poll_owner owner[MAX_POLL];
} N;

static void nlog(int level, const char *fmt, ...)
{
    char msg[256];
    va_list ap;
    if (!N.cfg.log)
        return;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    N.cfg.log(N.cfg.ctx, level, msg);
}

static const char *ipstr(uint32_t ip, char *buf)
{
    snprintf(buf, 16, "%u.%u.%u.%u", (unsigned)(ip >> 24), (unsigned)((ip >> 16) & 255),
             (unsigned)((ip >> 8) & 255), (unsigned)(ip & 255));
    return buf;
}

static uint32_t pcb_ip(const ip_addr_t *a)
{
    return lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(a)));
}

/* ---------------------------------------------------------- checksums */

static uint32_t sum16(const uint8_t *p, size_t n, uint32_t s)
{
    size_t i;
    for (i = 0; i + 1 < n; i += 2)
        s += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (n & 1)
        s += (uint32_t)(p[n - 1] << 8);
    return s;
}

static uint16_t fold(uint32_t s)
{
    while (s >> 16)
        s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;
}

static uint32_t pseudo(uint32_t src, uint32_t dst, uint8_t proto, size_t len)
{
    uint8_t ph[12];
    wr_t w = wr_init(ph, sizeof ph);
    wr_u32(&w, src);
    wr_u32(&w, dst);
    wr_u8(&w, 0);
    wr_u8(&w, proto);
    wr_u16(&w, (uint16_t)len);
    return sum16(ph, sizeof ph, 0);
}

/* ------------------------------------------------ packets to the Dreamcast */

/* l4 = transport header + payload with its checksum field zeroed */
static void send_to_dc(uint8_t proto, uint32_t src, const uint8_t *l4, size_t n, int csum_off)
{
    uint8_t pkt[1500];
    wr_t w = wr_init(pkt, sizeof pkt);
    struct pbuf *p;
    ip4_addr_t dst;
    uint16_t c;

    if (n > sizeof pkt - 20) {
        N.st.dropped++;
        return;
    }
    wr_u8(&w, 0x45);
    wr_u8(&w, 0);
    wr_u16(&w, (uint16_t)(20 + n));
    wr_u16(&w, N.ip_id++);
    wr_u16(&w, 0);
    wr_u8(&w, 64);
    wr_u8(&w, proto);
    wr_u16(&w, 0);
    wr_u32(&w, src);
    wr_u32(&w, N.cfg.dc_ip);
    c = fold(sum16(pkt, 20, 0));
    pkt[10] = (uint8_t)(c >> 8);
    pkt[11] = (uint8_t)c;
    wr_bytes(&w, l4, n);
    if (w.err)
        return;
    if (csum_off >= 0) {
        uint32_t s = sum16(pkt + 20, n, proto == 17 ? pseudo(src, N.cfg.dc_ip, proto, n) : 0);
        c = fold(s);
        if (proto == 17 && c == 0)
            c = 0xFFFF;
        pkt[20 + csum_off] = (uint8_t)(c >> 8);
        pkt[20 + csum_off + 1] = (uint8_t)c;
    }
    p = pbuf_alloc(PBUF_RAW, (u16_t)w.len, PBUF_RAM);
    if (!p) {
        N.st.dropped++;
        return;
    }
    pbuf_take(p, pkt, (u16_t)w.len);
    ip4_addr_set_u32(&dst, lwip_htonl(N.cfg.dc_ip));
    N.netif->output(N.netif, p, &dst);
    pbuf_free(p);
}

/* ----------------------------------------------------------- redirects */

static void redirect(uint8_t proto, uint32_t *ip, uint16_t port)
{
    size_t i;
    for (i = 0; i < N.cfg.nredirects; i++) {
        const nat_redirect_t *r = &N.cfg.redirects[i];
        if (r->from_ip == *ip && r->proto == proto && (r->port == 0 || r->port == port)) {
            *ip = r->to_ip;
            return;
        }
    }
}

static int local_tcp_allowed(uint16_t port)
{
    size_t i;
    for (i = 0; i < N.cfg.nlocal_tcp_ports; i++)
        if (N.cfg.local_tcp_ports[i] == port)
            return 1;
    return 0;
}

/* ----------------------------------------------------------------- TCP */

static void relay_free(tcp_relay *r)
{
    if (r->s != PLAT_BADSOCK)
        plat_close(r->s);
    if (r->up)
        pbuf_free(r->up);
    memset(r, 0, sizeof *r);
    r->s = PLAT_BADSOCK;
    if (N.st.tcp_open)
        N.st.tcp_open--;
}

/* end both sides at once (Dreamcast gets a RST) */
static void relay_abort(tcp_relay *r)
{
    if (r->pcb) {
        tcp_arg(r->pcb, NULL);
        tcp_abort(r->pcb);
        r->pcb = NULL;
    }
    relay_free(r);
}

static void relay_maybe_done(tcp_relay *r)
{
    if (r->dc_fin && r->host_shut && r->host_eof && r->dc_shut && r->down_len == 0) {
        if (r->pcb) {
            tcp_arg(r->pcb, NULL);
            tcp_recv(r->pcb, NULL);
            tcp_sent(r->pcb, NULL);
            tcp_err(r->pcb, NULL);
            if (tcp_close(r->pcb) != ERR_OK)
                tcp_abort(r->pcb);
            r->pcb = NULL;
        }
        relay_free(r);
    }
}

/* Dreamcast -> host. Returns -1 if the relay was aborted. */
static int flush_up(tcp_relay *r)
{
    while (r->up && !r->connecting) {
        struct pbuf *q = r->up;
        size_t left = q->len - r->up_off;
        long n = left ? plat_send(r->s, (const uint8_t *)q->payload + r->up_off, left) : 0;
        if (n == PLAT_AGAIN)
            return 0;
        if (n < 0) {
            relay_abort(r);
            return -1;
        }
        r->up_off += (size_t)n;
        if (r->pcb && n > 0)
            tcp_recved(r->pcb, (u16_t)n);
        if (r->up_off >= q->len) {
            r->up = q->next;
            q->next = NULL;          /* free just this one; we own the rest */
            pbuf_free(q);
            r->up_off = 0;
        }
    }
    if (!r->up && r->dc_fin && !r->host_shut && !r->connecting) {
        plat_shutdown_wr(r->s);
        r->host_shut = 1;
    }
    return 0;
}

/* host -> Dreamcast: hand buffered bytes to lwIP as far as it takes them */
static void push_down(tcp_relay *r)
{
    if (!r->pcb)
        return;
    while (r->down_off < r->down_len) {
        u16_t room = tcp_sndbuf(r->pcb);
        size_t chunk = r->down_len - r->down_off;
        if (room == 0 || tcp_sndqueuelen(r->pcb) >= TCP_SND_QUEUELEN - 1)
            break;
        if (chunk > room)
            chunk = room;
        if (tcp_write(r->pcb, r->down + r->down_off, (u16_t)chunk, TCP_WRITE_FLAG_COPY) != ERR_OK)
            break;
        r->down_off += chunk;
    }
    if (r->down_off >= r->down_len)
        r->down_len = r->down_off = 0;
    if (r->host_eof && r->down_len == 0 && !r->dc_shut) {
        /* The end of the reply. It can fail when lwIP's send queue is full; then
         * try again when the Dreamcast acknowledges something (on_sent) - else a
         * page that ends with the connection would never end for its browser. */
        if (tcp_shutdown(r->pcb, 0, 1) == ERR_OK) {
            char a[16];
            r->dc_shut = 1;
            nlog(0, "TCP %s:%u: told the Dreamcast it's the end", ipstr(r->real_ip, a), r->real_port);
        }
    }
    tcp_output(r->pcb);
}

/* DreamPi's dc2k2 fix: NBA 2K2 sends its server address in-band; the
 * Dreamcast must see the address it connected to. */
static void fix_dc2k2(tcp_relay *r, uint8_t *p, size_t n)
{
    if (N.cfg.fixes && !r->inbound && r->dc_port == DC2K2_PORT && n > 5 && p[0] == 1) {
        p[1] = (uint8_t)(r->vis_ip >> 24);
        p[2] = (uint8_t)(r->vis_ip >> 16);
        p[3] = (uint8_t)(r->vis_ip >> 8);
        p[4] = (uint8_t)r->vis_ip;
    }
}

/* ---- active FTP */

/* "PORT 192,168,1,2,4,1" from the Dreamcast's side -> "PASV". Clients send one
 * command per segment; anything else passes unchanged. */
static struct pbuf *ftp_command(tcp_relay *r, struct tcp_pcb *pcb, struct pbuf *p)
{
    char line[64];
    unsigned a[6];
    size_t n = pbuf_copy_partial(p, line, sizeof line - 1, 0);
    struct pbuf *q;
    int i;

    line[n] = 0;
    if (p->tot_len >= sizeof line || n < 2 || line[n - 1] != '\n')
        return p;
    for (i = 0; i < 4; i++)
        if ((line[i] & ~0x20) != "PORT"[i])
            return p;
    if (sscanf(line + 4, " %u,%u,%u,%u,%u,%u", &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) != 6)
        return p;
    for (i = 0; i < 6; i++)
        if (a[i] > 255)
            return p;
    if ((a[0] << 24 | a[1] << 16 | a[2] << 8 | a[3]) != N.cfg.dc_ip || a[4] < 4)
        return p;
    if (!(q = pbuf_alloc(PBUF_RAW, 6, PBUF_RAM)))
        return p;
    pbuf_take(q, "PASV\r\n", 6);
    if (p->tot_len > 6)
        tcp_recved(pcb, (u16_t)(p->tot_len - 6));   /* flush_up counts only what it sends */
    pbuf_free(p);
    r->ftp_data = (uint16_t)(a[4] << 8 | a[5]);
    r->ftp_n = 0;
    return q;
}

static int ftp_open(const tcp_relay *ctl, uint16_t port);

/* the server's answer to that PASV: open the data connection, and tell the
 * Dreamcast its PORT worked. Works on r->down; a refusal passes unchanged. */
static void ftp_reply(tcp_relay *r)
{
    size_t k = 0, rest;
    const char *say;
    unsigned a[6];
    char *q;

    while (k < r->down_len && r->ftp_n < sizeof r->ftp_line - 1) {
        r->ftp_line[r->ftp_n++] = (char)r->down[k++];
        if (r->ftp_line[r->ftp_n - 1] == '\n')
            break;
    }
    r->ftp_line[r->ftp_n] = 0;
    if (!r->host_eof && r->ftp_n < sizeof r->ftp_line - 1 && (!r->ftp_n || r->ftp_line[r->ftp_n - 1] != '\n')) {
        r->down_len = 0;             /* the rest of the line is still to come */
        return;
    }
    say = r->ftp_line;
    if (!strncmp(say, "227", 3)) {
        q = r->ftp_line + 3;
        while (*q && (*q < '0' || *q > '9'))
            q++;
        say = "425 Can't open data connection.\r\n";
        /* the address in it may be the server's private one: use the one we are connected to */
        if (sscanf(q, "%u,%u,%u,%u,%u,%u", &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) == 6 &&
            a[4] < 256 && a[5] < 256 && ftp_open(r, (uint16_t)(a[4] << 8 | a[5])))
            say = "200 PORT command successful.\r\n";
    }
    rest = r->down_len - k;
    if (strlen(say) + rest > sizeof r->down)
        rest = sizeof r->down - strlen(say);         /* can't be: a server waits for the next command */
    memmove(r->down + strlen(say), r->down + k, rest);
    memcpy(r->down, say, strlen(say));
    r->down_len = strlen(say) + rest;
    r->ftp_data = 0;
    r->ftp_n = 0;
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    tcp_relay *r = arg;
    (void)err;
    if (!r) {
        if (p)
            pbuf_free(p);
        return ERR_OK;
    }
    if (p && !r->inbound && !r->ftp_data && r->vis_port == (N.cfg.ftp_port ? N.cfg.ftp_port : 21))
        p = ftp_command(r, pcb, p);
    if (!p) {
        char a[16];
        r->dc_fin = 1;
        nlog(0, "TCP %s:%u: the Dreamcast closed its side", ipstr(r->real_ip, a), r->real_port);
    } else if (r->up) {
        pbuf_cat(r->up, p);
    } else {
        r->up = p;
        r->up_off = 0;
    }
    /* acknowledge at once: lwIP would wait up to 250 ms, and the Dreamcast sends
     * its next piece only after that (uploads ran at a third of the line's speed) */
    tcp_set_flags(pcb, TF_ACK_NOW);
    if (flush_up(r) < 0)
        return ERR_ABRT;
    (void)pcb;
    relay_maybe_done(r);
    return ERR_OK;
}

static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    tcp_relay *r = arg;
    (void)pcb; (void)len;
    if (r)
        push_down(r);
    return ERR_OK;
}

static void on_err(void *arg, err_t err)
{
    tcp_relay *r = arg;
    (void)err;
    if (!r)
        return;
    r->pcb = NULL;             /* lwIP already freed it */
    relay_free(r);
}

static tcp_listener *find_listener(uint32_t ip, uint16_t port)
{
    int i;
    for (i = 0; i < MAX_LISTEN; i++)
        if (N.lis[i].used && N.lis[i].ip == ip && N.lis[i].port == port)
            return &N.lis[i];
    return NULL;
}

/* ------------------------------------------- in-process services */

/* Our port on the link address, or - while dead_names_local is on ("game
 * website -> VMU page", one call) - any web page anywhere: a game's links
 * (parked domains, today's sites, revivals) all open the VMU page then. Web
 * = port 80 only; game servers use their own ports and are never touched. */
static const nat_service_t *find_service(uint32_t ip, uint16_t port)
{
    size_t i;
    int web = 0;
    if (ip != N.cfg.local_ip) {
        if (port != 80 || !N.cfg.dead_names_local || !N.cfg.dead_names_local())
            return NULL;
        web = 1;
    }
    for (i = 0; i < N.cfg.nservices; i++)
        if (N.cfg.services[i].port == port) {
            if (web) {
                char a[16];
                nlog(0, "Web page at %s: sent to the VMU page", ipstr(ip, a));
            }
            return &N.cfg.services[i];
        }
    return NULL;
}

static void svc_free(svc_conn *c)
{
    free(c->req);
    free(c->reply);
    memset(c, 0, sizeof *c);
}

static void svc_detach(svc_conn *c)
{
    tcp_arg(c->pcb, NULL);
    tcp_recv(c->pcb, NULL);
    tcp_sent(c->pcb, NULL);
    tcp_err(c->pcb, NULL);
}

static void svc_abort(svc_conn *c)
{
    if (c->pcb) {
        svc_detach(c);
        tcp_abort(c->pcb);
    }
    svc_free(c);
}

/* 0 = still sending, 1 = done and closed, -1 = aborted (callers inside an
 * lwIP callback must then return ERR_ABRT). */
static int svc_push(svc_conn *c)
{
    while (c->roff < c->rlen) {
        u16_t room = tcp_sndbuf(c->pcb);
        size_t chunk = c->rlen - c->roff;
        if (room == 0 || tcp_sndqueuelen(c->pcb) >= TCP_SND_QUEUELEN - 1)
            break;
        if (chunk > room)
            chunk = room;
        /* a few segments per write: tcp_write is all-or-nothing, and an uncopied write
         * takes two queue entries per segment, so one big write (a 40 KB .VMS) could
         * never fit TCP_SND_QUEUELEN and nothing at all went out */
        if (chunk > 4u * tcp_mss(c->pcb))
            chunk = 4u * tcp_mss(c->pcb);
        if (tcp_write(c->pcb, c->reply + c->roff, (u16_t)chunk, 0) != ERR_OK)
            break;
        c->roff += chunk;
    }
    tcp_output(c->pcb);
    if (c->roff >= c->rlen && tcp_sndqueuelen(c->pcb) == 0) {
        /* all acknowledged (the reply buffer was handed to lwIP uncopied) */
        int r = 1;
        svc_detach(c);
        if (tcp_close(c->pcb) != ERR_OK) {
            tcp_abort(c->pcb);
            r = -1;
        }
        svc_free(c);
        return r;
    }
    return 0;
}

static int svc_run(svc_conn *c, int eof)
{
    uint8_t *reply = NULL;
    size_t rlen = 0;
    int r = c->svc->handle(c->svc->ctx, c->req ? c->req : (const uint8_t *)"", c->n, eof, &reply, &rlen);
    if (r == 0 && !eof)
        return 0;
    if (r != 1 || !reply) {
        free(reply);
        svc_abort(c);
        return -1;
    }
    c->reply = reply;
    c->rlen = rlen;
    c->replying = 1;
    free(c->req);
    c->req = NULL;
    c->n = c->cap = 0;
    return svc_push(c);
}

static err_t svc_on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    svc_conn *c = arg;
    (void)err;
    if (!c) {
        if (p) {
            tcp_recved(pcb, p->tot_len);
            pbuf_free(p);
        }
        return ERR_OK;
    }
    c->last = N.now;
    if (!p) {
        if (c->replying)
            return ERR_OK;
        return svc_run(c, 1) < 0 ? ERR_ABRT : ERR_OK;
    }
    tcp_recved(pcb, p->tot_len);
    tcp_set_flags(pcb, TF_ACK_NOW);  /* at once, see on_recv (VMU uploads) */
    if (c->replying) {               /* one request per connection: ignore the rest */
        pbuf_free(p);
        return ERR_OK;
    }
    if (c->n + p->tot_len > c->svc->max_request) {
        pbuf_free(p);
        nlog(2, "Request to our port %u too large; dropped", c->svc->port);
        svc_abort(c);
        return ERR_ABRT;
    }
    if (c->n + p->tot_len > c->cap) {
        size_t cap = c->cap ? c->cap : 2048;
        uint8_t *nb;
        while (cap < c->n + p->tot_len)
            cap *= 2;
        if (cap > c->svc->max_request)
            cap = c->svc->max_request;
        if (!(nb = realloc(c->req, cap))) {
            pbuf_free(p);
            svc_abort(c);
            return ERR_ABRT;
        }
        c->req = nb;
        c->cap = cap;
    }
    c->n += pbuf_copy_partial(p, c->req + c->n, p->tot_len, 0);
    pbuf_free(p);
    return svc_run(c, 0) < 0 ? ERR_ABRT : ERR_OK;
}

static err_t svc_on_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    svc_conn *c = arg;
    (void)pcb; (void)len;
    if (c && c->replying) {
        c->last = N.now;
        if (svc_push(c) < 0)
            return ERR_ABRT;
    }
    return ERR_OK;
}

static void svc_on_err(void *arg, err_t err)
{
    svc_conn *c = arg;
    (void)err;
    if (c) {
        c->pcb = NULL;               /* lwIP freed it */
        svc_free(c);
    }
}

static err_t svc_accept(struct tcp_pcb *pcb, const nat_service_t *svc)
{
    svc_conn *c = NULL;
    int i;
    for (i = 0; i < MAX_SVC; i++)
        if (!N.svc[i].used) {
            c = &N.svc[i];
            break;
        }
    if (!c) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    memset(c, 0, sizeof *c);
    c->used = 1;
    c->pcb = pcb;
    c->svc = svc;
    c->last = N.now;
    tcp_arg(pcb, c);
    tcp_recv(pcb, svc_on_recv);
    tcp_sent(pcb, svc_on_sent);
    tcp_err(pcb, svc_on_err);
    tcp_nagle_disable(pcb);
    return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    tcp_relay *r = NULL;
    char a[16];
    int i;
    (void)arg;
    if (err != ERR_OK || !pcb)
        return ERR_VAL;
    {
        const nat_service_t *svc = find_service(pcb_ip(&pcb->local_ip), pcb->local_port);
        tcp_listener *l = find_listener(pcb_ip(&pcb->local_ip), pcb->local_port);
        if (l)
            l->last = N.now;
        if (svc)
            return svc_accept(pcb, svc);
    }
    for (i = 0; i < MAX_TCP; i++)
        if (!N.tcp[i].used) {
            r = &N.tcp[i];
            break;
        }
    if (!r) {
        nlog(2, "Too many TCP connections; refusing one");
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    memset(r, 0, sizeof *r);
    r->used = 1;
    r->pcb = pcb;
    r->s = PLAT_BADSOCK;
    r->vis_ip = pcb_ip(&pcb->local_ip);
    r->vis_port = pcb->local_port;
    r->dc_port = pcb->remote_port;
    r->real_ip = r->vis_ip;
    r->real_port = r->vis_port;
    r->started = N.now;
    N.st.tcp_open++;
    N.st.tcp_total++;
    {
        tcp_listener *l = find_listener(r->vis_ip, r->vis_port);
        if (l)
            l->last = N.now;
    }

    if (r->vis_ip == N.cfg.local_ip) {
        if (!local_tcp_allowed(r->vis_port)) {
            relay_abort(r);
            return ERR_ABRT;
        }
        r->real_ip = LOCALHOST;
    } else {
        redirect(6, &r->real_ip, r->real_port);
    }
    r->s = plat_tcp_connect(r->real_ip, r->real_port);
    if (r->s == PLAT_BADSOCK) {
        N.st.tcp_failed++;
        nlog(0, "Could not connect to %s:%u", ipstr(r->real_ip, a), r->real_port);
        relay_abort(r);
        return ERR_ABRT;
    }
    r->connecting = 1;
    tcp_arg(pcb, r);
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_err);
    tcp_nagle_disable(pcb);
    nlog(0, "TCP %s:%u", ipstr(r->real_ip, a), r->real_port);
    return ERR_OK;
}

/* lwIP has no "listen on every port": open one for this SYN's destination */
static void ensure_listener(uint32_t ip, uint16_t port)
{
    tcp_listener *l = find_listener(ip, port), *free_l = NULL;
    struct tcp_pcb *t, *lp;
    ip4_addr_t a;
    int i;

    if (l) {
        l->last = N.now;
        return;
    }
    for (i = 0; i < MAX_LISTEN; i++)
        if (!N.lis[i].used) {
            free_l = &N.lis[i];
            break;
        }
    if (!free_l) {   /* reuse the least recently used */
        free_l = &N.lis[0];
        for (i = 1; i < MAX_LISTEN; i++)
            if (N.lis[i].last < free_l->last)
                free_l = &N.lis[i];
        tcp_close(free_l->pcb);
        free_l->used = 0;
    }
    t = tcp_new();
    if (!t)
        return;
    ip4_addr_set_u32(&a, lwip_htonl(ip));
    if (tcp_bind(t, &a, port) != ERR_OK) {
        tcp_abort(t);
        return;
    }
    lp = tcp_listen_with_backlog(t, 8);
    if (!lp) {
        tcp_abort(t);
        return;
    }
    tcp_accept(lp, on_accept);
    free_l->used = 1;
    free_l->pcb = lp;
    free_l->ip = ip;
    free_l->port = port;
    free_l->last = N.now;
}

/* ------------------------------------------- inbound TCP game ports */

static err_t on_dc_connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
    tcp_relay *r = arg;
    (void)pcb;
    if (!r || err != ERR_OK)
        return ERR_OK;
    r->dc_connecting = 0;
    push_down(r);
    return ERR_OK;
}

/* FTP data: one connection to the server, one to the Dreamcast from the
 * server's address, port 20, as a server would open it. */
static int ftp_open(const tcp_relay *ctl, uint16_t port)
{
    tcp_relay *r = NULL;
    struct tcp_pcb *pcb;
    ip4_addr_t a;
    char b[16];
    int i;

    for (i = 0; i < MAX_TCP; i++)
        if (!N.tcp[i].used) {
            r = &N.tcp[i];
            break;
        }
    pcb = r ? tcp_new() : NULL;
    if (!pcb)
        return 0;
    ip4_addr_set_u32(&a, lwip_htonl(ctl->vis_ip));
    if (tcp_bind(pcb, &a, 20) != ERR_OK && tcp_bind(pcb, &a, 0) != ERR_OK) {
        tcp_abort(pcb);
        return 0;
    }
    memset(r, 0, sizeof *r);
    r->s = plat_tcp_connect(ctl->real_ip, port);
    if (r->s == PLAT_BADSOCK) {
        tcp_abort(pcb);
        return 0;
    }
    r->used = 1;
    r->inbound = r->dc_connecting = r->connecting = 1;
    r->pcb = pcb;
    r->vis_ip = ctl->vis_ip;
    r->real_ip = ctl->real_ip;
    r->vis_port = pcb->local_port;
    r->real_port = port;
    r->dc_port = ctl->ftp_data;
    r->started = N.now;
    N.st.tcp_open++;
    N.st.tcp_total++;
    tcp_arg(pcb, r);
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_err);
    tcp_nagle_disable(pcb);
    ip4_addr_set_u32(&a, lwip_htonl(N.cfg.dc_ip));
    if (tcp_connect(pcb, &a, r->dc_port, on_dc_connected) != ERR_OK) {
        relay_abort(r);
        return 0;
    }
    nlog(0, "FTP data: %s:%u to the Dreamcast's port %u", ipstr(r->real_ip, b), port, r->dc_port);
    return 1;
}

/* A caller reached one of the game ports on the PC: open the same
 * connection to the Dreamcast, from the caller's address and port, so the
 * game sees who is really calling (peer-to-peer games check). */
static void inbound_accept(tcp_fwd_lis *l)
{
    int tries;
    for (tries = 0; tries < 8; tries++) {
        uint32_t ip = 0, vis;
        uint16_t port = 0;
        tcp_relay *r = NULL;
        struct tcp_pcb *pcb;
        ip4_addr_t a;
        char b[16];
        int i;
        plat_sock s = plat_tcp_accept(l->s, &ip, &port);
        if (s == PLAT_BADSOCK)
            return;
        for (i = 0; i < MAX_TCP; i++)
            if (!N.tcp[i].used) {
                r = &N.tcp[i];
                break;
            }
        /* the Dreamcast's replies to loopback or our own link address would be
         * dropped as spoofed: a caller on this PC shows as the PC's end */
        vis = ((ip >> 24) == 127 || ip == N.cfg.dc_ip) ? N.cfg.local_ip : ip;
        pcb = r ? tcp_new() : NULL;
        if (!pcb) {
            nlog(2, "Too many TCP connections; refusing a game connection on port %u", l->port);
            plat_close(s);
            continue;
        }
        ip4_addr_set_u32(&a, lwip_htonl(vis));
        if (tcp_bind(pcb, &a, port) != ERR_OK && tcp_bind(pcb, &a, 0) != ERR_OK) {
            tcp_abort(pcb);
            plat_close(s);
            continue;
        }
        memset(r, 0, sizeof *r);
        r->used = 1;
        r->inbound = 1;
        r->dc_connecting = 1;
        r->pcb = pcb;
        r->s = s;
        r->vis_ip = r->real_ip = vis;
        r->vis_port = r->real_port = pcb->local_port;
        r->dc_port = l->port;
        r->started = N.now;
        N.st.tcp_open++;
        N.st.tcp_total++;
        N.st.tcp_inbound++;
        tcp_arg(pcb, r);
        tcp_recv(pcb, on_recv);
        tcp_sent(pcb, on_sent);
        tcp_err(pcb, on_err);
        tcp_nagle_disable(pcb);
        ip4_addr_set_u32(&a, lwip_htonl(N.cfg.dc_ip));
        if (tcp_connect(pcb, &a, l->port, on_dc_connected) != ERR_OK) {
            relay_abort(r);
            continue;
        }
        nlog(1, "Game connection from %s:%u to the Dreamcast's port %u", ipstr(ip, b), port, l->port);
    }
}

static void tcp_poll_done(tcp_relay *r, int got)
{
    char a[16];
    if (r->connecting) {
        int e;
        if (!(got & (PLAT_WRITE | PLAT_READ)))
            return;
        e = plat_connect_error(r->s);
        if (e) {
            N.st.tcp_failed++;
            nlog(0, "Connection to %s:%u failed", ipstr(r->real_ip, a), r->real_port);
            relay_abort(r);
            return;
        }
        r->connecting = 0;
        if (flush_up(r) < 0)
            return;
    }
    if ((got & PLAT_WRITE) && r->up) {
        if (flush_up(r) < 0)
            return;
    }
    if ((got & PLAT_READ) && r->pcb && r->down_len == 0 && !r->host_eof) {
        size_t room = tcp_sndbuf(r->pcb);
        long n;
        if (room > sizeof r->down)
            room = sizeof r->down;
        if (room == 0)
            return;
        n = plat_recv(r->s, r->down, room);
        if (n == PLAT_AGAIN)
            return;
        if (n < 0) {
            nlog(0, "TCP %s:%u: reset by the server", ipstr(r->real_ip, a), r->real_port);
            relay_abort(r);
            return;
        }
        if (n == 0) {
            r->host_eof = 1;
            nlog(0, "TCP %s:%u: the server closed its side", ipstr(r->real_ip, a), r->real_port);
        } else {
            r->down_len = (size_t)n;
            r->down_off = 0;
            fix_dc2k2(r, r->down, r->down_len);
        }
        if (r->ftp_data)
            ftp_reply(r);
        push_down(r);
    }
    if (r->used)
        relay_maybe_done(r);
}

/* ----------------------------------------------------------------- UDP */

static udp_flow *find_flow(uint16_t dc_port)
{
    int i;
    for (i = 0; i < MAX_UDP; i++)
        if (N.udp[i].used && N.udp[i].dc_port == dc_port)
            return &N.udp[i];
    return NULL;
}

static udp_flow *open_flow(uint16_t dc_port, int permanent)
{
    udp_flow *f = NULL;
    uint16_t bound = 0;
    int i;
    for (i = 0; i < MAX_UDP; i++)
        if (!N.udp[i].used) {
            f = &N.udp[i];
            break;
        }
    if (!f) {
        uint64_t oldest = UINT64_MAX;
        for (i = 0; i < MAX_UDP; i++)
            if (!N.udp[i].permanent && N.udp[i].last < oldest) {
                oldest = N.udp[i].last;
                f = &N.udp[i];
            }
        if (!f)
            return NULL;
        plat_close(f->s);
        f->used = 0;
        N.st.udp_open--;
    }
    memset(f, 0, sizeof *f);
    /* same port as the Dreamcast when we can get it (peer-to-peer games) */
    f->s = plat_udp_open(dc_port, &bound);
    if (f->s == PLAT_BADSOCK && !permanent)
        f->s = plat_udp_open(0, &bound);
    if (f->s == PLAT_BADSOCK)
        return NULL;
    f->used = 1;
    f->permanent = permanent;
    f->dc_port = dc_port;
    f->last = N.now;
    N.st.udp_open++;
    return f;
}

static void flow_map(udp_flow *f, uint32_t vis_ip, uint16_t vis_port, uint32_t real_ip, uint16_t real_port)
{
    int i;
    for (i = 0; i < f->nmap; i++)
        if (f->map[i].real_ip == real_ip && f->map[i].real_port == real_port) {
            f->map[i].vis_ip = vis_ip;
            f->map[i].vis_port = vis_port;
            return;
        }
    i = f->nmap < UDP_MAPS ? f->nmap++ : (f->next_map++ % UDP_MAPS);
    f->map[i].vis_ip = vis_ip;
    f->map[i].vis_port = vis_port;
    f->map[i].real_ip = real_ip;
    f->map[i].real_port = real_port;
}

/* DNS query name for the log and Dreamcast Now */
static void report_dns(const uint8_t *p, size_t n)
{
    rd_t r = rd_init(p, n);
    char name[256];
    size_t k = 0;
    int labels = 0;
    if (!N.cfg.dns_query)
        return;
    (void)rd_bytes(&r, 12);
    for (;;) {
        uint8_t len = rd_u8(&r);
        const uint8_t *lab;
        size_t i;
        if (r.err || len > 63 || ++labels > 64)
            return;
        if (len == 0)
            break;
        lab = rd_bytes(&r, len);
        if (!lab || k + len + 2 > sizeof name)
            return;
        if (k)
            name[k++] = '.';
        for (i = 0; i < len; i++)
            name[k++] = (lab[i] > 0x20 && lab[i] < 0x7F) ? (char)lab[i] : '?';
    }
    name[k] = 0;
    if (k)
        N.cfg.dns_query(N.cfg.ctx, name);
}

/* the answer to a Dreamcast DNS query, for the debug log: rcode, answers, first address */
static void report_dns_answer(const uint8_t *p, size_t n)
{
    rd_t r = rd_init(p, n);
    unsigned flags, qd, an, i;
    char a[16] = "-";
    if (!N.cfg.log)
        return;
    (void)rd_u16(&r);
    flags = rd_u16(&r);
    qd = rd_u16(&r);
    an = rd_u16(&r);
    (void)rd_bytes(&r, 4);
    for (i = 0; i < qd + an && !r.err; i++) {
        for (;;) {                          /* skip a name (labels or a pointer) */
            uint8_t len = rd_u8(&r);
            if (r.err || len == 0)
                break;
            if ((len & 0xC0) == 0xC0) {
                (void)rd_u8(&r);
                break;
            }
            (void)rd_bytes(&r, len);
        }
        if (i < qd) {
            (void)rd_bytes(&r, 4);
        } else {
            uint16_t type = rd_u16(&r), dlen;
            const uint8_t *d;
            (void)rd_bytes(&r, 6);
            dlen = rd_u16(&r);
            d = rd_bytes(&r, dlen);
            if (d && type == 1 && dlen == 4) {
                snprintf(a, sizeof a, "%u.%u.%u.%u", d[0], d[1], d[2], d[3]);
                break;
            }
        }
    }
    nlog(0, "DNS answer to the Dreamcast: rcode %u, %u answer(s), address %s, %u bytes", flags & 15, an, a,
         (unsigned)n);
}

/* DreamPi's dcvoip fix (Planet Ring voice chat carries addresses in-band).
 * off = offset in the UDP payload. */
static int dcvoip_off(size_t payload_len)
{
    if (payload_len == 56)       /* UDP length 64 */
        return 0x46 - 28;
    if (payload_len == 24)       /* UDP length 32 */
        return 0x2A - 28;
    return -1;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* A query for one of our own names (vmu.local): answer it here with one A
 * record (no records for other types), like dreamdial_engine.py. 1 = answered. */
static int dns_local(const uint8_t *q, size_t n, uint16_t dc_port)
{
    rd_t r = rd_init(q, n);
    char name[256];
    size_t k = 0, qend, i;
    uint16_t id, flags, qtype;
    uint8_t out[8 + 512];
    wr_t w;
    int labels = 0, match = 0;

    if (!N.cfg.nlocal_names)
        return 0;
    id = rd_u16(&r);
    flags = rd_u16(&r);
    if (rd_u16(&r) != 1 || (flags & 0x8000))     /* one question, a query */
        return 0;
    (void)rd_bytes(&r, 6);
    for (;;) {
        uint8_t len = rd_u8(&r);
        const uint8_t *lab;
        if (r.err || len > 63 || ++labels > 64)
            return 0;
        if (len == 0)
            break;
        if (!(lab = rd_bytes(&r, len)) || k + len + 2 > sizeof name)
            return 0;
        if (k)
            name[k++] = '.';
        for (i = 0; i < len; i++)
            name[k++] = (char)tolower(lab[i]);
    }
    name[k] = 0;
    qtype = rd_u16(&r);
    (void)rd_u16(&r);
    if (r.err)
        return 0;
    qend = r.pos;
    for (i = 0; i < N.cfg.nlocal_names && !match; i++)
        match = !strcmp(name, N.cfg.local_names[i]);
    if (!match)
        return 0;
    w = wr_init(out, sizeof out);
    wr_u16(&w, 53);
    wr_u16(&w, dc_port);
    wr_u16(&w, 0);                   /* length, below */
    wr_u16(&w, 0);
    wr_u16(&w, id);
    wr_u16(&w, (uint16_t)(0x8480 | (flags & 0x0100)));   /* answer, authoritative, RD copied */
    wr_u16(&w, 1);
    wr_u16(&w, (qtype == 1 || qtype == 255) ? 1 : 0);
    wr_u16(&w, 0);
    wr_u16(&w, 0);
    wr_bytes(&w, q + 12, qend - 12);
    if (qtype == 1 || qtype == 255) {
        wr_u16(&w, 0xC00C);
        wr_u16(&w, 1);
        wr_u16(&w, 1);
        wr_u32(&w, 60);
        wr_u16(&w, 4);
        wr_u32(&w, N.cfg.local_ip);
    }
    if (w.err)
        return 0;
    out[4] = (uint8_t)(w.len >> 8);
    out[5] = (uint8_t)w.len;
    send_to_dc(17, N.cfg.local_ip, out, w.len, 6);
    return 1;
}

/* dead_names_local: turn an upstream NXDOMAIN answer to an A (or ANY) question
 * into an answer with local_ip, like dns_local(). 1 = sent instead. */
static int dns_dead_to_local(const uint8_t *a, size_t n, uint16_t dc_port)
{
    rd_t r = rd_init(a, n);
    char name[256];
    size_t k = 0, qend, i;
    uint16_t id, flags, qtype;
    uint8_t out[8 + 512];
    wr_t w;
    int labels = 0;

    if (!N.cfg.dead_names_local || !N.cfg.dead_names_local())
        return 0;
    id = rd_u16(&r);
    flags = rd_u16(&r);
    if (rd_u16(&r) != 1 || !(flags & 0x8000) || (flags & 0x000F) != 3)   /* one question, NXDOMAIN */
        return 0;
    (void)rd_bytes(&r, 6);
    for (;;) {
        uint8_t len = rd_u8(&r);
        const uint8_t *lab;
        if (r.err || len > 63 || ++labels > 64)
            return 0;
        if (len == 0)
            break;
        if (!(lab = rd_bytes(&r, len)) || k + len + 2 > sizeof name)
            return 0;
        if (k)
            name[k++] = '.';
        for (i = 0; i < len; i++)
            name[k++] = (char)tolower(lab[i]);
    }
    name[k] = 0;
    qtype = rd_u16(&r);
    (void)rd_u16(&r);
    if (r.err || (qtype != 1 && qtype != 255) || labels < 3)   /* a.b: no bare one-label names */
        return 0;
    qend = r.pos;
    w = wr_init(out, sizeof out);
    wr_u16(&w, 53);
    wr_u16(&w, dc_port);
    wr_u16(&w, 0);                   /* length, below */
    wr_u16(&w, 0);
    wr_u16(&w, id);
    wr_u16(&w, (uint16_t)(0x8080 | (flags & 0x0100)));   /* answer, RD copied, RA */
    wr_u16(&w, 1);
    wr_u16(&w, 1);
    wr_u16(&w, 0);
    wr_u16(&w, 0);
    wr_bytes(&w, a + 12, qend - 12);
    wr_u16(&w, 0xC00C);
    wr_u16(&w, 1);
    wr_u16(&w, 1);
    wr_u32(&w, 0);                   /* TTL 0: don't keep it past this call */
    wr_u16(&w, 4);
    wr_u32(&w, N.cfg.local_ip);
    if (w.err)
        return 0;
    out[4] = (uint8_t)(w.len >> 8);
    out[5] = (uint8_t)w.len;
    send_to_dc(17, N.cfg.local_ip, out, w.len, 6);
    nlog(1, "%s doesn't exist any more: sent to the VMU page", name);
    return 1;
}

/* ---- DNS fallback: an upstream server that doesn't answer in DNS_RETRY_MS gets the query
 * passed to the other one, which is then tried first (dreamdial_engine.py DnsProxy) */

static int dns_first(void)
{
    return N.dns_pref == 1 && N.cfg.dns[1] ? 1 : 0;
}

static void dns_remember(uint16_t dc_port, const uint8_t *q, size_t n, int server)
{
    dns_pend *e = NULL, *old = NULL;
    int i;
    if (n < 12 || n > sizeof N.dnsp[0].q || !N.cfg.dns[1])
        return;                         /* only one server: nothing to fall back to */
    for (i = 0; i < DNS_PEND; i++) {
        dns_pend *d = &N.dnsp[i];
        if (d->used && d->dc_port == dc_port && d->id == (uint16_t)(q[0] << 8 | q[1])) {
            e = d;                      /* the Dreamcast resent it: start over */
            break;
        }
        if (!d->used && !e)
            e = d;
        if (d->used && (!old || d->sent < old->sent))
            old = d;
    }
    if (!e)
        e = old;                        /* full: forget the oldest */
    e->used = 1;
    e->dc_port = dc_port;
    e->id = (uint16_t)(q[0] << 8 | q[1]);
    e->server = server;
    e->tries = 1;
    e->sent = N.now;
    e->n = n;
    memcpy(e->q, q, n);
}

static void dns_answered(uint16_t dc_port, const uint8_t *a, size_t n, uint32_t from)
{
    int i;
    if (n < 2)
        return;
    for (i = 0; i < DNS_PEND; i++) {
        dns_pend *d = &N.dnsp[i];
        if (d->used && d->dc_port == dc_port && d->id == (uint16_t)(a[0] << 8 | a[1])) {
            d->used = 0;
            /* only the fallback's answer moves the preference (a late one from the slow server doesn't) */
            if (d->tries >= 2 && from == N.cfg.dns[d->server] && d->server != dns_first()) {
                char x[16], y[16];
                nlog(1, "DNS server %s didn't answer: using %s first now", ipstr(N.cfg.dns[dns_first()], x),
                     ipstr(from, y));
                N.dns_pref = d->server;
            }
            return;
        }
    }
}

static void dns_tick(void)
{
    int i;
    for (i = 0; i < DNS_PEND; i++) {
        dns_pend *d = &N.dnsp[i];
        udp_flow *f;
        uint32_t real;
        uint16_t port = N.cfg.dns_port ? N.cfg.dns_port : 53;
        if (!d->used || N.now - d->sent < DNS_RETRY_MS)
            continue;
        if (d->tries >= 2) {
            nlog(1, "DNS: no answer from either server");
            d->used = 0;
            continue;
        }
        f = find_flow(d->dc_port);
        if (!f) {
            d->used = 0;
            continue;
        }
        d->server = 1 - d->server;
        d->tries++;
        d->sent = N.now;
        real = N.cfg.dns[d->server];
        flow_map(f, N.cfg.local_ip, 53, real, port);
        if (plat_sendto(f->s, d->q, d->n, real, port) >= 0)
            N.st.udp_tx++;
    }
}

static void udp_from_dc(const uint8_t *ip, size_t iplen, size_t ihl)
{
    rd_t r = rd_init(ip + ihl, iplen - ihl);
    uint16_t sport = rd_u16(&r), dport = rd_u16(&r), ulen = rd_u16(&r);
    uint32_t dst = (uint32_t)ip[16] << 24 | (uint32_t)ip[17] << 16 | (uint32_t)ip[18] << 8 | ip[19];
    uint32_t real = dst;
    uint16_t real_port = dport;
    uint8_t payload[1500];
    size_t plen;
    udp_flow *f;

    (void)rd_u16(&r);
    if (r.err || ulen < 8 || ulen > iplen - ihl) {
        N.st.dropped++;
        return;
    }
    plen = (size_t)ulen - 8;
    memcpy(payload, ip + ihl + 8, plen);

    if (dst == N.cfg.local_ip) {
        if (dport != 53 || (!N.cfg.dns[0] && !N.cfg.nlocal_names)) {
            N.st.dropped++;
            return;
        }
        report_dns(payload, plen);
        if (dns_local(payload, plen, sport))
            return;
        if (!N.cfg.dns[0]) {
            N.st.dropped++;
            return;
        }
        real = N.cfg.dns[dns_first()];
        real_port = N.cfg.dns_port ? N.cfg.dns_port : 53;   /* answers map back to local_ip:53 */
        dns_remember(sport, payload, plen, dns_first());
    } else {
        redirect(17, &real, dport);
    }

    if (N.cfg.fixes && N.cfg.public_ip && sport == DCVOIP_PORT && dport == DCVOIP_PORT) {
        int off = dcvoip_off(plen);
        if (off >= 0)
            put32(payload + off, N.cfg.public_ip);
    }

    f = find_flow(sport);
    if (!f)
        f = open_flow(sport, 0);
    if (!f) {
        N.st.dropped++;
        return;
    }
    f->last = N.now;
    if (real != dst || real_port != dport)
        flow_map(f, dst, dport, real, real_port);
    if (plat_sendto(f->s, payload, plen, real, real_port) >= 0)
        N.st.udp_tx++;
    else
        N.st.dropped++;
}

static void udp_poll_done(udp_flow *f)
{
    uint8_t buf[8 + 1472];
    int k;
    for (k = 0; k < 16; k++) {          /* drain a few per round */
        uint32_t ip, vis_ip;
        uint16_t port, vis_port;
        long n = plat_recvfrom(f->s, buf + 8, sizeof buf - 8, &ip, &port);
        int i;
        wr_t w;
        if (n < 0)
            return;
        vis_ip = ip;
        vis_port = port;
        for (i = 0; i < f->nmap; i++)
            if (f->map[i].real_ip == ip && f->map[i].real_port == port) {
                vis_ip = f->map[i].vis_ip;
                vis_port = f->map[i].vis_port;
                break;
            }
        if (N.cfg.fixes && f->dc_port == DCVOIP_PORT && port == DCVOIP_PORT) {
            int off = dcvoip_off((size_t)n);
            if (off >= 0)
                put32(buf + 8 + off, vis_ip);
        }
        if (vis_port == 53 && vis_ip == N.cfg.local_ip) {
            report_dns_answer(buf + 8, (size_t)n);
            dns_answered(f->dc_port, buf + 8, (size_t)n, ip);
            if (dns_dead_to_local(buf + 8, (size_t)n, f->dc_port)) {
                f->last = N.now;
                N.st.udp_rx++;
                continue;
            }
        }
        w = wr_init(buf, 8);
        wr_u16(&w, vis_port);
        wr_u16(&w, f->dc_port);
        wr_u16(&w, (uint16_t)(8 + n));
        wr_u16(&w, 0);
        send_to_dc(17, vis_ip, buf, (size_t)(8 + n), 6);
        f->last = N.now;
        N.st.udp_rx++;
    }
}

/* ---------------------------------------------------------------- ICMP */

static void icmp_from_dc(const uint8_t *ip, size_t iplen, size_t ihl)
{
    rd_t r = rd_init(ip + ihl, iplen - ihl);
    uint8_t type = rd_u8(&r);
    uint32_t dst = (uint32_t)ip[16] << 24 | (uint32_t)ip[17] << 16 | (uint32_t)ip[18] << 8 | ip[19];
    uint16_t id, seq;
    ping_ent *e = NULL;
    int i;

    (void)rd_u8(&r);
    (void)rd_u16(&r);
    id = rd_u16(&r);
    seq = rd_u16(&r);
    if (r.err || type != 8)
        return;
    if (N.icmp == PLAT_BADSOCK) {
        if (!N.icmp_warned) {
            nlog(1, "Ping from the Dreamcast can't go out: this system doesn't allow ping sockets");
            N.icmp_warned = 1;
        }
        return;
    }
    redirect(1, &dst, 0);
    for (i = 0; i < MAX_PING; i++)
        if (!N.ping[i].used || N.now - N.ping[i].sent > PING_TIMEOUT_MS) {
            e = &N.ping[i];
            break;
        }
    if (!e)
        return;
    e->used = 1;
    e->ip = dst;
    e->dc_id = id;
    e->seq = seq;
    e->sent = N.now;
    /* the kernel fills in the id and checksum of a ping socket's echo */
    if (plat_sendto(N.icmp, ip + ihl, iplen - ihl, dst, 0) >= 0)
        N.st.icmp_tx++;
}

static void icmp_poll_done(void)
{
    uint8_t buf[1480];
    int k;
    for (k = 0; k < 8; k++) {
        uint32_t ip;
        uint16_t port, seq;
        long n = plat_recvfrom(N.icmp, buf, sizeof buf, &ip, &port);
        int i;
        if (n < 8)
            return;
        if (buf[0] != 0)
            continue;
        seq = (uint16_t)(buf[6] << 8 | buf[7]);
        for (i = 0; i < MAX_PING; i++) {
            ping_ent *e = &N.ping[i];
            if (e->used && e->ip == ip && e->seq == seq) {
                buf[4] = (uint8_t)(e->dc_id >> 8);
                buf[5] = (uint8_t)e->dc_id;
                buf[2] = buf[3] = 0;
                e->used = 0;
                send_to_dc(1, ip, buf, (size_t)n, 2);
                N.st.icmp_rx++;
                break;
            }
        }
    }
}

/* --------------------------------------------------------- input hook */

int nat_ip4_input(struct pbuf *p, struct netif *inp)
{
    uint8_t ip[1500];
    size_t len, ihl, total;
    uint32_t src, dst;
    uint8_t proto;

    if (!N.ready || inp != N.netif)
        return 0;
    N.st.dc_packets++;
    len = pbuf_copy_partial(p, ip, (u16_t)(p->tot_len < sizeof ip ? p->tot_len : sizeof ip), 0);
    if (len < 20 || (ip[0] >> 4) != 4)
        goto drop;
    ihl = (size_t)(ip[0] & 15) * 4;
    total = (size_t)(ip[2] << 8 | ip[3]);
    if (ihl < 20 || total < ihl || total > len || fold(sum16(ip, ihl, 0)) != 0)
        goto drop;
    src = (uint32_t)ip[12] << 24 | (uint32_t)ip[13] << 16 | (uint32_t)ip[14] << 8 | ip[15];
    dst = (uint32_t)ip[16] << 24 | (uint32_t)ip[17] << 16 | (uint32_t)ip[18] << 8 | ip[19];
    proto = ip[9];
    if (src != N.cfg.dc_ip || (dst >> 24) == 127 || (dst >> 28) >= 14)
        goto drop;                     /* spoofed, loopback, multicast/reserved */

    if (proto == 6) {
        if (total >= ihl + 14 && (ip[ihl + 13] & 0x12) == 0x02)    /* SYN, no ACK */
            ensure_listener(dst, (uint16_t)(ip[ihl + 2] << 8 | ip[ihl + 3]));
        return 0;                       /* lwIP takes TCP */
    }
    if ((ip[6] & 0x3F) || ip[7])        /* fragment: rare from a Dreamcast; drop */
        goto drop;
    if (proto == 17) {
        udp_from_dc(ip, total, ihl);
    } else if (proto == 1) {
        if (dst == N.cfg.local_ip)
            return 0;                   /* lwIP answers pings to the PC end */
        icmp_from_dc(ip, total, ihl);
    } else {
        N.st.dropped++;
    }
    pbuf_free(p);
    return 1;
drop:
    N.st.dropped++;
    pbuf_free(p);
    return 1;
}

/* ---------------------------------------------------------- event loop */

size_t nat_poll_fill(plat_pollent *e, size_t max)
{
    size_t n = 0;
    int i;
    if (!N.ready)
        return 0;
    if (max > MAX_POLL)
        max = MAX_POLL;
    for (i = 0; i < MAX_TCP && n < max; i++) {
        tcp_relay *r = &N.tcp[i];
        int want = 0;
        if (!r->used || r->dc_connecting)
            continue;
        if (r->connecting)
            want = PLAT_WRITE;
        else {
            if (r->up)
                want |= PLAT_WRITE;
            if (r->pcb && r->down_len == 0 && !r->host_eof && tcp_sndbuf(r->pcb) > 0)
                want |= PLAT_READ;
        }
        if (!want)
            continue;
        e[n].s = r->s;
        e[n].want = want;
        N.owner[n].kind = 1;
        N.owner[n].idx = i;
        n++;
    }
    for (i = 0; i < MAX_UDP && n < max; i++) {
        if (!N.udp[i].used)
            continue;
        e[n].s = N.udp[i].s;
        e[n].want = PLAT_READ;
        N.owner[n].kind = 2;
        N.owner[n].idx = i;
        n++;
    }
    for (i = 0; i < N.nfwd && n < max; i++) {
        e[n].s = N.fwd[i].s;
        e[n].want = PLAT_READ;
        N.owner[n].kind = 4;
        N.owner[n].idx = i;
        n++;
    }
    if (N.icmp != PLAT_BADSOCK && n < max) {
        e[n].s = N.icmp;
        e[n].want = PLAT_READ;
        N.owner[n].kind = 3;
        N.owner[n].idx = 0;
        n++;
    }
    return n;
}

void nat_poll_done(const plat_pollent *e, size_t n)
{
    size_t i;
    for (i = 0; i < n && i < MAX_POLL; i++) {
        if (!e[i].got)
            continue;
        switch (N.owner[i].kind) {
        case 1: {
            tcp_relay *r = &N.tcp[N.owner[i].idx];
            if (r->used && r->s == e[i].s)
                tcp_poll_done(r, e[i].got);
            break;
        }
        case 2: {
            udp_flow *f = &N.udp[N.owner[i].idx];
            if (f->used && f->s == e[i].s)
                udp_poll_done(f);
            break;
        }
        case 3:
            icmp_poll_done();
            break;
        case 4:
            if (N.owner[i].idx < N.nfwd && N.fwd[N.owner[i].idx].s == e[i].s)
                inbound_accept(&N.fwd[N.owner[i].idx]);
            break;
        default:
            break;
        }
    }
}

void nat_tick(uint64_t now)
{
    int i;
    N.now = now;
    dns_tick();
    for (i = 0; i < MAX_TCP; i++) {
        tcp_relay *r = &N.tcp[i];
        if (r->used && r->connecting && now - r->started > CONNECT_TIMEOUT_MS) {
            char a[16];
            N.st.tcp_failed++;
            nlog(0, "Connection to %s:%u timed out", ipstr(r->real_ip, a), r->real_port);
            relay_abort(r);
        } else if (r->used && r->dc_connecting && now - r->started > CONNECT_TIMEOUT_MS) {
            N.st.tcp_failed++;
            nlog(1, "The Dreamcast did not take the game connection on port %u", r->dc_port);
            relay_abort(r);
        } else if (r->used && r->up && !r->connecting) {
            flush_up(r);
        } else if (r->used && r->down_len) {
            push_down(r);
        }
    }
    for (i = 0; i < MAX_SVC; i++) {
        svc_conn *c = &N.svc[i];
        /* safety net: a reply with nothing in flight gets no "sent" callback, so push it here */
        if (c->used && c->replying && c->pcb && c->roff < c->rlen && tcp_sndqueuelen(c->pcb) == 0)
            if (svc_push(c) != 0)
                continue;
        /* a reply not moving for 5 s: say how far it got and what the Dreamcast allows */
        if (c->used && c->replying && c->pcb && now - c->last >= 5000 && now - c->last_note >= 5000) {
            c->last_note = now;
            nlog(1, "Our port %u: reply stalled %llu s: %zu of %zu bytes handed over, %u segment(s) unacknowledged, "
                 "Dreamcast window %u, our send room %u",
                 c->svc->port, (unsigned long long)((now - c->last) / 1000), c->roff, c->rlen,
                 (unsigned)tcp_sndqueuelen(c->pcb), (unsigned)c->pcb->snd_wnd, (unsigned)tcp_sndbuf(c->pcb));
        }
    }
    for (i = 0; i < MAX_SVC; i++)
        if (N.svc[i].used &&
            now - N.svc[i].last > (N.svc[i].replying ? SVC_REPLY_IDLE_MS : SVC_IDLE_MS)) {
            nlog(1, "Our port %u: the Dreamcast went quiet %s; connection closed",
                 N.svc[i].svc->port, N.svc[i].replying ? "while we were sending (10 min)" : "before its request (60 s)");
            svc_abort(&N.svc[i]);
        }
    for (i = 0; i < MAX_LISTEN; i++) {
        tcp_listener *l = &N.lis[i];
        if (l->used && now - l->last > LISTEN_IDLE_MS) {
            tcp_close(l->pcb);
            l->used = 0;
        }
    }
    for (i = 0; i < MAX_UDP; i++) {
        udp_flow *f = &N.udp[i];
        if (f->used && !f->permanent && now - f->last > UDP_IDLE_MS) {
            plat_close(f->s);
            f->used = 0;
            N.st.udp_open--;
        }
    }
}

/* ------------------------------------------------------------ setup */

int nat_init(const nat_config_t *cfg, struct netif *dc_netif, uint64_t now_ms)
{
    size_t i;
    unsigned opened = 0, failed = 0;
    memset(&N, 0, sizeof N);
    for (i = 0; i < MAX_TCP; i++)
        N.tcp[i].s = PLAT_BADSOCK;
    N.cfg = *cfg;
    N.netif = dc_netif;
    N.now = now_ms;
    N.ip_id = (uint16_t)plat_random32();
    N.icmp = plat_icmp_open();
    N.ready = 1;
    for (i = 0; i < cfg->nudp_fwd; i++) {
        unsigned p;
        for (p = cfg->udp_fwd[i].lo; p <= cfg->udp_fwd[i].hi && p <= 65535; p++) {
            if (!find_flow((uint16_t)p) && open_flow((uint16_t)p, 1))
                opened++;
            else if (!find_flow((uint16_t)p))
                failed++;
        }
    }
    if (cfg->nudp_fwd)
        nlog(1, "Game ports: listening on %u UDP ports%s", opened, failed ? " (some were busy)" : "");
    opened = failed = 0;
    for (i = 0; i < cfg->ntcp_fwd; i++) {
        unsigned p;
        for (p = cfg->tcp_fwd[i].lo; p <= cfg->tcp_fwd[i].hi && p <= 65535; p++) {
            plat_sock s = N.nfwd < MAX_TCP_FWD ? plat_tcp_listen((uint16_t)p) : PLAT_BADSOCK;
            if (s == PLAT_BADSOCK) {
                failed++;
                continue;
            }
            N.fwd[N.nfwd].s = s;
            N.fwd[N.nfwd].port = (uint16_t)p;
            N.nfwd++;
            opened++;
        }
    }
    if (cfg->ntcp_fwd)
        nlog(1, "Game ports: listening on %u TCP ports%s", opened, failed ? " (some were busy)" : "");
    return 0;
}

void nat_shutdown(void)
{
    int i;
    if (!N.ready)
        return;
    for (i = 0; i < MAX_TCP; i++)
        if (N.tcp[i].used)
            relay_abort(&N.tcp[i]);
    for (i = 0; i < MAX_SVC; i++)
        if (N.svc[i].used)
            svc_abort(&N.svc[i]);
    for (i = 0; i < MAX_LISTEN; i++)
        if (N.lis[i].used)
            tcp_close(N.lis[i].pcb);
    for (i = 0; i < MAX_UDP; i++)
        if (N.udp[i].used)
            plat_close(N.udp[i].s);
    for (i = 0; i < N.nfwd; i++)
        plat_close(N.fwd[i].s);
    if (N.icmp != PLAT_BADSOCK)
        plat_close(N.icmp);
    memset(&N, 0, sizeof N);
}

void nat_get_stats(nat_stats_t *st)
{
    *st = N.st;
}
