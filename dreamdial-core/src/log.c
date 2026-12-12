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
