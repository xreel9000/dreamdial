/* SPDX-License-Identifier: MPL-2.0 */
/* feeds_tool.c - runs src/services/feeds.c's parsers on files and prints JSON, for
 * tests/feeds_crosscheck.py (which runs dreamdial_games.py on the same input).
 *
 *   feeds_tool unescape|sylverant|names|players|about|norm|flag|rank|minutes FILE
 *   feeds_tool cards FILE SECTION
 *   feeds_tool games GAMES.json PAGE USERS.json HISTORY.json NOW
 *   feeds_tool activity HISTORY.json NOW
 *   feeds_tool events ICS START END GAMES.json
 *   feeds_tool iso TEXT
 *   feeds_tool dcl PAGE GAMES.json      (Dreamcast Live rows, then our list merged)
 *   feeds_tool playtime SESSIONS.json NOW_EPOCH
 *   feeds_tool emailhash|urlencode FILE
 *   feeds_tool macid TEXT
 * NOW = local wall clock "YYYY-MM-DDTHH:MM:SS"; START/END = ISO with a zone. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/services/dcnow_site.h"
#include "../src/services/feeds.h"
#include "../src/util/json.h"

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *raw, *t;
    size_t n;
    if (!f) {
        fprintf(stderr, "can't read %s\n", path);
        exit(2);
    }
    raw = malloc(64u << 20);
    n = fread(raw, 1, (64u << 20) - 1, f);
    fclose(f);
    t = feeds_utf8(raw, n);
    free(raw);
    return t;
}

static json *slurp_json(const char *path)
{
    char *t = slurp(path);
    json *j = json_parse(t, strlen(t), NULL, 0);
    free(t);
    return j ? j : json_new(JSON_NULL);
}

static void out(json *j)
{
    char *t = json_dump(j, 0);
    puts(t ? t : "null");
    free(t);
    json_free(j);
}

static int64_t civil(const char *s)
{
    int64_t t;
    if (feeds_parse_iso(s, &t) < 0) {         /* no zone = taken as UTC = the wall clock itself */
        fprintf(stderr, "bad time %s\n", s);
        exit(2);
    }
    return t;
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";
    if (argc < 3) {
        fprintf(stderr, "usage: see feeds_tool.c\n");
        return 2;
    }
    if (!strcmp(cmd, "unescape") || !strcmp(cmd, "norm") || !strcmp(cmd, "flag")) {
        char *t = slurp(argv[2]);
        char *r = !strcmp(cmd, "unescape") ? feeds_unescape(t, strlen(t)) : !strcmp(cmd, "norm") ? feeds_norm(t) : feeds_flag_emoji(t);
        out(json_new_str(r ? r : ""));
        free(r);
        free(t);
    } else if (!strcmp(cmd, "rank")) {
        char *t = slurp(argv[2]);
        out(json_new_int(feeds_level_rank(t)));
        free(t);
    } else if (!strcmp(cmd, "minutes")) {
        char *t = slurp(argv[2]);
        double m;
        int f;
        if (feeds_minutes_ago(t, &m, &f)) {
            json *n = json_new(JSON_NUM);
            n->num = m;
            if (!f) {
                n->is_int = 1;
                n->i = (int64_t)m;
            }
            out(n);
        } else {
            out(json_new(JSON_NULL));
        }
        free(t);
    } else if (!strcmp(cmd, "sylverant") || !strcmp(cmd, "names") || !strcmp(cmd, "players") || !strcmp(cmd, "about")) {
        char *t = slurp(argv[2]);
        out(!strcmp(cmd, "sylverant") ? feeds_sylverant(t) : !strcmp(cmd, "names") ? feeds_dcnow_names(t) :
            !strcmp(cmd, "players") ? feeds_page_players(t) : feeds_clean_about(t));
        free(t);
    } else if (!strcmp(cmd, "dcl") && argc > 3) {
        char *t = slurp(argv[2]);
        const char *paths[1] = {argv[3]};
        json *rows = feeds_dcl_games(t), *data = feeds_load_games(paths, 1), *r = json_new(JSON_OBJ);
        json_set_int(r, "added", feeds_merge_dcl(json_get(data, "games"), rows));
        json_set(r, "rows", rows);
        json_set(r, "games", json_copy(json_get(data, "games")));
        json_free(data);
        out(r);
        free(t);
    } else if (!strcmp(cmd, "news") && argc > 3) {     /* news FEED.xml SRC: one RSS feed's articles */
        char *t = slurp(argv[2]);
        out(feeds_news_parse(t, argv[3]));
        free(t);
    } else if (!strcmp(cmd, "newest") && argc > 3) {   /* newest RELEASES.json VERSION: what the update check makes of it */
        json *list = slurp_json(argv[2]), *r = feeds_newest_release(list);
        if (r)
            json_set_int(r, "cmp", feeds_version_cmp(json_get_str(r, "latest", ""), argv[3]));
        out(r ? r : json_new(JSON_NULL));
        json_free(list);
    } else if (!strcmp(cmd, "vercmp") && argc > 3) {
        printf("%d %d %d\n", feeds_version_ok(argv[2]), feeds_version_ok(argv[3]), feeds_version_cmp(argv[2], argv[3]));
    } else if (!strcmp(cmd, "cards") && argc > 3) {
        char *t = slurp(argv[2]);
        out(feeds_page_cards(t, argv[3]));
        free(t);
    } else if (!strcmp(cmd, "games") && argc > 6) {
        const char *paths[1] = {argv[2]};
        json *data = feeds_load_games(paths, 1), *users = slurp_json(argv[4]), *online, *offline, *hist, *pop, *names, *r;
        char *page = slurp(argv[3]);
        int64_t now = civil(argv[6]);
        online = users->type == JSON_OBJ && json_get(users, "users") ? json_copy(json_get(users, "users")) : json_new(JSON_ARR);
        offline = feeds_page_players(page);
        hist = feeds_record_history(slurp_json(argv[5]), online, offline, now);
        pop = feeds_popularity(online, offline, hist, now);
        names = feeds_dcnow_names(page);
        r = json_new(JSON_OBJ);
        json_set(r, "history", json_copy(hist));
        json_set(r, "pop", json_copy(pop));
        json_set(r, "rows", feeds_games_with_popularity(json_get(data, "games"), pop, names));
        json_set(r, "updated", json_copy(json_get(data, "updated")));
        out(r);
        json_free(data);
        json_free(users);
        json_free(online);
        json_free(offline);
        json_free(hist);
        json_free(pop);
        json_free(names);
        free(page);
    } else if (!strcmp(cmd, "activity") && argc > 3) {
        json *h = slurp_json(argv[2]);
        out(feeds_player_activity(h, civil(argv[3]), 30));
        json_free(h);
    } else if (!strcmp(cmd, "events") && argc > 5) {
        char *ics = slurp(argv[2]), err[200] = "";
        const char *paths[1] = {argv[5]};
        int64_t a, b;
        json *evs, *data = feeds_load_games(paths, 1);
        size_t i;
        if (feeds_parse_iso(argv[3], &a) < 0 || feeds_parse_iso(argv[4], &b) < 0)
            return 2;
        evs = feeds_parse_events(ics, a, b, err, sizeof err);
        if (!evs) {
            json *e = json_new(JSON_OBJ);
            json_set_str(e, "error", err);
            out(e);
        } else {
            for (i = 0; i < evs->len; i++)
                json_set(&evs->items[i], "game", feeds_event_game(json_get_str(&evs->items[i], "title", ""),
                                                                  json_get(data, "games"),
                                                                  json_get_str(&evs->items[i], "about", "")));
            out(evs);
        }
        json_free(data);
        free(ics);
    } else if (!strcmp(cmd, "playtime") && argc > 3) {
        json *ss = slurp_json(argv[2]);
        out(feeds_playtime_summary(ss, strtod(argv[3], NULL), 370, 600));
        json_free(ss);
    } else if (!strcmp(cmd, "emailhash") || !strcmp(cmd, "urlencode")) {
        char *t = slurp(argv[2]), h[33], *u;
        if (!strcmp(cmd, "emailhash")) {
            site_email_hash(t, h);
            out(json_new_str(h));
        } else {
            u = site_urlencode(t);
            out(json_new_str(u ? u : ""));
            free(u);
        }
        free(t);
    } else if (!strcmp(cmd, "macid")) {
        char id[65];
        out(site_id_from_mac(argv[2], id) == 0 ? json_new_str(id) : json_new(JSON_NULL));
    } else if (!strcmp(cmd, "iso")) {
        int64_t t;
        out(feeds_parse_iso(argv[2], &t) == 0 ? json_new_int(t) : json_new(JSON_NULL));
    } else {
        fprintf(stderr, "unknown command\n");
        return 2;
    }
    return 0;
}
