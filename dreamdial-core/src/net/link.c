/* SPDX-License-Identifier: MPL-2.0 */
/* link.c - see link.h. */
#include "link.h"

#include <string.h>

#include "lwip/init.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/timeouts.h"
#include "netif/ppp/ppp.h"
#include "netif/ppp/pppos.h"

#include "../app/log.h"
#include "dcnet.h"
#include "saturn.h"
#include "shaper.h"

#define TX_RING (64 * 1024)
#define MAX_POLL 400
#define TX_LOW 1024             /* shaper releases packets only while the ring is below this */

typedef struct {
    plat_serial *ser;
    uint8_t tx[TX_RING];
    size_t head, len;           /* ring: bytes waiting for the serial port */
    unsigned long tx_dropped;
    int up, ended, err;
    uint64_t up_at;                 /* when PPP came up (plat_now_ms), for the call's length */
    const link_config_t *cfg;
    uint64_t echo_at;               /* when the echo request still unanswered was sent; 0 = none */
    unsigned long pings, ping_sum, ping_min, ping_max;      /* ms */
    unsigned long dc_packets;       /* nat_stats_t's, and when it last changed */
    uint64_t active_at;
} link_t;

static link_t L;

/* download shaper: sits between lwIP's IP output and the PPP framer */
static shaper_t SH;
static netif_output_fn ppp_output;
static struct netif *NIF;
static uint32_t SH_DC;

static void shaped_send(void *ctx, void *pkt)
{
    ip4_addr_t dst;
    (void)ctx;
    ip4_addr_set_u32(&dst, lwip_htonl(SH_DC));
    ppp_output(NIF, pkt, &dst);
    pbuf_free(pkt);
}

static void shaped_drop(void *ctx, void *pkt)
{
    (void)ctx;
    pbuf_free(pkt);
}

/* netif->output: queue instead of sending. lwIP's TCP skips retransmitting
 * a segment whose pbuf is still referenced here (tcp_output_segment_busy). */
static err_t shaped_output(struct netif *nif, struct pbuf *p, const ip4_addr_t *dst)
{
    uint8_t hdr[24];
    u16_t got = pbuf_copy_partial(p, hdr, sizeof hdr, 0);
    (void)nif;
    (void)dst;
    pbuf_ref(p);
    shaper_push(&SH, p, p->tot_len, hdr, got);
    shaper_pump(&SH, plat_now_ms(), L.len < TX_LOW);
    return ERR_OK;
}

void link_shaper_start(struct netif *nif, unsigned bps, uint32_t dc_ip)
{
    shaper_init(&SH, bps, NULL, shaped_send, shaped_drop);
    NIF = nif;
    SH_DC = dc_ip;
    ppp_output = nif->output;
    if (bps)
        nif->output = shaped_output;
}

int link_shaper_pump(uint64_t now_ms)
{
    return shaper_pump(&SH, now_ms, L.len < TX_LOW);
}

void link_shaper_set_rate(unsigned bps)
{
    if (SH.rate_bps && bps)
        SH.rate_bps = bps;
}

void link_shaper_stop(unsigned long *sent, unsigned long *dropped)
{
    shaper_clear(&SH);
    if (NIF && ppp_output)
        NIF->output = ppp_output;
    if (sent)
        *sent = SH.sent;
    if (dropped)
        *dropped = SH.dropped;
    NIF = NULL;
    ppp_output = NULL;
}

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

/* cfg->idle_ms: 1 = the Dreamcast has sent no IP packet for that long (LCP keepalives don't count) */
static int idle(uint64_t now)
{
    nat_stats_t st;
    nat_get_stats(&st);
    if (!L.active_at || st.dc_packets != L.dc_packets) {
        L.dc_packets = st.dc_packets;
        L.active_at = now;
    }
    return L.cfg->idle_ms && now - L.active_at >= L.cfg->idle_ms;
}

static void status_cb(ppp_pcb *pcb, int err, void *ctx)
{
    (void)pcb;
    (void)ctx;
    if (err == PPPERR_NONE) {
        if (!L.up) {
            L.up = 1;
            L.up_at = plat_now_ms();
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
    case LINK_END_IDLE: return "nothing was used for a while (idle limit)";
    case LINK_END_NO_DCNET: return "couldn't reach DCNet";
    case LINK_END_DCNET: return "DCNet ended the call";
    case LINK_END_DCNET_LOGIN: return "DCNet refused the login";
    case LINK_END_NO_SERVER: return "couldn't reach the game's server";
    case LINK_END_SERVER: return "the game's server ended the call";
    case LINK_END_NO_PLAYER: return "no other player found";
    case LINK_END_PLAYER: return "the other player is gone";
    default: return "error";
    }
}

int link_end_is_drop(link_end_t why)
{
    return why != LINK_END_HANGUP && why != LINK_END_CARRIER && why != LINK_END_NO_PPP && why != LINK_END_STOP &&
           why != LINK_END_IDLE;
}

void link_log_end(link_end_t why, uint64_t up_at)
{
    if (up_at) {
        unsigned long s = (unsigned long)((plat_now_ms() - up_at) / 1000);
        if (s >= 3600)
            dpc_log(LOG_INFO, "Disconnected after %lu:%02lu:%02lu: %s", s / 3600, s / 60 % 60, s % 60, link_end_text(why));
        else
            dpc_log(LOG_INFO, "Disconnected after %lu:%02lu: %s", s / 60, s % 60, link_end_text(why));
    } else {
        dpc_log(LOG_INFO, "Disconnected: %s", link_end_text(why));
    }
}

/* Times lwIP's own echo requests (one every LCP_ECHOINTERVAL seconds): the round
 * trip to the Dreamcast over the line, with no extra traffic. */
static void ping_watch(const ppp_pcb *pcb, uint64_t now)
{
    unsigned long ms;
    if (pcb->lcp_echos_pending) {
        if (!L.echo_at)
            L.echo_at = now;
        else if (pcb->lcp_echos_pending > 1)
            L.echo_at = UINT64_MAX;     /* one got lost: don't time its successor */
        return;
    }
    if (L.echo_at && L.echo_at != UINT64_MAX) {
        ms = (unsigned long)(now - L.echo_at);
        if (!L.pings || ms < L.ping_min)
            L.ping_min = ms;
        if (ms > L.ping_max)
            L.ping_max = ms;
        L.ping_sum += ms;
        L.pings++;
        dpc_log(LOG_DEBUG, "Ping to the Dreamcast: %lu ms", ms);
    }
    L.echo_at = 0;
}

/* One pass of the event loop. */
static void step(ppp_pcb *pcb, int timeout_ms)
{
    static plat_pollent e[MAX_POLL];
    size_t n = nat_poll_fill(e, MAX_POLL), nt = 0;
    int got = 0;
    u32_t sleep = sys_timeouts_sleeptime();
    int due = link_shaper_pump(plat_now_ms());
    if (sleep != SYS_TIMEOUTS_SLEEPTIME_INFINITE && (int)sleep < timeout_ms)
        timeout_ms = (int)sleep;
    if (due >= 0 && due < timeout_ms)
        timeout_ms = due;
    if (L.cfg->task_fill && n < MAX_POLL)
        nt = L.cfg->task_fill(L.cfg->ctx, e + n, MAX_POLL - n, &timeout_ms);
    plat_poll_serial(e, n + nt, L.ser, PLAT_READ | (L.len ? PLAT_WRITE : 0), &got, timeout_ms);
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
    link_shaper_pump(plat_now_ms());
    nat_poll_done(e, n);
    if (L.cfg->task_done)
        L.cfg->task_done(L.cfg->ctx, e + n, nt);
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
    unsigned long sh_sent, sh_dropped;

    if (cfg->saturn)
        return saturn_run(ser, cfg);
    if (cfg->dcnet)
        return dcnet_run(ser, cfg);
    memset(&L, 0, sizeof L);
    L.ser = ser;
    L.cfg = cfg;
    memset(&nif, 0, sizeof nif);

    pcb = pppos_create(&nif, out_cb, status_cb, NULL);
    if (!pcb) {
        dpc_log(LOG_ERROR, "Could not start PPP (lwIP out of memory)");
        return LINK_END_ERROR;
    }
    link_shaper_start(&nif, cfg->shape_bps, cfg->nat.dc_ip);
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
        /* a retrain can stop the line for 30 s and more: echo replies can't come
         * through then, so they don't count as the Dreamcast going silent */
        if (cfg->line_stopped && cfg->line_stopped(cfg->ctx)) {
            pcb->lcp_echos_pending = 0;
            L.echo_at = 0;
        }
        ping_watch(pcb, now);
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
            why = cfg->hung_up && cfg->hung_up(cfg->ctx) ? LINK_END_HANGUP : LINK_END_CARRIER;
        } else if (!L.up && now - start > up_timeout) {
            why = LINK_END_NO_PPP;
        } else if (L.up && idle(now)) {
            why = LINK_END_IDLE;
        } else {
            carrier_lost_at = 0;
            continue;
        }
        closing = 1;
        closing_at = now;
        /* a stop request ends PPP politely; a dead line just drops it */
        ppp_close(pcb, why == LINK_END_STOP || why == LINK_END_IDLE ? 0 : 1);
    }
    if (!closing) {
        if (L.ended == PPPERR_PEERDEAD)
            why = LINK_END_SILENT;
        else
            why = L.up ? LINK_END_HANGUP : LINK_END_NO_PPP;
    }
    if (L.up && cfg->on_down)
        cfg->on_down(cfg->ctx);
    link_shaper_stop(&sh_sent, &sh_dropped);
    nat_get_stats(&st);
    nat_shutdown();
    tx_flush();
    if (ppp_free(pcb) != ERR_OK)
        dpc_log(LOG_WARN, "PPP did not shut down cleanly");
    link_log_end(why, L.up ? L.up_at : 0);
    dpc_log(LOG_TECH, "Call: %lu TCP connections, %lu UDP packets out, %lu in", st.tcp_total, st.udp_tx, st.udp_rx);
    if (L.pings)
        dpc_log(LOG_DEBUG, "Ping to the Dreamcast: average %lu ms, %lu to %lu (%lu replies)",
                L.ping_sum / L.pings, L.ping_min, L.ping_max, L.pings);
    if (L.tx_dropped)
        dpc_log(LOG_DEBUG, "Dropped %lu bytes the modem could not take", L.tx_dropped);
    if (cfg->shape_bps)
        dpc_log(LOG_DEBUG, "Download shaper: %lu packets sent, %lu dropped (queue full)", sh_sent, sh_dropped);
    return why;
}
