/* SPDX-License-Identifier: MPL-2.0 */
/* logs.c - session log names and the clean-up of old log days (see logs.h). */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "logs.h"
#include "../platform/plat.h"
#include "civil.h"

static int local_tm(time_t t, struct tm *out)
{
#ifdef _WIN32
    return localtime_s(out, &t) == 0 ? 0 : -1;
#else
    return localtime_r(&t, out) ? 0 : -1;
#endif
}

static int join(char *out, size_t cap, const char *dir, const char *name)
{
    int n = snprintf(out, cap, "%s%c%s", dir, PLAT_DIRSEP, name);
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}

static int exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

int logs_session_path(const char *logs_dir, time_t t, char *out, size_t cap)
{
    char day[600], date[16], name[48];
    struct tm tmv;
    int k;
    if (local_tm(t, &tmv) != 0 || !strftime(date, sizeof date, "%Y-%m-%d", &tmv))
        return -1;
    if (join(day, sizeof day, logs_dir, date) != 0)
        return -1;
    plat_mkdirs(day);                   /* a fresh install has no parents yet */
    for (k = 1; k < 100; k++) {
        size_t n = strftime(name, sizeof name, "session-%H-%M-%S", &tmv);
        if (!n)
            return -1;
        snprintf(name + n, sizeof name - n, k > 1 ? "-%d.log" : ".log", k);
        if (join(out, cap, day, name) != 0)
            return -1;
        if (!exists(out))
            return 0;
    }
    return -1;
}

/* "YYYY-MM-DD" -> day number; -1 if name isn't a date folder */
static long day_of(const char *name)
{
    unsigned y, m, d;
    int i;
    if (strlen(name) != 10 || name[4] != '-' || name[7] != '-')
        return -1;
    for (i = 0; i < 10; i++)
        if (i != 4 && i != 7 && (name[i] < '0' || name[i] > '9'))
            return -1;
    y = (unsigned)atoi(name);
    m = (unsigned)atoi(name + 5);
    d = (unsigned)atoi(name + 8);
    if (y < 2000 || m < 1 || m > 12 || d < 1 || d > 31)
        return -1;
    return (long)days_from_civil(y, (int)m, (int)d);
}

/* names of a folder's entries, sorted (dates and call-HH-MM-SS sort by time) */
typedef struct {
    char **v;
    size_t n, cap;
} names;

static void add_name(void *ctx, const char *name)
{
    names *l = ctx;
    char *s;
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 32;
        char **v = realloc(l->v, cap * sizeof *v);
        if (!v)
            return;
        l->v = v;
        l->cap = cap;
    }
    if ((s = malloc(strlen(name) + 1)) != NULL) {
        strcpy(s, name);
        l->v[l->n++] = s;
    }
}

static int cmp_name(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static int list(const char *dir, names *l)
{
    memset(l, 0, sizeof *l);
    if (plat_list_dir(dir, add_name, l) != 0)
        return -1;
    if (l->n)
        qsort(l->v, l->n, sizeof *l->v, cmp_name);
    return 0;
}

static void free_names(names *l)
{
    size_t i;
    for (i = 0; i < l->n; i++)
        free(l->v[i]);
    free(l->v);
}

/* a folder and what's in it, depth levels of sub-folders at most. A link
 * (symbolic link, Windows junction) is removed itself, never followed: what
 * it points to may be outside the logs folder. */
static void remove_tree(const char *dir, int depth)
{
    names l;
    size_t i;
    char p[1000];
    if (plat_is_link(dir)) {
        if (remove(dir) != 0)
            plat_rmdir(dir);            /* a Windows folder junction */
        return;
    }
    if (list(dir, &l) == 0) {
        for (i = 0; i < l.n; i++)
            if (join(p, sizeof p, dir, l.v[i]) == 0 && remove(p) != 0 && depth > 0)
                remove_tree(p, depth - 1);      /* not a file: a folder */
        free_names(&l);
    }
    plat_rmdir(dir);
}

static long file_size(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n = -1;
    if (!f)
        return -1;
    if (fseek(f, 0, SEEK_END) == 0)
        n = ftell(f);
    fclose(f);
    return n;
}

static int is_wav(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && (!strcmp(name + n - 4, ".wav") || !strcmp(name + n - 4, ".WAV"));
}

/* every recording, oldest first */
typedef struct {
    char path[1000];
    long size;
    int old;                /* past LOGS_KEEP_REC_DAYS */
} rec;

logs_pruned logs_prune(const char *logs_dir, time_t t)
{
    logs_pruned out = { 0, 0, 0 };
    struct tm tmv;
    names days;
    rec *recs = NULL;
    size_t nrec = 0, caprec = 0, i, j, k;
    long today;
    long long total = 0;
    /* a linked logs folder is left alone: its days live somewhere we didn't make */
    if (plat_is_link(logs_dir) || local_tm(t, &tmv) != 0 || list(logs_dir, &days) != 0)
        return out;
    today = (long)days_from_civil(tmv.tm_year + 1900L, tmv.tm_mon + 1, tmv.tm_mday);
    for (i = 0; i < days.n; i++) {
        long d = day_of(days.v[i]);
        char dp[700];
        names calls;
        if (d < 0 || join(dp, sizeof dp, logs_dir, days.v[i]) != 0)
            continue;
        if (today - d > LOGS_KEEP_DAYS) {
            remove_tree(dp, 2);
            out.days++;
            continue;
        }
        if (plat_is_link(dp) || list(dp, &calls) != 0)
            continue;
        for (j = 0; j < calls.n; j++) {
            char cp[850];
            names files;
            if (strncmp(calls.v[j], "call-", 5) || join(cp, sizeof cp, dp, calls.v[j]) != 0 || plat_is_link(cp) ||
                list(cp, &files) != 0)
                continue;
            for (k = 0; k < files.n; k++) {
                rec *r;
                if (!is_wav(files.v[k]))
                    continue;
                if (nrec == caprec) {
                    size_t cap = caprec ? caprec * 2 : 64;
                    rec *v = realloc(recs, cap * sizeof *v);
                    if (!v)
                        break;
                    recs = v;
                    caprec = cap;
                }
                r = &recs[nrec];
                if (join(r->path, sizeof r->path, cp, files.v[k]) != 0 || plat_is_link(r->path) ||
                    (r->size = file_size(r->path)) < 0)
                    continue;
                r->old = today - d > LOGS_KEEP_REC_DAYS;
                total += r->size;
                nrec++;
            }
            free_names(&files);
        }
        free_names(&calls);
    }
    free_names(&days);
    /* oldest first (days and calls were walked in time order): past the age, or while over the cap */
    for (i = 0; i < nrec; i++) {
        if (!recs[i].old && total <= LOGS_MAX_REC_BYTES)
            break;
        if (remove(recs[i].path) == 0) {
            out.recordings++;
            out.bytes += recs[i].size;
            total -= recs[i].size;
        }
    }
    free(recs);
    return out;
}
