/* link.h - one PPP call over the modem's serial port: lwIP's PPP server
 * (PPPoS) for the Dreamcast, with the NAT behind it.
 *
 * The program must call lwip_init() once at start and provide lwIP's glue
 * (sys_now, sys_jiffies, the dpc_hooks.h functions; dpc_hook_ip4_input
 * should pass packets to nat_ip4_input). */
#ifndef DPC_LINK_H
#define DPC_LINK_H

#include <stddef.h>

#include "nat.h"
#include "plat.h"

typedef enum {
    LINK_END_HANGUP,    /* the Dreamcast ended PPP (or hung up) */
    LINK_END_CARRIER,   /* the modem dropped the carrier */
    LINK_END_SILENT,    /* the Dreamcast stopped answering */
    LINK_END_NO_PPP,    /* PPP never came up */
    LINK_END_STOP,      /* we were asked to stop */
    LINK_END_ERROR,     /* serial port or lwIP error */
} link_end_t;

typedef struct {
    nat_config_t nat;           /* addresses, DNS, fixes, redirects ... */
    int require_pap;            /* ask for a PAP login (any name and password work) */
    unsigned up_timeout_ms;     /* PPP must come up within this; 0 = 60 s */
    void *ctx;
    void (*on_up)(void *ctx);   /* PPP is up: the Dreamcast is online */
} link_config_t;

link_end_t link_run(plat_serial *ser, const link_config_t *cfg);
const char *link_end_text(link_end_t why);

#endif
