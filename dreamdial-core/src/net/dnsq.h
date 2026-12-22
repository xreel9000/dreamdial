/* SPDX-License-Identifier: MPL-2.0 */
/* dnsq.h - one blocking DNS A lookup (used once at start for the public
 * IP: myip.opendns.com at an OpenDNS resolver, like dreamdial_engine.py). */
#ifndef DPC_DNSQ_H
#define DPC_DNSQ_H

#include <stddef.h>
#include <stdint.h>

/* 0 and *ip set (host order) on success, -1 otherwise. */
int dnsq_a(uint32_t server, uint16_t port, const char *name, unsigned timeout_ms, uint32_t *ip);

/* Exposed for tests/fuzzing: build a query / pick the first A record out of
 * a reply with the given id. */
size_t dnsq_build(uint8_t *out, size_t cap, uint16_t id, const char *name);
int dnsq_parse_a(const uint8_t *msg, size_t n, uint16_t id, uint32_t *ip);

#endif
