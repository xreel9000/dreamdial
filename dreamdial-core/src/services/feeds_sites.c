/* SPDX-License-Identifier: MPL-2.0 */
/* feeds_sites.c - Sylverant's ship list and the Dreamcast Now pages
 * (players, flags, levels, cards). See feeds.h. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "feeds.h"
#include "feeds_util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================== Sylverant */

static int digits(const char *s, size_t *i, long *v)
{
    size_t st = *i;
    long n = 0;
    while (s[*i] >= '0' && s[*i] <= '9') {
        if (n < 100000000)
            n = n * 10 + (s[*i] - '0');
        (*i)++;
    }
    *v = n;
    return *i > st;
}

static int lit(const char *s, size_t *i, const char *w)
{
    size_t n = strlen(w);
    if (strncmp(s + *i, w, n))
        return 0;
    *i += n;
    return 1;
}

/* text = \s+ -> " " of unescape(tags -> " " of (page without <script.*?</script>)) */
json *feeds_sylverant(const char *page)
{
    jbuf nos;
    char *tags, *un, *text;
    const char *p = page, *t;
    json *r, *ships;
    size_t i;
    long total = -1, sum = 0;
    jb_init(&nos);
    while ((t = strstr(p, "<script")) != NULL) {
        const char *e = strstr(t + 7, "</script>");
        if (!e)
            break;
        jb_add(&nos, p, (size_t)(t - p));
        p = e + 9;
    }
    jb_puts(&nos, p);
    if (!(text = feeds_take(&nos)))
        return NULL;
    tags = feeds_strip_tags(text, " ");
    free(text);
    un = tags ? feeds_unescape(tags, strlen(tags)) : NULL;
    free(tags);
    text = un ? feeds_collapse_space(un) : NULL;
    free(un);
    if (!text)
        return NULL;
    r = json_new(JSON_OBJ);
    ships = json_new(JSON_ARR);
    /* ([A-Z][A-Za-z]+) (\d+) hunters? online (\d+) teams? active */
    for (i = 0; text[i];) {
        size_t k = i, name_end;
        long h, tm;
        if (text[k] >= 'A' && text[k] <= 'Z') {
            k++;
            while (isalpha((unsigned char)text[k]) && !((unsigned char)text[k] & 0x80))
                k++;
            name_end = k;
            if (name_end - i >= 2 && lit(text, &k, " ") && digits(text, &k, &h) && lit(text, &k, " hunter") &&
                (lit(text, &k, "s"), lit(text, &k, " online ")) && digits(text, &k, &tm) && lit(text, &k, " team") &&
                (lit(text, &k, "s"), lit(text, &k, " active"))) {
                json *row = json_new(JSON_ARR);
                json_push(row, json_new_strn(text + i, name_end - i));
                json_push(row, json_new_int(h));
                json_push(row, json_new_int(tm));
                json_push(ships, row);
                sum += h;
                i = k;
                continue;
            }
        }
        i++;
    }
    if ((t = strstr(text, "Total Hunters Online: ")) != NULL) {
        size_t k = (size_t)(t - text) + 22;
        if (!digits(text, &k, &total))
            total = -1;
        /* re.search finds the first place where the digits follow */
        while (total < 0 && (t = strstr(t + 1, "Total Hunters Online: ")) != NULL) {
            k = (size_t)(t - text) + 22;
            if (!digits(text, &k, &total))
                total = -1;
        }
    }
    json_set_int(r, "total", total >= 0 ? total : sum);
    json_set(r, "ships", ships);
    free(text);
    return r;
}

/* ======================================================= Dreamcast Now */

static int id_char(char c)
{
    return isalnum((unsigned char)c) || c == '_' || c == '-';
}

/* /covers/[A-Z]{2}/([A-Za-z0-9_\-]+)\.jpg" at s: the id's span; then (?:\s+alt="([^"]*)")? if alt */
static int cover_at(const char *s, size_t *id0, size_t *id1, const char **alt, size_t *alt_len, size_t *end,
                    int alt_required)
{
    size_t k = 8;
    if (strncmp(s, "/covers/", 8) || !(s[8] >= 'A' && s[8] <= 'Z') || !(s[9] >= 'A' && s[9] <= 'Z') || s[10] != '/')
        return 0;
    k = 11;
    *id0 = k;
    while (id_char(s[k]))
        k++;
    *id1 = k;
    if (k == *id0 || strncmp(s + k, ".jpg\"", 5))
        return 0;
    k += 5;
    *alt = NULL;
    *alt_len = 0;
    if (alt_required) {                 /* exactly one space: '\.jpg" alt="' */
        if (strncmp(s + k, " alt=\"", 6))
            return 0;
        k += 6;
    } else {
        size_t w = k, sp;
        while ((sp = feeds_space_at(s, w)) != 0)
            w += sp;
        if (w > k && !strncmp(s + w, "alt=\"", 5))
            k = w + 5;
        else {
            *end = k;
            return 1;
        }
    }
    {
        const char *q = strchr(s + k, '"');
        if (!q) {
            if (alt_required)
                return 0;
            *end = k;                   /* the optional part didn't match */
            return 1;
        }
        *alt = s + k;
        *alt_len = (size_t)(q - (s + k));
        *end = (size_t)(q - s) + 1;
    }
    return 1;
}

json *feeds_dcnow_names(const char *page)
{
    json *r = json_new(JSON_OBJ);
    const char *p = page;
    while (r && (p = strstr(p, "/covers/")) != NULL) {
        size_t a, b, al, end;
        const char *alt;
        if (cover_at(p, &a, &b, &alt, &al, &end, 1)) {
            char *id = feeds_dupn(p + a, b - a), *name = feeds_unescape(alt, al);
            if (id && name)
                json_set_str(r, id, name);
            free(id);
            free(name);
            p += end;
        } else {
            p++;
        }
    }
    return r;
}

static const struct { const char *word; double per; } UNITS[] = {
    {"second", 1.0 / 60}, {"minute", 1}, {"hour", 60}, {"day", 1440}, {"week", 10080}, {"month", 43200}, {"year", 525600}};

/* minutes_ago: (\d+|an?|one)\s+(second|minute|hour|day|week|month|year), summed */
int feeds_minutes_ago(const char *text, double *minutes, int *is_float)
{
    jbuf b;
    char *t;
    size_t i = 0, len;
    int found = 0;
    double sum = 0;
    *minutes = 0;
    *is_float = 0;
    jb_init(&b);
    while (text && text[i]) {
        unsigned c = feeds_cp_at(text, i, &len);
        if (c == 0xA0)
            jb_add(&b, " ", 1);
        else if (c < 0x80)
            feeds_put_cp(&b, (unsigned)tolower((int)c));
        else
            jb_add(&b, text + i, len);
        i += len;
    }
    if (!(t = feeds_take(&b)))
        return 0;
    if (strstr(t, "just now") || strstr(t, "online")) {
        free(t);
        return 1;
    }
    for (i = 0; t[i];) {
        size_t k = i, sp;
        double n = 0;
        int ok = 0;
        size_t u;
        if (t[k] >= '0' && t[k] <= '9') {
            while (t[k] >= '0' && t[k] <= '9')
                n = n * 10 + (t[k++] - '0');
            ok = 1;
        } else if (t[k] == 'a') {
            k += t[k + 1] == 'n' ? 2 : 1;
            n = 1;
            ok = 1;
        } else if (!strncmp(t + k, "one", 3)) {
            k += 3;
            n = 1;
            ok = 1;
        }
        if (ok && (sp = feeds_space_at(t, k)) != 0) {
            while ((sp = feeds_space_at(t, k)) != 0)
                k += sp;
            for (u = 0; u < sizeof UNITS / sizeof UNITS[0]; u++)
                if (!strncmp(t + k, UNITS[u].word, strlen(UNITS[u].word))) {
                    sum += n * UNITS[u].per;
                    if (u == 0)
                        *is_float = 1;
                    found = 1;
                    i = k + strlen(UNITS[u].word);
                    break;
                }
            if (u < sizeof UNITS / sizeof UNITS[0])
                continue;
        }
        i++;
    }
    free(t);
    *minutes = sum;
    return found;
}

/* the first match of "<tag ...>(.*?)</close>" etc. are below; each returns
 * the cleaned text or NULL (no match) */

/* <h3[^>]*>(.*?)</h3> */
static char *grab_between(const char *card, const char *open, const char *close)
{
    const char *p = card;
    while ((p = strstr(p, open)) != NULL) {
        const char *gt = strchr(p + strlen(open), '>'), *e;
        if (!gt)
            return NULL;
        if ((e = strstr(gt + 1, close)) != NULL)
            return feeds_clean_fragment(gt + 1, (size_t)(e - gt - 1));
        p++;
    }
    return NULL;
}

/* </h3>\s*<span[^>]*>(.*?)</span> */
static char *grab_flag(const char *card)
{
    const char *p = card;
    while ((p = strstr(p, "</h3>")) != NULL) {
        size_t k = 5, sp;
        while ((sp = feeds_space_at(p, k)) != 0)
            k += sp;
        if (!strncmp(p + k, "<span", 5)) {
            const char *gt = strchr(p + k + 5, '>'), *e;
            if (gt && (e = strstr(gt + 1, "</span>")) != NULL)
                return feeds_clean_fragment(gt + 1, (size_t)(e - gt - 1));
        }
        p++;
    }
    return NULL;
}

/* a literal start, then (.*?) up to close */
static char *grab_after(const char *card, const char *start, const char *close)
{
    const char *p = strstr(card, start), *e;
    if (!p)
        return NULL;
    e = strstr(p + strlen(start), close);
    return e ? feeds_clean_fragment(p + strlen(start), (size_t)(e - p - strlen(start))) : NULL;
}

/* (Last seen[^<]*) */
static char *grab_seen(const char *card)
{
    const char *p = strstr(card, "Last seen");
    size_t n;
    if (!p)
        return NULL;
    n = strcspn(p, "<");
    return feeds_clean_fragment(p, n);
}

/* <img src="([^"]*gravatar[^"]*)" */
static char *grab_avatar(const char *card)
{
    const char *p = card;
    while ((p = strstr(p, "<img src=\"")) != NULL) {
        const char *v = p + 10, *q = strchr(v, '"');
        if (!q)
            return NULL;
        {
            char *val = feeds_dupn(v, (size_t)(q - v));
            if (val && strstr(val, "gravatar"))
                return val;
            free(val);
        }
        p++;
    }
    return NULL;
}

char *feeds_flag_emoji(const char *flag)
{
    char *f = feeds_dupn(flag ? flag : "", strlen(flag ? flag : ""));
    size_t i;
    int ascii = 1;
    if (!f)
        return NULL;
    feeds_py_strip(f);
    if (strlen(f) == 2 && isalpha((unsigned char)f[0]) && isalpha((unsigned char)f[1]) &&
        !((unsigned char)f[0] & 0x80) && !((unsigned char)f[1] & 0x80)) {
        jbuf b;
        jb_init(&b);
        feeds_put_cp(&b, 0x1F1E6 + (unsigned)(toupper((unsigned char)f[0]) - 'A'));
        feeds_put_cp(&b, 0x1F1E6 + (unsigned)(toupper((unsigned char)f[1]) - 'A'));
        free(f);
        return feeds_take(&b);
    }
    for (i = 0; f[i]; i++)
        if ((unsigned char)f[i] & 0x80)
            ascii = 0;
    if (!f[0] || ascii)
        f[0] = 0;
    return f;
}

static const char *const LEVELS[] = {"Newbie", "Occasional Gamer", "Enthusiastic Gamer", "Addict",
                                     "Heroic Player", "Frickin' Jedi!", "Master of the Universe"};

int feeds_level_rank(const char *level)
{
    char *n = feeds_norm(level ? level : "");
    int i, r = 0;
    for (i = 0; n && i < 7 && !r; i++) {
        char *m = feeds_norm(LEVELS[i]);
        if (m && !strcmp(m, n))
            r = i + 1;
        free(m);
    }
    free(n);
    return r;
}

static json *new_num(double v, int is_float)
{
    json *n;
    if (!is_float)
        return json_new_int((int64_t)v);
    n = json_new(JSON_NUM);
    if (n)
        n->num = v;
    return n;
}

json *feeds_page_cards(const char *page, const char *section)
{
    char want[64];
    const char *start, *end, *p;
    char *region;
    json *out = json_new(JSON_ARR);
    snprintf(want, sizeof want, "id=\"player-list-%s\"", section);
    if (!out || !(start = strstr(page, want)))
        return out;
    end = strstr(start + 10, "id=\"player-list-");
    region = feeds_dupn(start, end ? (size_t)(end - start) : strlen(start));
    if (!region)
        return out;
    p = strstr(region, "class=\"player-card group");
    while (p) {
        const char *next = strstr(p + 24, "class=\"player-card group");
        char *card = feeds_dupn(p + 24, next ? (size_t)(next - p - 24) : strlen(p + 24));
        json *c = json_new(JSON_OBJ), *recent = json_new(JSON_ARR);
        char *seen, *act, *flag, *fl;
        const char *q;
        double mins;
        int is_float;
        if (!card || !c || !recent) {
            free(card);
            json_free(c);
            json_free(recent);
            break;
        }
        for (q = card; (q = strstr(q, "/covers/")) != NULL;) {
            size_t a, b, al, e;
            const char *alt;
            if (cover_at(q, &a, &b, &alt, &al, &e, 0)) {
                char *id = feeds_dupn(q + a, b - a);
                if (id && !feeds_has_str(recent, "id", id)) {
                    json *r = json_new(JSON_OBJ);
                    json_set_str(r, "id", id);
                    feeds_set_owned_str(r, "name", alt ? feeds_unescape(alt, al) : NULL);
                    json_push(recent, r);
                }
                free(id);
                q += e;
            } else {
                q++;
            }
        }
        seen = grab_seen(card);
        feeds_set_owned_str(c, "name", grab_between(card, "<h3", "</h3>"));
        flag = grab_flag(card);
        fl = feeds_flag_emoji(flag ? flag : "");
        free(flag);
        feeds_set_owned_str(c, "flag", fl);
        {
            /* player-card__level[^>]*>(.*?)</p> */
            const char *lv = strstr(card, "player-card__level"), *gt = lv ? strchr(lv, '>') : NULL;
            const char *e = gt ? strstr(gt + 1, "</p>") : NULL;
            char *level = e ? feeds_clean_fragment(gt + 1, (size_t)(e - gt - 1)) : NULL;
            feeds_set_owned_str(c, "level", level);
        }
        act = grab_after(card, "<span class=\"font-medium text-white\">", "</span>");
        if (act && act[0]) {
            feeds_set_owned_str(c, "activity", act);
        } else {
            free(act);
            json_set_str(c, "activity", seen ? seen : "");
        }
        if (seen && seen[0] && feeds_minutes_ago(seen, &mins, &is_float))
            json_set(c, "seen_min", new_num(mins, is_float));
        else
            json_set_null(c, "seen_min");
        feeds_set_owned_str(c, "avatar", grab_avatar(card));
        json_set(c, "recent", recent);
        json_push(out, c);
        free(seen);
        free(card);
        p = next;
    }
    free(region);
    return out;
}

json *feeds_page_players(const char *page)
{
    json *cards = feeds_page_cards(page, "offline"), *out = json_new(JSON_ARR);
    size_t i, k;
    for (i = 0; cards && out && i < cards->len; i++) {
        const json *c = &cards->items[i], *recent = json_get(c, "recent");
        json *p = json_new(JSON_OBJ), *games = json_new(JSON_ARR);
        json_set_str(p, "name", json_get_str(c, "name", ""));
        json_set(p, "seen_min", json_copy(json_get(c, "seen_min")));
        for (k = 0; recent && k < recent->len; k++)
            json_push(games, json_new_str(json_get_str(&recent->items[k], "id", "")));
        json_set(p, "games", games);
        json_push(out, p);
    }
    json_free(cards);
    return out;
}
