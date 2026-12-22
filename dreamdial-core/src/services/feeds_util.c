/* SPDX-License-Identifier: MPL-2.0 */
/* feeds_util.c - the feeds' shared helpers: Python-exact text handling
 * (UTF-8, html.unescape, str.strip, tags), day numbers, small JSON helpers. See feeds.h. */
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

#include "html_entities.h"
#include "../util/civil.h"

/* ================================================================ text */

char *feeds_take(jbuf *b)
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

char *feeds_dupn(const char *s, size_t n)
{
    char *d = malloc(n + 1);
    if (d) {
        memcpy(d, s, n);
        d[n] = 0;
    }
    return d;
}

void feeds_put_cp(jbuf *b, unsigned c)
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
unsigned feeds_cp_at(const char *s, size_t i, size_t *len)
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
            feeds_put_cp(&b, 0xFFFD);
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
            feeds_put_cp(&b, 0xFFFD);
        i += 1 + k;
    }
    return feeds_take(&b);
}

/* str.isspace() / the \s of a str pattern */
static int py_space(unsigned c)
{
    return (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

/* the whitespace character at s[i]: its length, 0 if it isn't one */
size_t feeds_space_at(const char *s, size_t i)
{
    size_t len;
    if (!s[i])
        return 0;
    return py_space(feeds_cp_at(s, i, &len)) ? len : 0;
}

/* str.strip() (in place) */
char *feeds_py_strip(char *s)
{
    size_t start = 0, end = strlen(s), k, len;
    while ((k = feeds_space_at(s, start)) != 0)
        start += k;
    while (end > start) {
        size_t j = end - 1;
        while (j > start && ((unsigned char)s[j] & 0xC0) == 0x80)
            j--;
        if (!py_space(feeds_cp_at(s, j, &len)))
            break;
        end = j;
    }
    memmove(s, s + start, end - start);
    s[end - start] = 0;
    return s;
}

/* re.sub(r"\s+", " ", s) */
char *feeds_collapse_space(const char *s)
{
    jbuf b;
    size_t i = 0, k;
    jb_init(&b);
    while (s[i]) {
        if ((k = feeds_space_at(s, i)) != 0) {
            while ((k = feeds_space_at(s, i)) != 0)
                i += k;
            jb_add(&b, " ", 1);
        } else {
            jb_add(&b, s + i, 1);
            i++;
        }
    }
    return feeds_take(&b);
}

/* re.sub(r"<[^>]+>", repl, s) */
char *feeds_strip_tags(const char *s, const char *repl)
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
    return feeds_take(&b);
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
        feeds_put_cp(b, 0xFFFD);
        return;
    }
    for (k = 0; k < HTML_N_DROPPED_REFS; k++)
        if (HTML_DROPPED_REFS[k] == num)
            return;
    feeds_put_cp(b, (unsigned)num);
}

/* html.unescape: &(#[0-9]+;?|#[xX][0-9a-fA-F]+;?|[^\t\n\f <&#;]{1,32};?) */
char *feeds_unescape(const char *s, size_t n)
{
    jbuf b;
    size_t i = 0;
    jb_init(&b);
    if (!memchr(s, '&', n)) {
        jb_add(&b, s, n);
        return feeds_take(&b);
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
            feeds_cp_at(s, end, &len);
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
            char *name = feeds_dupn(s + j, end - j);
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
                    feeds_cp_at(name, p, &len);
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
    return feeds_take(&b);
}

/* norm(): name.lower().replace("&", "and"), then only [a-z0-9] */
char *feeds_norm(const char *s)
{
    jbuf b;
    size_t i = 0, len;
    jb_init(&b);
    while (s && s[i]) {
        unsigned c = feeds_cp_at(s, i, &len);
        if (c < 0x80) {
            int l = tolower((int)c);
            if (c == '&')
                jb_puts(&b, "and");
            else if ((l >= 'a' && l <= 'z') || (l >= '0' && l <= '9'))
                feeds_put_cp(&b, (unsigned)l);
        } else if (c == 0x130) {
            jb_add(&b, "i", 1);                /* 'İ'.lower() = 'i' + a combining dot */
        } else if (c == 0x212A) {
            jb_add(&b, "k", 1);                /* the Kelvin sign */
        }
        i += len;
    }
    return feeds_take(&b);
}

/* _clean: html.unescape(re.sub(r"\s+", " ", re.sub(r"<[^>]+>", "", s))).strip() */
char *feeds_clean_fragment(const char *s, size_t n)
{
    char *a = feeds_dupn(s, n), *b2 = a ? feeds_strip_tags(a, "") : NULL, *c = b2 ? feeds_collapse_space(b2) : NULL, *d;
    free(a);
    free(b2);
    if (!c)
        return NULL;
    d = feeds_unescape(c, strlen(c));
    free(c);
    return d ? feeds_py_strip(d) : NULL;
}

/* ===================================================== civil time */

int64_t feeds_floor_div(int64_t a, int64_t b)
{
    return a / b - ((a % b != 0) && ((a < 0) != (b < 0)));
}

void feeds_iso_day(int64_t day, char out[16])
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

/* ===================================================== json helpers */

int feeds_has_str(const json *arr, const char *key, const char *val)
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

void feeds_set_owned_str(json *o, const char *key, char *s)
{
    json_set_str(o, key, s ? s : "");
    free(s);
}

/* json value as a string when it's a non-empty string (Python's "x or ...") */
const char *feeds_truthy_str(const json *o, const char *key)
{
    const json *v = o && o->type == JSON_OBJ ? json_get(o, key) : NULL;
    return v && v->type == JSON_STR && v->len ? v->str : NULL;
}

char *feeds_ascii_lower(const char *s)
{
    char *d = feeds_dupn(s, strlen(s));
    size_t i;
    for (i = 0; d && d[i]; i++)
        if (!((unsigned char)d[i] & 0x80))
            d[i] = (char)tolower((unsigned char)d[i]);
    return d;
}

double feeds_pt_num_of(const json *o, const char *key, double fallback, int *ok)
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
