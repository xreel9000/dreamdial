/* SPDX-License-Identifier: MPL-2.0 */
/* dcnat.c - see dcnat.h. */
#include "dcnat.h"

#include <string.h>

/* Strict dotted quad: four 0-255 numbers, at most 3 digits each. */
static int parse_ip(const char *s, size_t n, uint32_t *ip)
{
    uint32_t v = 0;
    unsigned part = 0, digits = 0, dots = 0;
    size_t i;
    for (i = 0; i < n; i++) {
        char c = s[i];
        if (c >= '0' && c <= '9') {
            if (++digits > 3)
                return -1;
            part = part * 10 + (unsigned)(c - '0');
            if (part > 255)
                return -1;
        } else if (c == '.' && digits && dots < 3) {
            v = v << 8 | part;
            part = digits = 0;
            dots++;
        } else {
            return -1;
        }
    }
    if (dots != 3 || !digits)
        return -1;
    *ip = v << 8 | part;
    return 0;
}

static int is_private(uint32_t ip)
{
    return (ip >> 24) == 10 || (ip >> 24) == 127 || (ip >> 24) == 0 || (ip >> 28) >= 14 ||
           (ip >> 20) == (172u << 4 | 1) || (ip >> 16) == (192u << 8 | 168) ||
           (ip >> 16) == (169u << 8 | 254) || (ip >> 22) == (100u << 2 | 1);   /* 100.64/10 CGNAT */
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

static int word_is(const char *w, size_t n, const char *lower)
{
    size_t i;
    if (n != strlen(lower))
        return 0;
    for (i = 0; i < n; i++) {
        char c = w[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (c != lower[i])
            return 0;
    }
    return 1;
}

size_t dcnat_parse(const char *text, size_t n, nat_redirect_t *out, size_t max)
{
    size_t pos = 0, count = 0;
    while (pos < n && count < max) {
        const char *w[4];
        size_t wl[4], nw = 0, end = pos;
        uint32_t from, to;
        unsigned long port = 0;
        size_t i;
        while (end < n && text[end] != '\n')
            end++;
        /* split into up to 4 words; the rest of the line is ignored */
        i = pos;
        while (nw < 4) {
            while (i < end && is_space(text[i]))
                i++;
            if (i >= end)
                break;
            w[nw] = text + i;
            while (i < end && !is_space(text[i]))
                i++;
            wl[nw] = (size_t)(text + i - w[nw]);
            nw++;
        }
        pos = end + 1;
        if (nw < 2 || parse_ip(w[0], wl[0], &from) < 0 || parse_ip(w[1], wl[1], &to) < 0 || is_private(to))
            continue;
        out[count].from_ip = from;
        out[count].to_ip = to;
        out[count].port = 0;
        out[count].proto = 6;
        if (nw > 2 && w[2][0] >= '0' && w[2][0] <= '9') {
            for (i = 0; i < wl[2] && w[2][i] >= '0' && w[2][i] <= '9' && port <= 65535; i++)
                port = port * 10 + (unsigned long)(w[2][i] - '0');
            if (i < wl[2] || port == 0 || port > 65535)
                continue;           /* "9500x", "0", "70000": a broken line, skip it */
            out[count].port = (uint16_t)port;
        }
        if (nw > 3 && word_is(w[3], wl[3], "udp"))
            out[count].proto = 17;
        count++;
    }
    return count;
}
