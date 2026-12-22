/* SPDX-License-Identifier: MPL-2.0 */
/* dpc_hooks.h - functions lwIP calls into dreamdial-core (see lwipopts.h). */
#ifndef DPC_HOOKS_H
#define DPC_HOOKS_H

#include <stddef.h>
#include <stdint.h>

struct pbuf;
struct netif;
struct ppp_pcb_s;

/* Every IPv4 packet from the Dreamcast, before lwIP. Return 1 if taken
 * (the hook then owns and frees p), 0 to let lwIP handle it. */
int dpc_hook_ip4_input(struct pbuf *p, struct netif *inp);
/* 1 = accept packets for any destination on this interface */
int dpc_hook_accept_any(struct netif *inp);
/* PAP login seen; return 1 to accept */
int dpc_hook_pap_login(struct ppp_pcb_s *pcb, const char *user, unsigned int len);
uint32_t dpc_rand(void);

#endif
