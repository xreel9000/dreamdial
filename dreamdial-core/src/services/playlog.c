/* SPDX-License-Identifier: MPL-2.0 */
/* playlog.c - see playlog.h. Follows dreamdial_gui.py's PlayLog and
 * dreamdial_games.playtime_summary; sessions that Python couldn't read
 * either (not an object, times that aren't numbers) are skipped. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include "playlog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "feeds.h"
#include "../platform/plat.h"
#include "../util/file.h"

struct playlog {
    char *path;
    json *sessions;     /* JSON_ARR of objects */
    long cur;           /* index of the open session, -1 = none */
    int failed;         /* the last save */
    int locked;         /* the file is damaged and couldn't be moved away: never write over it */
    char *kept;         /* where the damaged file went */
};

/* ---- the file ---- */

static void save(playlog *p)
{
    json *root = json_new(JSON_OBJ);
    char *t;
    p->failed = 1;
    if (!root || p->locked) {
        json_free(root);
        return;
    }
    json_set(root, "sessions", json_copy(p->sessions));
    t = json_dump(root, 2);
    json_free(root);
    if (t)
        p->failed = file_write(p->path, t, strlen(t), 0) != 0;
    free(t);
}

playlog *playlog_open(const char *path)
{
    playlog *p = calloc(1, sizeof *p);
    size_t n;
    char *t;
    json *root, *s;
    int s_ok;
    if (!p || !(p->path = malloc(strlen(path) + 1))) {
        free(p);
        return NULL;
    }
    strcpy(p->path, path);
    p->cur = -1;
    t = file_read(path, 64u << 20, &n);
    root = t ? json_parse(t, n, NULL, 0) : NULL;
    free(t);
    s = root && root->type == JSON_OBJ ? json_get(root, "sessions") : NULL;
    s_ok = s && s->type == JSON_ARR;
    p->sessions = s_ok ? json_copy(s) : json_new(JSON_ARR);
    json_free(root);
    if (!s_ok && plat_file_mtime(path) >= 0) {
        char kept[1100];
        if (file_set_aside(path, kept, sizeof kept) != 0)
            p->locked = 1;
        else if ((p->kept = malloc(strlen(kept) + 1)) != NULL)
            strcpy(p->kept, kept);
    }
    if (!p->sessions) {
        playlog_free(p);
        return NULL;
    }
    return p;
}

void playlog_free(playlog *p)
{
    if (!p)
        return;
    json_free(p->sessions);
    free(p->path);
    free(p->kept);
    free(p);
}

const char *playlog_kept(const playlog *p) { return p->kept; }
int playlog_failed(const playlog *p) { return p->failed; }

static json *cur(playlog *p)
{
    return p->cur >= 0 && (size_t)p->cur < p->sessions->len ? &p->sessions->items[p->cur] : NULL;
}

static json *new_session(int64_t start, int64_t end, const char *game, const char *gid, const char *speed)
{
    json *s = json_new(JSON_OBJ);
    if (!s)
        return NULL;
    json_set_int(s, "start", start);
    json_set_int(s, "end", end);
    json_set_str(s, "game", game);
    json_set_str(s, "gid", gid);
    json_set_str(s, "speed", speed);
    json_set_str(s, "how", "");
    return s;
}

static void push_open(playlog *p, json *s)
{
    if (s && json_push(p->sessions, s) == 0)
        p->cur = (long)p->sessions->len - 1;
    else
        p->cur = -1;
}

void playlog_start(playlog *p, const char *speed, int64_t now)
{
    if (cur(p))         /* already counting this call */
        return;
    push_open(p, new_session(now, now, "", "", speed ? speed : ""));
}

void playlog_game(playlog *p, const char *name, const char *gid, int64_t now)
{
    json *c = cur(p);
    const char *old;
    if (!c || !name || !name[0])
        return;
    old = json_get_str(c, "game", "");
    if (old[0] && strcmp(old, name)) {
        json *n = json_copy(c);
        json_set_int(c, "end", now);
        if (n) {
            json_set_int(n, "start", now);
            json_set_str(n, "game", "");
            json_set_str(n, "gid", "");
            json_set_str(n, "how", "");
        }
        push_open(p, n);
        if (!(c = cur(p)))
            return;
    }
    json_set_str(c, "game", name);
    if (gid && gid[0])
        json_set_str(c, "gid", gid);
    save(p);
}

void playlog_tick(playlog *p, const char *speed, int64_t now)
{
    json *c = cur(p);
    if (!c)
        return;
    json_set_int(c, "end", now);
    if (speed && speed[0] && !json_get_str(c, "speed", "")[0])
        json_set_str(c, "speed", speed);
    save(p);
}

static double num_of(const json *o, const char *key, double fallback, int *ok)
{
    const json *v = json_get(o, key);
    if (!v)
        return fallback;
    if (v->type == JSON_NUM)
        return v->is_int ? (double)v->i : v->num;
    if (v->type == JSON_BOOL)
        return v->b;
    *ok = 0;
    return 0;
}

void playlog_stop(playlog *p, const char *how, int64_t now)
{
    json *c = cur(p);
    int ok = 1;
    if (!c)
        return;
    json_set_int(c, "end", now);
    json_set_str(c, "how", how);
    if ((double)now - num_of(c, "start", 0, &ok) < 30) {     /* never really played: drop it */
        json *rest = json_new(JSON_ARR);       /* json.h has no "remove at": copy the others */
        size_t k;
        if (rest) {
            for (k = 0; k < p->sessions->len; k++)
                if (k != (size_t)p->cur)
                    json_push(rest, json_copy(&p->sessions->items[k]));
            json_free(p->sessions);
            p->sessions = rest;
        }
    }
    p->cur = -1;
    save(p);
}

json *playlog_summary(playlog *p, int64_t now)
{
    json *c = cur(p);
    if (c)
        json_set_int(c, "end", now);
    return feeds_playtime_summary(p->sessions, (double)now, 370, 600);
}
