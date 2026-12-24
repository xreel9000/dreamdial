/* SPDX-License-Identifier: MPL-2.0 */
/* dcnet.h - a call to DCNet, flyinghead's free online service for Dreamcast
 * games whose own servers are gone (also used by the Flycast emulator).
 *
 * The PPP server is at DCNet's end: we only pass the modem's bytes to its
 * nearest server and back. So our NAT, DNS, game fixes and the VMU page play no
 * part in such a call; we only read the names it looks up, for Dreamcast Now. */
#ifndef DPC_DCNET_H
#define DPC_DCNET_H

#include "link.h"

#define DCNET_HOST "dcnet.flyca.st"
#define DCNET_MAX_AP 16

typedef struct {
    uint32_t ip;
    char name[64];
    unsigned ping_sum, pings;
} dcnet_ap;

/* The server list answer ("discover"). Returns how many; -1 = not one. */
int dcnet_parse_aps(const uint8_t *msg, size_t n, dcnet_ap *out, int max);
/* Power Smash's own numbers have their own port there. */
uint16_t dcnet_port_for(const char *dialled);

/* The name asked for, when this PPP frame is a DNS query (IPv4, UDP port 53).
 * 1 = yes; Dreamcast Now knows the game by it. */
int dcnet_lookup_name(const uint8_t *frame, size_t n, char *name, size_t cap);

/* The whole call, like link_run (which calls this when cfg->dcnet is set). */
link_end_t dcnet_run(plat_serial *ser, const link_config_t *cfg);

#endif
