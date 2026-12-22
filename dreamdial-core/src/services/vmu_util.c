/* SPDX-License-Identifier: MPL-2.0 */
/* vmu_util.c - the VMU code's helpers: a growing byte buffer, little-endian
 * numbers, dates, Shift-JIS text. See vmu.h. */
#define _POSIX_C_SOURCE 200809L

#include "vmu.h"
#include "vmu_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sjis_table.h"

const char *const VMU_WEEKDAYS[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };

/* ------------------------------------------------------------ helpers */


void vmu_sb_put(sb_t *b, const void *d, size_t n)
{
    if (b->err || !n)
        return;
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        uint8_t *np;
        while (cap < b->len + n)
            cap *= 2;
        if (!(np = realloc(b->p, cap))) {
            b->err = 1;
            return;
        }
        b->p = np;
        b->cap = cap;
    }
    memcpy(b->p + b->len, d, n);
    b->len += n;
}

void vmu_sb_puts(sb_t *b, const char *s)
{
    vmu_sb_put(b, s, strlen(s));
}

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
void vmu_sb_printf(sb_t *b, const char *fmt, ...)
{
    char tmp[2048];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp)
        b->err = 1;
    else
        vmu_sb_put(b, tmp, (size_t)n);
}

void vmu_sb_u8(sb_t *b, unsigned v)
{
    uint8_t c = (uint8_t)v;
    vmu_sb_put(b, &c, 1);
}

void vmu_sb_le16(sb_t *b, unsigned v)
{
    vmu_sb_u8(b, v & 255);
    vmu_sb_u8(b, (v >> 8) & 255);
}

/* HTML-escape (& < > " '). Safe byte by byte on Shift-JIS: trail bytes are >= 0x40. */
void vmu_sb_esc(sb_t *b, const char *s)
{
    for (; *s; s++) {
        switch (*s) {
        case '&': vmu_sb_puts(b, "&amp;"); break;
        case '<': vmu_sb_puts(b, "&lt;"); break;
        case '>': vmu_sb_puts(b, "&gt;"); break;
        case '"': vmu_sb_puts(b, "&quot;"); break;
        case '\'': vmu_sb_puts(b, "&#x27;"); break;
        default: vmu_sb_put(b, s, 1);
        }
    }
}

uint16_t vmu_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t vmu_le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

void vmu_put16le(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
void vmu_put32le(uint8_t *p, uint32_t v) { vmu_put16le(p, v & 0xFFFF); vmu_put16le(p + 2, v >> 16); }

int vmu_weekday(int y, int m, int d)   /* 0 = Sunday */
{
    static const int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3)
        y -= 1;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

int vmu_valid_time(const vmu_time *t)
{
    static const int mdays[] = { 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int leap = (t->year % 4 == 0 && t->year % 100 != 0) || t->year % 400 == 0;
    if (t->year < 1 || t->month < 1 || t->month > 12 || t->day < 1 || t->hour > 23 || t->hour < 0 ||
        t->minute < 0 || t->minute > 59 || t->second < 0 || t->second > 59)
        return 0;
    return t->day <= mdays[t->month - 1] - (t->month == 2 && !leap);
}

void vmu_time_from(vmu_time *out, time_t t)
{
    struct tm tmv;
    memset(out, 0, sizeof *out);
#ifdef _WIN32
    if (localtime_s(&tmv, &t) != 0)
        return;
#else
    if (!localtime_r(&t, &tmv))
        return;
#endif
    out->year = tmv.tm_year + 1900;
    out->month = tmv.tm_mon + 1;
    out->day = tmv.tm_mday;
    out->hour = tmv.tm_hour;
    out->minute = tmv.tm_min;
    out->second = tmv.tm_sec;
}

uint64_t vmu_time_key(const vmu_time *t)
{
    return ((((uint64_t)t->year * 13 + (uint64_t)t->month) * 32 + (uint64_t)t->day) * 24 + (uint64_t)t->hour) * 3600 +
           (uint64_t)t->minute * 60 + (uint64_t)t->second;
}

int vmu_py_space(uint8_t c)   /* str.strip()'s whitespace, as far as Shift-JIS text can hold it */
{
    return c == ' ' || (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x1F);
}

/* the Unicode character of a Shift-JIS pair (Python's shift_jis codec), 0 = none */
unsigned vmu_sjis_pair(const uint8_t *p, size_t left)
{
    int row = p[0] >= 0x81 && p[0] <= 0x9F ? p[0] - 0x81 : p[0] >= 0xE0 && p[0] <= 0xEA ? p[0] - 0xE0 + 31 : -1;
    if (row < 0 || left < 2 || p[1] < 0x40 || p[1] > 0xFC)
        return 0;
    return SJIS_PAIR[row][p[1] - 0x40];
}

/* Text field of a save, as dreamdial_vmu.py's sjis() then .encode("shift_jis",
 * "replace"): cut at NUL, what Python can't decode -> '?', the ideographic
 * space -> space, stripped. Stays Shift-JIS (the Dreamcast's page is). */
void vmu_sjis_text(const uint8_t *p, size_t n, char *out, size_t cap)
{
    size_t i, k = 0;
    for (i = 0; i < n && p[i] && k + 3 < cap; i++) {
        uint8_t c = p[i];
        unsigned u;
        if (c < 0x80 || (c >= 0xA1 && c <= 0xDF)) {
            out[k++] = (char)c;
        } else if ((u = vmu_sjis_pair(p + i, n - i)) != 0) {
            if (u == 0x3000) {
                out[k++] = ' ';
            } else {
                out[k++] = (char)c;
                out[k++] = (char)p[i + 1];
            }
            i++;
        } else {
            out[k++] = '?';     /* one byte, then on with the next (Python's decoder) */
        }
    }
    while (k && vmu_py_space((uint8_t)out[k - 1]))
        k--;
    out[k] = 0;
    for (i = 0; vmu_py_space((uint8_t)out[i]); i++)
        ;
    if (i)
        memmove(out, out + i, k - i + 1);
}
