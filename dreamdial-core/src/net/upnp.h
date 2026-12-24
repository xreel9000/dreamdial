/* SPDX-License-Identifier: MPL-2.0 */
/* upnp.h - asks the home router (UPnP IGD) to forward game ports to this PC,
 * like dreamdial_engine.py's UPnP class: SSDP search, the router's description,
 * then SOAP AddPortMapping / DeletePortMapping on WANIPConnection or
 * WANPPPConnection. Blocking with short timeouts; run it before the call loop.
 *
 * Everything the router sends is untrusted: bounded buffers, IPv4 URLs only,
 * and nothing from it reaches a request unless it passes a character check. */
#ifndef DPC_UPNP_H
#define DPC_UPNP_H

#include <stddef.h>
#include <stdint.h>

#include "../platform/plat.h"

#define UPNP_MAX_MAPS 256

typedef struct {
    uint32_t ip;                /* router's control address */
    uint16_t port;
    char path[256];             /* control URL path */
    char service[128];          /* serviceType, e.g. urn:...:WANIPConnection:1 */
    uint32_t lan_ip;            /* this PC as the router sees it */
    unsigned timeout_ms;        /* per request; 0 = 3000 */
    struct { uint16_t port; uint8_t proto; } added[UPNP_MAX_MAPS];
    size_t nadded;
    unsigned lease;             /* seconds the router keeps a mapping we don't renew; 0 = for good */
    int lease_known;            /* it has accepted one, so lease is what it takes */
    plat_thread *keeper;        /* renews them (upnp_keep_start) */
    plat_mutex *lock;
    int keep_stop;
} upnp_t;

/* Find the router. ssdp_ip/ssdp_port 0 = the SSDP multicast group (tests
 * point it at a fake). 0 = found. */
int upnp_discover(upnp_t *u, uint32_t ssdp_ip, uint16_t ssdp_port, unsigned wait_ms);

/* port -> lan_ip:port. proto 6 or 17. 0 = router accepted; else the HTTP
 * status (500 = refused, e.g. port taken) or -1 (no answer). */
int upnp_add(upnp_t *u, uint16_t port, uint8_t proto, const char *desc);

/* Remove every mapping upnp_add made (a minute at most). Returns how many were
 * removed; the ones the router didn't remove stay in u->added. */
size_t upnp_remove_all(upnp_t *u);

/* Renew the mappings twice a day on a thread of their own, till upnp_keep_stop
 * (also when it was never started). Nothing else may use u in between. */
void upnp_keep_start(upnp_t *u);
void upnp_keep_stop(upnp_t *u);

/* ---- parsers (exposed for tests and the fuzzer) ---- */
/* LOCATION header of an SSDP answer into buf. 0 = found. */
int upnp_parse_ssdp(const char *msg, size_t n, char *buf, size_t cap);
/* "http://a.b.c.d[:port]/path" -> parts. 0 = ok (hostnames refused). */
int upnp_parse_url(const char *url, uint32_t *ip, uint16_t *port, char *path, size_t cap);
/* Description XML: the first WANIPConnection / WANPPPConnection service.
 * base = where the description came from (URLBase overrides it). Fills
 * u->ip, port, path, service. 0 = found. */
int upnp_parse_desc(upnp_t *u, const char *xml, size_t n, const char *base);

#endif
