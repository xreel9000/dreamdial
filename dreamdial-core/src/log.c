/* log.c - see log.h. Messages are cut at 512 bytes. */
#include "log.h"

#include <stdarg.h>
#include <stdio.h>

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
