/* SPDX-License-Identifier: MPL-2.0 */
/* glue.c - what lwIP needs from the program (real clock). The tests that
 * drive lwIP with a fake clock bring their own copy instead. */
#include <stdio.h>
#include <stdlib.h>

#include "lwip/arch.h"
#include "dpc_hooks.h"

#include "../app/log.h"
#include "nat.h"
#include "../platform/plat.h"

u32_t sys_now(void);
u32_t sys_jiffies(void);
void dpc_lwip_assert(const char *msg, const char *file, int line);

u32_t sys_now(void) { return (u32_t)plat_now_ms(); }
u32_t sys_jiffies(void) { return (u32_t)plat_now_ms(); }

void dpc_lwip_assert(const char *msg, const char *file, int line)
{
    dpc_log(LOG_ERROR, "lwIP assert: %s (%s:%d)", msg, file, line);
    fflush(stdout);
    abort();
}

int dpc_hook_ip4_input(struct pbuf *p, struct netif *inp) { return nat_ip4_input(p, inp); }
int dpc_hook_accept_any(struct netif *inp) { (void)inp; return 1; }

/* Like DreamPi: any name and password log in. */
int dpc_hook_pap_login(struct ppp_pcb_s *pcb, const char *user, unsigned int len)
{
    char name[33];
    unsigned i;
    (void)pcb;
    for (i = 0; i < len && i < sizeof name - 1; i++)
        name[i] = (user[i] >= 0x20 && user[i] < 0x7f) ? user[i] : '?';
    name[i] = 0;
    dpc_log(LOG_INFO, "Dreamcast logged in as \"%s\"", name);
    return 1;
}

uint32_t dpc_rand(void) { return plat_random32(); }
