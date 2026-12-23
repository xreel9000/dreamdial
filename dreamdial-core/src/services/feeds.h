/* SPDX-License-Identifier: MPL-2.0 */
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

#include "../net/https.h"
#include "../util/json.h"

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
/* Dreamcast Live's games page (dreamcastlive.net/games/): [{name, status,
 * players, net, features, host}], status = online / offline / wip */
json *feeds_dcl_games(const char *html);
/* its statuses and hosts onto our list (matched by name or aka); games it
 * has that we don't are added. Returns how many were added. */
int feeds_merge_dcl(json *games, const json *dcl);
json *feeds_games_with_popularity(const json *games, const json *pop, const json *names);
json *feeds_player_activity(const json *history, int64_t now_civil, int days);

/* ---- "My play": totals from our own play log (playtime_summary) ---- */
#define FEEDS_MIN_SESSION 60    /* s: shorter calls (tests, failed logins) don't count as play */
#define FEEDS_COUNT_SESSION 600 /* s: play time counts from 60 s, a "session" only from 10 min
                                 * (VMU swaps, quick log-ins); recent[] says which with "counts" */
/* sessions = playtime.json's list [{start, end, game, gid, speed, how}];
 * days are this PC's local days (a session that spans midnight counts on
 * the day it started); 'recent' = the newest sessions, newest first; 'days'
 * = seconds per day for the calendar. Sessions Python couldn't read either
 * (not objects, times that aren't numbers) are skipped. */
json *feeds_playtime_summary(const json *sessions, double now, int heat_days, int recent);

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

/* One request through the same lock and test redirect as the feeds (the
 * HTTPS client is single-threaded). test_name: where DREAMDIAL_TEST_FEEDS
 * sends it in tests. user_agent NULL = the app's. Returns the HTTP status
 * (any; *text = the body as cleaned UTF-8, free it) or -1 with err. */
int feeds_request(const https_opts *o, const char *test_name, char **text, char *err, size_t errcap);
/* One request to a device on the home network (https_opts.lan_device), through
 * the same lock. For ata_https. */
int feeds_lan_request(const https_opts *o, char **text, char *err, size_t errcap);
/* Game covers kept on disk. A cover id is a dreamcast.online game id
 * (letters, digits, _ and -, 1-40) or "dcl/YYYY/MM/name.jpg" (or .png), a
 * cover under Dreamcast Live's uploads. feeds_cover_url: its web address;
 * feeds_cover_file: where it's kept (none: the "site has none" marker).
 * feeds_save_cover downloads it, or leaves an empty marker when the site has
 * none. 0 = saved, 1 = none, -1 = failed (try again later). Blocking: call it
 * off the event loop. feeds_dcl_cover_ok checks "YYYY/MM/name.jpg". */
int feeds_cover_id_ok(const char *id);
int feeds_dcl_cover_ok(const char *rel);
int feeds_cover_is_png(const char *id);
int feeds_cover_url(const char *id, char *out, size_t cap);
int feeds_cover_file(const char *dir, const char *id, int none, char *out, size_t cap);
int feeds_save_cover(const char *dir, const char *id);
/* A player's picture: gravatar.com's for that hash (32 hex digits), 80x80.
 * 0 = *pic (free it), 1 = has none, -1 = failed. Blocking. */
int feeds_avatar_ok(const char *hash);
int feeds_avatar(const char *hash, char **pic, size_t *len);
/* ---- News: The Dreamcast Junkyard and Dreamcast Live ---- */
/* one RSS feed's articles: [{src, title, link, date, img, text, video?}] */
json *feeds_news_parse(const char *xml, const char *src);
int64_t feeds_rss_date(const char *s);      /* RFC 822 date -> Unix time, -1 if not one */
/* both sites' articles, newest first: {items, updated (Unix time), error?}.
 * Fetched at most hourly, kept in memory only. */
json *feeds_api_news(void);

/* ---- Is there a newer DreamDial? (feeds_update.c) ---- */
int feeds_version_ok(const char *s);         /* "0.2", "v0.2.1", "0.2-beta.3" ... */
int feeds_version_cmp(const char *a, const char *b);     /* -1, 0, 1; a beta is older than its release */
char *feeds_release_note(const char *body);  /* a release's text -> its first real line, as plain text */
json *feeds_newest_release(const json *list);        /* GitHub's list -> {latest, note} or NULL */
/* {current, latest, note, newer} or {current, error} */
json *feeds_api_update(const char *current);

/* dreamcast.online's users.json now, not the cached copy; NULL + err if unreachable */
json *feeds_users_fresh(char *err, size_t errcap);

#endif
