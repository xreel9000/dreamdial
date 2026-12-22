/* SPDX-License-Identifier: MPL-2.0 */
/* feeds_events.c - the Dreamcast Live events calendar: iCalendar parsing,
 * time zones, recurring events, which game an event is for. See feeds.h. */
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

#include "../util/civil.h"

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
                    out[n].params = feeds_dupn(ln + ne, (size_t)colon - ne);
                    out[n].value = feeds_dupn(ln + colon + 1, len - (size_t)colon - 1);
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
                found = feeds_dupn(v, (size_t)(ve - v));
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
    return feeds_take(&b);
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
    civil_from_days(feeds_floor_div(wall, 86400), &y, &m, &d);
    for (i = 0; i < z->nparts; i++) {
        const tz_part *p = &z->part[i];
        if (!p->yearly) {
            if (nt < 64)
                t[nt++] = (transition){p->start - p->from, p->from, p->to};
            continue;
        }
        for (yy = y - 1; yy <= y + 1 && nt < 64; yy++) {
            int64_t day, at;
            int tod = (int)(p->start - feeds_floor_div(p->start, 86400) * 86400);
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
    char *v = feeds_dupn(value_in, strlen(value_in));
    size_t n, w;
    int r = -1, all = 0, i, only_digits = 1;
    if (!v) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    feeds_py_strip(v);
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
    char *d = feeds_dupn(s ? s : "", strlen(s ? s : ""));
    return d ? feeds_py_strip(d) : NULL;
}

/* int() of a str: whitespace, a sign, digits with single '_' between */
static int py_int(const char *s, long *out)
{
    long v = 0;
    int neg = 0, any = 0;
    size_t k;
    while ((k = feeds_space_at(s, 0)) != 0)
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
    while ((k = feeds_space_at(s, 0)) != 0)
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
            found = feeds_dupn(eq + 1, len - kl - 1);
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
            days[nd++] = weekday_mon0(feeds_floor_div(local, 86400));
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
        week0 = local - (int64_t)((weekday_mon0(feeds_floor_div(local, 86400)) - wkst + 7) % 7) * 86400;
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
    if (!(raw = feeds_take(&b)))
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
    return feeds_has_str(links, "url", url);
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
    if (!ci_eq(s, "<a") || !(ws = feeds_space_at(s, 2)))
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
            char *inner = feeds_dupn(text + i + x0, x1 - x0), *nt = inner ? feeds_strip_tags(inner, "") : NULL;
            char *label = nt ? feeds_unescape(nt, strlen(nt)) : NULL;
            free(inner);
            free(nt);
            if (g) {
                free(url);
                url = g;
            }
            if (url && label) {
                feeds_py_strip(label);
                if (!label[0]) {
                    free(label);
                    label = feeds_dupn(url, strlen(url));
                }
            }
            if (url && label) {
                if (!starts_http(url)) {
                    jb_puts(&b, label);
                } else {
                    char *lu = feeds_dupn(label, strlen(label)), *uu = feeds_dupn(url, strlen(url));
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
    if (!(t1 = feeds_take(&b))) {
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
                while ((sp = feeds_space_at(t1, i + k)) != 0)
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
    t1 = feeds_take(&b);
    t2 = t1 ? feeds_strip_tags(t1, "") : NULL;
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
    if (!(t3 = feeds_take(&b))) {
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
            while (t3[e] && !feeds_space_at(t3, e) && !strchr("<>\"'", t3[e]))
                e++;
            if (e > i + k) {
                char *url = feeds_dupn(t3 + i, e - i);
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
            while ((sp = feeds_space_at(t3, k)) != 0) {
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
    t4 = feeds_take(&b);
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
    t4 = feeds_take(&b);
    feeds_set_owned_str(r, "about", t4 ? feeds_py_strip(t4) : NULL);
    json_set(r, "links", links);
    return r;
}

static void iso_utc(int64_t t, char out[40])
{
    int y, m, d;
    int64_t day = feeds_floor_div(t, 86400), s = t - day * 86400;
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
        char *up = feeds_dupn(ev->status, strlen(ev->status));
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
    feeds_set_owned_str(o, "title", title);
    feeds_set_owned_str(o, "where", where);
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
                    char *one = feeds_dupn(v, c ? (size_t)(c - v) : strlen(v));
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
                    *slot = !strcmp(nm, "RRULE") ? feeds_dupn(pr[k].value, strlen(pr[k].value)) : ics_unescape(pr[k].value);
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
