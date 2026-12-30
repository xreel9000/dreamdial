/* SPDX-License-Identifier: MPL-2.0 */
/* feeds.c - see feeds.h. The fetching (the GUI's side) is here; the parsers
 * are in feeds_sites.c, feeds_games.c, feeds_events.c and feeds_play.c, with
 * the shared helpers in feeds_util.c. Every parser mirrors a regular
 * expression or a function of dreamdial_games.py / dreamdial_gui.py; the
 * comment above each one quotes it. tests/feeds_crosscheck.py compares the
 * two on the live pages and on made-up ones. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "feeds.h"
#include "feeds_util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../net/https.h"
#include "../platform/plat.h"

/* ============================================ fetching (the GUI's side) */

static const char SYLVERANT_STATUS[] = "https://account.sylverant.net/status";
static const char DCNOW_JSON[] = "https://dreamcast.online/now/api/users.json";
static const char EVENTS_ICS[] = "https://calendar.google.com/calendar/ical/"
                                 "otql30vgu6m49o9a37133broio%40group.calendar.google.com/public/basic.ics";
#ifdef _WIN32
static const char UA[] = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) dreamdial";
#else
static const char UA[] = "Mozilla/5.0 (X11; Linux x86_64) dreamdial";
#endif
#define RETRY_AFTER_FAIL 60     /* s: a site that's down doesn't make every refresh wait for its timeout */

/* One lock: one fetch at a time (the HTTPS client is single-threaded) and the cache. */
static plat_mutex *g_lock;
static plat_mutex *g_hist_lock;
static int64_t g_hist_saved;

typedef struct {
    const char *key;
    char *text;
    int64_t at, failed_at;
    char err[200];
} cache_t;

static cache_t g_cache[] = {{"dcnow_page", NULL, 0, 0, ""}, {"dcnow_json", NULL, 0, 0, ""}, {"events_ics", NULL, 0, 0, ""}};

static plat_mutex *g_news_lock;    /* the News tab's list (feeds_api_news) */

int feeds_init(void)
{
    if (!g_lock)
        g_lock = plat_mutex_new();
    if (!g_hist_lock)
        g_hist_lock = plat_mutex_new();
    if (!g_news_lock)
        g_news_lock = plat_mutex_new();
    return g_lock && g_hist_lock && g_news_lock ? 0 : -1;
}

static int64_t now_s(void)
{
    return (int64_t)time(NULL);
}

/* tests point the feeds at a local server: DREAMDIAL_TEST_FEEDS=http://127.0.0.1:port */
static void feed_url(const char *url, const char *test_name, char *out, size_t cap)
{
    const char *base = getenv("DREAMDIAL_TEST_FEEDS");
    if (base && base[0])
        snprintf(out, cap, "%s/%s", base, test_name);
    else
        snprintf(out, cap, "%s", url);
}

/* the root certificates: loaded on the first fetch, not at start-up; call with g_lock held */
static int roots_ready(const char *url, char *err, size_t errcap)
{
    static int ready;
    if (!ready) {
        char why[160];
        if (https_init(NULL, why, sizeof why) <= 0 && strncmp(url, "http://", 7)) {
            snprintf(err, errcap, "no HTTPS: %s", why);
            return 0;
        }
        ready = 1;
    }
    return 1;
}

/* GET as text (decoded like Python's decode("utf-8", "replace")); call with g_lock held */
static char *fetch_locked(const char *url, unsigned timeout_ms, char *err, size_t errcap)
{
    https_opts o;
    char *body = NULL, *text;
    size_t len = 0;
    int st;
    if (!roots_ready(url, err, errcap))
        return NULL;
    memset(&o, 0, sizeof o);
    o.url = url;
    o.user_agent = UA;
    o.max_body = 16u << 20;
    o.timeout_ms = timeout_ms;
    o.max_redirects = 5;
    st = https_fetch(&o, &body, &len, err, errcap);
    if (st < 0)
        return NULL;
    if (st >= 400) {
        snprintf(err, errcap, "HTTP Error %d", st);
        free(body);
        return NULL;
    }
    text = feeds_utf8(body ? body : "", body ? len : 0);
    free(body);
    if (!text)
        snprintf(err, errcap, "out of memory");
    return text;
}

int feeds_request(const https_opts *opts, const char *test_name, char **text, char *err, size_t errcap)
{
    https_opts o = *opts;
    char u[1400], *body = NULL;
    size_t len = 0;
    int st;
    *text = NULL;
    feed_url(o.url, test_name, u, sizeof u);
    o.url = u;
    if (!o.user_agent)
        o.user_agent = UA;
    plat_mutex_lock(g_lock);
    st = roots_ready(u, err, errcap) ? https_fetch(&o, &body, &len, err, errcap) : -1;
    plat_mutex_unlock(g_lock);
    if (st < 0)
        return -1;
    *text = feeds_utf8(body ? body : "", body ? len : 0);
    free(body);
    if (!*text) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    return st;
}

int feeds_lan_request(const https_opts *opts, char **text, char *err, size_t errcap)
{
    https_opts o = *opts;
    char *body = NULL;
    size_t len = 0;
    int st;
    *text = NULL;
    o.lan_device = 1;
    o.max_redirects = 0;
    plat_mutex_lock(g_lock);
    st = roots_ready(o.url, err, errcap) ? https_fetch(&o, &body, &len, err, errcap) : -1;
    plat_mutex_unlock(g_lock);
    if (st < 0)
        return -1;
    *text = feeds_utf8(body ? body : "", body ? len : 0);
    free(body);
    if (!*text) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    return st;
}

json *feeds_users_fresh(char *err, size_t errcap)
{
    https_opts o;
    char *t;
    json *j, *u;
    int st;
    memset(&o, 0, sizeof o);
    o.url = DCNOW_JSON;
    o.max_body = 16u << 20;
    o.timeout_ms = 8000;
    o.max_redirects = 5;
    st = feeds_request(&o, "users.json", &t, err, errcap);
    if (st >= 400)
        snprintf(err, errcap, "HTTP Error %d", st);
    if (st < 0 || st >= 400) {
        free(t);
        return NULL;
    }
    j = json_parse(t, strlen(t), NULL, 0);
    free(t);
    if (!j || j->type != JSON_OBJ) {
        snprintf(err, errcap, "users.json isn't what we expected");
        json_free(j);
        return NULL;
    }
    u = json_get(j, "users") ? json_copy(json_get(j, "users")) : json_new(JSON_ARR);
    json_free(j);
    if (u && u->type != JSON_ARR) {
        snprintf(err, errcap, "users.json isn't what we expected");
        json_free(u);
        return NULL;
    }
    return u;
}

/* "YYYY/MM/name.jpg" or ".png": a cover under Dreamcast Live's uploads */
static int dcl_cover_rel_ok(const char *r)
{
    size_t n, i;
    for (i = 0; i < 8; i++)
        if (i == 4 || i == 7 ? r[i] != '/' : !isdigit((unsigned char)r[i]))
            return 0;
    r += 8;
    n = strlen(r);
    if (n < 5 || n > 100 || r[0] == '.' || strstr(r, ".."))
        return 0;
    for (i = 0; i < n; i++)
        if (!isalnum((unsigned char)r[i]) && r[i] != '_' && r[i] != '-' && r[i] != '.')
            return 0;
    return !strcmp(r + n - 4, ".jpg") || !strcmp(r + n - 4, ".png");
}

int feeds_dcl_cover_ok(const char *rel)
{
    return rel && dcl_cover_rel_ok(rel);
}

int feeds_cover_id_ok(const char *id)
{
    size_t n = 0;
    if (!strncmp(id, "dcl/", 4))
        return dcl_cover_rel_ok(id + 4);
    for (; id[n]; n++)
        if (!isalnum((unsigned char)id[n]) && id[n] != '_' && id[n] != '-')
            return 0;
    return n > 0 && n <= 40;
}

static int write_whole(const char *path, const char *data, size_t len)
{
    char tmp[1100];
    FILE *f;
    int ok;
    if ((size_t)snprintf(tmp, sizeof tmp, "%s.tmp", path) >= sizeof tmp || !(f = fopen(tmp, "wb")))
        return -1;
    ok = fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0 || !ok || plat_replace_file(tmp, path) != 0) {
        remove(tmp);
        return -1;
    }
    return 0;
}

int feeds_cover_is_png(const char *id)
{
    size_t n = strlen(id);
    return n > 4 && !strcmp(id + n - 4, ".png");
}

int feeds_cover_url(const char *id, char *out, size_t cap)
{
    int n;
    if (!feeds_cover_id_ok(id))
        return -1;
    n = !strncmp(id, "dcl/", 4) ? snprintf(out, cap, "%s%s", FEEDS_DCL_UPLOADS, id + 4)
                                : snprintf(out, cap, FEEDS_COVER_URL, id);
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}

/* dreamcast.online's: dir/ID.jpg and dir/ID.none; Dreamcast Live's
 * "dcl/YYYY/MM/name.ext": dir/dcl/YYYY-MM-name.ext and that + ".none" */
int feeds_cover_file(const char *dir, const char *id, int none, char *out, size_t cap)
{
    int n;
    if (!feeds_cover_id_ok(id))
        return -1;
    if (!strncmp(id, "dcl/", 4))
        n = snprintf(out, cap, "%s%cdcl%c%.4s-%.2s-%s%s", dir, PLAT_DIRSEP, PLAT_DIRSEP, id + 4, id + 9, id + 12,
                     none ? ".none" : "");
    else
        n = snprintf(out, cap, "%s%c%s%s", dir, PLAT_DIRSEP, id, none ? ".none" : ".jpg");
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}

int feeds_save_cover(const char *dir, const char *id)
{
    https_opts o;
    char url[256], u[512], path[1024], err[200];
    char *body = NULL, *s;
    size_t len = 0;
    int st;
    if (feeds_cover_url(id, url, sizeof url) != 0 || feeds_cover_file(dir, id, 0, path, sizeof path) != 0)
        return -1;
    if ((s = strrchr(path, PLAT_DIRSEP)) != NULL) {     /* dir, or dir/dcl */
        *s = 0;
        st = plat_mkdirs(path);
        *s = PLAT_DIRSEP;
        if (st != 0)
            return -1;
    }
    snprintf(path, sizeof path, "cover-%s", id);
    for (s = path; *s; s++)
        if (*s == '/')
            *s = '-';
    if (strncmp(id, "dcl/", 4))
        strcat(path, ".jpg");
    feed_url(url, path, u, sizeof u);
    memset(&o, 0, sizeof o);
    o.url = u;
    o.user_agent = UA;
    o.max_body = 4u << 20;
    o.timeout_ms = 8000;
    o.max_redirects = 5;
    plat_mutex_lock(g_lock);
    st = roots_ready(u, err, sizeof err) ? https_fetch(&o, &body, &len, err, sizeof err) : -1;
    plat_mutex_unlock(g_lock);
    if (st == 200 && len > 8 && ((unsigned char)body[0] == 0xFF && (unsigned char)body[1] == 0xD8 ?
                                     !feeds_cover_is_png(id) : !memcmp(body, "\x89PNG", 4) && feeds_cover_is_png(id))) {
        feeds_cover_file(dir, id, 0, path, sizeof path);
        st = write_whole(path, body, len) == 0 ? 0 : -1;
    } else if (st == 404 || st == 410) {
        feeds_cover_file(dir, id, 1, path, sizeof path);
        st = write_whole(path, "", 0) == 0 ? 1 : -1;
    } else {
        st = -1;
    }
    free(body);
    return st;
}

int feeds_avatar_ok(const char *hash)
{
    return strlen(hash) == 32 && strspn(hash, "0123456789abcdef") == 32;
}

int feeds_avatar(const char *hash, char **pic, size_t *len)
{
    https_opts o;
    char url[120], test[60], u[512], err[200];
    int st;
    *pic = NULL;
    *len = 0;
    if (!feeds_avatar_ok(hash))
        return 1;
    snprintf(url, sizeof url, "https://www.gravatar.com/avatar/%s?s=80&d=404", hash);
    snprintf(test, sizeof test, "gravatar/%s", hash);
    feed_url(url, test, u, sizeof u);
    memset(&o, 0, sizeof o);
    o.url = u;
    o.user_agent = UA;
    o.max_body = 1u << 20;
    o.timeout_ms = 8000;
    o.max_redirects = 5;
    plat_mutex_lock(g_lock);
    st = roots_ready(u, err, sizeof err) ? https_fetch(&o, pic, len, err, sizeof err) : -1;
    plat_mutex_unlock(g_lock);
    if (st == 200 && *len)
        return 0;
    free(*pic);
    *pic = NULL;
    return st == 404 ? 1 : -1;
}

static char *fetch(const char *url, const char *test_name, unsigned timeout_ms, char *err, size_t errcap)
{
    char u[512];
    char *t;
    feed_url(url, test_name, u, sizeof u);
    plat_mutex_lock(g_lock);
    t = fetch_locked(u, timeout_ms, err, errcap);
    plat_mutex_unlock(g_lock);
    return t;
}

/* cached(): fetched at most once per ttl; a failed fetch falls back to the
 * last good copy and isn't tried again for RETRY_AFTER_FAIL. malloc'd copy. */
static char *cached(int which, const char *url, const char *test_name, int ttl, unsigned timeout_ms, char *err,
                    size_t errcap)
{
    cache_t *c = &g_cache[which];
    char *t, u[512];
    int64_t now;
    feed_url(url, test_name, u, sizeof u);
    plat_mutex_lock(g_lock);
    now = now_s();
    if (c->text && now - c->at < ttl) {
        t = feeds_dupn(c->text, strlen(c->text));
    } else if (c->failed_at && now - c->failed_at < RETRY_AFTER_FAIL) {
        t = c->text ? feeds_dupn(c->text, strlen(c->text)) : NULL;
        if (!t)
            snprintf(err, errcap, "%s", c->err);
    } else if ((t = fetch_locked(u, timeout_ms, err, errcap)) != NULL) {
        free(c->text);
        c->text = feeds_dupn(t, strlen(t));
        c->at = now_s();
        c->failed_at = 0;
    } else {
        c->failed_at = now_s();
        snprintf(c->err, sizeof c->err, "%s", err);
        t = c->text ? feeds_dupn(c->text, strlen(c->text)) : NULL;
    }
    plat_mutex_unlock(g_lock);
    return t;
}

static json *error_reply(const char *err)
{
    json *r = json_new(JSON_OBJ);
    json_set_str(r, "error", err && err[0] ? err : "couldn't reach the site");
    return r;
}

json *feeds_api_sylverant(void)
{
    char err[200] = "";
    char *page = fetch(SYLVERANT_STATUS, "sylverant", 8000, err, sizeof err);
    json *r;
    if (!page)
        return error_reply(err);
    r = feeds_sylverant(page);
    free(page);
    return r ? r : error_reply("out of memory");
}

static void join_path(char *out, size_t cap, const char *dir, const char *name)
{
    snprintf(out, cap, "%s%c%s", dir ? dir : "", PLAT_DIRSEP, name);
}

static json *load_json_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *text;
    size_t len;
    json *j;
    if (!f)
        return NULL;
    text = malloc(32u << 20);
    len = text ? fread(text, 1, 32u << 20, f) : 0;
    fclose(f);
    j = text ? json_parse(text, len, NULL, 0) : NULL;
    free(text);
    return j;
}

static json *games_of(const feeds_paths *p)
{
    char user[1024], shipped[1024];
    const char *paths[2];
    join_path(user, sizeof user, p->config_dir, "games.json");
    join_path(shipped, sizeof shipped, p->here, "games.json");
    paths[0] = user;
    paths[1] = shipped;
    return feeds_load_games(paths, 2);
}

static json *load_history(const feeds_paths *p)
{
    char path[1024];
    json *h;
    join_path(path, sizeof path, p->config_dir, "popularity.json");
    h = load_json_file(path);
    if (h && h->type != JSON_OBJ) {
        json_free(h);
        h = NULL;
    }
    return h ? h : json_new(JSON_OBJ);
}

static void save_history(const feeds_paths *p, const json *hist)
{
    char path[1024], tmp[1040];
    char *t = json_dump(hist, 2);
    FILE *f;
    if (!t)
        return;
    plat_mkdirs(p->config_dir);
    join_path(path, sizeof path, p->config_dir, "popularity.json");
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if ((f = fopen(tmp, "wb")) != NULL) {
        int ok = fwrite(t, 1, strlen(t), f) == strlen(t);
        if (fclose(f) == 0 && ok && plat_replace_file(tmp, path) == 0)
            g_hist_saved = now_s();
        else
            remove(tmp);
    }
    free(t);
}

/* Dreamcast Live's games list: downloaded once per run (the first time the
 * games are asked for), saved for when the site can't be reached. Called with
 * g_hist_lock held. */
#define DCL_GAMES "https://dreamcastlive.net/games/"
static json *g_dcl;
static int g_dcl_tried;

static json *dcl_list(const feeds_paths *p)
{
    char err[200] = "", path[1024], tmp[1040];
    char *page, *t;
    json *l;
    FILE *f;
    if (g_dcl_tried)
        return g_dcl;
    g_dcl_tried = 1;
    join_path(path, sizeof path, p->config_dir, "dreamcastlive_games.json");
    page = fetch(DCL_GAMES, "dclgames", 10000, err, sizeof err);
    l = page ? feeds_dcl_games(page) : NULL;
    free(page);
    if (l && l->len >= 20) {        /* a real list, not a changed or broken page */
        if ((t = json_dump(l, 2)) != NULL) {
            plat_mkdirs(p->config_dir);
            snprintf(tmp, sizeof tmp, "%s.tmp", path);
            if ((f = fopen(tmp, "wb")) != NULL) {
                int ok = fwrite(t, 1, strlen(t), f) == strlen(t);
                if (fclose(f) != 0 || !ok || plat_replace_file(tmp, path) != 0)
                    remove(tmp);
            }
            free(t);
        }
    } else {
        json_free(l);
        l = load_json_file(path);   /* the last good one */
        if (l && l->type != JSON_ARR) {
            json_free(l);
            l = NULL;
        }
    }
    g_dcl = l;
    return g_dcl;
}

/* the users of dreamcast.online/now/api/users.json; NULL if unreachable or odd */
static json *online_users(char *err, size_t errcap)
{
    char *t = cached(1, DCNOW_JSON, "users.json", 50, 8000, err, errcap);
    json *j = t ? json_parse(t, strlen(t), NULL, 0) : NULL, *u;
    free(t);
    if (!j || j->type != JSON_OBJ) {
        json_free(j);
        return NULL;
    }
    u = json_get(j, "users") ? json_copy(json_get(j, "users")) : json_new(JSON_ARR);
    json_free(j);
    if (u && u->type != JSON_ARR) {     /* iterating it would go wrong in Python too */
        json_free(u);
        return NULL;
    }
    return u;
}

json *feeds_api_games(const feeds_paths *p)
{
    char err[200] = "";
    json *data = games_of(p), *games = json_get(data, "games"), *hist, *rows, *r = json_new(JSON_OBJ);
    char *page;
    int live = 0;
    plat_mutex_lock(g_hist_lock);
    if (games)
        feeds_merge_dcl(games, dcl_list(p));
    hist = load_history(p);
    page = cached(0, FEEDS_DCNOW_LIST, "dcnow", 50, 8000, err, sizeof err);
    if (page) {
        json *online = online_users(err, sizeof err), *offline = feeds_page_players(page), *pop, *names;
        int64_t now = feeds_now_civil();
        if (!online)
            online = json_new(JSON_ARR);
        hist = feeds_record_history(hist, online, offline, now);
        if (now_s() - g_hist_saved > 600)       /* written at most every 10 minutes */
            save_history(p, hist);
        pop = feeds_popularity(online, offline, hist, now);
        names = feeds_dcnow_names(page);
        rows = feeds_games_with_popularity(games, pop, names);
        live = 1;
        json_free(online);
        json_free(offline);
        json_free(pop);
        json_free(names);
        free(page);
    } else {
        json *none = json_new(JSON_OBJ);
        rows = feeds_games_with_popularity(games, none, NULL);
        json_free(none);
    }
    json_set(r, "updated", json_copy(json_get(data, "updated")));
    json_set(r, "games", rows);
    json_set_bool(r, "popularity", live);
    json_set_str(r, "tracking_since", json_get_str(hist, "since", ""));
    json_free(hist);
    plat_mutex_unlock(g_hist_lock);
    json_free(data);
    return r;
}

json *feeds_api_events(const feeds_paths *p, const char *from, const char *to)
{
    char err[200] = "";
    char *ics = cached(2, EVENTS_ICS, "events.ics", 3600, 10000, err, sizeof err);
    int64_t now = now_s(), a, b;
    json *evs, *data, *r;
    size_t i;
    if (!ics) {
        r = error_reply(err);
        json_set(r, "events", json_new(JSON_ARR));
        return r;
    }
    if (!from || feeds_parse_iso(from, &a) < 0)
        a = now - 4 * 3600;
    if (!to || feeds_parse_iso(to, &b) < 0)
        b = now + 21 * 86400;
    if (b > a + 62 * 86400)
        b = a + 62 * 86400;
    evs = feeds_parse_events(ics, a, b, err, sizeof err);
    free(ics);
    if (!evs) {
        r = error_reply(err);
        json_set(r, "events", json_new(JSON_ARR));
        return r;
    }
    data = games_of(p);
    for (i = 0; i < evs->len; i++) {
        json *e = &evs->items[i];
        json_set(e, "game", feeds_event_game(json_get_str(e, "title", ""), json_get(data, "games"),
                                             json_get_str(e, "about", "")));
    }
    json_free(data);
    r = json_new(JSON_OBJ);
    json_set(r, "events", evs);
    json_set_str(r, "source", "Dreamcast Live calendar");
    return r;
}

/* ---- News: both sites' RSS feeds, merged, newest first. Fetched at most
 * hourly (a failed try waits RETRY_AFTER_FAIL), kept in memory only. A site
 * that fails keeps the articles it had this run. Called on feed worker
 * threads: g_news_lock. */
#define NEWS_TTL 3600
#define NEWS_MAX 40
static const struct {
    const char *src, *url, *test_name;
} NEWS_FEEDS[] = {
    {"junkyard", "https://www.thedreamcastjunkyard.co.uk/feeds/posts/default?alt=rss", "news-junkyard.xml"},
    {"dclive", "https://dreamcastlive.net/feed", "news-dclive.xml"},
};
static json *g_news;            /* {"at": Unix time, "items": [...]} */
static int64_t g_news_tried;

static int news_newer(const void *a, const void *b)
{
    int64_t x = json_get_int(a, "date", 0), y = json_get_int(b, "date", 0);
    return x < y ? 1 : x > y ? -1 : 0;
}

/* this run's articles: fetched ones replace the site's, the others stay */
static json *news_merge(json *fresh[], const json *old)
{
    const json *items = json_get(old, "items");
    json *out = json_new(JSON_ARR);
    size_t k, i;
    for (k = 0; out && k < sizeof NEWS_FEEDS / sizeof NEWS_FEEDS[0]; k++) {
        if (fresh[k]) {
            for (i = 0; i < fresh[k]->len; i++)
                json_push(out, json_copy(&fresh[k]->items[i]));
        } else {
            for (i = 0; items && items->type == JSON_ARR && i < items->len; i++)
                if (!strcmp(json_get_str(&items->items[i], "src", ""), NEWS_FEEDS[k].src))
                    json_push(out, json_copy(&items->items[i]));
        }
    }
    if (out && out->len)
        qsort(out->items, out->len, sizeof out->items[0], news_newer);
    if (out && out->len > NEWS_MAX) {           /* the newest NEWS_MAX */
        json *keep = json_new(JSON_ARR);
        for (i = 0; keep && i < NEWS_MAX; i++)
            json_push(keep, json_copy(&out->items[i]));
        json_free(out);
        out = keep;
    }
    return out;
}

json *feeds_api_news(void)
{
    char err[200] = "";
    json *r = json_new(JSON_OBJ);
    int64_t now = now_s();
    plat_mutex_lock(g_news_lock);
    if ((!g_news || now - json_get_int(g_news, "at", 0) >= NEWS_TTL) && now - g_news_tried >= RETRY_AFTER_FAIL) {
        json *fresh[sizeof NEWS_FEEDS / sizeof NEWS_FEEDS[0]] = {0};
        size_t k, got = 0;
        g_news_tried = now;
        for (k = 0; k < sizeof NEWS_FEEDS / sizeof NEWS_FEEDS[0]; k++) {
            char e[200] = "", *xml = fetch(NEWS_FEEDS[k].url, NEWS_FEEDS[k].test_name, 10000, e, sizeof e);
            json *l = xml ? feeds_news_parse(xml, NEWS_FEEDS[k].src) : NULL;
            free(xml);
            if (l && l->len) {
                fresh[k] = l;
                got++;
            } else {
                json_free(l);
                if (!err[0])
                    snprintf(err, sizeof err, "%s", e[0] ? e : "the feed had no articles");
            }
        }
        if (got) {
            json *n = json_new(JSON_OBJ), *items = news_merge(fresh, g_news);
            json_set_int(n, "at", now);
            json_set(n, "items", items ? items : json_new(JSON_ARR));
            json_free(g_news);
            g_news = n;
        }
        for (k = 0; k < sizeof NEWS_FEEDS / sizeof NEWS_FEEDS[0]; k++)
            json_free(fresh[k]);
    }
    json_set(r, "items", g_news ? json_copy(json_get(g_news, "items")) : json_new(JSON_ARR));
    json_set_int(r, "updated", g_news ? json_get_int(g_news, "at", 0) : 0);
    if (err[0])
        json_set_str(r, "error", err);
    plat_mutex_unlock(g_news_lock);
    return r;
}

/* urljoin(FEEDS_DCNOW_LIST, u) for the page's picture addresses */
static char *abs_url(const char *u)
{
    jbuf b;
    jb_init(&b);
    if (!u || !u[0])
        return feeds_take(&b);
    if (!strncmp(u, "//", 2))
        jb_printf(&b, "https:%s", u);
    else if (strstr(u, "://") && isalpha((unsigned char)u[0]))
        jb_puts(&b, u);
    else if (u[0] == '/')
        jb_printf(&b, "https://dreamcast.online%s", u);
    else
        jb_printf(&b, "%s%s", FEEDS_DCNOW_LIST, u);
    return feeds_take(&b);
}

/* finish(p): avatar address, rank, at most 6 recent games with covers, the first cover */
static void finish_player(json *pl)
{
    json *recent = json_get(pl, "recent"), *nr = json_new(JSON_ARR);
    const char *av = feeds_truthy_str(pl, "avatar");
    char cover[256];
    size_t i;
    feeds_set_owned_str(pl, "avatar", abs_url(av));
    json_set_int(pl, "rank", feeds_level_rank(feeds_truthy_str(pl, "level")));
    for (i = 0; recent && recent->type == JSON_ARR && i < recent->len && i < 6; i++) {
        json *r = json_copy(&recent->items[i]);
        snprintf(cover, sizeof cover, FEEDS_COVER_URL, json_get_str(r, "id", ""));
        json_set_str(r, "cover", cover);
        json_push(nr, r);
    }
    json_set_str(pl, "cover", nr->len ? json_get_str(&nr->items[0], "cover", "") : "");
    json_set(pl, "recent", nr);
}

json *feeds_api_players(const feeds_paths *p)
{
    char err[200] = "", uerr[200] = "";
    char *page = cached(0, FEEDS_DCNOW_LIST, "dcnow", 50, 8000, err, sizeof err);
    json *users, *online, *offline, *cards, *hist, *act, *r;
    size_t i, k;
    /* the page and users.json fail separately: without the page there are
     * still the online players, just no offline ones */
    users = online_users(uerr, sizeof uerr);
    if (!page && !users)
        return error_reply(err);
    online = json_new(JSON_ARR);
    if (users) {
        for (i = 0; i < users->len; i++) {
            const json *u = &users->items[i], *rg = u->type == JSON_OBJ ? json_get(u, "recent_games") : NULL;
            const char *cg = feeds_truthy_str(u, "current_game"), *disp = feeds_truthy_str(u, "current_game_display");
            json *pl = json_new(JSON_OBJ), *recent = json_new(JSON_ARR);
            char *flag;
            if (cg) {
                json *x = json_new(JSON_OBJ);
                json_set_str(x, "id", cg);
                json_set_str(x, "name", disp ? disp : "");
                json_push(recent, x);
            }
            for (k = 0; rg && rg->type == JSON_ARR && k < rg->len; k++) {
                const char *id = feeds_truthy_str(&rg->items[k], "id"), *desc = feeds_truthy_str(&rg->items[k], "description");
                if (id && !feeds_has_str(recent, "id", id)) {
                    json *x = json_new(JSON_OBJ);
                    json_set_str(x, "id", id);
                    json_set_str(x, "name", desc ? desc : "");
                    json_push(recent, x);
                }
            }
            json_set_str(pl, "name", json_get_str(u, "username", ""));
            flag = feeds_flag_emoji(json_get_str(u, "flag", ""));
            feeds_set_owned_str(pl, "flag", flag);
            json_set_str(pl, "level", feeds_truthy_str(u, "level") ? feeds_truthy_str(u, "level") : "");
            if (disp) {
                jbuf b;
                jb_init(&b);
                jb_printf(&b, "Playing %s", disp);
                feeds_set_owned_str(pl, "activity", feeds_take(&b));
            } else {
                json_set_str(pl, "activity", "Online");
            }
            json_set_str(pl, "game", disp ? disp : "");
            json_set_str(pl, "avatar", feeds_truthy_str(u, "avatar") ? feeds_truthy_str(u, "avatar") : "");
            json_set(pl, "recent", recent);
            finish_player(pl);
            json_push(online, pl);
        }
        json_free(users);
    } else {
        cards = feeds_page_cards(page, "online");
        for (i = 0; cards && i < cards->len; i++) {
            json *pl = json_copy(&cards->items[i]);
            finish_player(pl);
            json_push(online, pl);
        }
        json_free(cards);
    }
    offline = json_new(JSON_ARR);
    cards = page ? feeds_page_cards(page, "offline") : NULL;
    for (i = 0; cards && i < cards->len && i < 150; i++) {
        json *pl = json_copy(&cards->items[i]);
        finish_player(pl);
        json_push(offline, pl);
    }
    json_free(cards);
    plat_mutex_lock(g_hist_lock);
    hist = load_history(p);
    plat_mutex_unlock(g_hist_lock);
    act = feeds_player_activity(hist, feeds_now_civil(), 30);
    for (k = 0; k < 2; k++) {
        json *list = k ? offline : online;
        for (i = 0; i < list->len; i++) {
            json *pl = &list->items[i];
            char *low = feeds_ascii_lower(json_get_str(pl, "name", ""));
            const json *a = low ? json_get(act, low) : NULL;
            free(low);
            if (a) {
                json_set(pl, "days", json_copy(json_get(a, "days")));
                json_set(pl, "games_days", json_copy(json_get(a, "games")));
            }
        }
    }
    r = json_new(JSON_OBJ);
    json_set(r, "online", online);
    json_set(r, "offline", offline);
    json_set_bool(r, "offline_down", !page);
    json_set_str(r, "tracking_since", json_get_str(hist, "since", ""));
    free(page);
    json_free(hist);
    json_free(act);
    return r;
}
