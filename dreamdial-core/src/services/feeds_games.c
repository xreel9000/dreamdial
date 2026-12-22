/* SPDX-License-Identifier: MPL-2.0 */
/* feeds_games.c - the games list: games.json, popularity from Dreamcast Now
 * and our own history, Dreamcast Live's games, the players' activity. See feeds.h. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "feeds.h"
#include "feeds_util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================ games + popularity */

static int py_isupper(const char *s)
{
    int cased = 0;
    for (; *s; s++) {
        if (islower((unsigned char)*s) && !((unsigned char)*s & 0x80))
            return 0;
        if (isupper((unsigned char)*s) && !((unsigned char)*s & 0x80))
            cased = 1;
    }
    return cased;
}

json *feeds_load_games(const char *const *paths, size_t n)
{
    size_t i, k;
    for (i = 0; i < n; i++) {
        FILE *f;
        char *text;
        size_t len;
        json *data, *games, *r;
        int bad = 0;
        if (!paths[i] || !(f = fopen(paths[i], "rb")))
            continue;
        text = malloc(8u << 20);
        len = text ? fread(text, 1, (8u << 20) - 1, f) : 0;
        fclose(f);
        if (!text)
            continue;
        data = json_parse(text, len, NULL, 0);
        free(text);
        if (!data || data->type != JSON_OBJ) {
            json_free(data);
            continue;
        }
        games = json_get(data, "games");
        if (games && games->type != JSON_ARR)
            bad = 1;
        for (k = 0; games && !bad && k < games->len; k++) {
            json *g = &games->items[k];
            const json *id = g->type == JSON_OBJ ? json_get(g, "id") : NULL;
            if (!id || id->type != JSON_STR) {
                bad = 1;
                break;
            }
            if (!json_get(g, "dcnow")) {
                json *l = json_new(JSON_ARR);
                if (py_isupper(id->str))
                    json_push(l, json_new_str(id->str));
                json_set(g, "dcnow", l);
            }
            if (!json_get(g, "aka"))
                json_set(g, "aka", json_new(JSON_ARR));
            if (!json_get(g, "status"))
                json_set_str(g, "status", "online");
        }
        if (bad) {
            json_free(data);
            continue;
        }
        r = json_new(JSON_OBJ);
        json_set(r, "updated", json_get(data, "updated") ? json_copy(json_get(data, "updated")) : json_new_str(""));
        json_set(r, "games", games ? json_copy(games) : json_new(JSON_ARR));
        json_free(data);
        return r;
    }
    {
        json *r = json_new(JSON_OBJ);
        json_set_str(r, "updated", "");
        json_set(r, "games", json_new(JSON_ARR));
        return r;
    }
}

/* a set of strings kept as a JSON array (insertion order) */
static void set_add(json *arr, const char *s)
{
    if (!feeds_has_str(arr, NULL, s))
        json_push(arr, json_new_str(s));
}

static json *obj_at(json *o, const char *key)
{
    json *v = json_get(o, key);
    if (!v) {
        json_set(o, key, json_new(JSON_OBJ));
        v = json_get(o, key);
    }
    return v;
}

static json *arr_at(json *o, const char *key)
{
    json *v = json_get(o, key);
    if (!v) {
        json_set(o, key, json_new(JSON_ARR));
        v = json_get(o, key);
    }
    return v;
}

static const json *days_of(const json *history)
{
    const json *d = history && history->type == JSON_OBJ ? json_get(history, "days") : NULL;
    return d && d->type == JSON_OBJ ? d : NULL;
}

/* history_players: {game id: [players]} seen in the last n_days */
static json *history_players(const json *history, int64_t today, int n_days)
{
    json *out = json_new(JSON_OBJ);
    const json *days = days_of(history);
    char cut[16];
    size_t i, g, p;
    feeds_iso_day(today - (n_days - 1), cut);
    for (i = 0; days && i < days->len; i++) {
        const json *games = &days->items[i];
        if (strcmp(days->keys[i], cut) < 0 || games->type != JSON_OBJ)
            continue;
        for (g = 0; g < games->len; g++) {
            const json *pl = &games->items[g];
            json *set;
            if (pl->type != JSON_ARR)
                continue;
            set = arr_at(out, games->keys[g]);
            for (p = 0; set && p < pl->len; p++)
                if (pl->items[p].type == JSON_STR)
                    set_add(set, pl->items[p].str);
        }
    }
    return out;
}

static double seen_minutes(const json *pl, int *ok)
{
    const json *m = json_get(pl, "seen_min");
    *ok = m && m->type == JSON_NUM;
    return *ok ? (m->is_int ? (double)m->i : m->num) : 0;
}

json *feeds_record_history(json *history, const json *online, const json *offline, int64_t now_civil)
{
    json *days, *out = json_new(JSON_OBJ), *kept = json_new(JSON_OBJ);
    char day[16], cut[16];
    int64_t today = feeds_floor_div(now_civil, 86400);
    size_t i;
    if (history && history->type == JSON_OBJ && json_get(history, "days") && json_get(history, "days")->type == JSON_OBJ)
        days = json_copy(json_get(history, "days"));
    else
        days = json_new(JSON_OBJ);
    json_free(history);
#define PUT(dayiso, gid, who)                                          \
    do {                                                               \
        json *games_ = obj_at(days, dayiso), *l_ = arr_at(games_, gid); \
        if (l_)                                                        \
            set_add(l_, who);                                          \
    } while (0)
    for (i = 0; online && online->type == JSON_ARR && i < online->len; i++) {
        const char *g = feeds_truthy_str(&online->items[i], "current_game"), *u = feeds_truthy_str(&online->items[i], "username");
        if (g && u) {
            feeds_iso_day(today, day);
            PUT(day, g, u);
        }
    }
    for (i = 0; offline && i < offline->len; i++) {
        const json *pl = &offline->items[i], *games = json_get(pl, "games");
        const char *name = feeds_truthy_str(pl, "name");
        int ok;
        double m = seen_minutes(pl, &ok);
        if (ok && games && games->type == JSON_ARR && games->len && games->items[0].type == JSON_STR && name) {
            double secs = (double)now_civil - m * 60.0;
            feeds_iso_day(feeds_floor_div((int64_t)(secs >= 0 ? secs : secs - 1), 86400), day);
            PUT(day, games->items[0].str, name);
        }
    }
#undef PUT
    feeds_iso_day(today - 35, cut);
    for (i = 0; i < days->len; i++)
        if (strcmp(days->keys[i], cut) >= 0)
            json_set(kept, days->keys[i], json_copy(&days->items[i]));
    json_free(days);
    if (kept->len) {
        const char *min = kept->keys[0];
        for (i = 1; i < kept->len; i++)
            if (strcmp(kept->keys[i], min) < 0)
                min = kept->keys[i];
        json_set_str(out, "since", min);
    } else {
        feeds_iso_day(today, day);
        json_set_str(out, "since", day);
    }
    json_set(out, "days", kept);
    return out;
}

/* one game's sets while counting */
static json *pop_sets(json *sets, const char *gid)
{
    json *s = json_get(sets, gid);
    if (!s) {
        s = json_new(JSON_OBJ);
        json_set(s, "now", json_new(JSON_ARR));
        json_set(s, "day", json_new(JSON_ARR));
        json_set(s, "week", json_new(JSON_ARR));
        json_set(sets, gid, s);
        s = json_get(sets, gid);
    }
    return s;
}

static void pop_add(json *sets, json *names, const char *gid, const char *kind, const char *who, const char *name)
{
    json *s = pop_sets(sets, gid);
    if (s)
        set_add(json_get(s, kind), who);
    if (name && name[0] && !feeds_truthy_str(names, gid))
        json_set_str(names, gid, name);
}

json *feeds_popularity(const json *online, const json *offline, const json *history, int64_t now_civil)
{
    json *sets = json_new(JSON_OBJ), *names = json_new(JSON_OBJ), *month = NULL, *pop = json_new(JSON_OBJ);
    size_t i, k;
    char who[64];
    for (i = 0; online && online->type == JSON_ARR && i < online->len; i++) {
        const json *u = &online->items[i], *rg = u->type == JSON_OBJ ? json_get(u, "recent_games") : NULL;
        const char *user = feeds_truthy_str(u, "username"), *gid = feeds_truthy_str(u, "current_game");
        json *order = json_new(JSON_ARR);
        if (!user)
            snprintf(who, sizeof who, "#%lu", (unsigned long)i);
        if (gid) {
            const char *disp = json_get_str(u, "current_game_display", "");
            pop_add(sets, names, gid, "now", user ? user : who, disp);
            set_add(order, gid);
        }
        for (k = 0; rg && rg->type == JSON_ARR && k < rg->len; k++) {
            const char *id = feeds_truthy_str(&rg->items[k], "id");
            if (id)
                set_add(order, id);
        }
        for (k = 0; k < order->len; k++) {
            const char *r = order->items[k].str, *desc = "";
            size_t j;
            /* desc = {g["id"]: g.get("description", "")}: the last one with that id */
            for (j = 0; rg && rg->type == JSON_ARR && j < rg->len; j++) {
                const json *g = &rg->items[j], *id = g->type == JSON_OBJ ? json_get(g, "id") : NULL;
                if (id && id->type == JSON_STR && !strcmp(id->str, r))
                    desc = json_get_str(g, "description", "");
            }
            pop_add(sets, names, r, "day", user ? user : who, desc);
            pop_add(sets, names, r, "week", user ? user : who, NULL);
        }
        json_free(order);
    }
    for (i = 0; offline && i < offline->len; i++) {
        const json *pl = &offline->items[i], *games = json_get(pl, "games");
        const char *name = feeds_truthy_str(pl, "name");
        int ok;
        double m = seen_minutes(pl, &ok);
        if (!ok || m > 7 * 1440)
            continue;
        if (!name)
            snprintf(who, sizeof who, "~%lu", (unsigned long)i);
        for (k = 0; games && games->type == JSON_ARR && k < games->len; k++) {
            if (games->items[k].type != JSON_STR)
                continue;
            pop_add(sets, names, games->items[k].str, "week", name ? name : who, NULL);
            if (m <= 1440)
                pop_add(sets, names, games->items[k].str, "day", name ? name : who, NULL);
        }
    }
    if (history && history->type == JSON_OBJ && history->len)
        month = history_players(history, feeds_floor_div(now_civil, 86400), 30);
    else
        month = json_new(JSON_OBJ);
    /* every game in sets, then the ones only the history has */
    for (i = 0; i < sets->len + month->len; i++) {
        const char *gid = i < sets->len ? sets->keys[i] : month->keys[i - sets->len];
        const json *s = json_get(sets, gid), *mo = json_get(month, gid);
        json *p, *all;
        if (i >= sets->len && s)
            continue;
        p = json_new(JSON_OBJ);
        all = s ? json_copy(json_get(s, "week")) : json_new(JSON_ARR);
        for (k = 0; mo && k < mo->len; k++)
            set_add(all, mo->items[k].str);
        json_set_int(p, "now", s ? (int64_t)json_get(s, "now")->len : 0);
        json_set_int(p, "day", s ? (int64_t)json_get(s, "day")->len : 0);
        json_set_int(p, "week", s ? (int64_t)json_get(s, "week")->len : 0);
        json_set_int(p, "month", (int64_t)all->len);
        json_set_str(p, "name", json_get_str(names, gid, ""));
        json_free(all);
        json_set(pop, gid, p);
    }
    json_free(sets);
    json_free(names);
    json_free(month);
    return pop;
}

static const char *const COUNTS[] = {"now", "day", "week", "month"};

static void add_counts(json *row, const json *p)
{
    size_t k;
    for (k = 0; k < 4; k++) {
        json *v = json_get(row, COUNTS[k]);
        int64_t add = json_get_int(p, COUNTS[k], 0);
        if (v && v->type == JSON_NUM)
            v->i += add, v->num = (double)v->i;
    }
}

/* ===================================================== Dreamcast Live's games list */

static char *cell_text(const char *a, const char *b)
{
    char *raw = feeds_dupn(a, (size_t)(b - a)), *t, *u;
    size_t n;
    if (!raw)
        return NULL;
    t = feeds_strip_tags(raw, "");
    free(raw);
    if (!t)
        return NULL;
    u = feeds_unescape(t, strlen(t));
    free(t);
    if (!u)
        return NULL;
    n = strlen(u);
    while (n && isspace((unsigned char)u[n - 1]))
        u[--n] = 0;
    for (t = u; *t && isspace((unsigned char)*t); t++)
        ;
    memmove(u, t, strlen(t) + 1);
    return u;
}

/* the cover in a row's first cell: "YYYY/MM/name.jpg" of
 * https://dreamcastlive.net/wp-content/uploads/YYYY/MM/name.jpg, else NULL */
static char *dcl_cover(const char *a, const char *b)
{
    static const char at[] = "src=\"" FEEDS_DCL_UPLOADS;
    char *cell = feeds_dupn(a, (size_t)(b - a)), *s, *e;
    if (!cell)
        return NULL;
    if ((s = strstr(cell, at)) != NULL && (e = strchr(s += sizeof at - 1, '"')) != NULL) {
        *e = 0;
        if (feeds_dcl_cover_ok(s)) {
            memmove(cell, s, strlen(s) + 1);
            return cell;
        }
    }
    free(cell);
    return NULL;
}

json *feeds_dcl_games(const char *html)
{
    json *out = json_new(JSON_ARR);
    const char *p = html;
    while (out && p && (p = strstr(p, "<tr>")) != NULL) {
        const char *end = strstr(p, "</tr>"), *q;
        const char *cell[9][2];
        int nc = 0, name_at, net_at, feat_at, host_at;
        char *row, *name;
        const char *status;
        size_t k;
        int dup = 0;
        if (!end)
            break;
        if (!(row = feeds_dupn(p, (size_t)(end - p))))
            break;
        p = end + 5;
        for (q = row; nc < 9;) {
            const char *td = strstr(q, "<td"), *gt, *close;
            if (!td || !(gt = strchr(td, '>')) || !(close = strstr(gt, "</td>")))
                break;
            cell[nc][0] = gt + 1;
            cell[nc][1] = close;
            nc++;
            q = close + 5;
        }
        /* Multiplayer / BBA tables: cover, name, players, connection, features,
         * region, status, host; Online Features: the same without players */
        status = strstr(row, "offline-icon") ? "offline" : strstr(row, "online-icon") ? "online"
                 : strstr(row, "wip-icon") ? "wip" : NULL;
        if ((nc != 8 && nc != 7) || !status) {
            free(row);
            continue;
        }
        name_at = 1;
        net_at = nc == 8 ? 3 : 2;
        feat_at = net_at + 1;
        host_at = nc - 1;
        name = cell_text(cell[name_at][0], cell[name_at][1]);
        for (k = 0; name && k < out->len; k++)
            if (!strcmp(json_get_str(&out->items[k], "name", ""), name))
                dup = 1;            /* the BBA table repeats games */
        if (name && name[0] && !dup) {
            json *g = json_new(JSON_OBJ);
            char *t;
            json_set_str(g, "name", name);
            json_set_str(g, "status", status);
            if ((t = dcl_cover(cell[0][0], cell[0][1])) != NULL) {
                json_set_str(g, "dcl_cover", t);
                free(t);
            }
            if (nc == 8 && (t = cell_text(cell[2][0], cell[2][1])) != NULL) {
                if (atoi(t) > 0)
                    json_set_int(g, "players", atoi(t));
                free(t);
            }
            if ((t = cell_text(cell[net_at][0], cell[net_at][1])) != NULL) {
                json_set_str(g, "net", t);
                free(t);
            }
            if ((t = cell_text(cell[feat_at][0], cell[feat_at][1])) != NULL) {
                json_set_str(g, "features", t);
                free(t);
            }
            if ((t = cell_text(cell[host_at][0], cell[host_at][1])) != NULL) {
                json_set_str(g, "host", t);
                free(t);
            }
            json_push(out, g);
        }
        free(name);
        free(row);
    }
    return out;
}

/* lower-case letters and digits only ("4×4 Evolution" = "4x4evolution") */
static void game_key(const char *s, char *out, size_t cap)
{
    size_t n = 0;
    for (; *s && n + 1 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == 0xC3 && (unsigned char)s[1] == 0x97) {      /* × */
            out[n++] = 'x';
            s++;
        } else if (isalnum(c) && c < 0x80) {
            out[n++] = (char)tolower(c);
        }
    }
    out[n] = 0;
}

static int game_has_key(const json *g, const char *key)
{
    char k[256];
    const json *aka = json_get(g, "aka");
    size_t i;
    game_key(json_get_str(g, "name", ""), k, sizeof k);
    if (!strcmp(k, key))
        return 1;
    for (i = 0; aka && aka->type == JSON_ARR && i < aka->len; i++)
        if (aka->items[i].type == JSON_STR) {
            game_key(aka->items[i].str, k, sizeof k);
            if (!strcmp(k, key))
                return 1;
        }
    return 0;
}

int feeds_merge_dcl(json *games, const json *dcl)
{
    size_t i, k, known;
    int added = 0;
    if (!games || games->type != JSON_ARR || !dcl || dcl->type != JSON_ARR)
        return 0;
    known = games->len;
    for (i = 0; i < dcl->len; i++) {
        const json *d = &dcl->items[i];
        const char *name = json_get_str(d, "name", "");
        char key[256];
        json *g = NULL;
        game_key(name, key, sizeof key);
        if (!key[0])
            continue;
        for (k = 0; k < known && !g; k++)
            if (game_has_key(&games->items[k], key))
                g = &games->items[k];
        if (g) {
            static const char *const KEEP[] = {"status", "host", "net", "features", "dcl_cover"};
            size_t j;
            for (j = 0; j < sizeof KEEP / sizeof KEEP[0]; j++) {
                const char *v = json_get_str(d, KEEP[j], "");
                if (v[0])
                    json_set_str(g, KEEP[j], v);
            }
            if (json_get_int(d, "players", 0) > 0)
                json_set_int(g, "players", json_get_int(d, "players", 0));
        } else {
            json *row = json_copy(d);
            char id[300];
            snprintf(id, sizeof id, "dcl-%s", key);
            json_set_str(row, "id", id);
            json_set(row, "dcnow", json_new(JSON_ARR));
            json_set(row, "aka", json_new(JSON_ARR));
            json_set_str(row, "note", "From Dreamcast Live's games list.");
            if (json_push(games, row) == 0)
                added++;
        }
    }
    return added;
}

json *feeds_games_with_popularity(const json *games, const json *pop, const json *names)
{
    json *out = json_new(JSON_ARR), *seen = json_new(JSON_ARR);
    char **bykey = NULL;
    size_t *byrow = NULL, nby = 0, i, k;
    char cover[256];
    for (i = 0; games && i < games->len; i++) {
        json *row = json_copy(&games->items[i]);
        const json *dc;
        for (k = 0; k < 4; k++)               /* first: adding keys can move the others */
            json_set_int(row, COUNTS[k], 0);
        dc = json_get(row, "dcnow");
        for (k = 0; dc && dc->type == JSON_ARR && k < dc->len; k++) {
            const json *p = dc->items[k].type == JSON_STR ? json_get(pop, dc->items[k].str) : NULL;
            if (p) {
                set_add(seen, dc->items[k].str);
                add_counts(row, p);
            }
        }
        dc = json_get(row, "dcnow");
        if (dc && dc->type == JSON_ARR && dc->len && dc->items[0].type == JSON_STR)
            snprintf(cover, sizeof cover, FEEDS_COVER_URL, dc->items[0].str);
        else if (feeds_dcl_cover_ok(json_get_str(row, "dcl_cover", "")))   /* not on DCNow: Dreamcast Live's */
            snprintf(cover, sizeof cover, "%s%s", FEEDS_DCL_UPLOADS, json_get_str(row, "dcl_cover", ""));
        else
            cover[0] = 0;
        json_set_str(row, "cover", cover);
        json_push(out, row);
    }
    /* by_name = {norm(n): row for row in out for n in [row["name"]] + row.get("aka", [])} */
    for (i = 0; i < out->len; i++) {
        const json *row = &out->items[i], *aka = json_get(row, "aka");
        size_t na = aka && aka->type == JSON_ARR ? aka->len : 0;
        for (k = 0; k <= na; k++) {
            const char *n = k == 0 ? json_get_str(row, "name", "") : (aka->items[k - 1].type == JSON_STR ? aka->items[k - 1].str : NULL);
            char **nk;
            size_t *nr;
            if (!n)
                continue;
            nk = realloc(bykey, (nby + 1) * sizeof *bykey);
            if (nk)
                bykey = nk;
            nr = realloc(byrow, (nby + 1) * sizeof *byrow);
            if (nr)
                byrow = nr;
            if (!nk || !nr)
                break;
            bykey[nby] = feeds_norm(n);
            byrow[nby++] = i;
        }
    }
    {
        size_t known = out->len;
        for (i = 0; pop && i < pop->len; i++) {
            const char *gid = pop->keys[i];
            const json *p = &pop->items[i];
            const char *label = feeds_truthy_str(p, "name");
            char *key;
            size_t j, hit = (size_t)-1;
            if (feeds_has_str(seen, NULL, gid))
                continue;
            if (!label)
                label = names ? feeds_truthy_str(names, gid) : NULL;
            if (!label)
                label = gid;
            key = feeds_norm(label);
            for (j = nby; key && j-- > 0;)
                if (bykey[j] && !strcmp(bykey[j], key)) {
                    hit = byrow[j];
                    break;
                }
            free(key);
            if (hit != (size_t)-1 && hit < known) {
                json *row = &out->items[hit];
                add_counts(row, p);
                if (!json_get_str(row, "cover", "")[0]) {
                    snprintf(cover, sizeof cover, FEEDS_COVER_URL, gid);
                    json_set_str(row, "cover", cover);
                }
                continue;
            }
            if (!strcmp(gid, "OPENMENU") || !strcmp(gid, "DCPLAYA"))
                continue;
            {
                json *row = json_new(JSON_OBJ), *dc = json_new(JSON_ARR);
                json_push(dc, json_new_str(gid));
                json_set_str(row, "id", gid);
                json_set_str(row, "name", label);
                json_set_str(row, "status", "online");
                json_set(row, "dcnow", dc);
                json_set(row, "aka", json_new(JSON_ARR));
                json_set_str(row, "net", "");
                json_set_str(row, "features", "");
                json_set_str(row, "host", "");
                json_set_str(row, "note", "Seen on Dreamcast Now; not in our list yet.");
                for (k = 0; k < 4; k++)
                    json_set_int(row, COUNTS[k], json_get_int(p, COUNTS[k], 0));
                snprintf(cover, sizeof cover, FEEDS_COVER_URL, gid);
                json_set_str(row, "cover", cover);
                json_push(out, row);
            }
        }
    }
    for (i = 0; i < nby; i++)
        free(bykey[i]);
    free(bykey);
    free(byrow);
    json_free(seen);
    return out;
}

static int key_cmp(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

json *feeds_player_activity(const json *history, int64_t now_civil, int n_days)
{
    json *out = json_new(JSON_OBJ);
    const json *days = days_of(history);
    const char **order;
    char cut[16];
    size_t i, g, p;
    if (!days || !days->len)
        return out;
    feeds_iso_day(feeds_floor_div(now_civil, 86400) - (n_days - 1), cut);
    order = malloc(days->len * sizeof *order);
    if (!order)
        return out;
    for (i = 0; i < days->len; i++)
        order[i] = days->keys[i];
    qsort(order, days->len, sizeof *order, key_cmp);
    for (i = 0; i < days->len; i++) {
        const char *day = order[i];
        const json *games = json_get(days, day);
        if (strcmp(day, cut) < 0 || !games || games->type != JSON_OBJ)
            continue;
        for (g = 0; g < games->len; g++) {
            const json *pl = &games->items[g];
            for (p = 0; pl->type == JSON_ARR && p < pl->len; p++) {
                char *low;
                json *a, *dl, *gm, *cnt;
                if (pl->items[p].type != JSON_STR || !(low = feeds_ascii_lower(pl->items[p].str)))
                    continue;
                a = obj_at(out, low);
                free(low);
                if (!a)
                    continue;
                arr_at(a, "days");          /* make both first: adding one can move the other */
                obj_at(a, "games");
                dl = json_get(a, "days");
                gm = json_get(a, "games");
                if (dl && (!dl->len || strcmp(dl->items[dl->len - 1].str, day)))
                    json_push(dl, json_new_str(day));
                if (gm && (cnt = json_get(gm, games->keys[g])) != NULL)
                    cnt->i++, cnt->num = (double)cnt->i;
                else if (gm)
                    json_set_int(gm, games->keys[g], 1);
            }
        }
    }
    free(order);
    return out;
}
