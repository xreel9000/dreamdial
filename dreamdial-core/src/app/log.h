/* SPDX-License-Identifier: MPL-2.0 */
/* log.h - one logger for the whole core. The program sets the sink. */
#ifndef DPC_LOG_H
#define DPC_LOG_H

#include <stddef.h>

/* LOG_TECH: a technical line that belongs to the event logged before it (SoftV90 / V.42 /
 * PPP details): shown without -v, written "TECH"; the app dims it or tucks it under its event. */
enum { LOG_DEBUG = 0, LOG_TECH = 1, LOG_INFO = 2, LOG_WARN = 3, LOG_ERROR = 4 };

typedef void (*dpc_log_sink)(void *ctx, int level, const char *msg);
void dpc_log_set_sink(dpc_log_sink fn, void *ctx);

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
void dpc_log(int level, const char *fmt, ...);

/* How a problem is told (docs/error-messages-mockup.html): an ERROR or WARN line in plain
 * words, then what to try on "-> " lines (dpc_fix), then the technical part on one
 * "details: " line (dpc_details). Both are INFO, so they show without -v; the app shows
 * them under the error, the fix in blue and the details dimmed. */
#if defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
void dpc_fix(const char *fmt, ...);
#if defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
void dpc_details(const char *fmt, ...);

/* A path as it reads best in the log: "build/../../x" resolved, the home folder as "~"
 * (Linux). Writes into buf and returns it. */
const char *dpc_short_path(const char *path, char *buf, size_t cap);

/* 48000 -> "48,000" (into buf, returned). */
const char *dpc_num(long v, char *buf, size_t cap);

#endif
