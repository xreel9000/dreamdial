/* SPDX-License-Identifier: MPL-2.0 */
/* logs.h - the logs folder: logs/<YYYY-MM-DD>/ per day, holding a log per
 * session (session-HH-MM-SS.log), applemodem.log and recorded calls
 * (call-HH-MM-SS/: call.log + WAVs). Old days are cleaned up at start-up. */
#ifndef DPC_LOGS_H
#define DPC_LOGS_H

#include <stddef.h>
#include <time.h>

#define LOGS_KEEP_DAYS        90                  /* a day's folder, then it goes */
#define LOGS_KEEP_REC_DAYS    30                  /* call recordings (WAVs); their call.log stays */
#ifndef LOGS_MAX_REC_BYTES                       /* (tests set a small one) */
#define LOGS_MAX_REC_BYTES    (1024L * 1024 * 1024)   /* recordings in all, oldest go first */
#endif

/* A new session log path for time t: logs_dir/<date>/session-HH-MM-SS.log
 * (-2, -3... if taken), the day's folder made. 0 = ok. */
int logs_session_path(const char *logs_dir, time_t t, char *out, size_t cap);

/* What a clean-up removed. */
typedef struct {
    unsigned days;          /* whole day folders */
    unsigned recordings;    /* WAV files */
    long long bytes;        /* WAV bytes freed */
} logs_pruned;

/* Removes day folders older than LOGS_KEEP_DAYS, recordings older than
 * LOGS_KEEP_REC_DAYS, then the oldest recordings while they add up to more
 * than LOGS_MAX_REC_BYTES. Only touches folders named YYYY-MM-DD. "today" is
 * the local date of t. */
logs_pruned logs_prune(const char *logs_dir, time_t t);

#endif
