/* SPDX-License-Identifier: MPL-2.0 */
/* nat.h - shares the PC's internet connection with the Dreamcast, in user
 * space (no iptables, no admin rights).
 *
 *  TCP:  lwIP ends each Dreamcast connection; we open an ordinary socket to
 *        the real destination and relay bytes both ways.
 *        Active FTP (the server connects back) can't get through a home
 *        router, so PORT is turned into PASV on its way to the server, and
 *        we open the data connection both ways ourselves.
 *  UDP:  one PC socket per Dreamcast source port (bound to the same port when
 *        possible, so peer-to-peer games see the port they expect).
 *  ICMP: echo through a Linux ping socket (Windows: IcmpSendEcho).
 *  DNS:  the Dreamcast is told the PC's link address is its DNS server;
 *        queries go to the upstream servers, names are reported for
 *        Dreamcast Now.
 *  Plus DreamPi's server redirects (dcnat), packet fixes (dc2k2, dcvoip;
 *  dcgamespy needs nothing since lwIP ends the SYN), and inbound game ports:
 *  UDP as above; TCP through a PC listener per port, each connection it
 *  accepts is opened toward the Dreamcast by lwIP, from the caller's
 *  address and port.
 *
 * One NAT per process (lwIP's hooks are global). Single-threaded: call
 * nat_poll_fill / plat_poll / nat_poll_done / nat_tick from the event loop.
 * Addresses and ports are host byte order.
 */
#ifndef DPC_NAT_H
#define DPC_NAT_H

#include <stddef.h>
#include <stdint.h>

#include "../platform/plat.h"

struct netif;
struct pbuf;

typedef struct {
    uint32_t from_ip;   /* dead server address the game uses */
    uint32_t to_ip;     /* where it lives now */
    uint16_t port;      /* 0 = all ports */
    uint8_t proto;      /* 6 = TCP, 17 = UDP */
} nat_redirect_t;

typedef struct {
    uint16_t lo, hi;    /* inbound game ports */
} nat_portrange_t;

/* A service of ours on the PC's link address (the VMU page), answered in
 * this process: the Dreamcast's connection never touches a PC socket. One
 * request per connection. handle() gets everything the Dreamcast sent so far
 * (eof = it sent FIN) and returns 0 = need more, 1 = *reply (malloc'd, the
 * NAT frees it) is the whole answer, send it and close, -1 = drop. */
typedef struct {
    uint16_t port;
    size_t max_request;         /* bigger requests are dropped */
    void *ctx;
    int (*handle)(void *ctx, const uint8_t *req, size_t n, int eof, uint8_t **reply, size_t *reply_len);
} nat_service_t;

typedef struct {
    uint32_t local_ip;          /* PC end of the PPP link */
    uint32_t dc_ip;             /* the Dreamcast */
    uint32_t dns[2];            /* upstream DNS servers (dns[1] may be 0) */
    uint16_t dns_port;          /* 0 = 53 (tests use another port) */
    uint16_t ftp_port;          /* 0 = 21 (tests use another port) */
    uint32_t public_ip;         /* for the Planet Ring voice fix; 0 = unknown */
    int fixes;                  /* dc2k2 + dcvoip packet fixes */
    const nat_redirect_t *redirects;
    size_t nredirects;
    const nat_portrange_t *udp_fwd;   /* inbound UDP game ports */
    size_t nudp_fwd;
    const nat_portrange_t *tcp_fwd;   /* inbound TCP game ports */
    size_t ntcp_fwd;
    const uint16_t *local_tcp_ports;  /* PC services the Dreamcast may reach on local_ip */
    size_t nlocal_tcp_ports;
    const nat_service_t *services;    /* answered in-process on local_ip */
    size_t nservices;
    const char *const *local_names;   /* DNS names answered with local_ip (vmu.local) */
    size_t nlocal_names;
    int (*dead_names_local)(void);   /* non-NULL and 1: a name the real DNS says doesn't
                                       * exist (NXDOMAIN) is answered with local_ip too, so
                                       * a game's dead home page opens the VMU page */

    void *ctx;
    void (*log)(void *ctx, int level, const char *msg);   /* 0 debug, 1 info, 2 warn */
    void (*dns_query)(void *ctx, const char *name);
} nat_config_t;

typedef struct {
    unsigned tcp_open, udp_open;
    unsigned long tcp_total, tcp_failed, tcp_inbound, udp_rx, udp_tx, icmp_tx, icmp_rx, dropped;
    unsigned long dc_packets;   /* everything the Dreamcast sent (IP) */
} nat_stats_t;

int nat_init(const nat_config_t *cfg, struct netif *dc_netif, uint64_t now_ms);
void nat_shutdown(void);

/* From dpc_hook_ip4_input(): 1 = packet taken (and freed). */
int nat_ip4_input(struct pbuf *p, struct netif *inp);

/* Event loop: fill up to max entries, poll, then hand the results back. */
size_t nat_poll_fill(plat_pollent *e, size_t max);
void nat_poll_done(const plat_pollent *e, size_t n);
void nat_tick(uint64_t now_ms);

void nat_get_stats(nat_stats_t *st);

#endif
