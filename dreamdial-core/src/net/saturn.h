/* SPDX-License-Identifier: MPL-2.0 */
/* saturn.h - calls from a Sega Saturn with the NetLink modem.
 *
 * Saturn games don't use PPP: the two consoles talk straight over the phone
 * line. We answer, find the other player (or the game's server) on the internet
 * and pass the bytes on, compatible with DreamPi and the PC tunnel scripts.
 * A Saturn is known by the number it dials:
 *   #0NN#            wait for a player of game NN (match service)
 *   #NNN#            call one (match service)
 *   0 or 00          wait for a direct call
 *   #a*b*c*d#        call this IPv4 address; also as 12 digits
 *   a server's code  from the server list the scripts use too
 * XBAND isn't supported. */
#ifndef DPC_SATURN_H
#define DPC_SATURN_H

#include "link.h"

typedef enum { SAT_NONE, SAT_WAIT, SAT_CALL, SAT_CALL_IP, SAT_SERVER, SAT_XBAND } sat_kind;

typedef struct {
    char code[24];          /* the number that picks it */
    char name[40];
    char host[128];
    uint16_t port;
    char magic[16];         /* login: magic + a length byte + secret, answered by 0x01 */
    char secret[96];        /* "" = no login */
    int ppp_flags;          /* double the PPP frame marks (ppp_fix_delimiters) */
    int dreamcast;          /* a Dreamcast game after all (Sega Rally 2) */
} sat_server;
#define SAT_MAX_SERVERS 64

struct saturn_call {
    sat_kind kind;
    char game[4];           /* the match service's game number, "" = none */
    uint32_t ip;            /* SAT_CALL_IP */
    const sat_server *server;
};

/* The server list (netlink_config.ini). Returns how many. */
int saturn_parse_servers(const char *text, size_t n, sat_server *out, int max);
void saturn_set_servers(const sat_server *list, int n);     /* the list must stay */
int saturn_is_dreamcast(const saturn_call *c);
/* What a dialled number means; SAT_NONE = not a Saturn's */
sat_kind saturn_parse_number(const char *dialled, saturn_call *out);

/* Tests: other addresses. NULL / 0 = the real ones. */
typedef struct {
    const char *match_url;
    const char *stun_host;
    uint16_t stun_port;
    uint16_t tcp_port, wait_udp, call_udp;      /* 65432, 20001, 20002 */
    unsigned wait_ms;                           /* 120 s */
    unsigned silent_ms;                         /* 30 s */
} saturn_test;
void saturn_set_test(const saturn_test *t);

/* The whole call once the modem is connected, like link_run (which calls this
 * when cfg->saturn is set). */
link_end_t saturn_run(plat_serial *ser, const link_config_t *cfg);

/* ---- the tunnel's packets (exposed for tests) ----
 * Each holds the last 5 pieces of data, newest first, so a lost one is made up
 * for by the next: data "<dataSplit>" number, joined by "<packetSplit>". */
#define SAT_PIECE 150       /* bytes: 5 of them stay under the scripts' 1024-byte reads */
#define SAT_KEEP 5
#define SAT_PACKET 1024
typedef struct {
    uint8_t data[SAT_KEEP][SAT_PIECE];
    size_t len[SAT_KEEP];
    int n;                  /* kept; [0] = newest */
    unsigned long seq;      /* the next piece's number */
} sat_tx;
size_t sat_tx_add(sat_tx *t, const uint8_t *p, size_t n, uint8_t out[SAT_PACKET]);
typedef struct {
    unsigned long want;     /* the next number we need */
    unsigned long made_up, lost;
} sat_rx;
/* the new bytes in a packet, in order; returns how many went to out */
size_t sat_rx_packet(sat_rx *r, const uint8_t *p, size_t n, uint8_t *out, size_t cap);

#endif
