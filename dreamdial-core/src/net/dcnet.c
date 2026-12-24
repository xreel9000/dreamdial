/* SPDX-License-Identifier: MPL-2.0 */
/* dcnet.c - see dcnet.h.
 *
 * On the wire: UDP port 7655 takes small messages, 4 bytes of magic + a type:
 * 1 = ping (8 bytes of ours come back as type 2), 3 = list the servers, answered
 * by type 3 + for each one its IPv4 address, a length byte and its name. TCP
 * port 7654 (7656 for Power Smash) of a server is a PPP line, byte for byte. */
#include "dcnet.h"

#include <stdio.h>
#include <string.h>

#include "../app/log.h"
#include "hdlc.h"

#define PORT_INFO 7655
#define PORT_PPP 7654
#define PORT_PPP_SMASH 7656
#define FIND_MS 1200            /* the server search, at most */
#define CONNECT_MS 8000
#define BUF 2048

enum { T_PING = 1, T_PONG = 2, T_LIST = 3 };
static const uint8_t MAGIC[4] = { 0x01, 0xC0, 0x15, 0xDC };

int dcnet_parse_aps(const uint8_t *msg, size_t n, dcnet_ap *out, int max)
{
    size_t i = 5;
    int k = 0;
    if (n < 5 || memcmp(msg, MAGIC, 4) || msg[4] != T_LIST)
        return -1;
    while (k < max && n - i >= 5) {
        size_t len = msg[i + 4], j, keep;
        if (n - i - 5 < len)
            break;
        memset(&out[k], 0, sizeof out[k]);
        out[k].ip = (uint32_t)msg[i] << 24 | (uint32_t)msg[i + 1] << 16 | (uint32_t)msg[i + 2] << 8 | msg[i + 3];
        keep = len < sizeof out[k].name ? len : sizeof out[k].name - 1;
        for (j = 0; j < keep; j++) {        /* it goes in our log */
            uint8_t c = msg[i + 5 + j];
            out[k].name[j] = c >= 0x20 && c < 0x7F ? (char)c : '?';
        }
        i += 5 + len;
        k++;
    }
    return k;
}

uint16_t dcnet_port_for(const char *d)
{
    int n;
    if (!d || strncmp(d, "0053600100", 10) || strlen(d) != 12 || d[10] < '0' || d[10] > '9' || d[11] < '0' || d[11] > '9')
        return PORT_PPP;
    n = (d[10] - '0') * 10 + d[11] - '0';
    return (n >= 1 && n <= 10) || (n >= 13 && n <= 16) ? PORT_PPP_SMASH : PORT_PPP;
}

static int parse_ip(const char *s, uint32_t *ip)
{
    unsigned a, b, c, d;
    if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
        return -1;
    *ip = a << 24 | b << 16 | c << 8 | d;
    return 0;
}

static void send_ping(plat_sock s, uint32_t ip, uint16_t port)
{
    uint8_t m[13];
    uint64_t now = plat_now_ms();
    memcpy(m, MAGIC, 4);
    m[4] = T_PING;
    memcpy(m + 5, &now, 8);
    plat_sendto(s, m, sizeof m, ip, port);
}

/* The nearest server: 3 pings each, whoever has answered when the time is up.
 * Falls back to home, the address of DCNet's own name. */
static uint32_t find_server(uint32_t home, uint16_t port, char *name, size_t cap)
{
    dcnet_ap ap[DCNET_MAX_AP];
    uint8_t ask[5];
    int n = 0, best = -1, i;
    uint64_t start = plat_now_ms(), again = start + 400;
    plat_sock s = plat_udp_open(0, NULL);
    snprintf(name, cap, "main server");
    if (s == PLAT_BADSOCK)
        return home;
    memcpy(ask, MAGIC, 4);
    ask[4] = T_LIST;
    plat_sendto(s, ask, sizeof ask, home, port);
    while (!plat_stop_requested()) {
        uint64_t now = plat_now_ms();
        plat_pollent e = { s, PLAT_READ, 0 };
        uint8_t m[1024];
        uint32_t ip;
        uint16_t from;
        long r;
        int waiting = 0;
        if (now - start >= FIND_MS)
            break;
        if (now >= again) {                 /* UDP gets lost: once more */
            again = now + 400;
            if (!n)
                plat_sendto(s, ask, sizeof ask, home, port);
            for (i = 0; i < n; i++)
                if (!ap[i].pings)
                    send_ping(s, ap[i].ip, port);
        }
        plat_poll(&e, 1, 50);
        while ((r = plat_recvfrom(s, m, sizeof m, &ip, &from)) >= 0) {
            if (!n && ip == home && (i = dcnet_parse_aps(m, (size_t)r, ap, DCNET_MAX_AP)) > 0) {
                n = i;
                for (i = 0; i < n; i++)
                    send_ping(s, ap[i].ip, port);
            } else if (r == 13 && !memcmp(m, MAGIC, 4) && m[4] == T_PONG) {
                uint64_t sent;
                memcpy(&sent, m + 5, 8);
                now = plat_now_ms();
                for (i = 0; i < n; i++)
                    if (ap[i].ip == ip && ap[i].pings < 3 && sent <= now && now - sent < FIND_MS) {
                        ap[i].ping_sum += (unsigned)(now - sent);
                        if (++ap[i].pings < 3)
                            send_ping(s, ip, port);
                        break;
                    }
            }
        }
        for (i = 0; i < n; i++)
            waiting += ap[i].pings < 3;
        if (n && !waiting)
            break;
    }
    plat_close(s);
    for (i = 0; i < n; i++) {
        if (!ap[i].pings) {
            dpc_log(LOG_DEBUG, "DCNet server %s: no answer", ap[i].name);
            continue;
        }
        dpc_log(LOG_DEBUG, "DCNet server %s: %u ms", ap[i].name, ap[i].ping_sum / ap[i].pings);
        if (best < 0 || ap[i].ping_sum * ap[best].pings < ap[best].ping_sum * ap[i].pings)
            best = i;
    }
    if (best < 0)
        return home;
    snprintf(name, cap, "%s", ap[best].name);
    return ap[best].ip;
}

/* connected socket, or PLAT_BADSOCK */
static plat_sock connect_to(uint32_t ip, uint16_t port)
{
    uint64_t until = plat_now_ms() + CONNECT_MS;
    plat_sock s = plat_tcp_connect(ip, port);
    if (s == PLAT_BADSOCK)
        return s;
    while (!plat_stop_requested() && plat_now_ms() < until) {
        plat_pollent e = { s, PLAT_WRITE, 0 };
        if (plat_poll(&e, 1, 100) > 0 && e.got) {
            if (plat_connect_error(s) == 0)
                return s;
            break;
        }
    }
    plat_close(s);
    return PLAT_BADSOCK;
}

/* What passes by: is PPP up, did a side end it? */
typedef struct {
    int acked;          /* IPCP Configure-Ack seen from this side */
    int bye;            /* LCP Terminate-Request seen from this side */
    int refused;        /* login refused (CHAP Failure or PAP Nak) */
    const nat_config_t *lookups;    /* told about DNS queries from this side; NULL = none */
} watch_t;

int dcnet_lookup_name(const uint8_t *f, size_t n, char *name, size_t cap)
{
    size_t ihl, i, k = 0, len;
    if (n >= 2 && f[0] == 0xFF && f[1] == 0x03) {   /* address + control, and the protocol's 00, may be left out */
        f += 2;
        n -= 2;
    }
    if (n >= 1 && f[0] == 0) {
        f++;
        n--;
    }
    if (n < 21 || f[0] != 0x21)
        return 0;
    f++;
    n--;
    if (f[0] >> 4 != 4 || f[9] != 17 || (f[6] & 0x1F) || f[7])
        return 0;
    ihl = (size_t)(f[0] & 15) * 4;
    if (ihl < 20 || n < ihl + 8 + 12 || f[ihl + 2] != 0 || f[ihl + 3] != 53)
        return 0;
    f += ihl + 8;
    n -= ihl + 8;
    if ((f[2] & 0x80) || f[4] || f[5] != 1)         /* an answer, or not one question */
        return 0;
    for (i = 12; i < n && (len = f[i]) != 0; i += len + 1) {
        size_t j;
        if (len > 63 || n - i <= len || k + len + 2 > cap)
            return 0;
        if (k)
            name[k++] = '.';
        for (j = 1; j <= len; j++)
            name[k++] = f[i + j] > 0x20 && f[i + j] < 0x7F ? (char)f[i + j] : '?';
    }
    if (i >= n || !k)                               /* cut short, or no name */
        return 0;
    name[k] = 0;
    return 1;
}

static void on_frame(void *ctx, const uint8_t *f, size_t n)
{
    watch_t *w = ctx;
    char name[256];
    if (w->lookups && w->lookups->dns_query && dcnet_lookup_name(f, n, name, sizeof name))
        w->lookups->dns_query(w->lookups->ctx, name);
    if (n >= 2 && f[0] == 0xFF && f[1] == 0x03) {   /* address + control: may be left out */
        f += 2;
        n -= 2;
    }
    if (n < 3)
        return;
    if (f[0] == 0x80 && f[1] == 0x21 && f[2] == 2)
        w->acked = 1;
    if (f[0] == 0xC0 && f[1] == 0x21 && f[2] == 5)
        w->bye = 1;
    if (f[0] == 0xC2 && f[1] == 0x23)
        w->refused = f[2] == 4;
    if (f[0] == 0xC0 && f[1] == 0x23)
        w->refused = f[2] == 3;
}

typedef struct {
    uint8_t b[BUF];
    size_t n;
} buf_t;

static void took(buf_t *b, size_t n)
{
    b->n -= n;
    memmove(b->b, b->b + n, b->n);
}

link_end_t dcnet_run(plat_serial *ser, const link_config_t *cfg)
{
    static hdlc_rx_t from_dc, from_net;
    static buf_t up, down;                  /* to DCNet, to the Dreamcast */
    watch_t dc = { 0, 0, 0, &cfg->nat }, net = { 0, 0, 0, NULL };
    const char *host = cfg->dcnet_host && cfg->dcnet_host[0] ? cfg->dcnet_host : DCNET_HOST;
    uint16_t info = cfg->dcnet_info_port ? cfg->dcnet_info_port : PORT_INFO;
    uint16_t port = cfg->dcnet_ppp_port ? cfg->dcnet_ppp_port : dcnet_port_for(cfg->dialled);
    unsigned up_timeout = cfg->up_timeout_ms ? cfg->up_timeout_ms : 60000;
    unsigned long bytes_up = 0, bytes_down = 0;
    uint64_t start, up_at = 0, lost_at = 0, bye_at = 0;
    link_end_t why;
    uint32_t home, ip;
    char text[64], name[64];
    plat_sock s;
    int use_dcd;

    dpc_log(LOG_INFO, "Connecting to DCNet...");
    if (plat_resolve_ipv4(host, text, sizeof text) != 0 || parse_ip(text, &home) != 0) {
        dpc_log(LOG_WARN, "Can't find DCNet's server. Check this PC's internet connection.");
        return LINK_END_NO_DCNET;
    }
    ip = find_server(home, info, name, sizeof name);
    s = connect_to(ip, port);
    if (s == PLAT_BADSOCK && ip != home && !plat_stop_requested()) {
        snprintf(name, sizeof name, "main server");
        s = connect_to(home, port);
    }
    if (s == PLAT_BADSOCK) {
        if (plat_stop_requested())
            return LINK_END_STOP;
        dpc_log(LOG_WARN, "DCNet doesn't answer. It may be down: try again later.");
        return LINK_END_NO_DCNET;
    }
    dpc_log(LOG_INFO, "DCNet server: %s", name);
    hdlc_rx_init(&from_dc);
    hdlc_rx_init(&from_net);
    up.n = down.n = 0;
    use_dcd = plat_serial_carrier(ser) == 1;
    start = plat_now_ms();

    for (;;) {
        plat_pollent e[72];
        size_t nt = 0;
        int got = 0, timeout = 50;
        long r;
        uint64_t now;
        e[0].s = s;
        e[0].want = (down.n < BUF ? PLAT_READ : 0) | (up.n ? PLAT_WRITE : 0);
        e[0].got = 0;
        if (cfg->task_fill)
            nt = cfg->task_fill(cfg->ctx, e + 1, 71, &timeout);
        plat_poll_serial(e, 1 + nt, ser, (up.n < BUF ? PLAT_READ : 0) | (down.n ? PLAT_WRITE : 0), &got, timeout);
        if (cfg->task_done)
            cfg->task_done(cfg->ctx, e + 1, nt);
        now = plat_now_ms();

        if (up.n < BUF && (got & PLAT_READ)) {
            r = plat_serial_read(ser, up.b + up.n, BUF - up.n);
            if (r > 0) {
                hdlc_rx_feed(&from_dc, up.b + up.n, (size_t)r, on_frame, &dc);
                up.n += (size_t)r;
                bytes_up += (unsigned long)r;
            } else if (r == PLAT_ERR) {
                why = bye_at ? LINK_END_HANGUP : LINK_END_CARRIER;
                if (cfg->hung_up && cfg->hung_up(cfg->ctx))
                    why = LINK_END_HANGUP;
                break;
            }
        }
        if (up.n) {
            r = plat_send(s, up.b, up.n);
            if (r > 0)
                took(&up, (size_t)r);
        }
        if (down.n < BUF && (e[0].got & PLAT_READ)) {
            r = plat_recv(s, down.b + down.n, BUF - down.n);
            if (r > 0) {
                hdlc_rx_feed(&from_net, down.b + down.n, (size_t)r, on_frame, &net);
                down.n += (size_t)r;
                bytes_down += (unsigned long)r;
            } else if (r != PLAT_AGAIN) {
                why = bye_at ? LINK_END_HANGUP : LINK_END_DCNET;
                break;
            }
        }
        if (down.n) {
            r = plat_serial_write(ser, down.b, down.n);
            if (r > 0)
                took(&down, (size_t)r);
        }

        if (!up_at && dc.acked && net.acked) {
            up_at = now;
            dpc_log(LOG_INFO, "PPP is up (DCNet)");
            if (cfg->on_up)
                cfg->on_up(cfg->ctx);
        }
        if (dc.bye && !bye_at)
            bye_at = now;
        if (plat_stop_requested()) {
            why = LINK_END_STOP;
            break;
        }
        if (bye_at && now - bye_at > 3000) {    /* the answer has had time to reach it */
            why = LINK_END_HANGUP;
            break;
        }
        if (use_dcd && plat_serial_carrier(ser) == 0) {
            if (!lost_at)
                lost_at = now;
            if (now - lost_at >= 1000) {
                why = bye_at || (cfg->hung_up && cfg->hung_up(cfg->ctx)) ? LINK_END_HANGUP : LINK_END_CARRIER;
                break;
            }
        } else {
            lost_at = 0;
        }
        if (!up_at && now - start > up_timeout) {
            why = LINK_END_NO_PPP;
            break;
        }
    }
    plat_close(s);
    if (net.refused && !up_at && why != LINK_END_STOP) {
        why = LINK_END_DCNET_LOGIN;
        dpc_log(LOG_WARN, "DCNet refused the login. It needs the password \"password\"; the user name can be anything.");
        dpc_fix("Change it in the Dreamcast's internet settings (for example in its web browser), then dial again.");
    }
    if (up_at && cfg->on_down)
        cfg->on_down(cfg->ctx);
    link_log_end(why, up_at);
    dpc_log(LOG_TECH, "DCNet call: %lu bytes sent, %lu received", bytes_up, bytes_down);
    return why;
}
