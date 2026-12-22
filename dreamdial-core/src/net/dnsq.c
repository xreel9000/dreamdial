/* SPDX-License-Identifier: MPL-2.0 */
/* dnsq.c - see dnsq.h. Replies are read through buf.h (bounds-checked). */
#include "dnsq.h"

#include <string.h>

#include "../util/buf.h"
#include "../platform/plat.h"

size_t dnsq_build(uint8_t *out, size_t cap, uint16_t id, const char *name)
{
    wr_t w = wr_init(out, cap);
    const char *p = name;
    wr_u16(&w, id);
    wr_u16(&w, 0x0100);     /* recursion desired */
    wr_u16(&w, 1);
    wr_u16(&w, 0);
    wr_u16(&w, 0);
    wr_u16(&w, 0);
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t len = dot ? (size_t)(dot - p) : strlen(p);
        if (len == 0 || len > 63)
            return 0;
        wr_u8(&w, (uint8_t)len);
        wr_bytes(&w, p, len);
        p += len;
        if (*p == '.')
            p++;
    }
    wr_u8(&w, 0);
    wr_u16(&w, 1);          /* A */
    wr_u16(&w, 1);          /* IN */
    return w.err ? 0 : w.len;
}

/* Skip a (possibly compressed) name. */
static void skip_name(rd_t *r)
{
    int guard = 0;
    while (rd_left(r) && guard++ < 128) {
        uint8_t len = rd_u8(r);
        if (len == 0)
            return;
        if ((len & 0xC0) == 0xC0) {
            rd_u8(r);
            return;
        }
        if (len & 0xC0) {
            r->err = 1;
            return;
        }
        rd_bytes(r, len);
    }
    r->err = 1;
}

int dnsq_parse_a(const uint8_t *msg, size_t n, uint16_t id, uint32_t *ip)
{
    rd_t r = rd_init(msg, n);
    uint16_t flags, qd, an, i;
    if (rd_u16(&r) != id)
        return -1;
    flags = rd_u16(&r);
    qd = rd_u16(&r);
    an = rd_u16(&r);
    rd_u16(&r);
    rd_u16(&r);
    if (r.err || !(flags & 0x8000) || (flags & 0x000F) != 0)
        return -1;
    for (i = 0; i < qd && !r.err; i++) {
        skip_name(&r);
        rd_u32(&r);
    }
    for (i = 0; i < an && !r.err; i++) {
        uint16_t type, cls, len;
        skip_name(&r);
        type = rd_u16(&r);
        cls = rd_u16(&r);
        rd_u32(&r);
        len = rd_u16(&r);
        if (r.err)
            return -1;
        if (type == 1 && cls == 1 && len == 4) {
            uint32_t v = rd_u32(&r);
            if (r.err)
                return -1;
            *ip = v;
            return 0;
        }
        rd_bytes(&r, len);
    }
    return -1;
}

int dnsq_a(uint32_t server, uint16_t port, const char *name, unsigned timeout_ms, uint32_t *ip)
{
    uint8_t q[300], a[1500];
    uint16_t id = (uint16_t)plat_random32(), bound;
    size_t qn = dnsq_build(q, sizeof q, id, name);
    uint64_t deadline = plat_now_ms() + timeout_ms;
    plat_sock s;
    int ret = -1;
    if (!qn)
        return -1;
    s = plat_udp_open(0, &bound);
    if (s == PLAT_BADSOCK)
        return -1;
    if (plat_sendto(s, q, qn, server, port) != (long)qn)
        goto out;
    for (;;) {
        plat_pollent e;
        uint64_t now = plat_now_ms();
        uint32_t from;
        uint16_t fport;
        long n;
        if (now >= deadline)
            break;
        e.s = s;
        e.want = PLAT_READ;
        if (plat_poll(&e, 1, (int)(deadline - now)) <= 0)
            continue;
        n = plat_recvfrom(s, a, sizeof a, &from, &fport);
        if (n <= 0 || from != server || fport != port)
            continue;
        if (dnsq_parse_a(a, (size_t)n, id, ip) == 0) {
            ret = 0;
            break;
        }
    }
out:
    plat_close(s);
    return ret;
}
