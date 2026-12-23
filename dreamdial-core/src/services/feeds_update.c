/* SPDX-License-Identifier: MPL-2.0 */
/* feeds_update.c - is there a newer DreamDial? Reads the list of releases on
 * GitHub and compares version numbers. It only tells: nothing is downloaded
 * or installed, and the page to get it from is fixed here, never taken from
 * the reply. */
#include "feeds.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "feeds_util.h"

/* the list, not /releases/latest: that one leaves out pre-releases (our betas) */
#define RELEASES_API "https://api.github.com/repos/xreel9000/dreamdial/releases?per_page=20"
#define NOTE_MAX 160            /* bytes of the release's text that are shown */

typedef struct { int part[4], stage, num; } version;     /* stage: 0 alpha, 1 beta, 2 rc, 3 final */

/* "0.2", "v0.2.1", "0.2-beta", "v0.2-beta.3", "0.2rc1"; anything else isn't a version */
static int version_read(const char *s, version *v)
{
    static const char *const STAGES[] = {"alpha", "beta", "rc"};
    int n = 0, i;
    memset(v, 0, sizeof *v);
    v->stage = 3;
    if (*s == 'v' || *s == 'V')
        s++;
    for (;;) {
        int d = 0, x = 0;
        for (; isdigit((unsigned char)*s); s++, d++)
            x = x * 10 + (*s - '0');
        if (!d || d > 6 || n == 4)
            return 0;
        v->part[n++] = x;
        if (*s != '.' || !isdigit((unsigned char)s[1]))
            break;
        s++;
    }
    if (!*s)
        return 1;
    if (*s == '-' || *s == '.')
        s++;
    for (i = 0; i < 3; i++) {
        size_t k = strlen(STAGES[i]);
        int d = 0;
        if (strncmp(s, STAGES[i], k))
            continue;
        s += k;
        if ((*s == '.' || *s == '-') && s[1])
            s++;
        for (; isdigit((unsigned char)*s) && d < 6; s++, d++)
            v->num = v->num * 10 + (*s - '0');
        v->stage = i;
        return !*s;
    }
    return 0;
}

int feeds_version_ok(const char *s)
{
    version v;
    return s && version_read(s, &v);
}

int feeds_version_cmp(const char *a, const char *b)
{
    version x, y;
    int i;
    if (!version_read(a, &x) || !version_read(b, &y))
        return 0;
    for (i = 0; i < 4; i++)
        if (x.part[i] != y.part[i])
            return x.part[i] < y.part[i] ? -1 : 1;
    if (x.stage != y.stage)
        return x.stage < y.stage ? -1 : 1;
    return x.num == y.num ? 0 : x.num < y.num ? -1 : 1;
}

/* One line of Markdown as plain text: no list marks, no * ` _ around words,
 * a link's text without its address, no control characters. */
static void plain_line(const char *s, size_t n, jbuf *out)
{
    size_t i = 0;
    while (i < n && strchr(" \t>-*+", s[i]))
        i++;
    for (; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == '*' || ch == '`' || ch == '[' || ch < 32 || ch == 127)
            continue;
        if (ch == ']') {
            const char *end;
            if (i + 1 < n && s[i + 1] == '(' && (end = memchr(s + i, ')', n - i)) != NULL)
                i = (size_t)(end - s);
            continue;
        }
        jb_add(out, s + i, 1);
    }
}

/* the first line of the release's text that says something, cut at a word; "" = none */
char *feeds_release_note(const char *body)
{
    const char *p = body ? body : "";
    while (*p) {
        size_t n = strcspn(p, "\r\n");
        const char *q = p;
        jbuf b;
        char *t;
        while (q < p + n && (*q == ' ' || *q == '\t'))
            q++;
        /* headings, pictures, HTML, rules and GitHub's own changelog line aren't the note */
        if (q < p + n && *q != '#' && *q != '<' && strncmp(q, "![", 2) && strncmp(q, "---", 3) &&
            strncmp(q, "**Full Changelog", 16)) {
            jb_init(&b);
            plain_line(q, (size_t)(p + n - q), &b);
            if (!(t = feeds_take(&b)))
                return NULL;
            feeds_py_strip(t);
            if (*t) {
                if (strlen(t) > NOTE_MAX) {
                    size_t cut = NOTE_MAX - 3, sp;
                    while (cut > 0 && ((unsigned char)t[cut] & 0xC0) == 0x80)     /* not inside a character */
                        cut--;
                    for (sp = cut; sp > NOTE_MAX / 2 && t[sp] != ' '; sp--) {
                    }
                    strcpy(t + (t[sp] == ' ' ? sp : cut), "...");
                }
                return t;
            }
            free(t);
        }
        p += n;
        p += strspn(p, "\r\n");
    }
    return feeds_dupn("", 0);
}

/* the newest release in GitHub's list, as {"latest", "note"}; NULL = there is none */
json *feeds_newest_release(const json *list)
{
    const json *best = NULL;
    const char *tag = NULL;
    json *r;
    size_t i;
    if (!list || list->type != JSON_ARR)
        return NULL;
    for (i = 0; i < list->len; i++) {
        const json *x = &list->items[i], *draft;
        const char *t;
        if (x->type != JSON_OBJ)
            continue;
        draft = json_get(x, "draft");
        t = json_get_str(x, "tag_name", "");
        if ((draft && draft->type == JSON_BOOL && draft->b) || !feeds_version_ok(t))
            continue;
        if (!best || feeds_version_cmp(t, tag) > 0) {
            best = x;
            tag = t;
        }
    }
    if (!best)
        return NULL;
    r = json_new(JSON_OBJ);
    json_set_str(r, "latest", *tag == 'v' || *tag == 'V' ? tag + 1 : tag);
    feeds_set_owned_str(r, "note", feeds_release_note(json_get_str(best, "body", "")));
    return r;
}

json *feeds_api_update(const char *current)
{
    json *r = NULL, *list;
    char err[300] = "", *t = NULL;
    https_opts o;
    int st;
    memset(&o, 0, sizeof o);
    o.url = RELEASES_API;
    o.max_body = 2u << 20;
    o.timeout_ms = 10000;
    o.max_redirects = 2;
    st = feeds_request(&o, "releases.json", &t, err, sizeof err);
    if (st == 200) {
        list = json_parse(t, strlen(t), NULL, 0);
        if (!list || list->type != JSON_ARR)
            snprintf(err, sizeof err, "GitHub sent something unexpected");
        else if (!(r = feeds_newest_release(list)))
            snprintf(err, sizeof err, "no version has been published yet");
        json_free(list);
    } else if (st == 404) {
        snprintf(err, sizeof err, "no version has been published yet");
    } else if (st == 403 || st == 429) {
        snprintf(err, sizeof err, "GitHub is busy, try again in an hour");
    } else if (st > 0) {
        snprintf(err, sizeof err, "GitHub answered with error %d", st);
    }
    free(t);
    if (!r) {
        r = json_new(JSON_OBJ);
        json_set_str(r, "error", err[0] ? err : "unknown problem");
    } else {
        json_set_bool(r, "newer", feeds_version_cmp(json_get_str(r, "latest", ""), current) > 0);
    }
    json_set_str(r, "current", current);
    return r;
}
