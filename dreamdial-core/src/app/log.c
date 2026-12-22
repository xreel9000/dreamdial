/* SPDX-License-Identifier: MPL-2.0 */
/* log.c - see log.h. Messages are cut at 512 bytes. */
#ifndef _WIN32
#  define _DEFAULT_SOURCE              /* realpath */
#endif
#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#  include <limits.h>
#  include <stdlib.h>
#endif

static dpc_log_sink g_sink;
static void *g_ctx;

void dpc_log_set_sink(dpc_log_sink fn, void *ctx)
{
    g_sink = fn;
    g_ctx = ctx;
}

static void log_prefixed(const char *prefix, const char *fmt, va_list ap)
{
    char msg[512];
    vsnprintf(msg, sizeof msg, fmt, ap);
    dpc_log(LOG_INFO, "%s%s", prefix, msg);
}

void dpc_fix(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_prefixed("-> ", fmt, ap);          /* plain ASCII: Windows consoles; the app shows → */
    va_end(ap);
}

void dpc_details(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_prefixed("details: ", fmt, ap);
    va_end(ap);
}

void dpc_log(int level, const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (g_sink)
        g_sink(g_ctx, level, msg);
    else if (level >= LOG_INFO)
        fprintf(stderr, "%s\n", msg);
}

const char *dpc_short_path(const char *path, char *buf, size_t cap)
{
#ifndef _WIN32
    char real[PATH_MAX];
    const char *home = getenv("HOME");
    size_t hl = home ? strlen(home) : 0;
    if (realpath(path, real))
        path = real;
    if (hl > 1 && !strncmp(path, home, hl) && (path[hl] == '/' || !path[hl])) {
        snprintf(buf, cap, "~%s", path + hl);
        return buf;
    }
#endif
    snprintf(buf, cap, "%s", path);
    return buf;
}

const char *dpc_num(long v, char *buf, size_t cap)
{
    char d[24];
    int n = snprintf(d, sizeof d, "%ld", v < 0 ? -v : v), lead = n % 3 ? n % 3 : 3;
    size_t o = 0;
    if (v < 0 && o + 1 < cap)
        buf[o++] = '-';
    for (int i = 0; i < n && o + 1 < cap; i++) {
        if (i && (i - lead) % 3 == 0 && o + 2 < cap)
            buf[o++] = ',';
        buf[o++] = d[i];
    }
    if (cap)
        buf[o < cap ? o : cap - 1] = 0;
    return buf;
}
