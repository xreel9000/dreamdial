/* log.h - one logger for the whole core. The program sets the sink. */
#ifndef DPC_LOG_H
#define DPC_LOG_H

enum { LOG_DEBUG = 0, LOG_INFO = 1, LOG_WARN = 2, LOG_ERROR = 3 };

typedef void (*dpc_log_sink)(void *ctx, int level, const char *msg);
void dpc_log_set_sink(dpc_log_sink fn, void *ctx);

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
void dpc_log(int level, const char *fmt, ...);

#endif
