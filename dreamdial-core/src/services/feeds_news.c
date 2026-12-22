/* SPDX-License-Identifier: MPL-2.0 */
/* feeds_news.c - the News tab: one site's RSS feed as a list of articles
 * (headline, link, date, picture, a short teaser). Parsing only; feeds.c
 * fetches the feeds and keeps the merged list on disk. */
#include "feeds.h"
#include "feeds_util.h"
#include "../util/civil.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEASER_MAX 240          /* bytes; the page shows two lines */

/* where <tag ...> or <tag> starts in s (not <tagmore>), NULL if absent */
static const char *tag_at(const char *s, const char *tag)
{
    size_t n = strlen(tag);
    const char *p = s;
    while ((p = strstr(p, "<")) != NULL) {
        if (!strncmp(p + 1, tag, n) && (p[n + 1] == '>' || p[n + 1] == ' ' || p[n + 1] == '/' || p[n + 1] == '\t' ||
                                         p[n + 1] == '\n' || p[n + 1] == '\r'))
            return p;
        p++;
    }
    return NULL;
}

/* the text of <tag>...</tag>: a CDATA section as is, else with XML/HTML
 * entities decoded. malloc'd, NULL if there's no such element. */
static char *elem(const char *s, const char *tag)
{
    char close[64];
    const char *a = tag_at(s, tag), *gt, *e;
    size_t n;
    if (!a || !(gt = strchr(a, '>')) || gt[-1] == '/')
        return NULL;
    snprintf(close, sizeof close, "</%s>", tag);
    if (!(e = strstr(gt + 1, close)))
        return NULL;
    for (a = gt + 1; a < e && isspace((unsigned char)*a); a++)
        ;
    n = (size_t)(e - a);
    if (n >= 12 && !strncmp(a, "<![CDATA[", 9)) {
        const char *z = strstr(a, "]]>");
        if (z && z < e)
            return feeds_dupn(a + 9, (size_t)(z - a - 9));
    }
    return feeds_unescape(a, n);
}

/* attr="value" inside the tag that starts at t (up to its '>'); malloc'd or NULL */
static char *attr(const char *t, const char *name)
{
    char want[48];
    const char *end = t ? strchr(t, '>') : NULL, *p, *q;
    if (!end)
        return NULL;
    snprintf(want, sizeof want, " %s=\"", name);
    if (!(p = strstr(t, want)) || p > end)
        return NULL;
    p += strlen(want);
    if (!(q = strchr(p, '"')) || q > end)
        return NULL;
    return feeds_unescape(p, (size_t)(q - p));
}

/* an https address with nothing odd in it (it goes into the page's img src / opens in a browser) */
static int url_ok(const char *u)
{
    size_t i;
    if (!u || strncmp(u, "https://", 8) || strlen(u) > 600)
        return 0;
    for (i = 0; u[i]; i++)
        if ((unsigned char)u[i] <= ' ' || u[i] == '"' || u[i] == '\'' || u[i] == '<' || u[i] == '>' || u[i] == '\\')
            return 0;
    return 1;
}

/* the first <img src> of an HTML fragment that is a usable address */
static char *first_img(const char *html)
{
    const char *p = html;
    while (p && (p = tag_at(p, "img")) != NULL) {
        char *u = attr(p, "src");
        if (url_ok(u))
            return u;
        free(u);
        p++;
    }
    return NULL;
}

/* a YouTube embed's video id (letters, digits, - and _), written to out; 0 if none */
static int youtube_id(const char *html, char out[32])
{
    const char *p = html ? strstr(html, "youtube.com/embed/") : NULL;
    size_t n = 0;
    if (!p)
        return 0;
    for (p += 18; n + 1 < 32 && (isalnum((unsigned char)p[n]) || p[n] == '-' || p[n] == '_'); n++)
        out[n] = p[n];
    out[n] = 0;
    return n >= 6;
}

/* "Sun, 13 Dec 2026 18:25:26 +0000" -> Unix time; -1 if it isn't one */
int64_t feeds_rss_date(const char *s)
{
    static const char mons[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = "", zone[8] = "";
    int d, y, h, mi, se, m;
    const char *c = s ? strchr(s, ',') : NULL, *at;
    if (!s)
        return -1;
    if (sscanf(c ? c + 1 : s, "%d %3s %d %d:%d:%d %7s", &d, mon, &y, &h, &mi, &se, zone) < 6)
        return -1;
    if (strlen(mon) != 3 || !(at = strstr(mons, mon)) || (at - mons) % 3)
        return -1;
    m = (int)(at - mons) / 3 + 1;
    if (y < 1990 || y > 2200 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60)
        return -1;
    {
        int64_t t = days_from_civil(y, m, d) * 86400 + h * 3600 + mi * 60 + se;
        if ((zone[0] == '+' || zone[0] == '-') && isdigit((unsigned char)zone[1]) && strlen(zone) == 5) {
            int z = atoi(zone + 1);
            int off = (z / 100) * 3600 + (z % 100) * 60;
            t -= zone[0] == '+' ? off : -off;
        }
        return t;
    }
}

/* the teaser: the text of the post's HTML, cut at a word near TEASER_MAX bytes.
 * WordPress's closing "The post X appeared first on Y." paragraph goes first. */
static char *teaser(char *html)
{
    char *cut = strstr(html, "<p>The post "), *t;
    size_t n;
    if (cut)
        *cut = 0;
    if (!(t = feeds_clean_fragment(html, strlen(html))))
        return NULL;
    if ((n = strlen(t)) > TEASER_MAX) {
        n = TEASER_MAX;
        while (n > 0 && ((unsigned char)t[n] & 0xC0) == 0x80)     /* not inside a UTF-8 character */
            n--;
        {
            size_t sp = n;
            while (sp > TEASER_MAX / 2 && t[sp] != ' ')
                sp--;
            if (t[sp] == ' ')
                n = sp;
        }
        t[n] = 0;
    }
    return t;
}

json *feeds_news_parse(const char *xml, const char *src)
{
    json *out = json_new(JSON_ARR);
    const char *p = xml;
    while (out && p && (p = strstr(p, "<item>")) != NULL) {
        const char *end = strstr(p, "</item>");
        char *item, *title, *link, *date, *desc, *content, *img = NULL;
        int video = 0;
        char yt[32];
        int64_t when;
        if (!end || !(item = feeds_dupn(p, (size_t)(end - p))))
            break;
        p = end + 7;
        title = elem(item, "title");
        link = elem(item, "link");
        date = elem(item, "pubDate");
        desc = elem(item, "description");
        content = elem(item, "content:encoded");
        when = feeds_rss_date(date);
        /* the picture: the feed's thumbnail (Blogger), the post's first image, or its YouTube video's */
        {
            char *u = attr(tag_at(item, "media:thumbnail"), "url");
            if (url_ok(u))
                img = u;
            else
                free(u);
        }
        if (!img)
            img = first_img(content ? content : desc ? desc : "");
        if (!img && youtube_id(content ? content : desc, yt)) {
            char u[96];
            snprintf(u, sizeof u, "https://i.ytimg.com/vi/%s/hqdefault.jpg", yt);
            img = feeds_dupn(u, strlen(u));
            video = 1;
        }
        if (title && link && url_ok(link) && when > 0) {
            char *t = feeds_clean_fragment(title, strlen(title)), *x = desc ? teaser(desc) : NULL;
            json *n = json_new(JSON_OBJ);
            json_set_str(n, "src", src);
            feeds_set_owned_str(n, "title", t);
            json_set_str(n, "link", link);
            json_set_int(n, "date", when);
            json_set_str(n, "img", img ? img : "");
            feeds_set_owned_str(n, "text", x);
            if (video)
                json_set_bool(n, "video", 1);
            json_push(out, n);              /* frees n if it can't */
        }
        free(title);
        free(link);
        free(date);
        free(desc);
        free(content);
        free(img);
        free(item);
    }
    return out;
}
