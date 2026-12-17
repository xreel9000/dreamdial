/* feeds.h - the app's web feeds (dreamdial-gui; dreamdial_gui.py's
 * sylverant_status / games_list / events_list / dcnow_players and
 * dreamdial_games.py): Sylverant's ship list, the games list with popularity
 * from Dreamcast Now (plus our own history of who played what), the Dreamcast
 * Live events calendar, and Dreamcast Now's players.
 *
 * The parsers below are pure (text in, JSON out) and follow the Python
 * versions to the letter - its regular expressions, html.unescape and
 * str.strip included - so the page gets the same answers from either app.
 * Text is UTF-8 (feeds_utf8 cleans what came off the network the way
 * Python's decode("utf-8", "replace") does).
 *
 * Times: "civil" = seconds since 1970-01-01 00:00 on a wall clock, without a
 * time zone (Python's naive datetime). Instants are UTC seconds. */
#ifndef DPC_FEEDS_H
#define DPC_FEEDS_H

#include <stddef.h>
#include <stdint.h>

#include "json.h"

/* ---- text ---- */
char *feeds_utf8(const char *s, size_t n);           /* bad bytes -> U+FFFD, as Python */
char *feeds_unescape(const char *s, size_t n);       /* html.unescape */
char *feeds_norm(const char *s);                     /* dreamdial_games.norm */

/* ---- Sylverant ---- */
/* {"total", "ships": [[name, hunters, teams]]} from https://account.sylverant.net/status */
json *feeds_sylverant(const char *page);

/* ---- Dreamcast Now ---- */
/* player cards of a section ("online" / "offline") of dreamcast.online/now */
json *feeds_page_cards(const char *page, const char *section);
json *feeds_page_players(const char *page);          /* [{name, seen_min, games}] */
json *feeds_dcnow_names(const char *page);           /* {id: name} */
/* "Last seen 3 days, 4 hours ago" -> minutes; 0 none. *is_float when seconds were in it. */
int feeds_minutes_ago(const char *text, double *minutes, int *is_float);
int feeds_level_rank(const char *level);
char *feeds_flag_emoji(const char *flag);

/* ---- games list + popularity ---- */
json *feeds_load_games(const char *const *paths, size_t n);   /* {"updated", "games"} */
/* history (taken; may be NULL) + who plays now -> the new history */
json *feeds_record_history(json *history, const json *online, const json *offline, int64_t now_civil);
json *feeds_popularity(const json *online, const json *offline, const json *history, int64_t now_civil);
json *feeds_games_with_popularity(const json *games, const json *pop, const json *names);
json *feeds_player_activity(const json *history, int64_t now_civil, int days);

/* ---- the events calendar (iCalendar) ---- */
/* events overlapping [start, end) (UTC), or NULL with err (a bad date in the feed) */
json *feeds_parse_events(const char *ics, int64_t start, int64_t end, char *err, size_t errcap);
json *feeds_clean_about(const char *html);           /* {"about", "links"} */
json *feeds_event_game(const char *title, const json *games, const char *about);   /* id or null */
/* an ISO 8601 time (Python's fromisoformat; no zone = UTC) -> UTC seconds; -1 = unreadable */
int feeds_parse_iso(const char *s, int64_t *out);

int64_t feeds_now_civil(void);                       /* this PC's wall clock */

/* ---- the GUI's endpoints: fetch (blocking: call from a helper thread) ---- */
typedef struct {
    const char *config_dir;      /* games.json (user copy), popularity.json */
    const char *here;            /* the shipped games.json */
} feeds_paths;

/* Once at start (the lock that keeps one fetch at a time, the cache). */
int feeds_init(void);
json *feeds_api_sylverant(void);
json *feeds_api_games(const feeds_paths *p);
json *feeds_api_events(const feeds_paths *p, const char *from, const char *to);
json *feeds_api_players(const feeds_paths *p);

#endif
