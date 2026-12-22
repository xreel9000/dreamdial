/* SPDX-License-Identifier: MPL-2.0 */
/* fuzz_lwip_ppp.c - libFuzzer target: Dreamcast-side bytes into lwIP's PPP server
 * (with our port settings and patches).
 *
 * The first byte picks the mode:
 *  bit 1 clear: raw line bytes in uneven chunks (HDLC decoder)
 *  bit 1 set:   [len][frame]... each wrapped with a valid FCS, so the fuzzer
 *               reaches LCP/PAP/IPCP/IP/TCP instead of failing the checksum
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lwip/init.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "lwip/priv/tcp_priv.h"
#include "netif/ppp/pppos.h"

#include "../src/net/hdlc.h"
#include "../src/net/nat.h"

static u32_t g_now;

/* in-process service (like the VMU page): replies once it has 8+ bytes or FIN */
static int fz_service(void *ctx, const uint8_t *req, size_t n, int eof, uint8_t **reply, size_t *reply_len)
{
    (void)ctx; (void)req;
    if (n < 8 && !eof)
        return 0;
    if (n == 13)
        return -1;
    *reply = malloc(3000);
    if (!*reply)
        return -1;
    memset(*reply, 'r', 3000);
    *reply_len = 1 + n * 7 % 3000;
    return 1;
}
u32_t sys_now(void) { return g_now; }
u32_t sys_jiffies(void) { return g_now; }
void dpc_lwip_assert(const char *msg, const char *file, int line)
{
    fprintf(stderr, "FUZZ: lwIP assert %s (%s:%d)\n", msg, file, line);
    abort();
}
int dpc_hook_accept_any(struct netif *inp) { (void)inp; return 1; }
int dpc_hook_pap_login(struct ppp_pcb_s *pcb, const char *user, unsigned int len) { (void)pcb; (void)user; (void)len; return 1; }
static uint32_t rand_state;
uint32_t dpc_rand(void) { rand_state = rand_state * 1103515245u + 12345u; return rand_state; }

int dpc_hook_ip4_input(struct pbuf *p, struct netif *inp) { return nat_ip4_input(p, inp); }

static u32_t out_cb(ppp_pcb *p, const void *data, u32_t len, void *ctx) { (void)p; (void)data; (void)ctx; return len; }
static void status_cb(ppp_pcb *p, int err, void *ctx) { (void)p; (void)err; (void)ctx; }

static uint64_t nat_clock;

static void run(u32_t ms)
{
    u32_t i;
    for (i = 0; i < ms; i += 100) {   /* count steps: g_now wraps around */
        plat_pollent e[1024];
        size_t n = nat_poll_fill(e, 1024);
        plat_poll(e, n, 0);
        nat_poll_done(e, n);
        g_now += 100;
        nat_clock += 100;
        sys_check_timeouts();
        nat_tick(nat_clock);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    static struct netif nif;
    ppp_pcb *pcb;
    ip4_addr_t a;
    size_t i, step;

    if (!inited) {
        lwip_init();
        inited = 1;
    }
    rand_state = 1;   /* same magic numbers every run, so failures replay */
    pcb = pppos_create(&nif, out_cb, status_cb, NULL);
    if (!pcb)
    {
        fprintf(stderr, "FUZZ: pppos_create failed (previous run leaked its PPP session?)\n");
        abort();
    }
    IP4_ADDR(&a, 10, 250, 250, 1); ppp_set_ipcp_ouraddr(pcb, &a);
    IP4_ADDR(&a, 10, 250, 250, 2); ppp_set_ipcp_hisaddr(pcb, &a);
    IP4_ADDR(&a, 1, 1, 1, 1); ppp_set_ipcp_dnsaddr(pcb, 0, &a);
    ppp_set_auth(pcb, PPPAUTHTYPE_PAP, "", "");
    ppp_set_auth_required(pcb, size > 0 && (data[0] & 1));
    netif_set_default(&nif);
    ppp_listen(pcb);
    {
        static const nat_redirect_t red[] = { { 0x5DB8D822u, 0x01020304u, 0, 6 }, { 0x5DB8D822u, 0x01020304u, 53, 17 } };
        static const nat_portrange_t fwd[] = { { 1285, 1285 } };
        static const uint16_t lports[] = { 80 };
        nat_config_t cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.local_ip = 0x0AFAFA01u;
        cfg.dc_ip = 0x0AFAFA02u;
        cfg.dns[0] = 0x01010101u;
        cfg.public_ip = 0xC0A80A0Au;
        cfg.fixes = 1;
        cfg.redirects = red;
        cfg.nredirects = 2;
        cfg.udp_fwd = fwd;
        cfg.nudp_fwd = 1;
        cfg.local_tcp_ports = lports;
        cfg.nlocal_tcp_ports = 1;
        {
            static nat_service_t svc;
            static const char *const names[] = { "vmu.local" };
            svc.port = 8056;
            svc.max_request = 600;
            svc.handle = fz_service;
            cfg.services = &svc;
            cfg.nservices = 1;
            cfg.local_names = names;
            cfg.nlocal_names = 1;
        }
        nat_init(&cfg, &nif, nat_clock);
    }

    if (size > 0 && (data[0] & 2)) {
        uint8_t out[HDLC_ENCODED_MAX(256)];
        for (i = 1; i < size; i += step) {
            size_t len = data[i], n;
            step = 1 + len;
            if (len > size - i - 1)
                len = size - i - 1;
            n = hdlc_encode(data + i + 1, len, 0xFFFFFFFFu, out, sizeof out);
            pppos_input(pcb, out, (int)n);
            run((data[i] & 3) ? 100 : 3100);
        }
    } else {
        for (i = 0; i < size; i += step) {
            step = (size_t)(data[i] % 61) + 1;
            if (step > size - i)
                step = size - i;
            pppos_input(pcb, data + i, (int)step);
            run(700);
        }
    }

    /* tear down completely so every run starts clean (and leaks show up) */
    nat_shutdown();
    ppp_close(pcb, 1);
    run(30000);
    if (ppp_free(pcb) != ERR_OK) {
        struct sys_timeo **t = sys_timeouts_get_next_timeout();
        fprintf(stderr, "FUZZ: PPP not dead 30 s after ppp_close (phase %d, lcp state %d, ipcp state %d, lcp retransmits %d)\n",
                pcb->phase, pcb->lcp_fsm.state, pcb->ipcp_fsm.state, pcb->lcp_fsm.retransmits);
        for (; t && *t; t = &(*t)->next)
            fprintf(stderr, "FUZZ:   timer in %ld ms -> %p (arg %p, pcb %p)\n",
                    (long)((*t)->time - g_now), (void *)(size_t)(*t)->h, (*t)->arg, (void *)pcb);
        abort();
    }
    {
        /* drop any TCP state left behind by this input */
        while (tcp_active_pcbs)
            tcp_abort(tcp_active_pcbs);
        while (tcp_tw_pcbs)
            tcp_abort(tcp_tw_pcbs);
        while (tcp_listen_pcbs.listen_pcbs)
            tcp_close((struct tcp_pcb *)tcp_listen_pcbs.listen_pcbs);
    }
    return 0;
}
