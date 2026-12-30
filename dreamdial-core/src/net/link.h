/* SPDX-License-Identifier: MPL-2.0 */
/* link.h - one PPP call over the modem's serial port: lwIP's PPP server
 * (PPPoS) for the Dreamcast, with the NAT behind it.
 *
 * The program must call lwip_init() once at start and provide lwIP's glue
 * (sys_now, sys_jiffies, the dpc_hooks.h functions; dpc_hook_ip4_input
 * should pass packets to nat_ip4_input). */
#ifndef DPC_LINK_H
#define DPC_LINK_H

#include <stddef.h>
#include <stdint.h>

#include "nat.h"
#include "../platform/plat.h"

typedef enum {
    LINK_END_HANGUP,    /* the Dreamcast ended PPP (or hung up) */
    LINK_END_CARRIER,   /* the modem dropped the carrier */
    LINK_END_SILENT,    /* the Dreamcast stopped answering */
    LINK_END_NO_PPP,    /* PPP never came up */
    LINK_END_STOP,      /* we were asked to stop */
    LINK_END_IDLE,      /* idle_ms without a packet from the Dreamcast */
    LINK_END_ERROR,     /* serial port or lwIP error */
    LINK_END_NO_DCNET,  /* DCNet could not be reached */
    LINK_END_DCNET,     /* DCNet ended the call */
    LINK_END_DCNET_LOGIN,   /* DCNet refused the Dreamcast's login */
    /* Saturn calls (saturn.h) */
    LINK_END_NO_SERVER, /* the game's server could not be reached */
    LINK_END_SERVER,    /* it ended the call */
    LINK_END_NO_PLAYER, /* no other player found */
    LINK_END_PLAYER,    /* the other player is gone */
} link_end_t;

typedef struct saturn_call saturn_call;

typedef struct {
    nat_config_t nat;           /* addresses, DNS, fixes, redirects ... */
    int require_pap;            /* ask for a PAP login (any name and password work) */
    unsigned up_timeout_ms;     /* PPP must come up within this; 0 = 60 s */
    unsigned idle_ms;           /* end the call after this long without a packet from it; 0 = never */
    unsigned shape_bps;         /* download shaper towards the Dreamcast (shaper.h); 0 = off */
    /* DCNet (dcnet.h): pass the call on to it instead of serving PPP here */
    int dcnet;
    const saturn_call *saturn;  /* a Saturn is calling (saturn.h): no PPP at all; NULL = a Dreamcast */
    const char *dialled;        /* the number, "" / NULL = unknown */
    const char *dcnet_host;     /* tests; NULL = the real one, and 0 = its ports */
    uint16_t dcnet_info_port, dcnet_ppp_port;
    void *ctx;
    void (*on_up)(void *ctx);   /* PPP is up: the Dreamcast is online */
    void (*on_down)(void *ctx); /* the call that was up has ended */
    /* carrier gone: 1 if the far end hung up normally (a softmodem knows the
     * Dreamcast hung up; a hardware modem only reports NO CARRIER); may be NULL */
    int (*hung_up)(void *ctx);
    /* 1 while the line carries nothing for a while (softmodem retrain): the
     * LCP keepalive doesn't count those missing echo replies; may be NULL */
    int (*line_stopped)(void *ctx);
    /* extra work in the call's event loop (Dreamcast Now updates): like
     * https_poll_fill / https_poll_done; either may be NULL */
    size_t (*task_fill)(void *ctx, plat_pollent *e, size_t max, int *timeout_ms);
    void (*task_done)(void *ctx, const plat_pollent *e, size_t n);
} link_config_t;

link_end_t link_run(plat_serial *ser, const link_config_t *cfg);

/* The download shaper on lwIP's PPP netif (link_run does this itself; the
 * NAT test drives it directly). bps 0 = off. */
struct netif;
void link_shaper_start(struct netif *nif, unsigned bps, uint32_t dc_ip);
int link_shaper_pump(uint64_t now_ms);     /* ms until the next packet, -1 = queue empty */
void link_shaper_stop(unsigned long *sent, unsigned long *dropped);
/* new rate while it runs (the line speed changed); ignored when the shaper is off */
void link_shaper_set_rate(unsigned bps);
const char *link_end_text(link_end_t why);
int link_end_is_drop(link_end_t why);      /* 1 = tell the user: nobody simply hung up */
void link_log_end(link_end_t why, uint64_t up_at);     /* "Disconnected after ..."; up_at 0 = never came up */

#endif
