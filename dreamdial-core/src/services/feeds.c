/* feeds.c - see feeds.h. Every parser here mirrors a regular expression or a
 * function of dreamdial_games.py / dreamdial_gui.py; the comment above each
 * one quotes it. tests/feeds_crosscheck.py compares the two on the live
 * pages and on made-up ones. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "feeds.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "html_entities.h"
#include "../net/https.h"
#include "../platform/plat.h"

/* ================================================================ text */

static char *take(jbuf *b)
{
    if (b->err) {
        jb_free(b);
        return NULL;
    }
    if (!b->p) {
        char *e = malloc(1);
        if (e)
            e[0] = 0;
        return e;
    }
    return b->p;
}

static char *dupn(const char *s, size_t n)
{
    char *d = malloc(n + 1);
    if (d) {
        memcpy(d, s, n);
        d[n] = 0;
    }
    return d;
}

static void put_cp(jbuf *b, unsigned c)
{
    char t[4];
    if (c < 0x80) {
        t[0] = (char)c;
        jb_add(b, t, 1);
    } else if (c < 0x800) {
        t[0] = (char)(0xC0 | (c >> 6));
        t[1] = (char)(0x80 | (c & 63));
        jb_add(b, t, 2);
    } else if (c < 0x10000) {
        t[0] = (char)(0xE0 | (c >> 12));
        t[1] = (char)(0x80 | ((c >> 6) & 63));
        t[2] = (char)(0x80 | (c & 63));
        jb_add(b, t, 3);
    } else {
        t[0] = (char)(0xF0 | (c >> 18));
        t[1] = (char)(0x80 | ((c >> 12) & 63));
        t[2] = (char)(0x80 | ((c >> 6) & 63));
        t[3] = (char)(0x80 | (c & 63));
        jb_add(b, t, 4);
    }
}

/* the code point at s[i] (valid UTF-8 from feeds_utf8); *len = its bytes */
static unsigned cp_at(const char *s, size_t i, size_t *len)
{
    const unsigned char *p = (const unsigned char *)s + i;
    if (p[0] < 0x80) {
        *len = 1;
        return p[0];
    }
    if (p[0] >= 0xC2 && p[0] < 0xE0 && (p[1] & 0xC0) == 0x80) {
        *len = 2;
        return (unsigned)(p[0] & 31) << 6 | (p[1] & 63);
    }
    if (p[0] >= 0xE0 && p[0] < 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        *len = 3;
        return (unsigned)(p[0] & 15) << 12 | (unsigned)(p[1] & 63) << 6 | (p[2] & 63);
    }
    if (p[0] >= 0xF0 && p[0] < 0xF5 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        *len = 4;
        return (unsigned)(p[0] & 7) << 18 | (unsigned)(p[1] & 63) << 12 | (unsigned)(p[2] & 63) << 6 | (p[3] & 63);
    }
    *len = 1;
    return 0xFFFD;
}

/* bytes.decode("utf-8", "replace"): each maximal bad piece -> one U+FFFD */
char *feeds_utf8(const char *s, size_t n)
{
    jbuf b;
    size_t i = 0;
    jb_init(&b);
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        unsigned need, lo = 0x80, hi = 0xBF, k;
        if (c < 0x80) {
            size_t j = i;
            while (j < n && (unsigned char)s[j] < 0x80)
                j++;
            jb_add(&b, s + i, j - i);
            i = j;
            continue;
        }
        if (c >= 0xC2 && c <= 0xDF) {
            need = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 2;
            if (c == 0xE0)
                lo = 0xA0;
            if (c == 0xED)
                hi = 0x9F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3;
            if (c == 0xF0)
                lo = 0x90;
            if (c == 0xF4)
                hi = 0x8F;
        } else {
            put_cp(&b, 0xFFFD);
            i++;
            continue;
        }
        for (k = 0; k < need && i + 1 + k < n; k++) {
            unsigned char d = (unsigned char)s[i + 1 + k];
            if (k == 0 ? (d < lo || d > hi) : (d & 0xC0) != 0x80)
                break;
        }
        if (k == need)
            jb_add(&b, s + i, need + 1);
        else
            put_cp(&b, 0xFFFD);
        i += 1 + k;
    }
    return take(&b);
}

/* str.isspace() / the \s of a str pattern */
static int py_space(unsigned c)
{
    return (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

/* the whitespace character at s[i]: its length, 0 if it isn't one */
static size_t space_at(const char *s, size_t i)
{
    size_t len;
    if (!s[i])
        return 0;
    return py_space(cp_at(s, i, &len)) ? len : 0;
}

/* str.strip() (in place) */
static char *py_strip(char *s)
{
    size_t start = 0, end = strlen(s), k, len;
    while ((k = space_at(s, start)) != 0)
        start += k;
    while (end > start) {
        size_t j = end - 1;
        while (j > start && ((unsigned char)s[j] & 0xC0) == 0x80)
            j--;
        if (!py_space(cp_at(s, j, &len)))
            break;
        end = j;
    }
    memmove(s, s + start, end - start);
    s[end - start] = 0;
    return s;
}

/* re.sub(r"\s+", " ", s) */
static char *collapse_space(const char *s)
{
    jbuf b;
    size_t i = 0, k;
    jb_init(&b);
    while (s[i]) {
        if ((k = space_at(s, i)) != 0) {
            while ((k = space_at(s, i)) != 0)
                i += k;
            jb_add(&b, " ", 1);
        } else {
            jb_add(&b, s + i, 1);
            i++;
        }
    }
    return take(&b);
}

/* re.sub(r"<[^>]+>", repl, s) */
static char *strip_tags(const char *s, const char *repl)
{
    jbuf b;
    size_t i = 0;
    jb_init(&b);
    while (s[i]) {
        if (s[i] == '<' && s[i + 1] && s[i + 1] != '>') {
            const char *gt = strchr(s + i + 1, '>');
            if (gt) {
                jb_puts(&b, repl);
                i = (size_t)(gt - s) + 1;
                continue;
            }
        }
        jb_add(&b, s + i, 1);
        i++;
    }
    return take(&b);
}

static int ent_cmp(const void *key, const void *e)
{
    return strcmp((const char *)key, ((const html_entity *)e)->name);
}

static const char *entity(const char *name)
{
    const html_entity *e = bsearch(name, HTML_ENTITIES, HTML_N_ENTITIES, sizeof *HTML_ENTITIES, ent_cmp);
    return e ? e->text : NULL;
}

static int is_hex(int c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* a numeric reference (html._replace_charref) */
static void charref(jbuf *b, unsigned long num, int big)
{
    size_t k;
    if (!big)
        for (k = 0; k < HTML_N_BAD_REFS; k++)
            if (HTML_BAD_REFS[k].code == num) {
                jb_puts(b, HTML_BAD_REFS[k].text);
                return;
            }
    if (big || (num >= 0xD800 && num <= 0xDFFF) || num > 0x10FFFF) {
        put_cp(b, 0xFFFD);
        return;
    }
    for (k = 0; k < HTML_N_DROPPED_REFS; k++)
        if (HTML_DROPPED_REFS[k] == num)
            return;
    put_cp(b, (unsigned)num);
}

/* html.unescape: &(#[0-9]+;?|#[xX][0-9a-fA-F]+;?|[^\t\n\f <&#;]{1,32};?) */
char *feeds_unescape(const char *s, size_t n)
{
    jbuf b;
    size_t i = 0;
    jb_init(&b);
    if (!memchr(s, '&', n)) {
        jb_add(&b, s, n);
        return take(&b);
    }
    while (i < n) {
        size_t j, end, cps, len;
        if (s[i] != '&') {
            const char *amp = memchr(s + i, '&', n - i);
            j = amp ? (size_t)(amp - s) : n;
            jb_add(&b, s + i, j - i);
            i = j;
            continue;
        }
        j = i + 1;
        if (j < n && s[j] == '#') {
            int hex = j + 1 < n && (s[j + 1] == 'x' || s[j + 1] == 'X');
            size_t d = j + 1 + (hex ? 1 : 0), e = d;
            unsigned long num = 0;
            int big = 0;
            while (e < n && (hex ? is_hex(s[e]) : (s[e] >= '0' && s[e] <= '9'))) {
                int v = s[e] <= '9' ? s[e] - '0' : (s[e] | 0x20) - 'a' + 10;
                if (num > 0x10FFFF)
                    big = 1;
                else
                    num = num * (hex ? 16 : 10) + (unsigned long)v;
                e++;
            }
            if (e == d && hex) {           /* "&#x" without digits: the decimal form fails too */
                jb_add(&b, "&", 1);
                i++;
                continue;
            }
            if (e > d) {
                if (e < n && s[e] == ';')
                    e++;
                charref(&b, num, big || num > 0x10FFFF);
                i = e;
                continue;
            }
            jb_add(&b, "&", 1);            /* '#' isn't a name character */
            i++;
            continue;
        }
        /* a name: up to 32 characters, then an optional ';' */
        end = j;
        for (cps = 0; cps < 32 && end < n; cps++) {
            char c = s[end];
            if (c == '\t' || c == '\n' || c == '\f' || c == ' ' || c == '<' || c == '&' || c == '#' || c == ';' || !c)
                break;
            cp_at(s, end, &len);
            end += len;
        }
        if (end == j) {
            jb_add(&b, "&", 1);
            i++;
            continue;
        }
        if (end < n && s[end] == ';')
            end++;
        {
            char *name = dupn(s + j, end - j);
            const char *t = name ? entity(name) : NULL;
            if (!name) {
                jb_free(&b);
                return NULL;
            }
            if (t) {
                jb_puts(&b, t);
            } else {
                /* the longest known prefix of at least 2 characters (legacy names without ';') */
                size_t starts[40], ns = 0, p = 0, x;
                while (name[p] && ns < 40) {
                    starts[ns++] = p;
                    cp_at(name, p, &len);
                    p += len;
                }
                for (x = ns - 1; x >= 2; x--) {
                    char save = name[starts[x]];
                    name[starts[x]] = 0;
                    t = entity(name);
                    name[starts[x]] = save;
                    if (t) {
                        jb_puts(&b, t);
                        jb_puts(&b, name + starts[x]);
                        break;
                    }
                }
                if (!t) {
                    jb_add(&b, "&", 1);
                    jb_puts(&b, name);
                }
            }
            free(name);
        }
        i = end;
    }
    return take(&b);
}

/* norm(): name.lower().replace("&", "and"), then only [a-z0-9] */
char *feeds_norm(const char *s)
{
    jbuf b;
    size_t i = 0, len;
    jb_init(&b);
    while (s && s[i]) {
        unsigned c = cp_at(s, i, &len);
        if (c < 0x80) {
            int l = tolower((int)c);
            if (c == '&')
                jb_puts(&b, "and");
            else if ((l >= 'a' && l <= 'z') || (l >= '0' && l <= '9'))
                put_cp(&b, (unsigned)l);
        } else if (c == 0x130) {
            jb_add(&b, "i", 1);                /* 'İ'.lower() = 'i' + a combining dot */
        } else if (c == 0x212A) {
            jb_add(&b, "k", 1);                /* the Kelvin sign */
        }
        i += len;
    }
    return take(&b);
}

/* _clean: html.unescape(re.sub(r"\s+", " ", re.sub(r"<[^>]+>", "", s))).strip() */
static char *clean_fragment(const char *s, size_t n)
{
    char *a = dupn(s, n), *b2 = a ? strip_tags(a, "") : NULL, *c = b2 ? collapse_space(b2) : NULL, *d;
    free(a);
    free(b2);
    if (!c)
        return NULL;
    d = feeds_unescape(c, strlen(c));
    free(c);
    return d ? py_strip(d) : NULL;
}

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
    if (!(text = take(&nos)))
        return NULL;
    tags = strip_tags(text, " ");
    free(text);
    un = tags ? feeds_unescape(tags, strlen(tags)) : NULL;
    free(tags);
    text = un ? collapse_space(un) : NULL;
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

static const char COVER_URL[] = "https://dreamcast.online/static/img/games/covers/US/%s.jpg";
static const char DCNOW_LIST[] = "https://dreamcast.online/now/";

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
        while ((sp = space_at(s, w)) != 0)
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
            char *id = dupn(p + a, b - a), *name = feeds_unescape(alt, al);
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
        unsigned c = cp_at(text, i, &len);
        if (c == 0xA0)
            jb_add(&b, " ", 1);
        else if (c < 0x80)
            put_cp(&b, (unsigned)tolower((int)c));
        else
            jb_add(&b, text + i, len);
        i += len;
    }
    if (!(t = take(&b)))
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
        if (ok && (sp = space_at(t, k)) != 0) {
            while ((sp = space_at(t, k)) != 0)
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
            return clean_fragment(gt + 1, (size_t)(e - gt - 1));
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
        while ((sp = space_at(p, k)) != 0)
            k += sp;
        if (!strncmp(p + k, "<span", 5)) {
            const char *gt = strchr(p + k + 5, '>'), *e;
            if (gt && (e = strstr(gt + 1, "</span>")) != NULL)
                return clean_fragment(gt + 1, (size_t)(e - gt - 1));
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
    return e ? clean_fragment(p + strlen(start), (size_t)(e - p - strlen(start))) : NULL;
}

/* (Last seen[^<]*) */
static char *grab_seen(const char *card)
{
    const char *p = strstr(card, "Last seen");
    size_t n;
    if (!p)
        return NULL;
    n = strcspn(p, "<");
    return clean_fragment(p, n);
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
            char *val = dupn(v, (size_t)(q - v));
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
    char *f = dupn(flag ? flag : "", strlen(flag ? flag : ""));
    size_t i;
    int ascii = 1;
    if (!f)
        return NULL;
    py_strip(f);
    if (strlen(f) == 2 && isalpha((unsigned char)f[0]) && isalpha((unsigned char)f[1]) &&
        !((unsigned char)f[0] & 0x80) && !((unsigned char)f[1] & 0x80)) {
        jbuf b;
        jb_init(&b);
        put_cp(&b, 0x1F1E6 + (unsigned)(toupper((unsigned char)f[0]) - 'A'));
        put_cp(&b, 0x1F1E6 + (unsigned)(toupper((unsigned char)f[1]) - 'A'));
        free(f);
        return take(&b);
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

static int has_str(const json *arr, const char *key, const char *val)
{
    size_t i;
    for (i = 0; arr && i < arr->len; i++) {
        const char *v = key ? json_get_str(&arr->items[i], key, NULL)
                            : (arr->items[i].type == JSON_STR ? arr->items[i].str : NULL);
        if (v && !strcmp(v, val))
            return 1;
    }
    return 0;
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

static void set_owned_str(json *o, const char *key, char *s)
{
    json_set_str(o, key, s ? s : "");
    free(s);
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
    region = dupn(start, end ? (size_t)(end - start) : strlen(start));
    if (!region)
        return out;
    p = strstr(region, "class=\"player-card group");
    while (p) {
        const char *next = strstr(p + 24, "class=\"player-card group");
        char *card = dupn(p + 24, next ? (size_t)(next - p - 24) : strlen(p + 24));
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
                char *id = dupn(q + a, b - a);
                if (id && !has_str(recent, "id", id)) {
                    json *r = json_new(JSON_OBJ);
                    json_set_str(r, "id", id);
                    set_owned_str(r, "name", alt ? feeds_unescape(alt, al) : NULL);
                    json_push(recent, r);
                }
                free(id);
                q += e;
            } else {
                q++;
            }
        }
        seen = grab_seen(card);
        set_owned_str(c, "name", grab_between(card, "<h3", "</h3>"));
        flag = grab_flag(card);
        fl = feeds_flag_emoji(flag ? flag : "");
        free(flag);
        set_owned_str(c, "flag", fl);
        {
            /* player-card__level[^>]*>(.*?)</p> */
            const char *lv = strstr(card, "player-card__level"), *gt = lv ? strchr(lv, '>') : NULL;
            const char *e = gt ? strstr(gt + 1, "</p>") : NULL;
            char *level = e ? clean_fragment(gt + 1, (size_t)(e - gt - 1)) : NULL;
            set_owned_str(c, "level", level);
        }
        act = grab_after(card, "<span class=\"font-medium text-white\">", "</span>");
        if (act && act[0]) {
            set_owned_str(c, "activity", act);
        } else {
            free(act);
            json_set_str(c, "activity", seen ? seen : "");
        }
        if (seen && seen[0] && feeds_minutes_ago(seen, &mins, &is_float))
            json_set(c, "seen_min", new_num(mins, is_float));
        else
            json_set_null(c, "seen_min");
        set_owned_str(c, "avatar", grab_avatar(card));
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

/* ===================================================== civil time */

static int64_t days_from_civil(int64_t y, int m, int d)
{
    int64_t era;
    unsigned yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int *y, int *m, int *d)
{
    int64_t era;
    unsigned doe, yoe, doy, mp;
    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned)(z - era * 146097);
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(era * 400 + yoe + (*m <= 2));
}

static int64_t floor_div(int64_t a, int64_t b)
{
    return a / b - ((a % b != 0) && ((a < 0) != (b < 0)));
}

static void iso_day(int64_t day, char out[16])
{
    int y, m, d;
    civil_from_days(day, &y, &m, &d);
    snprintf(out, 16, "%04d-%02d-%02d", y, m, d);
}

int64_t feeds_now_civil(void)
{
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    if (localtime_s(&tmv, &t) != 0)
        return (int64_t)t;
#else
    if (!localtime_r(&t, &tmv))
        return (int64_t)t;
#endif
    return days_from_civil(tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday) * 86400 + tmv.tm_hour * 3600 +
           tmv.tm_min * 60 + tmv.tm_sec;
}

/* ================================================ games + popularity */

/* json value as a string when it's a non-empty string (Python's "x or ...") */
static const char *truthy_str(const json *o, const char *key)
{
    const json *v = o && o->type == JSON_OBJ ? json_get(o, key) : NULL;
    return v && v->type == JSON_STR && v->len ? v->str : NULL;
}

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
    if (!has_str(arr, NULL, s))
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
    iso_day(today - (n_days - 1), cut);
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
    int64_t today = floor_div(now_civil, 86400);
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
        const char *g = truthy_str(&online->items[i], "current_game"), *u = truthy_str(&online->items[i], "username");
        if (g && u) {
            iso_day(today, day);
            PUT(day, g, u);
        }
    }
    for (i = 0; offline && i < offline->len; i++) {
        const json *pl = &offline->items[i], *games = json_get(pl, "games");
        const char *name = truthy_str(pl, "name");
        int ok;
        double m = seen_minutes(pl, &ok);
        if (ok && games && games->type == JSON_ARR && games->len && games->items[0].type == JSON_STR && name) {
            double secs = (double)now_civil - m * 60.0;
            iso_day(floor_div((int64_t)(secs >= 0 ? secs : secs - 1), 86400), day);
            PUT(day, games->items[0].str, name);
        }
    }
#undef PUT
    iso_day(today - 35, cut);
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
        iso_day(today, day);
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
    if (name && name[0] && !truthy_str(names, gid))
        json_set_str(names, gid, name);
}

json *feeds_popularity(const json *online, const json *offline, const json *history, int64_t now_civil)
{
    json *sets = json_new(JSON_OBJ), *names = json_new(JSON_OBJ), *month = NULL, *pop = json_new(JSON_OBJ);
    size_t i, k;
    char who[64];
    for (i = 0; online && online->type == JSON_ARR && i < online->len; i++) {
        const json *u = &online->items[i], *rg = u->type == JSON_OBJ ? json_get(u, "recent_games") : NULL;
        const char *user = truthy_str(u, "username"), *gid = truthy_str(u, "current_game");
        json *order = json_new(JSON_ARR);
        if (!user)
            snprintf(who, sizeof who, "#%lu", (unsigned long)i);
        if (gid) {
            const char *disp = json_get_str(u, "current_game_display", "");
            pop_add(sets, names, gid, "now", user ? user : who, disp);
            set_add(order, gid);
        }
        for (k = 0; rg && rg->type == JSON_ARR && k < rg->len; k++) {
            const char *id = truthy_str(&rg->items[k], "id");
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
        const char *name = truthy_str(pl, "name");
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
        month = history_players(history, floor_div(now_civil, 86400), 30);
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
    char *raw = dupn(a, (size_t)(b - a)), *t, *u;
    size_t n;
    if (!raw)
        return NULL;
    t = strip_tags(raw, "");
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
        if (!(row = dupn(p, (size_t)(end - p))))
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
            static const char *const KEEP[] = {"status", "host", "net", "features"};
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
            snprintf(cover, sizeof cover, COVER_URL, dc->items[0].str);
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
            const char *label = truthy_str(p, "name");
            char *key;
            size_t j, hit = (size_t)-1;
            if (has_str(seen, NULL, gid))
                continue;
            if (!label)
                label = names ? truthy_str(names, gid) : NULL;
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
                    snprintf(cover, sizeof cover, COVER_URL, gid);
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
                snprintf(cover, sizeof cover, COVER_URL, gid);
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

static char *ascii_lower(const char *s)
{
    char *d = dupn(s, strlen(s));
    size_t i;
    for (i = 0; d && d[i]; i++)
        if (!((unsigned char)d[i] & 0x80))
            d[i] = (char)tolower((unsigned char)d[i]);
    return d;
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
    iso_day(floor_div(now_civil, 86400) - (n_days - 1), cut);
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
                if (pl->items[p].type != JSON_STR || !(low = ascii_lower(pl->items[p].str)))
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

/* ============================================== the events calendar */

/* ---- property lines (_props) ---- */

/* re.match(r"([A-Za-z\-]+)((?:;[^:;]+=(?:\"[^\"]*\"|[^:;]*))*):(.*)$", line):
 * the parameters' part as the regex backtracks through it (memo[p] = the
 * colon it ends at from p, -1 none, -2 not worked out yet) */
static long params_from(const char *ln, size_t n, size_t p, long *memo, int depth)
{
    size_t run, k;
    long r;
    if (memo[p] != -2)
        return memo[p];
    r = -1;
    if (depth < 200 && p < n && ln[p] == ';') {
        run = p + 1;
        while (run < n && ln[run] != ':' && ln[run] != ';')
            run++;
        /* key = [^:;]+ greedy: the last '=' first */
        for (k = run; r < 0 && k-- > p + 2;) {
            if (ln[k] != '=')
                continue;
            if (k + 1 < n && ln[k + 1] == '"') {             /* "[^"]*" */
                const char *q = memchr(ln + k + 2, '"', n - k - 2);
                if (q)
                    r = params_from(ln, n, (size_t)(q - ln) + 1, memo, depth + 1);
            }
            if (r < 0)                                       /* [^:;]* to the end of the run */
                r = params_from(ln, n, run, memo, depth + 1);
        }
    }
    if (r < 0 && p < n && ln[p] == ':')
        r = (long)p;
    memo[p] = r;
    return r;
}

typedef struct {
    char name[48];
    char *params;           /* the ";K=V;..." part */
    char *value;
} prop_t;

static void free_props(prop_t *p, size_t n)
{
    size_t i;
    for (i = 0; p && i < n; i++) {
        free(p[i].params);
        free(p[i].value);
    }
    free(p);
}

/* the length of a splitlines() line break at s (0 = none) */
static size_t line_break(const char *s)
{
    unsigned char c = (unsigned char)s[0];
    if (c == '\r')
        return s[1] == '\n' ? 2 : 1;
    if (c == '\n' || c == 0x0B || c == 0x0C || c == 0x1C || c == 0x1D || c == 0x1E)
        return 1;
    if (c == 0xC2 && (unsigned char)s[1] == 0x85)
        return 2;
    if (c == 0xE2 && (unsigned char)s[1] == 0x80 && ((unsigned char)s[2] == 0xA8 || (unsigned char)s[2] == 0xA9))
        return 3;
    return 0;
}

static prop_t *props_of(const char *block, size_t blen, size_t *count)
{
    jbuf u;
    prop_t *out = NULL;
    size_t n = 0, cap = 0, i, start;
    *count = 0;
    jb_init(&u);
    /* re.sub(r"\r?\n[ \t]", "", block) */
    for (i = 0; i < blen;) {
        if (block[i] == '\r' && i + 2 < blen && block[i + 1] == '\n' && (block[i + 2] == ' ' || block[i + 2] == '\t')) {
            i += 3;
            continue;
        }
        if (block[i] == '\n' && i + 1 < blen && (block[i + 1] == ' ' || block[i + 1] == '\t')) {
            i += 2;
            continue;
        }
        jb_add(&u, block + i, 1);
        i++;
    }
    if (u.err || !u.p) {
        jb_free(&u);
        return NULL;
    }
    for (start = 0, i = 0;; ) {
        size_t br = u.p[i] ? line_break(u.p + i) : 0;
        if (u.p[i] && !br) {
            i++;
            continue;
        }
        {
            const char *ln = u.p + start;
            size_t len = i - start, ne = 0;
            while (ne < len && (isalpha((unsigned char)ln[ne]) || ln[ne] == '-') && !((unsigned char)ln[ne] & 0x80))
                ne++;
            if (ne > 0 && ne < sizeof out->name) {
                long *memo = malloc((len + 1) * sizeof *memo), colon;
                size_t k;
                for (k = 0; memo && k <= len; k++)
                    memo[k] = -2;
                colon = memo ? params_from(ln, len, ne, memo, 0) : -1;
                free(memo);
                if (colon >= 0) {
                    if (n == cap) {
                        prop_t *np = realloc(out, (cap = cap ? cap * 2 : 32) * sizeof *out);
                        if (!np)
                            break;
                        out = np;
                    }
                    for (k = 0; k < ne; k++)
                        out[n].name[k] = (char)toupper((unsigned char)ln[k]);
                    out[n].name[ne] = 0;
                    out[n].params = dupn(ln + ne, (size_t)colon - ne);
                    out[n].value = dupn(ln + colon + 1, len - (size_t)colon - 1);
                    n++;
                }
            }
        }
        if (!u.p[i])
            break;
        i += br;
        start = i;
    }
    jb_free(&u);
    *count = n;
    return out;
}

/* the value of parameter key (upper case) of a prop, quotes stripped; NULL if absent.
 * dict(p.split("=", 1) for p in params.split(";")[1:] if "=" in p): the last one wins */
static char *param(const prop_t *p, const char *key)
{
    const char *s = p->params;
    char *found = NULL;
    if (!s || *s != ';')
        return NULL;
    s++;
    for (;;) {
        const char *e = strchr(s, ';'), *eq;
        size_t len = e ? (size_t)(e - s) : strlen(s);
        eq = memchr(s, '=', len);
        if (eq) {
            size_t kl = (size_t)(eq - s), i;
            int same = kl == strlen(key);
            for (i = 0; same && i < kl; i++)
                same = toupper((unsigned char)s[i]) == key[i];
            if (same) {
                const char *v = eq + 1, *ve = s + len;
                while (v < ve && *v == '"')
                    v++;
                while (ve > v && ve[-1] == '"')
                    ve--;
                free(found);
                found = dupn(v, (size_t)(ve - v));
            }
        }
        if (!e)
            break;
        s = e + 1;
    }
    return found;
}

/* _unescape: \\ \; \, \n \N */
static char *ics_unescape(const char *v)
{
    jbuf b;
    size_t i;
    jb_init(&b);
    for (i = 0; v[i]; i++) {
        if (v[i] == '\\' && v[i + 1] && strchr("\\;,nN", v[i + 1])) {
            jb_add(&b, v[i + 1] == 'n' || v[i + 1] == 'N' ? "\n" : v + i + 1, 1);
            i++;
        } else {
            jb_add(&b, v + i, 1);
        }
    }
    return take(&b);
}

/* ---- time zones: the feed's own VTIMEZONE blocks ---- */

typedef struct {
    int from, to;                   /* UTC offsets, seconds */
    int64_t start;                  /* DTSTART, wall clock in 'from' */
    int yearly, month, nth, wd;     /* RRULE:FREQ=YEARLY;BYMONTH=..;BYDAY=nWD */
    int has_until;
    int64_t until;                  /* UTC */
} tz_part;

typedef struct {
    char id[96];
    tz_part part[16];
    size_t nparts;
} tz_zone;

typedef struct {
    tz_zone *z;
    size_t n;
} tz_set;

static const char *const WD[] = {"MO", "TU", "WE", "TH", "FR", "SA", "SU"};

static int wd_of(const char *s)
{
    int i;
    for (i = 0; i < 7; i++)
        if (!strncmp(s, WD[i], 2) && !s[2])
            return i;
    return -1;
}

static int weekday_mon0(int64_t day)        /* 1970-01-01 was a Thursday */
{
    return (int)((day % 7 + 7 + 3) % 7);
}

static int parse_offset(const char *s, int *out)
{
    int sign, h, m, sec = 0;
    size_t n = strlen(s);
    if ((s[0] != '+' && s[0] != '-') || (n != 5 && n != 7))
        return -1;
    sign = s[0] == '-' ? -1 : 1;
    if (!isdigit((unsigned char)s[1]) || !isdigit((unsigned char)s[2]) || !isdigit((unsigned char)s[3]) ||
        !isdigit((unsigned char)s[4]))
        return -1;
    h = (s[1] - '0') * 10 + (s[2] - '0');
    m = (s[3] - '0') * 10 + (s[4] - '0');
    if (n == 7)
        sec = (s[5] - '0') * 10 + (s[6] - '0');
    *out = sign * (h * 3600 + m * 60 + sec);
    return 0;
}

static int two(const char *s)
{
    return isdigit((unsigned char)s[0]) && isdigit((unsigned char)s[1]) ? (s[0] - '0') * 10 + (s[1] - '0') : -1;
}

static int date_ok(int y, int m, int d)
{
    static const int md[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int leap = (y % 4 == 0 && y % 100) || y % 400 == 0;
    return y >= 1 && y <= 9999 && m >= 1 && m <= 12 && d >= 1 && d <= md[m - 1] - (m == 2 && !leap);
}

/* YYYYMMDD[THHMMSS] (exactly) -> wall seconds; -1 = not that */
static int basic_time(const char *s, size_t n, int with_time, int64_t *out)
{
    size_t i;
    int y, mo, d, h = 0, mi = 0, se = 0;
    if (n != (with_time ? 15u : 8u))
        return -1;
    for (i = 0; i < n; i++)
        if (!(i == 8 && with_time ? s[i] == 'T' : isdigit((unsigned char)s[i])))
            return -1;
    y = two(s) * 100 + two(s + 2);
    mo = two(s + 4);
    d = two(s + 6);
    if (with_time) {
        h = two(s + 9);
        mi = two(s + 11);
        se = two(s + 13);
    }
    if (!date_ok(y, mo, d) || h > 23 || mi > 59 || se > 59)
        return -1;
    *out = days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + se;
    return 0;
}

static void parse_zones(const char *ics, tz_set *zs)
{
    const char *p = ics;
    zs->z = NULL;
    zs->n = 0;
    while ((p = strstr(p, "BEGIN:VTIMEZONE")) != NULL) {
        const char *e = strstr(p, "END:VTIMEZONE");
        size_t np, i;
        prop_t *pr;
        tz_zone z;
        tz_part *cur = NULL;
        if (!e)
            break;
        memset(&z, 0, sizeof z);
        pr = props_of(p, (size_t)(e - p), &np);
        for (i = 0; pr && i < np; i++) {
            const char *v = pr[i].value;
            if (!strcmp(pr[i].name, "TZID") && !cur) {
                snprintf(z.id, sizeof z.id, "%s", v);
            } else if (!strcmp(pr[i].name, "BEGIN") && (!strcmp(v, "STANDARD") || !strcmp(v, "DAYLIGHT"))) {
                cur = z.nparts < 16 ? &z.part[z.nparts++] : NULL;
                if (cur)
                    memset(cur, 0, sizeof *cur);
            } else if (!strcmp(pr[i].name, "END")) {
                cur = NULL;
            } else if (cur && !strcmp(pr[i].name, "TZOFFSETFROM")) {
                parse_offset(v, &cur->from);
            } else if (cur && !strcmp(pr[i].name, "TZOFFSETTO")) {
                parse_offset(v, &cur->to);
            } else if (cur && !strcmp(pr[i].name, "DTSTART")) {
                basic_time(v, strlen(v), 1, &cur->start);
            } else if (cur && !strcmp(pr[i].name, "RRULE")) {
                const char *q = v;
                cur->nth = 1;
                while (*q) {
                    const char *semi = strchr(q, ';');
                    size_t len = semi ? (size_t)(semi - q) : strlen(q);
                    char part[64];
                    snprintf(part, sizeof part, "%.*s", (int)(len < 63 ? len : 63), q);
                    if (!strcmp(part, "FREQ=YEARLY")) {
                        cur->yearly = 1;
                    } else if (!strncmp(part, "BYMONTH=", 8)) {
                        cur->month = atoi(part + 8);
                    } else if (!strncmp(part, "BYDAY=", 6)) {
                        char *d = part + 6;
                        size_t dl = strlen(d);
                        if (dl >= 2) {
                            cur->wd = wd_of(d + dl - 2);
                            d[dl - 2] = 0;
                            cur->nth = d[0] ? atoi(d) : 1;
                        }
                    } else if (!strncmp(part, "UNTIL=", 6)) {
                        int64_t u;
                        size_t ul = strlen(part + 6);
                        if (ul == 16 && part[6 + 15] == 'Z' && basic_time(part + 6, 15, 1, &u) == 0) {
                            cur->has_until = 1;
                            cur->until = u;
                        }
                    }
                    q += len + (semi ? 1 : 0);
                }
                if (cur->month < 1 || cur->month > 12 || cur->wd < 0 || !cur->nth)
                    cur->yearly = 0;
            }
        }
        free_props(pr, np);
        if (z.id[0]) {
            tz_zone *nz = realloc(zs->z, (zs->n + 1) * sizeof *nz);
            if (nz) {
                zs->z = nz;
                zs->z[zs->n++] = z;
            }
        }
        p = e;
    }
}

static int zone_index(const tz_set *zs, const char *id)
{
    size_t i;
    for (i = 0; id && i < zs->n; i++)
        if (!strcmp(zs->z[i].id, id))
            return (int)i;
    return -1;
}

typedef struct {
    int64_t utc;
    int from, to;
} transition;

static int trans_cmp(const void *a, const void *b)
{
    const transition *x = a, *y = b;
    return x->utc < y->utc ? -1 : x->utc > y->utc;
}

/* wall clock -> UTC as zoneinfo does with fold=0: a transition counts from
 * its UTC instant + the larger of the two offsets (gap: the old offset;
 * overlap: the first time round) */
static int64_t zone_utc(const tz_zone *z, int64_t wall)
{
    transition t[64];
    size_t nt = 0, i;
    int y, m, d, yy, off;
    civil_from_days(floor_div(wall, 86400), &y, &m, &d);
    for (i = 0; i < z->nparts; i++) {
        const tz_part *p = &z->part[i];
        if (!p->yearly) {
            if (nt < 64)
                t[nt++] = (transition){p->start - p->from, p->from, p->to};
            continue;
        }
        for (yy = y - 1; yy <= y + 1 && nt < 64; yy++) {
            int64_t day, at;
            int tod = (int)(p->start - floor_div(p->start, 86400) * 86400);
            if (p->nth > 0) {
                day = days_from_civil(yy, p->month, 1);
                day += (p->wd - weekday_mon0(day) + 7) % 7 + 7 * (p->nth - 1);
            } else {
                int ny = p->month == 12 ? yy + 1 : yy, nm = p->month == 12 ? 1 : p->month + 1;
                day = days_from_civil(ny, nm, 1) - 1;
                day -= (weekday_mon0(day) - p->wd + 7) % 7 + 7 * (-p->nth - 1);
            }
            at = day * 86400 + tod;
            if (at < p->start || (p->has_until && at - p->from > p->until))
                continue;
            t[nt++] = (transition){at - p->from, p->from, p->to};
        }
    }
    if (!nt)
        return wall;
    qsort(t, nt, sizeof *t, trans_cmp);
    off = t[0].from;
    for (i = 0; i < nt; i++)
        if (t[i].utc + (t[i].from > t[i].to ? t[i].from : t[i].to) <= wall)
            off = t[i].to;
    return wall - off;
}

/* a time from the feed: wall clock + zone (-1 = UTC) */
typedef struct {
    int64_t wall;
    int tz;
} dtv;

static int64_t dt_utc(const tz_set *zs, dtv v)
{
    return v.tz < 0 ? v.wall : zone_utc(&zs->z[v.tz], v.wall);
}

/* parse_dt -> 0 (all_day set), -1 with err */
static int parse_dt(const char *value_in, const char *value_param, const char *tzid, const tz_set *zs, dtv *out,
                    int *all_day, char *err, size_t errcap)
{
    char *v = dupn(value_in, strlen(value_in));
    size_t n, w;
    int r = -1, all = 0, i, only_digits = 1;
    if (!v) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    py_strip(v);
    n = strlen(v);
    for (i = 0; i < (int)n; i++)
        if (!isdigit((unsigned char)v[i]))
            only_digits = 0;
    if ((value_param && !strcmp(value_param, "DATE")) || (n == 8 && only_digits)) {
        all = 1;
        r = basic_time(v, n < 8 ? n : 8, 0, &out->wall);
        if (n < 8)
            r = -1;
        out->tz = -1;
    } else {
        w = n;
        while (w && v[w - 1] == 'Z')
            w--;
        r = basic_time(v, w < 15 ? w : 15, 1, &out->wall);
        if (w < 15)
            r = -1;
        out->tz = n && v[n - 1] == 'Z' ? -1 : zone_index(zs, tzid);
    }
    if (r < 0)
        snprintf(err, errcap, "time data '%.40s' does not match format", v);
    if (all_day)
        *all_day = all;
    free(v);
    return r;
}

/* ---- events ---- */

typedef struct {
    int has_start, has_end, has_rec;
    dtv start, end, rec;
    int start_all;
    dtv *ex;
    size_t nex;
    char *summary, *location, *description, *uid, *status, *rrule;
} vev;

static void vev_free(vev *e)
{
    free(e->ex);
    free(e->summary);
    free(e->location);
    free(e->description);
    free(e->uid);
    free(e->status);
    free(e->rrule);
}

static char *opt_strip(const char *s)
{
    char *d = dupn(s ? s : "", strlen(s ? s : ""));
    return d ? py_strip(d) : NULL;
}

/* int() of a str: whitespace, a sign, digits with single '_' between */
static int py_int(const char *s, long *out)
{
    long v = 0;
    int neg = 0, any = 0;
    size_t k;
    while ((k = space_at(s, 0)) != 0)
        s += k;
    if (*s == '+' || *s == '-')
        neg = *s++ == '-';
    while (isdigit((unsigned char)*s) || (*s == '_' && any && isdigit((unsigned char)s[1]))) {
        if (*s != '_') {
            if (v < 100000000)
                v = v * 10 + (*s - '0');
            any = 1;
        }
        s++;
    }
    while ((k = space_at(s, 0)) != 0)
        s += k;
    if (!any || *s)
        return -1;
    *out = neg ? -v : v;
    return 0;
}

/* RRULE "K=V;..." -> V of key (last wins); NULL if absent */
static char *rule_get(const char *rule, const char *key)
{
    const char *s = rule;
    char *found = NULL;
    size_t kl = strlen(key);
    for (;;) {
        const char *e = strchr(s, ';');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        const char *eq = memchr(s, '=', len);
        if (eq && (size_t)(eq - s) == kl && !strncmp(s, key, kl)) {
            free(found);
            found = dupn(eq + 1, len - kl - 1);
        }
        if (!e)
            break;
        s = e + 1;
    }
    return found;
}

typedef struct {
    dtv *t;
    size_t n, cap;
} occ_list;

static int occ_push(occ_list *o, dtv v)
{
    if (o->n == o->cap) {
        dtv *nt = realloc(o->t, (o->cap = o->cap ? o->cap * 2 : 64) * sizeof *nt);
        if (!nt)
            return -1;
        o->t = nt;
    }
    o->t[o->n++] = v;
    return 0;
}

/* _occurrences: the start times of a recurring event (WEEKLY, DAILY; else just the first) */
static int occurrences(const tz_set *zs, dtv start, const char *rrule, int64_t window_end, occ_list *out,
                       char *err, size_t errcap)
{
    char *freq = rule_get(rrule, "FREQ"), *iv = rule_get(rrule, "INTERVAL"), *cnt = rule_get(rrule, "COUNT"),
         *until_s = rule_get(rrule, "UNTIL"), *byday = rule_get(rrule, "BYDAY"), *wkst_s = rule_get(rrule, "WKST");
    long interval = 1, count = 0, n = 0;
    int has_until = 0, has_count = 0, r = 0;
    int64_t until = 0;
    if (iv && iv[0] && py_int(iv, &interval) < 0) {
        snprintf(err, errcap, "invalid literal for int() with base 10: '%.20s'", iv);
        r = -1;
    }
    if (!r && cnt && cnt[0]) {
        if (py_int(cnt, &count) < 0) {
            snprintf(err, errcap, "invalid literal for int() with base 10: '%.20s'", cnt);
            r = -1;
        }
        has_count = 1;
    }
    if (!r && interval < 1)
        interval = 1;               /* Python would loop forever on these */
    if (!r && until_s && until_s[0]) {
        dtv u;
        size_t ul = strlen(until_s);
        if (parse_dt(until_s, NULL, NULL, zs, &u, NULL, err, errcap) < 0) {
            r = -1;
        } else {
            if (until_s[ul - 1] != 'Z' && ul > 8)
                u.tz = start.tz;
            if (ul == 8) {
                u.tz = start.tz;
                u.wall += 86400;
            }
            until = dt_utc(zs, u);
            has_until = 1;
        }
    }
    if (!r && freq && !strcmp(freq, "WEEKLY")) {
        int days[64], nd = 0, wkst = 0, i, j;
        int64_t local = start.wall, week0;
        long w;
        if (wkst_s) {
            wkst = wd_of(wkst_s);
            if (wkst < 0)
                wkst = 0;
        }
        if (byday) {
            const char *q = byday;
            for (;;) {
                const char *c = strchr(q, ',');
                size_t len = c ? (size_t)(c - q) : strlen(q);
                if (len >= 2 && nd < 64) {
                    char d2[3] = {q[len - 2], q[len - 1], 0};
                    int wd = wd_of(d2);
                    if (wd >= 0)
                        days[nd++] = wd;
                }
                if (!c)
                    break;
                q = c + 1;
            }
        }
        if (!nd)
            days[nd++] = weekday_mon0(floor_div(local, 86400));
        /* sorted(days), then sorted by (d - wkst) % 7 (stable) */
        for (i = 1; i < nd; i++)
            for (j = i; j > 0 && days[j - 1] > days[j]; j--) {
                int t = days[j];
                days[j] = days[j - 1];
                days[j - 1] = t;
            }
        for (i = 1; i < nd; i++)
            for (j = i; j > 0 && (days[j - 1] - wkst + 7) % 7 > (days[j] - wkst + 7) % 7; j--) {
                int t = days[j];
                days[j] = days[j - 1];
                days[j - 1] = t;
            }
        week0 = local - (int64_t)((weekday_mon0(floor_div(local, 86400)) - wkst + 7) % 7) * 86400;
        for (w = 0;; w++) {
            int64_t base = week0 + (int64_t)w * interval * 7 * 86400;
            for (i = 0; i < nd; i++) {
                dtv t = {base + (int64_t)((days[i] - wkst + 7) % 7) * 86400, start.tz};
                int64_t tu;
                if (t.wall < local)
                    continue;
                tu = dt_utc(zs, t);
                if ((has_until && tu > until) || (has_count && n >= count) || tu > window_end)
                    goto done;
                n++;
                if (occ_push(out, t) < 0)
                    goto done;
            }
        }
    } else if (!r && freq && !strcmp(freq, "DAILY")) {
        dtv t = start;
        for (;;) {
            int64_t tu = dt_utc(zs, t);
            if ((has_until && tu > until) || (has_count && n >= count) || tu > window_end)
                break;
            n++;
            if (occ_push(out, t) < 0)
                break;
            t.wall += (int64_t)interval * 86400;
        }
    } else if (!r) {
        occ_push(out, start);
    }
done:
    free(freq);
    free(iv);
    free(cnt);
    free(until_s);
    free(byday);
    free(wkst_s);
    return r;
}

/* ---- descriptions: clean_about ---- */

static int ci_eq(const char *s, const char *w)
{
    for (; *w; s++, w++)
        if (tolower((unsigned char)*s) != *w)
            return 0;
    return 1;
}

static const char *ci_find(const char *s, const char *w)
{
    for (; *s; s++)
        if (ci_eq(s, w))
            return s;
    return NULL;
}

static int hexv(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* urllib.parse.unquote_plus (UTF-8, errors replaced) */
static char *unquote_plus(const char *s, size_t n)
{
    jbuf b;
    size_t i;
    char *raw, *r;
    jb_init(&b);
    for (i = 0; i < n; i++) {
        if (s[i] == '+') {
            jb_add(&b, " ", 1);
        } else if (s[i] == '%' && i + 2 < n && hexv(s[i + 1]) >= 0 && hexv(s[i + 2]) >= 0) {
            char c = (char)(hexv(s[i + 1]) * 16 + hexv(s[i + 2]));
            jb_add(&b, &c, 1);
            i += 2;
        } else {
            jb_add(&b, s + i, 1);
        }
    }
    if (!(raw = take(&b)))
        return NULL;
    r = feeds_utf8(raw, strlen(raw));
    free(raw);
    return r;
}

/* Google's redirect links (www.google.com/url?q=...) -> the real address */
static char *unwrap_google(const char *url)
{
    const char *p = url, *colon = strchr(url, ':'), *net, *path, *q, *end;
    size_t i;
    if (colon && colon > url && isalpha((unsigned char)url[0])) {
        for (i = 0; url + i < colon; i++)
            if (!(isalnum((unsigned char)url[i]) || url[i] == '+' || url[i] == '-' || url[i] == '.'))
                break;
        if (url + i == colon)
            p = colon + 1;
    }
    if (strncmp(p, "//", 2))
        return NULL;
    net = p + 2;
    path = net + strcspn(net, "/?#");
    {
        /* netloc.endswith("google.com") */
        size_t nl = (size_t)(path - net);
        if (nl < 10 || strncmp(path - 10, "google.com", 10))
            return NULL;
    }
    q = path + strcspn(path, "?#");
    {
        /* urlparse splits ";params" off the last path segment */
        const char *seg = path, *s;
        size_t plen = (size_t)(q - path);
        for (s = path; s < q; s++)
            if (*s == '/')
                seg = s;
        s = memchr(seg, ';', (size_t)(q - seg));
        if (s)
            plen = (size_t)(s - path);
        if (plen != 4 || strncmp(path, "/url", 4))
            return NULL;
    }
    if (*q != '?')
        return NULL;
    q++;
    end = q + strcspn(q, "#");
    while (q < end) {
        const char *amp = memchr(q, '&', (size_t)(end - q)), *fe = amp ? amp : end, *eq = memchr(q, '=', (size_t)(fe - q));
        if (eq && eq + 1 < fe) {
            char *name = unquote_plus(q, (size_t)(eq - q));
            int is_q = name && !strcmp(name, "q");
            free(name);
            if (is_q)
                return unquote_plus(eq + 1, (size_t)(fe - eq - 1));
        }
        q = amp ? amp + 1 : end;
    }
    return NULL;
}

static int has_link(const json *links, const char *url)
{
    return has_str(links, "url", url);
}

static void add_link(json *links, const char *text, const char *url)
{
    json *l;
    if (has_link(links, url))
        return;
    l = json_new(JSON_OBJ);
    json_set_str(l, "text", text);
    json_set_str(l, "url", url);
    json_push(links, l);
}

static int starts_http(const char *s)
{
    return !strncmp(s, "http://", 7) || !strncmp(s, "https://", 8);
}

static char *rstrip_chars(char *s, const char *chars)
{
    size_t n = strlen(s);
    while (n && strchr(chars, s[n - 1]))
        n--;
    s[n] = 0;
    return s;
}

/* (?is)<a\s[^>]*href=["']([^"']+)["'][^>]*>(.*?)</a> at s; 0 = no */
static int anchor_at(const char *s, size_t *u0, size_t *u1, size_t *t0, size_t *t1, size_t *end)
{
    size_t ws, k, gt;
    const char *gtp;
    if (!ci_eq(s, "<a") || !(ws = space_at(s, 2)))
        return 0;
    gtp = strchr(s + 2 + ws, '>');
    gt = gtp ? (size_t)(gtp - s) : strlen(s);
    for (k = gt; k-- > 2 + ws;) {
        size_t v, c;
        const char *g2, *close;
        if (k + 5 > gt || !ci_eq(s + k, "href="))
            continue;
        if (s[k + 5] != '"' && s[k + 5] != '\'')
            continue;
        v = k + 6;
        c = v;
        while (s[c] && s[c] != '"' && s[c] != '\'')
            c++;
        if (c == v || !s[c])
            continue;
        g2 = strchr(s + c + 1, '>');
        if (!g2)
            continue;
        close = ci_find(g2 + 1, "</a>");
        if (!close)
            continue;
        *u0 = v;
        *u1 = c;
        *t0 = (size_t)(g2 + 1 - s);
        *t1 = (size_t)(close - s);
        *end = *t1 + 4;
        return 1;
    }
    return 0;
}

json *feeds_clean_about(const char *text)
{
    json *links = json_new(JSON_ARR), *r = json_new(JSON_OBJ);
    jbuf b;
    size_t i;
    char *t1, *t2, *t3, *t4;
    jb_init(&b);
    /* links */
    for (i = 0; text && text[i];) {
        size_t u0, u1, x0, x1, end;
        if (text[i] == '<' && anchor_at(text + i, &u0, &u1, &x0, &x1, &end)) {
            char *url = feeds_unescape(text + i + u0, u1 - u0), *g = url ? unwrap_google(url) : NULL;
            char *inner = dupn(text + i + x0, x1 - x0), *nt = inner ? strip_tags(inner, "") : NULL;
            char *label = nt ? feeds_unescape(nt, strlen(nt)) : NULL;
            free(inner);
            free(nt);
            if (g) {
                free(url);
                url = g;
            }
            if (url && label) {
                py_strip(label);
                if (!label[0]) {
                    free(label);
                    label = dupn(url, strlen(url));
                }
            }
            if (url && label) {
                if (!starts_http(url)) {
                    jb_puts(&b, label);
                } else {
                    char *lu = dupn(label, strlen(label)), *uu = dupn(url, strlen(url));
                    add_link(links, label, url);
                    if (lu && uu && (!strcmp(rstrip_chars(lu, "/"), rstrip_chars(uu, "/")) || !strncmp(label, "http", 4)))
                        jb_puts(&b, url);
                    else
                        jb_printf(&b, "%s (%s)", label, url);
                    free(lu);
                    free(uu);
                }
            }
            free(url);
            free(label);
            i += end;
            continue;
        }
        jb_add(&b, text + i, 1);
        i++;
    }
    if (!(t1 = take(&b))) {
        json_free(links);
        json_free(r);
        return NULL;
    }
    /* (?i)<br\s*\/?>|</p>|</div>|</li> -> newline */
    jb_init(&b);
    for (i = 0; t1[i];) {
        if (t1[i] == '<') {
            size_t k = 0, sp;
            if (ci_eq(t1 + i, "<br")) {
                k = 3;
                while ((sp = space_at(t1, i + k)) != 0)
                    k += sp;
                if (t1[i + k] == '/')
                    k++;
                k = t1[i + k] == '>' ? k + 1 : 0;
            }
            if (!k && ci_eq(t1 + i, "</p>"))
                k = 4;
            if (!k && ci_eq(t1 + i, "</div>"))
                k = 6;
            if (!k && ci_eq(t1 + i, "</li>"))
                k = 5;
            if (k) {
                jb_add(&b, "\n", 1);
                i += k;
                continue;
            }
        }
        jb_add(&b, t1 + i, 1);
        i++;
    }
    free(t1);
    t1 = take(&b);
    t2 = t1 ? strip_tags(t1, "") : NULL;
    free(t1);
    t3 = t2 ? feeds_unescape(t2, strlen(t2)) : NULL;
    free(t2);
    if (!t3) {
        json_free(links);
        json_free(r);
        return NULL;
    }
    /* .replace("\xa0", " ") */
    jb_init(&b);
    for (i = 0; t3[i];) {
        if ((unsigned char)t3[i] == 0xC2 && (unsigned char)t3[i + 1] == 0xA0) {
            jb_add(&b, " ", 1);
            i += 2;
        } else {
            jb_add(&b, t3 + i, 1);
            i++;
        }
    }
    free(t3);
    if (!(t3 = take(&b))) {
        json_free(links);
        json_free(r);
        return NULL;
    }
    /* bare addresses: https?://[^\s<>"']+ */
    for (i = 0; t3[i];) {
        size_t k = 0;
        if (!strncmp(t3 + i, "http://", 7))
            k = 7;
        else if (!strncmp(t3 + i, "https://", 8))
            k = 8;
        if (k) {
            size_t e = i + k;
            while (t3[e] && !space_at(t3, e) && !strchr("<>\"'", t3[e]))
                e++;
            if (e > i + k) {
                char *url = dupn(t3 + i, e - i);
                if (url) {
                    rstrip_chars(url, ".,)");
                    add_link(links, url, url);
                }
                free(url);
                i = e;
                continue;
            }
        }
        i++;
    }
    /* re.sub(r"\n\s*\n+", "\n", t) */
    jb_init(&b);
    for (i = 0; t3[i];) {
        if (t3[i] == '\n') {
            size_t k = i + 1, last = 0, sp;
            while ((sp = space_at(t3, k)) != 0) {
                if (t3[k] == '\n')
                    last = k;
                k += sp;
            }
            if (last) {
                jb_add(&b, "\n", 1);
                i = last + 1;
                continue;
            }
        }
        jb_add(&b, t3 + i, 1);
        i++;
    }
    free(t3);
    t4 = take(&b);
    /* re.sub(r"[ \t]+", " ", t).strip() */
    jb_init(&b);
    for (i = 0; t4 && t4[i];) {
        if (t4[i] == ' ' || t4[i] == '\t') {
            while (t4[i] == ' ' || t4[i] == '\t')
                i++;
            jb_add(&b, " ", 1);
        } else {
            jb_add(&b, t4 + i, 1);
            i++;
        }
    }
    free(t4);
    t4 = take(&b);
    set_owned_str(r, "about", t4 ? py_strip(t4) : NULL);
    json_set(r, "links", links);
    return r;
}

static void iso_utc(int64_t t, char out[40])
{
    int y, m, d;
    int64_t day = floor_div(t, 86400), s = t - day * 86400;
    civil_from_days(day, &y, &m, &d);
    snprintf(out, 40, "%04d-%02d-%02dT%02d:%02d:%02d+00:00", y, m, d, (int)(s / 3600), (int)(s / 60 % 60),
             (int)(s % 60));
}

typedef struct {
    char start[40];
    size_t idx;
    json *ev;
} found_t;

static int found_cmp(const void *a, const void *b)
{
    const found_t *x = a, *y = b;
    int c = strcmp(x->start, y->start);
    return c ? c : (x->idx < y->idx ? -1 : x->idx > y->idx);
}

typedef struct {
    found_t *f;
    size_t n, cap;
    int64_t start, end;
} found_list;

static void add_event(found_list *fl, const tz_set *zs, const vev *ev, dtv s, dtv e, int repeat, int tba)
{
    int64_t su = dt_utc(zs, s), eu = dt_utc(zs, e);
    json *o, *about;
    char *title, *where;
    if (ev->status) {
        char *up = dupn(ev->status, strlen(ev->status));
        size_t i;
        int cancelled;
        for (i = 0; up && up[i]; i++)
            up[i] = (char)toupper((unsigned char)up[i]);
        cancelled = up && !strcmp(up, "CANCELLED");
        free(up);
        if (cancelled)
            return;
    }
    if (eu <= fl->start || su >= fl->end)
        return;
    if (fl->n == fl->cap) {
        found_t *nf = realloc(fl->f, (fl->cap = fl->cap ? fl->cap * 2 : 32) * sizeof *nf);
        if (!nf)
            return;
        fl->f = nf;
    }
    o = json_new(JSON_OBJ);
    about = feeds_clean_about(ev->description ? ev->description : "");
    iso_utc(su, fl->f[fl->n].start);
    json_set_str(o, "start", fl->f[fl->n].start);
    {
        char iso[40];
        iso_utc(eu, iso);
        json_set_str(o, "end", iso);
    }
    json_set_bool(o, "all_day", ev->start_all);
    title = opt_strip(ev->summary);
    where = opt_strip(ev->location);
    set_owned_str(o, "title", title);
    set_owned_str(o, "where", where);
    json_set_str(o, "about", about ? json_get_str(about, "about", "") : "");
    json_set(o, "links", about && json_get(about, "links") ? json_copy(json_get(about, "links")) : json_new(JSON_ARR));
    json_set_bool(o, "repeat", repeat);
    json_set_bool(o, "tba", tba);
    json_free(about);
    fl->f[fl->n].idx = fl->n;
    fl->f[fl->n].ev = o;
    fl->n++;
}

/* aware datetime subtraction: same zone -> wall clocks, else instants */
static int64_t dt_diff(const tz_set *zs, dtv a, dtv b)
{
    return a.tz == b.tz ? a.wall - b.wall : dt_utc(zs, a) - dt_utc(zs, b);
}

json *feeds_parse_events(const char *ics, int64_t start, int64_t end, char *err, size_t errcap)
{
    tz_set zs;
    vev *evs = NULL;
    size_t nev = 0, i, j;
    const char *p = ics;
    found_list fl;
    json *out = NULL;
    int failed = 0;
    memset(&fl, 0, sizeof fl);
    fl.start = start;
    fl.end = end;
    parse_zones(ics, &zs);
    /* BEGIN:VEVENT\r?\n(.*?)END:VEVENT */
    while (!failed && (p = strstr(p, "BEGIN:VEVENT")) != NULL) {
        const char *body = p + 12, *e;
        size_t np, k;
        prop_t *pr;
        vev ev;
        if (*body == '\r')
            body++;
        if (*body != '\n') {
            p++;
            continue;
        }
        body++;
        if (!(e = strstr(body, "END:VEVENT")))
            break;
        memset(&ev, 0, sizeof ev);
        pr = props_of(body, (size_t)(e - body), &np);
        for (k = 0; pr && k < np && !failed; k++) {
            const char *nm = pr[k].name;
            if (!strcmp(nm, "DTSTART") || !strcmp(nm, "DTEND") || !strcmp(nm, "RECURRENCE-ID")) {
                char *vp = param(&pr[k], "VALUE"), *tzid = param(&pr[k], "TZID");
                dtv d;
                int all;
                if (parse_dt(pr[k].value, vp, tzid, &zs, &d, &all, err, errcap) < 0) {
                    failed = 1;
                } else if (nm[1] == 'T' && nm[2] == 'S') {
                    ev.start = d, ev.has_start = 1, ev.start_all = all;
                } else if (nm[1] == 'T') {
                    ev.end = d, ev.has_end = 1;
                } else {
                    ev.rec = d, ev.has_rec = 1;
                }
                free(vp);
                free(tzid);
            } else if (!strcmp(nm, "EXDATE")) {
                char *vp = param(&pr[k], "VALUE"), *tzid = param(&pr[k], "TZID");
                const char *v = pr[k].value;
                for (;;) {
                    const char *c = strchr(v, ',');
                    char *one = dupn(v, c ? (size_t)(c - v) : strlen(v));
                    dtv d;
                    if (!one || parse_dt(one, vp, tzid, &zs, &d, NULL, err, errcap) < 0) {
                        failed = 1;
                    } else {
                        dtv *nx = realloc(ev.ex, (ev.nex + 1) * sizeof *nx);
                        if (nx) {
                            ev.ex = nx;
                            ev.ex[ev.nex++] = d;
                        }
                    }
                    free(one);
                    if (!c || failed)
                        break;
                    v = c + 1;
                }
                free(vp);
                free(tzid);
            } else {
                char **slot = !strcmp(nm, "SUMMARY") ? &ev.summary : !strcmp(nm, "LOCATION") ? &ev.location :
                              !strcmp(nm, "DESCRIPTION") ? &ev.description : !strcmp(nm, "UID") ? &ev.uid :
                              !strcmp(nm, "STATUS") ? &ev.status : !strcmp(nm, "RRULE") ? &ev.rrule : NULL;
                if (slot) {
                    free(*slot);
                    *slot = !strcmp(nm, "RRULE") ? dupn(pr[k].value, strlen(pr[k].value)) : ics_unescape(pr[k].value);
                }
            }
        }
        free_props(pr, np);
        p = e + 10;
        if (failed || !ev.has_start) {
            vev_free(&ev);
            continue;
        }
        if (!ev.has_end) {
            ev.end = ev.start;
            ev.end.wall += ev.start_all ? 86400 : 3600;
            ev.has_end = 1;
        }
        {
            vev *ne = realloc(evs, (nev + 1) * sizeof *ne);
            if (!ne) {
                vev_free(&ev);
                break;
            }
            evs = ne;
            evs[nev++] = ev;
        }
    }
    if (!failed) {
        /* singles, series (by UID, the last one kept in the first one's place), overrides (by UID + RECURRENCE-ID) */
        size_t *series = calloc(nev + 1, sizeof *series), ns = 0;
        size_t *ovr = calloc(nev + 1, sizeof *ovr), no = 0;     /* overrides in dict order */
        for (i = 0; series && ovr && i < nev; i++) {
            const char *uid = evs[i].uid ? evs[i].uid : "";
            if (evs[i].has_rec) {
                int64_t rec = dt_utc(&zs, evs[i].rec);
                for (j = 0; j < no; j++) {
                    const char *u2 = evs[ovr[j]].uid ? evs[ovr[j]].uid : "";
                    if (!strcmp(u2, uid) && dt_utc(&zs, evs[ovr[j]].rec) == rec)
                        break;
                }
                if (j < no) {
                    ovr[j] = i;
                } else {
                    /* new key: after the last one with this UID (dict of dicts: grouped by UID) */
                    size_t at = no, q;
                    for (q = 0; q < no; q++) {
                        const char *u2 = evs[ovr[q]].uid ? evs[ovr[q]].uid : "";
                        if (!strcmp(u2, uid))
                            at = q + 1;
                    }
                    memmove(ovr + at + 1, ovr + at, (no - at) * sizeof *ovr);
                    ovr[at] = i;
                    no++;
                }
            } else if (evs[i].rrule) {
                for (j = 0; j < ns; j++) {
                    const char *u2 = evs[series[j]].uid ? evs[series[j]].uid : "";
                    if (!strcmp(u2, uid))
                        break;
                }
                if (j < ns)
                    series[j] = i;
                else
                    series[ns++] = i;
            } else {
                add_event(&fl, &zs, &evs[i], evs[i].start, evs[i].end, 0, 0);
            }
        }
        for (j = 0; series && ovr && j < ns && !failed; j++) {
            const vev *ev = &evs[series[j]];
            const char *uid = ev->uid ? ev->uid : "";
            int64_t len = dt_diff(&zs, ev->end, ev->start);
            int renamed = 0;
            occ_list occ = {0};
            char *sum0 = opt_strip(ev->summary);
            size_t k, q;
            for (q = 0; q < no; q++) {
                const vev *o = &evs[ovr[q]];
                if (!strcmp(o->uid ? o->uid : "", uid)) {
                    char *s2 = opt_strip(o->summary);
                    if (s2 && sum0 && strcmp(s2, sum0))
                        renamed = 1;
                    free(s2);
                }
            }
            free(sum0);
            if (occurrences(&zs, ev->start, ev->rrule, end, &occ, err, errcap) < 0)
                failed = 1;
            for (k = 0; !failed && k < occ.n; k++) {
                int64_t tu = dt_utc(&zs, occ.t[k]);
                int skip = 0;
                size_t x;
                for (x = 0; x < ev->nex && !skip; x++)
                    skip = dt_utc(&zs, ev->ex[x]) == tu;
                for (q = 0; q < no && !skip; q++) {
                    const vev *o = &evs[ovr[q]];
                    skip = !strcmp(o->uid ? o->uid : "", uid) && dt_utc(&zs, o->rec) == tu;
                }
                if (!skip) {
                    dtv e2 = occ.t[k];
                    e2.wall += len;
                    add_event(&fl, &zs, ev, occ.t[k], e2, 1, renamed);
                }
            }
            free(occ.t);
        }
        for (j = 0; ovr && j < no && !failed; j++)
            add_event(&fl, &zs, &evs[ovr[j]], evs[ovr[j]].start, evs[ovr[j]].end, 0, 0);
        free(series);
        free(ovr);
    }
    if (!failed) {
        out = json_new(JSON_ARR);
        if (fl.n)
            qsort(fl.f, fl.n, sizeof *fl.f, found_cmp);
        for (i = 0; i < fl.n; i++)
            json_push(out, fl.f[i].ev);
    } else {
        for (i = 0; i < fl.n; i++)
            json_free(fl.f[i].ev);
    }
    free(fl.f);
    for (i = 0; i < nev; i++)
        vev_free(&evs[i]);
    free(evs);
    free(zs.z);
    return out;
}

/* event_game: the game an event is about */
json *feeds_event_game(const char *title, const json *games, const char *about)
{
    const char *colon = strchr(title ? title : "", ':');
    char *key = feeds_norm(colon ? colon + 1 : (title ? title : "")), *text = feeds_norm(about ? about : "");
    char **nk = NULL;
    const char **nid = NULL;
    size_t nn = 0, i, k, kl;
    json *r = NULL;
    for (i = 0; games && games->type == JSON_ARR && i < games->len; i++) {
        const json *g = &games->items[i], *aka = json_get(g, "aka");
        const char *id = json_get_str(g, "id", NULL);
        size_t na = aka && aka->type == JSON_ARR ? aka->len : 0;
        for (k = 0; id && k <= na; k++) {
            const char *n = k == 0 ? json_get_str(g, "name", "") : (aka->items[k - 1].type == JSON_STR ? aka->items[k - 1].str : NULL);
            char **a;
            const char **b;
            if (!n)
                continue;
            a = realloc(nk, (nn + 1) * sizeof *nk);
            if (a)
                nk = a;
            b = realloc((void *)nid, (nn + 1) * sizeof *nid);
            if (b)
                nid = b;
            if (!a || !b)
                break;
            nk[nn] = feeds_norm(n);
            nid[nn++] = id;
        }
    }
    kl = key ? strlen(key) : 0;
    if (key && kl >= 3) {
        for (i = 0; i < nn && !r; i++)
            if (nk[i] && !strcmp(nk[i], key))
                r = json_new_str(nid[i]);
        for (i = 0; kl >= 5 && i < nn && !r; i++)
            if (nk[i] && nk[i][0] && (strstr(nk[i], key) || strstr(key, nk[i])))
                r = json_new_str(nid[i]);
    }
    if (!r && text) {
        /* max((len(k), gid)) over names of 6+ characters found in the text */
        size_t best = 0;
        const char *best_id = NULL;
        for (i = 0; i < nn; i++) {
            size_t l = nk[i] ? strlen(nk[i]) : 0;
            if (l >= 6 && strstr(text, nk[i]) && (l > best || (l == best && strcmp(nid[i], best_id) > 0))) {
                best = l;
                best_id = nid[i];
            }
        }
        if (best_id)
            r = json_new_str(best_id);
    }
    for (i = 0; i < nn; i++)
        free(nk[i]);
    free(nk);
    free((void *)nid);
    free(key);
    free(text);
    return r ? r : json_new(JSON_NULL);
}

/* datetime.fromisoformat(v.replace("Z", "+00:00")); a time without a zone is UTC */
int feeds_parse_iso(const char *s, int64_t *out)
{
    int y, mo, d, h = 0, mi = 0, se = 0, off = 0;
    size_t i;
    if (!s || strlen(s) < 10 || !isdigit((unsigned char)s[0]) || !isdigit((unsigned char)s[1]) || two(s) < 0 ||
        two(s + 2) < 0 || s[4] != '-' || two(s + 5) < 0 || s[7] != '-' || two(s + 8) < 0)
        return -1;
    y = two(s) * 100 + two(s + 2);
    mo = two(s + 5);
    d = two(s + 8);
    i = 10;
    if (s[i] == 'T' || s[i] == ' ') {
        if ((h = two(s + i + 1)) < 0)
            return -1;
        i += 3;
        if (s[i] == ':') {
            if ((mi = two(s + i + 1)) < 0)
                return -1;
            i += 3;
            if (s[i] == ':') {
                if ((se = two(s + i + 1)) < 0)
                    return -1;
                i += 3;
                if (s[i] == '.' || s[i] == ',') {
                    size_t f = ++i;
                    while (isdigit((unsigned char)s[i]))
                        i++;
                    if (i == f)
                        return -1;
                }
            }
        }
        if (s[i] == 'Z') {
            i++;
        } else if (s[i] == '+' || s[i] == '-') {
            int sign = s[i] == '-' ? -1 : 1, oh, om = 0;
            if ((oh = two(s + i + 1)) < 0)
                return -1;
            i += 3;
            if (s[i] == ':')
                i++;
            if (isdigit((unsigned char)s[i])) {
                if ((om = two(s + i)) < 0)
                    return -1;
                i += 2;
            }
            off = sign * (oh * 3600 + om * 60);
        }
    }
    if (s[i] || !date_ok(y, mo, d) || h > 23 || mi > 59 || se > 59)
        return -1;
    *out = days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + se - off;
    return 0;
}

static double pt_num_of(const json *o, const char *key, double fallback, int *ok)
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

/* ============================================ "My play" (playtime_summary) */

static int64_t pt_days_from_civil(int64_t y, int m, int d)
{
    int64_t era, yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void pt_civil_from_days(int64_t z, int *y, int *m, int *d)
{
    int64_t era, doe, yoe, doy, mp;
    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*m <= 2));
}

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
    return pt_days_from_civil((int64_t)tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
}

static void pt_iso_day(int64_t day, char out[16])
{
    int y, m, d;
    pt_civil_from_days(day, &y, &m, &d);
    snprintf(out, 16, "%04d-%02d-%02d", y, m, d);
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
    size_t n = 0, ng = 0, i, k;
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
        st = pt_num_of(s, "start", 0, &ok);
        en = pt_num_of(s, "end", 0, &ok);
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
        pt_iso_day(ss[i].day, iso);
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
        json_set_int(games[k].g, "sessions", json_get_int(games[k].g, "sessions", 0) + 1);
        if (ss[i].end > games[k].last)
            games[k].last = ss[i].end;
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
        json_set_int(row, "sessions", json_get_int(g, "sessions", 0));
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
        json_push(recent_arr, r);
    }
    json_set_int(out, "total", total);
    json_set_int(out, "week", week);
    json_set_int(out, "month", month);
    json_set_int(out, "count", (int64_t)n);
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

int feeds_init(void)
{
    if (!g_lock)
        g_lock = plat_mutex_new();
    if (!g_hist_lock)
        g_hist_lock = plat_mutex_new();
    return g_lock && g_hist_lock ? 0 : -1;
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
        t = dupn(c->text, strlen(c->text));
    } else if (c->failed_at && now - c->failed_at < RETRY_AFTER_FAIL) {
        t = c->text ? dupn(c->text, strlen(c->text)) : NULL;
        if (!t)
            snprintf(err, errcap, "%s", c->err);
    } else if ((t = fetch_locked(u, timeout_ms, err, errcap)) != NULL) {
        free(c->text);
        c->text = dupn(t, strlen(t));
        c->at = now_s();
        c->failed_at = 0;
    } else {
        c->failed_at = now_s();
        snprintf(c->err, sizeof c->err, "%s", err);
        t = c->text ? dupn(c->text, strlen(c->text)) : NULL;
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

/* os.makedirs(dir, exist_ok=True) */
static void make_dirs(const char *dir)
{
    char p[1024];
    size_t i;
    snprintf(p, sizeof p, "%s", dir);
    for (i = 1; p[i]; i++) {
        if ((p[i] == '/' || p[i] == '\\') && !(i == 2 && p[1] == ':')) {
            char c = p[i];
            p[i] = 0;
            plat_mkdir(p);
            p[i] = c;
        }
    }
    plat_mkdir(p);
}

static void save_history(const feeds_paths *p, const json *hist)
{
    char path[1024], tmp[1040];
    char *t = json_dump(hist, 0);
    FILE *f;
    if (!t)
        return;
    make_dirs(p->config_dir);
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
        if ((t = json_dump(l, 0)) != NULL) {
            make_dirs(p->config_dir);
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
    page = cached(0, DCNOW_LIST, "dcnow", 50, 8000, err, sizeof err);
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

/* urljoin(DCNOW_LIST, u) for the page's picture addresses */
static char *abs_url(const char *u)
{
    jbuf b;
    jb_init(&b);
    if (!u || !u[0])
        return take(&b);
    if (!strncmp(u, "//", 2))
        jb_printf(&b, "https:%s", u);
    else if (strstr(u, "://") && isalpha((unsigned char)u[0]))
        jb_puts(&b, u);
    else if (u[0] == '/')
        jb_printf(&b, "https://dreamcast.online%s", u);
    else
        jb_printf(&b, "%s%s", DCNOW_LIST, u);
    return take(&b);
}

/* finish(p): avatar address, rank, at most 6 recent games with covers, the first cover */
static void finish_player(json *pl)
{
    json *recent = json_get(pl, "recent"), *nr = json_new(JSON_ARR);
    const char *av = truthy_str(pl, "avatar");
    char cover[256];
    size_t i;
    set_owned_str(pl, "avatar", abs_url(av));
    json_set_int(pl, "rank", feeds_level_rank(truthy_str(pl, "level")));
    for (i = 0; recent && recent->type == JSON_ARR && i < recent->len && i < 6; i++) {
        json *r = json_copy(&recent->items[i]);
        snprintf(cover, sizeof cover, COVER_URL, json_get_str(r, "id", ""));
        json_set_str(r, "cover", cover);
        json_push(nr, r);
    }
    json_set_str(pl, "cover", nr->len ? json_get_str(&nr->items[0], "cover", "") : "");
    json_set(pl, "recent", nr);
}

json *feeds_api_players(const feeds_paths *p)
{
    char err[200] = "";
    char *page = cached(0, DCNOW_LIST, "dcnow", 50, 8000, err, sizeof err);
    json *users, *online, *offline, *cards, *hist, *act, *r;
    size_t i, k;
    if (!page)
        return error_reply(err);
    online = json_new(JSON_ARR);
    if ((users = online_users(err, sizeof err)) != NULL) {
        for (i = 0; i < users->len; i++) {
            const json *u = &users->items[i], *rg = u->type == JSON_OBJ ? json_get(u, "recent_games") : NULL;
            const char *cg = truthy_str(u, "current_game"), *disp = truthy_str(u, "current_game_display");
            json *pl = json_new(JSON_OBJ), *recent = json_new(JSON_ARR);
            char *flag;
            if (cg) {
                json *x = json_new(JSON_OBJ);
                json_set_str(x, "id", cg);
                json_set_str(x, "name", disp ? disp : "");
                json_push(recent, x);
            }
            for (k = 0; rg && rg->type == JSON_ARR && k < rg->len; k++) {
                const char *id = truthy_str(&rg->items[k], "id"), *desc = truthy_str(&rg->items[k], "description");
                if (id && !has_str(recent, "id", id)) {
                    json *x = json_new(JSON_OBJ);
                    json_set_str(x, "id", id);
                    json_set_str(x, "name", desc ? desc : "");
                    json_push(recent, x);
                }
            }
            json_set_str(pl, "name", json_get_str(u, "username", ""));
            flag = feeds_flag_emoji(json_get_str(u, "flag", ""));
            set_owned_str(pl, "flag", flag);
            json_set_str(pl, "level", truthy_str(u, "level") ? truthy_str(u, "level") : "");
            if (disp) {
                jbuf b;
                jb_init(&b);
                jb_printf(&b, "Playing %s", disp);
                set_owned_str(pl, "activity", take(&b));
            } else {
                json_set_str(pl, "activity", "Online");
            }
            json_set_str(pl, "game", disp ? disp : "");
            json_set_str(pl, "avatar", truthy_str(u, "avatar") ? truthy_str(u, "avatar") : "");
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
    cards = feeds_page_cards(page, "offline");
    for (i = 0; cards && i < cards->len && i < 150; i++) {
        json *pl = json_copy(&cards->items[i]);
        finish_player(pl);
        json_push(offline, pl);
    }
    json_free(cards);
    free(page);
    plat_mutex_lock(g_hist_lock);
    hist = load_history(p);
    plat_mutex_unlock(g_hist_lock);
    act = feeds_player_activity(hist, feeds_now_civil(), 30);
    for (k = 0; k < 2; k++) {
        json *list = k ? offline : online;
        for (i = 0; i < list->len; i++) {
            json *pl = &list->items[i];
            char *low = ascii_lower(json_get_str(pl, "name", ""));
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
    json_set_str(r, "tracking_since", json_get_str(hist, "since", ""));
    json_free(hist);
    json_free(act);
    return r;
}
