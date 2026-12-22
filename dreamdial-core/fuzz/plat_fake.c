/* SPDX-License-Identifier: MPL-2.0 */
/* plat_fake.c - plat.h with no real I/O, for fuzzing: sockets are numbers,
 * sends succeed, connects complete, nothing ever arrives. The fuzzer must
 * never put packets on the real network. */
#include "../src/platform/plat.h"

static long next_sock = 100;
static uint64_t fake_now;
static uint32_t rnd = 1;

int plat_init(void) { return 0; }
uint64_t plat_now_ms(void) { return fake_now += 10; }
uint32_t plat_random32(void) { rnd = rnd * 1103515245u + 12345u; return rnd; }
plat_sock plat_tcp_connect(uint32_t ip, uint16_t port) { (void)ip; return port == 9 ? PLAT_BADSOCK : next_sock++; }
int plat_connect_error(plat_sock s) { return (int)(s % 3 == 0); }
plat_sock plat_udp_open(uint16_t port, uint16_t *bound) { if (bound) *bound = port ? port : 40000; return next_sock++; }
plat_sock plat_tcp_listen(uint16_t port) { (void)port; return next_sock++; }
plat_sock plat_tcp_accept(plat_sock ls, uint32_t *ip, uint16_t *port) { (void)ls; (void)ip; (void)port; return PLAT_BADSOCK; }
uint32_t plat_sock_local_ip(plat_sock s) { (void)s; return 0xC0A80002u; }
plat_sock plat_icmp_open(void) { return next_sock++; }
long plat_send(plat_sock s, const void *p, size_t n) { (void)p; return s % 5 == 0 ? PLAT_AGAIN : (long)(n > 100 ? 100 : n); }
long plat_recv(plat_sock s, void *p, size_t n) { (void)s; (void)p; (void)n; return PLAT_AGAIN; }
long plat_sendto(plat_sock s, const void *p, size_t n, uint32_t ip, uint16_t port) { (void)s; (void)p; (void)ip; (void)port; return (long)n; }
long plat_recvfrom(plat_sock s, void *p, size_t n, uint32_t *ip, uint16_t *port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return PLAT_AGAIN; }
void plat_shutdown_wr(plat_sock s) { (void)s; }
void plat_close(plat_sock s) { (void)s; }
int plat_poll(plat_pollent *e, size_t n, int timeout_ms)
{
    size_t i;
    (void)timeout_ms;
    for (i = 0; i < n; i++)
        e[i].got = e[i].want;      /* everything is always ready */
    return (int)n;
}
