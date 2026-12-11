/* link.c - see link.h. */
#include "link.h"

#include <string.h>

#include "lwip/init.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/timeouts.h"
#include "netif/ppp/ppp.h"
#include "netif/ppp/pppos.h"

#include "log.h"

#define TX_RING (64 * 1024)
#define MAX_POLL 400

typedef struct {
    plat_serial *ser;
    uint8_t tx[TX_RING];
    size_t head, len;           /* ring: bytes waiting for the serial port */
    unsigned long tx_dropped;
    int up, ended, err;
    const link_config_t *cfg;
} link_t;

static link_t L;

static void tx_flush(void)
{
    while (L.len) {
        size_t chunk = L.len;
        long w;
        if (L.head + chunk > TX_RING)
            chunk = TX_RING - L.head;
        w = plat_serial_write(L.ser, L.tx + L.head, chunk);
        if (w <= 0) {
            if (w != PLAT_AGAIN && w != 0)
                L.err = 1;
            return;
        }
        L.head = (L.head + (size_t)w) % TX_RING;
        L.len -= (size_t)w;
    }
}

static u32_t out_cb(ppp_pcb *pcb, const void *data, u32_t n, void *ctx)
{
    const uint8_t *p = data;
    size_t i;
    (void)pcb;
    (void)ctx;
    if (n > TX_RING - L.len) {
        /* serial port stuck: drop; the next frame flag resyncs the Dreamcast */
        L.tx_dropped += n;
        return n;
    }
    for (i = 0; i < n; i++)
        L.tx[(L.head + L.len + i) % TX_RING] = p[i];
    L.len += n;
    tx_flush();
    return n;
}

static void status_cb(ppp_pcb *pcb, int err, void *ctx)
{
    (void)pcb;
    (void)ctx;
    if (err == PPPERR_NONE) {
        if (!L.up) {
            L.up = 1;
            dpc_log(LOG_INFO, "PPP is up");
            if (L.cfg->on_up)
                L.cfg->on_up(L.cfg->ctx);
        }
        return;
    }
    L.ended = err;
}

const char *link_end_text(link_end_t why)
{
    switch (why) {
    case LINK_END_HANGUP: return "the Dreamcast hung up";
    case LINK_END_CARRIER: return "the modem lost the carrier";
    case LINK_END_SILENT: return "the Dreamcast stopped answering";
    case LINK_END_NO_PPP: return "the Dreamcast never started PPP";
    case LINK_END_STOP: return "stopped";
    default: return "error";
    }
}

/* One pass of the event loop. */
static void step(ppp_pcb *pcb, int timeout_ms)
{
    static plat_pollent e[MAX_POLL];
    size_t n = nat_poll_fill(e, MAX_POLL);
    int got = 0;
    u32_t sleep = sys_timeouts_sleeptime();
    if (sleep != SYS_TIMEOUTS_SLEEPTIME_INFINITE && (int)sleep < timeout_ms)
        timeout_ms = (int)sleep;
    plat_poll_serial(e, n, L.ser, PLAT_READ | (L.len ? PLAT_WRITE : 0), &got, timeout_ms);
    if (got & PLAT_READ) {
        uint8_t buf[4096];
        long r;
        int rounds = 0;
        while (rounds++ < 8 && (r = plat_serial_read(L.ser, buf, sizeof buf)) > 0)
            pppos_input(pcb, buf, (int)r);
        if (r == PLAT_ERR)
            L.err = 1;
    }
    if (L.len)
        tx_flush();
    nat_poll_done(e, n);
    nat_tick(plat_now_ms());
    sys_check_timeouts();
}

link_end_t link_run(plat_serial *ser, const link_config_t *cfg)
{
    static struct netif nif;
    ppp_pcb *pcb;
    ip4_addr_t a;
    link_end_t why = LINK_END_ERROR;
    uint64_t start = plat_now_ms(), carrier_lost_at = 0, closing_at = 0, now;
    unsigned up_timeout = cfg->up_timeout_ms ? cfg->up_timeout_ms : 60000;
    int use_dcd, closing = 0;
    nat_stats_t st;

    memset(&L, 0, sizeof L);
    L.ser = ser;
    L.cfg = cfg;
    memset(&nif, 0, sizeof nif);

    pcb = pppos_create(&nif, out_cb, status_cb, NULL);
    if (!pcb) {
        dpc_log(LOG_ERROR, "Could not start PPP (lwIP out of memory)");
        return LINK_END_ERROR;
    }
    ip4_addr_set_u32(&a, lwip_htonl(cfg->nat.local_ip));
    ppp_set_ipcp_ouraddr(pcb, &a);
    ip4_addr_set_u32(&a, lwip_htonl(cfg->nat.dc_ip));
    ppp_set_ipcp_hisaddr(pcb, &a);
    /* the Dreamcast asks us for DNS: the NAT answers on local_ip:53 */
    ip4_addr_set_u32(&a, lwip_htonl(cfg->nat.local_ip));
    ppp_set_ipcp_dnsaddr(pcb, 0, &a);
    if (cfg->require_pap) {
        ppp_set_auth(pcb, PPPAUTHTYPE_PAP, "", "");
        ppp_set_auth_required(pcb, 1);
    }
    netif_set_default(&nif);
    nat_init(&cfg->nat, &nif, plat_now_ms());
    ppp_listen(pcb);

    /* DCD only counts if the modem showed carrier at the start (some USB
     * modems never report it) */
    use_dcd = plat_serial_carrier(ser) == 1;
    dpc_log(LOG_DEBUG, "Carrier detect: %s", use_dcd ? "used" : "not reported by this modem");

    while (!L.ended) {
        step(pcb, 50);
        now = plat_now_ms();
        if (closing) {
            /* lwIP sends Terminate-Requests for a few seconds unless the link
             * was running; don't wait forever */
            if (now - closing_at > 30000)
                break;
            continue;
        }
        if (L.err) {
            dpc_log(LOG_WARN, "Lost the modem's serial port");
            why = LINK_END_ERROR;
        } else if (plat_stop_requested()) {
            why = LINK_END_STOP;
        } else if (use_dcd && plat_serial_carrier(ser) == 0) {
            if (!carrier_lost_at)
                carrier_lost_at = now;
            if (now - carrier_lost_at < 1000)
                continue;
            why = LINK_END_CARRIER;
        } else if (!L.up && now - start > up_timeout) {
            why = LINK_END_NO_PPP;
        } else {
            carrier_lost_at = 0;
            continue;
        }
        closing = 1;
        closing_at = now;
        /* a stop request ends PPP politely; a dead line just drops it */
        ppp_close(pcb, why == LINK_END_STOP ? 0 : 1);
    }
    if (!closing) {
        if (L.ended == PPPERR_PEERDEAD)
            why = LINK_END_SILENT;
        else
            why = L.up ? LINK_END_HANGUP : LINK_END_NO_PPP;
    }
    nat_get_stats(&st);
    nat_shutdown();
    tx_flush();
    if (ppp_free(pcb) != ERR_OK)
        dpc_log(LOG_WARN, "PPP did not shut down cleanly");
    dpc_log(LOG_INFO, "Call ended: %s (%lu TCP connections, %lu UDP packets out, %lu in)",
            link_end_text(why), st.tcp_total, st.udp_tx, st.udp_rx);
    if (L.tx_dropped)
        dpc_log(LOG_DEBUG, "Dropped %lu bytes the modem could not take", L.tx_dropped);
    return why;
}
