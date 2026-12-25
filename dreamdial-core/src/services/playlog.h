/* SPDX-License-Identifier: MPL-2.0 */
/* playlog.h - your own play sessions ("My play"; dreamdial_gui.py's PlayLog
 * and dreamdial_games.playtime_summary).
 *
 * One session per call, split when the game changes, kept in playtime.json
 * ({"sessions": [{start, end, game, gid, speed, how}]}, times in epoch
 * seconds) - the same file the Python app writes, so either app can read
 * the other's. The open session is saved every tick so a crash loses little.
 * Used from one thread only (the GUI's event loop). */
#ifndef DPC_PLAYLOG_H
#define DPC_PLAYLOG_H

#include <stdint.h>

#include "../util/json.h"

typedef struct playlog playlog;

playlog *playlog_open(const char *path);        /* a missing/odd file = no sessions yet */
void playlog_free(playlog *p);
void playlog_start(playlog *p, const char *speed, int64_t now);      /* connected */
/* the game being played; a different game than before starts a new session */
void playlog_game(playlog *p, const char *name, const char *gid, int64_t now);
void playlog_tick(playlog *p, const char *speed, int64_t now);       /* every 30 s */
void playlog_stop(playlog *p, const char *how, int64_t now);         /* "ended" / "dropped" */
int playlog_failed(const playlog *p);        /* 1 = the last save didn't reach the disk */
/* A damaged history file was moved to this path at the start; NULL = no. */
const char *playlog_kept(const playlog *p);
/* GET /api/playtime: feeds_playtime_summary of the log, the open session up to now */
json *playlog_summary(playlog *p, int64_t now);

#endif
