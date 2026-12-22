/* SPDX-License-Identifier: MPL-2.0 */
/* dcnat.h - DreamPi's server redirect list (dcnatrules, dnat.txt): game
 * servers that moved, as "old-ip new-ip [port] [tcp|udp]" per line.
 *
 * The list comes from the internet (https://shumania.ddns.net/dnat.txt), so
 * it is untrusted text: any length, any bytes; bad lines are skipped. */
#ifndef DPC_DCNAT_H
#define DPC_DCNAT_H

#include <stddef.h>

#include "nat.h"

#define DCNAT_URL "https://shumania.ddns.net/dnat.txt"

/* Parse text (n bytes, need not be NUL-terminated) into out[0..max).
 * Targets on private networks are skipped (only reachable through DreamPi's
 * DCNet VPN). No port = all ports; no protocol = tcp. Returns the count. */
size_t dcnat_parse(const char *text, size_t n, nat_redirect_t *out, size_t max);

#endif
