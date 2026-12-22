/* SPDX-License-Identifier: MPL-2.0 */
/* feeds_play.c - "My play": the play log summed up per game and per day
 * (dreamdial_gui.py playtime_summary). See feeds.h. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "feeds.h"
#include "feeds_util.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../util/civil.h"

/* ============================================ "My play" (playtime_summary) */

/* the local day (days since 1970-01-01) of an epoch time */
static int64_t local_day(double ts)
{
    time_t t = (time_t)floor(ts);
    struct tm tmv;
#ifdef _WIN32
    if (localtime_s(&tmv, &t) != 0)
        return (int64_t)floor(ts / 86400);
#else
    if (!localtime_r(&t, &tmv))
        return (int64_t)floor(ts / 86400);
#endif
    return days_from_civil((int64_t)tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
}

static json *pt_num(double v)
{
    json *j;
    if (v == floor(v) && fabs(v) < 9e15)
        return json_new_int((int64_t)v);
    if ((j = json_new(JSON_NUM)) != NULL)
        j->num = v;
    return j;
}

typedef struct {
    const json *s;
    double start, end;
    int64_t secs, day;
} sess;

static int by_start(const void *a, const void *b)
{
    const sess *x = a, *y = b;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    return x->s < y->s ? -1 : x->s > y->s;     /* stable: file order */
}

typedef struct {
    char *key;
    json *g;            /* {"game", "gid", "secs", "sessions", "last"} */
    int64_t secs;
    double last;
    size_t order;
} game_t;

static int by_time(const void *a, const void *b)
{
    const game_t *x = a, *y = b;
    if (x->secs != y->secs)
        return x->secs > y->secs ? -1 : 1;
    if (x->last != y->last)
        return x->last > y->last ? -1 : 1;
    return x->order < y->order ? -1 : x->order > y->order;
}

static const char *str_or(const json *o, const char *key)
{
    const json *v = json_get(o, key);
    return v && v->type == JSON_STR ? v->str : "";
}

/* re.match(r"\s*(\d+)", str(speed or "")) */
static int64_t speed_of(const json *s)
{
    const json *v = json_get(s, "speed");
    const char *t;
    int64_t n = 0;
    int any = 0;
    if (!v)
        return 0;
    if (v->type == JSON_NUM)
        return v->is_int && v->i > 0 ? v->i : v->num > 0 ? (int64_t)v->num : 0;
    if (v->type != JSON_STR)
        return 0;
    for (t = v->str; *t && strchr(" \t\n\r\v\f\x1c\x1d\x1e\x1f", *t); t++) {
    }
    for (; *t >= '0' && *t <= '9' && n < 1000000000; t++, any = 1)
        n = n * 10 + (*t - '0');
    return any ? n : 0;
}

json *feeds_playtime_summary(const json *sessions, double now, int heat_days, int recent)
{
    json *out = json_new(JSON_OBJ), *days = json_new(JSON_OBJ), *games_arr = json_new(JSON_ARR),
         *recent_arr = json_new(JSON_ARR), *longest = NULL;
    sess *ss = NULL;
    game_t *games = NULL;
    size_t n = 0, ng = 0, i, k, counted = 0;
    int64_t today = local_day(now), total = 0, week = 0, month = 0, top = 0, consecutive = 0, day;
    if (!out || !days || !games_arr || !recent_arr)
        goto oom;
    if (sessions && sessions->type == JSON_ARR && sessions->len) {
        ss = calloc(sessions->len, sizeof *ss);
        games = calloc(sessions->len, sizeof *games);
        if (!ss || !games)
            goto oom;
    }
    for (i = 0; sessions && sessions->type == JSON_ARR && i < sessions->len; i++) {
        const json *s = &sessions->items[i];
        int ok = 1;
        double st, en;
        if (s->type != JSON_OBJ)
            continue;
        st = feeds_pt_num_of(s, "start", 0, &ok);
        en = feeds_pt_num_of(s, "end", 0, &ok);
        if (!ok || en - st < FEEDS_MIN_SESSION)
            continue;
        ss[n].s = s;
        ss[n].start = st;
        ss[n].end = en;
        ss[n].secs = (int64_t)(en - st);
        ss[n].day = local_day(st);
        n++;
    }
    if (n)
        qsort(ss, n, sizeof *ss, by_start);
    for (i = 0; i < n; i++) {
        const json *s = ss[i].s;
        int64_t d = ss[i].secs, age = today - ss[i].day;
        char iso[16], *key;
        const char *gid = str_or(s, "gid"), *game = str_or(s, "game");
        int64_t sp;
        total += d;
        week += age < 7 ? d : 0;
        month += age < 30 ? d : 0;
        feeds_iso_day(ss[i].day, iso);
        if (age < heat_days)
            json_set_int(days, iso, json_get_int(days, iso, 0) + d);
        if (!longest || d > json_get_int(longest, "secs", 0)) {
            json_free(longest);
            longest = json_new(JSON_OBJ);
            json_set_int(longest, "secs", d);
            json_set_str(longest, "game", game);
            json_set_str(longest, "day", iso);
        }
        if (gid[0]) {
            key = malloc(strlen(gid) + 1);
            if (key)
                strcpy(key, gid);
        } else {
            key = feeds_norm(game);
            if (key && !key[0]) {
                free(key);
                key = malloc(2);
                if (key)
                    strcpy(key, "?");
            }
        }
        if (!key)
            goto oom;
        for (k = 0; k < ng && strcmp(games[k].key, key); k++) {
        }
        if (k == ng) {
            games[ng].key = key;
            games[ng].order = ng;
            games[ng].last = 0;
            if (!(games[ng].g = json_new(JSON_OBJ)))
                goto oom;
            json_set_str(games[ng].g, "game", "");
            json_set_str(games[ng].g, "gid", "");
            ng++;
        } else {
            free(key);
        }
        if (game[0])
            json_set_str(games[k].g, "game", game);
        if (gid[0])
            json_set_str(games[k].g, "gid", gid);
        games[k].secs += d;
        json_set_int(games[k].g, "sessions", json_get_int(games[k].g, "sessions", 0) + (d >= FEEDS_COUNT_SESSION));
        if (ss[i].end > games[k].last)
            games[k].last = ss[i].end;
        if (d >= FEEDS_COUNT_SESSION)
            counted++;
        sp = speed_of(s);
        top = sp > top ? sp : top;
    }
    if (ng)
        qsort(games, ng, sizeof *games, by_time);
    for (k = 0; k < ng; k++) {
        json *g = games[k].g;
        json *row = json_new(JSON_OBJ);
        games[k].g = NULL;
        if (!row) {
            json_free(g);
            goto oom;
        }
        json_set_str(row, "game", json_get_str(g, "game", ""));
        json_set_str(row, "gid", json_get_str(g, "gid", ""));
        json_set_int(row, "secs", games[k].secs);
        json_set_int(row, "sessions", json_get_int(g, "sessions", 0) ? json_get_int(g, "sessions", 0) : 1);
        json_set(row, "last", pt_num(games[k].last));
        json_free(g);
        json_push(games_arr, row);
    }
    /* days in a row with play, up to today (or yesterday if not played yet today) */
    {
        int played_today = 0;
        for (i = 0; i < n; i++)
            played_today |= ss[i].day == today;
        day = played_today ? today : today - 1;
        for (;;) {
            int found = 0;
            for (i = 0; i < n && !found; i++)
                found = ss[i].day == day;
            if (!found)
                break;
            consecutive++;
            day--;
        }
    }
    for (i = n; i > 0 && n - i < (size_t)(recent > 0 ? recent : 0); i--) {
        json *r = json_copy(ss[i - 1].s);
        if (!r)
            goto oom;
        json_set_int(r, "secs", ss[i - 1].secs);
        json_set_bool(r, "counts", ss[i - 1].secs >= FEEDS_COUNT_SESSION);
        json_push(recent_arr, r);
    }
    json_set_int(out, "total", total);
    json_set_int(out, "week", week);
    json_set_int(out, "month", month);
    json_set_int(out, "count", (int64_t)(counted ? counted : n ? 1 : 0));  /* played, if only briefly: 1 */
    if (longest)
        json_set(out, "longest", longest);
    else
        json_set_null(out, "longest");
    longest = NULL;
    json_set_int(out, "consecutive", consecutive);
    json_set_int(out, "top_speed", top);
    json_set(out, "games", games_arr);
    json_set(out, "days", days);
    json_set(out, "recent", recent_arr);
    for (k = 0; k < ng; k++)
        free(games[k].key);
    free(games);
    free(ss);
    return out;
oom:
    for (k = 0; games && k < ng; k++) {
        free(games[k].key);
        json_free(games[k].g);
    }
    free(games);
    free(ss);
    json_free(longest);
    json_free(out);
    json_free(days);
    json_free(games_arr);
    json_free(recent_arr);
    return NULL;
}
