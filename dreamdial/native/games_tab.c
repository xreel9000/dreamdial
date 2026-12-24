/* SPDX-License-Identifier: MPL-2.0 */
/* games_tab.c - Games, Events, My play and Sylverant */
#ifndef _WIN32
#  define _POSIX_C_SOURCE 200809L      /* localtime_r */
#endif
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "legacy.h"

static cJSON *g_games, *g_events, *g_play, *g_syl;
static int g_missing;                   /* 1 games, 2 events: the server couldn't get them */

/* ------------------------------------------------------------------ dates and times */

static struct tm local(time_t t)
{
    struct tm v;
#ifdef _WIN32
    struct tm *p = localtime(&t);
    memset(&v, 0, sizeof v);
    if (p)
        v = *p;
#else
    memset(&v, 0, sizeof v);
    localtime_r(&t, &v);
#endif
    return v;
}

static int day_key(time_t t)            /* 20261222 */
{
    struct tm v = local(t);
    return (v.tm_year + 1900) * 10000 + (v.tm_mon + 1) * 100 + v.tm_mday;
}

static const char *WDAY[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
static const char *MONTH[] = {"January", "February", "March", "April", "May", "June", "July", "August",
                              "September", "October", "November", "December"};

static void clock_time(time_t t, char *out, size_t n)
{
    struct tm v = local(t);
    snprintf(out, n, "%d:%02d %s", v.tm_hour % 12 ? v.tm_hour % 12 : 12, v.tm_min, v.tm_hour < 12 ? "AM" : "PM");
}

static void day_name(time_t t, char *out, size_t n)
{
    struct tm v = local(t);
    time_t now = time(NULL);
    if (day_key(t) == day_key(now))
        copystr(out, n, "Today");
    else if (day_key(t) == day_key(now + 86400))
        copystr(out, n, "Tomorrow");
    else
        snprintf(out, n, "%.3s, %.3s %d", WDAY[v.tm_wday], MONTH[v.tm_mon], v.tm_mday);
}

/* "2026-12-26T01:00:00+00:00" -> time_t (its offset counts; a bare date is local) */
static time_t iso_time(const char *s)
{
    int y, mo, d, h = 0, mi = 0, se = 0, oh = 0, om = 0, n;
    char sign = '+';
    long days;
    n = sscanf(s, "%d-%d-%dT%d:%d:%d%c%d:%d", &y, &mo, &d, &h, &mi, &se, &sign, &oh, &om);
    if (n < 3)
        return 0;
    if (n < 6) {
        struct tm v;
        memset(&v, 0, sizeof v);
        v.tm_year = y - 1900;
        v.tm_mon = mo - 1;
        v.tm_mday = d;
        v.tm_isdst = -1;
        return mktime(&v);
    }
    y -= mo <= 2;                       /* days since 1970, from the civil date */
    days = 365L * y + y / 4 - y / 100 + y / 400 + (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1 - 719468L;
    return (time_t)(days * 86400L + h * 3600L + mi * 60 + se - (sign == '-' ? -1 : 1) * (oh * 3600L + om * 60));
}

void play_time(double secs, char *out, size_t n)
{
    long m = (long)(secs / 60 + 0.5);
    if (m < 1)
        copystr(out, n, "<1m");
    else if (m < 60)
        snprintf(out, n, "%ldm", m);
    else
        snprintf(out, n, "%ldh %02ldm", m / 60, m % 60);
}

/* ------------------------------------------------------------------ games */

static CList g_list;
static Ihandle *cv_cover, *txt_game, *txt_find, *lst_which, *lst_per, *box_per;
static const cJSON **g_rows;            /* the games shown, into g_games */
static int g_nrows;
static char g_game[48];                 /* the chosen one's id */

static int same_name(const char *a, const char *b)      /* letters and digits only, "&" = "and" */
{
    for (;;) {
        while (*a && !isalnum((unsigned char)*a)) a++;
        while (*b && !isalnum((unsigned char)*b)) b++;
        if (!*a || !*b)
            return !*a && !*b;
        if (tolower((unsigned char)*a++) != tolower((unsigned char)*b++))
            return 0;
    }
}

static int in_strings(const cJSON *list, const char *s, int by_name)
{
    const cJSON *x;
    cJSON_ArrayForEach(x, list)
        if (cJSON_IsString(x) && (by_name ? same_name(x->valuestring, s) : !strcmp(x->valuestring, s)))
            return 1;
    return 0;
}

/* a Dreamcast Now id and / or a name -> the game, or NULL */
static const cJSON *game_for(const char *id, const char *name)
{
    const cJSON *g;
    if (*id)
        cJSON_ArrayForEach(g, cJSON_GetObjectItem(g_games, "games"))
            if (!strcmp(jstr(g, "id"), id) || in_strings(cJSON_GetObjectItem(g, "dcnow"), id, 0))
                return g;
    if (*name)
        cJSON_ArrayForEach(g, cJSON_GetObjectItem(g_games, "games"))
            if (same_name(jstr(g, "name"), name) || in_strings(cJSON_GetObjectItem(g, "aka"), name, 1))
                return g;
    return NULL;
}

static const char *period(void) { return IupGetInt(lst_per, "VALUE") == 2 ? "month" : "week"; }

static int days_counted(void)
{
    const char *s = jstr(g_games, "tracking_since");
    int n = *s ? (int)((time(NULL) - iso_time(s)) / 86400) + 1 : 0;
    return n > 30 ? 30 : n;
}

static void period_text(char *out, size_t n)
{
    int d = days_counted();
    if (!strcmp(period(), "week"))
        copystr(out, n, "this week");
    else if (d >= 30)
        copystr(out, n, "this month");
    else
        snprintf(out, n, "in %d days", d > 1 ? d : 1);
}

static int game_cmp(const void *a, const void *b)
{
    const cJSON *x = *(const cJSON *const *)a, *y = *(const cJSON *const *)b;
    double d = !strcmp(jstr(x, "kind"), "app") - !strcmp(jstr(y, "kind"), "app");
    if (d == 0) d = jnum(y, "now") - jnum(x, "now");
    if (d == 0) d = jnum(y, period()) - jnum(x, period());
    if (d == 0) d = !strcmp(jstr(x, "status"), "offline") - !strcmp(jstr(y, "status"), "offline");
    return d > 0 ? 1 : d < 0 ? -1 : strcmp(jstr(x, "name"), jstr(y, "name"));
}

static void draw_cover(Ihandle *cv, const cJSON *g, const char *name, int x, int y, int size)
{
    static const char *COL[] = {"192 83 43", "47 111 208", "31 138 112", "142 68 173", "184 134 11", "192 57 43",
                                "22 115 143", "109 76 65"};
    char path[200], bold[128], first[2] = {0, 0};
    unsigned h = 0;
    const char *p;
    if (g && cover_path(g, path, sizeof path) && pic_draw(cv, path, x, y, size, size))
        return;
    for (p = name; *p; p++)
        h = h * 31 + (unsigned char)*p;
    fill(cv, COL[h % 8], x, y, size, size);
    for (p = name; *p && !isalnum((unsigned char)*p); p++)
        ;
    first[0] = (char)toupper((unsigned char)*p);
    bold_font(bold, sizeof bold);
    draw_text(cv, first, x + (size - text_width(cv, first, bold)) / 2, y + (size - g_line) / 2, 0, bold, "255 255 255");
}

static void draw_game(Ihandle *cv, int i, int x, int y, int w, int h, int sel)
{
    const cJSON *g = i < g_nrows ? g_rows[i] : NULL;
    const char *ink = sel ? "255 255 255" : txt_fg(), *grey = sel ? "225 232 255" : col(C_GREY);
    char bold[128], t[200], per[40];
    int th, now = (int)jnum(g, "now"), n = (int)jnum(g, period());
    if (!g)
        return;
    bold_font(bold, sizeof bold);
    draw_cover(cv, g, jstr(g, "name"), x + dp(4), y + (h - dp(34)) / 2, dp(34));
    th = draw_text(cv, jstr(g, "name"), x + dp(46), y + dp(4), w - dp(50), bold, ink);
    if (now > 0)
        snprintf(t, sizeof t, "%d playing now", now);
    else if (!strcmp(jstr(g, "status"), "offline"))
        copystr(t, sizeof t, "Offline");
    else if (!strcmp(jstr(g, "status"), "wip"))
        copystr(t, sizeof t, "Being revived");
    else if (n > 0) {
        period_text(per, sizeof per);
        snprintf(t, sizeof t, "%d player%s %s", n, n == 1 ? "" : "s", per);
    } else {
        copystr(t, sizeof t, jstr(g, "genre"));
    }
    draw_text(cv, t, x + dp(46), y + dp(4) + th, w - dp(50), NULL, now > 0 && !sel ? col(C_OK) : grey);
}

static int cover_draw(Ihandle *ih, float px, float py)
{
    const cJSON *g = game_for(g_game, "");
    int w, h;
    (void)px;
    (void)py;
    IupDrawBegin(ih);
    IupDrawGetSize(ih, &w, &h);
    fill(ih, IupGetGlobal("DLGBGCOLOR"), 0, 0, w, h);
    if (g && *g_game)
        draw_cover(ih, g, jstr(g, "name"), (w - h) / 2, 0, h);
    IupDrawEnd(ih);
    return IUP_DEFAULT;
}

/* play time on this PC for a game: 1 if any */
static int played(const cJSON *g, double *secs, int *sessions, double *last)
{
    const cJSON *x;
    *secs = *last = 0;
    *sessions = 0;
    cJSON_ArrayForEach(x, cJSON_GetObjectItem(g_play, "games"))
        if (game_for(jstr(x, "gid"), jstr(x, "game")) == g) {
            *secs += jnum(x, "secs");
            *sessions += (int)jnum(x, "sessions");
            if (jnum(x, "last") > *last)
                *last = jnum(x, "last");
        }
    return *secs > 0;
}

static void show_game(int i)
{
    const cJSON *g = i >= 0 && i < g_nrows ? g_rows[i] : NULL, *e;
    char t[2500], when[40], at[24], dur[24];
    double secs, last;
    int n, d = days_counted();
    size_t o;
#define ADD(...) do { if (o < sizeof t) o += (size_t)snprintf(t + o, sizeof t - o, __VA_ARGS__); } while (0)
    copystr(g_game, sizeof g_game, jstr(g, "id"));
    IupUpdate(cv_cover);
    if (!g) {
        IupSetAttribute(txt_game, "VALUE", "Pick a game to see its details.");
        return;
    }
    o = 0;
    ADD("%s\n%s\n", jstr(g, "name"), jstr(g, "genre"));
    ADD("%s%s%s\n", !strcmp(jstr(g, "status"), "online") ? "Online" : !strcmp(jstr(g, "status"), "wip")
        ? "Being revived" : "Offline", *jstr(g, "net") ? ", " : "", jstr(g, "net"));
    if (jnum(g, "players") > 0)
        ADD("Players: %d\n", (int)jnum(g, "players"));
    if (*jstr(g, "host"))
        ADD("Server: %s\n", jstr(g, "host"));
    if (*jstr(g, "features"))
        ADD("%s\n", jstr(g, "features"));
    if (*jstr(g, "note"))
        ADD("%s\n", jstr(g, "note"));
    if (strcmp(jstr(g, "status"), "offline")) {
        ADD("\nPlaying now: %d\nToday: %d\nThis week: %d\n", (int)jnum(g, "now"), (int)jnum(g, "day"), (int)jnum(g, "week"));
        if (d >= 30)
            ADD("This month: %d\n", (int)jnum(g, "month"));
        else if (d >= 14)               /* fewer: about the same as this week */
            ADD("Last %d days: %d\n", d, (int)jnum(g, "month"));
    }
    if (played(g, &secs, &n, &last)) {
        play_time(secs, dur, sizeof dur);
        day_name((time_t)last, when, sizeof when);
        ADD("\nYou played %s over %d session%s, last: %s\n", dur, n, n == 1 ? "" : "s", when);
    }
    n = 0;
    cJSON_ArrayForEach(e, cJSON_GetObjectItem(g_events, "events")) {
        time_t s = iso_time(jstr(e, "start"));
        if (strcmp(jstr(e, "game"), jstr(g, "id")) || jbool(e, "tba") || iso_time(jstr(e, "end")) < time(NULL) || n++ > 2)
            continue;
        day_name(s, when, sizeof when);
        clock_time(s, at, sizeof at);
        ADD("%s%s, %s: %s\n", n == 1 ? "\nEvents\n" : "", when, at, jstr(e, "title"));
    }
#undef ADD
    IupSetStrAttribute(txt_game, "VALUE", t);
    IupSetAttribute(txt_game, "SCROLLTOPOS", "0");
}

static void fill_games(void)
{
    static const char *WHICH[] = {"online", "wip", "offline", ""};
    const cJSON *all = cJSON_GetObjectItem(g_games, "games"), *g;
    const char *find = IupGetAttribute(txt_find, "VALUE");
    int w = IupGetInt(lst_which, "VALUE"), i, sel = -1, hit;
    const cJSON *a;
    const cJSON **rows = calloc((size_t)cJSON_GetArraySize(all) + 1, sizeof *rows);
    if (!rows)
        return;
    free(g_rows);
    g_rows = rows;
    g_nrows = 0;
    if (w < 1 || w > 4)
        w = 1;
    cJSON_ArrayForEach(g, all) {
        if (*WHICH[w - 1] && strcmp(jstr(g, "status"), WHICH[w - 1]))
            continue;
        hit = !find || !*find || has_nocase(jstr(g, "name"), find) || has_nocase(jstr(g, "genre"), find);
        cJSON_ArrayForEach(a, cJSON_GetObjectItem(g, "aka"))
            if (!hit && cJSON_IsString(a) && has_nocase(a->valuestring, find))
                hit = 1;
        if (hit)
            g_rows[g_nrows++] = g;
    }
    if (g_nrows)
        qsort((void *)g_rows, (size_t)g_nrows, sizeof *g_rows, game_cmp);
    for (i = 0; i < g_nrows; i++)
        if (*g_game && !strcmp(jstr(g_rows[i], "id"), g_game))
            sel = i;
    g_list.empty = g_games ? "No game matches." : "Loading the games list...";
    clist_set(&g_list, g_nrows, sel);
    show_game(sel);
}

/* the longer choice: only once two weeks have been counted */
static void name_periods(void)
{
    int d = days_counted();
    if (d >= 30)
        IupSetAttribute(lst_per, "2", "This month");
    else
        IupSetStrf(lst_per, "2", "Last %d days", d);
    if (d < 14)
        IupSetAttribute(lst_per, "VALUE", "1");
    set_shown(box_per, d >= 14);
}

static int refilter(Ihandle *ih)
{
    (void)ih;
    IupSetInt(g_list.cv, "POSY", 0);
    fill_games();
    return IUP_DEFAULT;
}

static int refilter_list(Ihandle *ih, char *text, int item, int on)
{
    (void)text;
    (void)item;
    return on ? refilter(ih) : IUP_DEFAULT;
}

Ihandle *build_games_tab(void)
{
    static const char *WHICH[] = {"Online", "Being revived", "Offline", "All"}, *PER[] = {"This week", "This month"};
    Ihandle *bar, *side, *body;
    txt_find = IupText(NULL);
    IupSetAttribute(txt_find, "EXPAND", "HORIZONTAL");
    IupSetAttribute(txt_find, "CUEBANNER", "Find a game or genre");
    IupSetCallback(txt_find, "VALUECHANGED_CB", (Icallback)refilter);
    lst_which = droplist(WHICH, 4, (Icallback)refilter_list);
    IupSetAttribute(lst_which, "EXPAND", "NO");
    IupSetAttribute(lst_which, "VALUE", "1");
    lst_per = droplist(PER, 2, (Icallback)refilter_list);
    IupSetAttribute(lst_per, "EXPAND", "NO");
    IupSetAttribute(lst_per, "VALUE", "1");
    IupSetAttribute(lst_per, "TIP", "Most played first: players this PC has seen on Dreamcast Now while DreamDial was open.");
    box_per = IupHbox(IupLabel("Most played:"), lst_per, NULL);
    IupSetAttribute(box_per, "NGAP", "6");
    IupSetAttribute(box_per, "ALIGNMENT", "ACENTER");
    set_shown(box_per, 0);
    bar = IupHbox(IupLabel("Find:"), txt_find, IupLabel("Show:"), lst_which, box_per, NULL);
    IupSetAttribute(bar, "NGAP", "6");
    IupSetAttribute(bar, "ALIGNMENT", "ACENTER");

    g_list.cell_h = 2 * g_line + dp(12);
    g_list.draw = draw_game;
    g_list.pick = show_game;
    g_list.empty = "Loading the games list...";
    clist_new(&g_list, 300, 120);
    cv_cover = IupCanvas(NULL);
    IupSetAttribute(cv_cover, "BORDER", "NO");
    IupSetStrf(cv_cover, "RASTERSIZE", "%dx%d", dp(240), dp(110));
    IupSetAttribute(cv_cover, "EXPAND", "NO");
    IupSetCallback(cv_cover, "ACTION", (Icallback)cover_draw);
    pics_canvas(cv_cover);
    txt_game = textbox(5);
    IupSetAttribute(txt_game, "EXPAND", "VERTICAL");
    IupSetStrf(txt_game, "RASTERSIZE", "%dx", dp(240));
    IupSetAttribute(txt_game, "VALUE", "Pick a game to see its details.");
    side = IupVbox(cv_cover, txt_game, NULL);
    IupSetAttribute(side, "NGAP", "6");
    body = IupHbox(g_list.cv, side, NULL);
    IupSetAttribute(body, "NGAP", "8");
    return page(IupVbox(bar, body, NULL));
}

/* ------------------------------------------------------------------ a month's grid */

static int month_days(int y, int m)     /* m 0-11 */
{
    static const int D[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return D[m] + (m == 1 && ((y % 4 == 0 && y % 100) || y % 400 == 0));
}

static int first_weekday(int y, int m)
{
    struct tm v;
    memset(&v, 0, sizeof v);
    v.tm_year = y - 1900;
    v.tm_mon = m;
    v.tm_mday = 1;
    v.tm_hour = 12;
    v.tm_isdst = -1;
    mktime(&v);
    return v.tm_wday;
}

static void month_cell(int year, int mon, int w, int h, int day, int *x, int *y, int *cw, int *ch)
{
    int first = first_weekday(year, mon), i = first + day - 1, rows = (first + month_days(year, mon) + 6) / 7;
    *cw = w / 7;
    *ch = (h - g_line - 2) / rows;
    *x = i % 7 * *cw;
    *y = g_line + 2 + i / 7 * *ch;
}

static void month_begin(Ihandle *ih, int *w, int *h)   /* white, with the weekdays' letters */
{
    int i;
    IupDrawBegin(ih);
    IupDrawGetSize(ih, w, h);
    fill(ih, txt_bg(), 0, 0, *w, *h);
    for (i = 0; i < 7; i++) {
        char s[2] = {WDAY[i][0], 0};
        draw_text(ih, s, i * (*w / 7) + (*w / 7 - text_width(ih, s, NULL)) / 2, 1, 0, NULL, col(C_GREY));
    }
}

static int month_hit(Ihandle *ih, int year, int mon, int px, int py)   /* the day there, or 0 */
{
    int w, h, d, x, y, cw, ch;
    IupGetIntInt(ih, "DRAWSIZE", &w, &h);
    for (d = 1; d <= month_days(year, mon); d++) {
        month_cell(year, mon, w, h, d, &x, &y, &cw, &ch);
        if (px >= x && px < x + cw && py >= y && py < y + ch)
            return d;
    }
    return 0;
}

static void month_add(int *year, int *mon, int by)
{
    *mon += by;
    if (*mon < 0) { *mon = 11; --*year; }
    if (*mon > 11) { *mon = 0; ++*year; }
}

/* "<  December 2026  >" */
static Ihandle *month_nav(Ihandle **title, Icallback prev, Icallback next)
{
    Ihandle *nav;
    *title = IupLabel("");
    IupSetAttribute(*title, "EXPAND", "HORIZONTAL");
    IupSetAttribute(*title, "ALIGNMENT", "ACENTER");
    IupSetAttribute(*title, "FONTSTYLE", "Bold");
    nav = IupHbox(button("<", prev), *title, button(">", next), NULL);
    IupSetAttribute(nav, "ALIGNMENT", "ACENTER");
    return nav;
}

/* ------------------------------------------------------------------ events */

static CList g_evlist;
static Ihandle *txt_event, *btn_link, *cv_evmonth, *lbl_evmonth, *lbl_evday;
static int g_evyear, g_evmon, g_evday;  /* the month shown; the chosen day's key, 0 = none */
static const cJSON *g_evrows[200];
static int g_nev;

static void draw_event(Ihandle *cv, int i, int x, int y, int w, int h, int sel)
{
    const cJSON *e = i < g_nev ? g_evrows[i] : NULL;
    const char *ink = sel ? "255 255 255" : txt_fg(), *grey = sel ? "225 232 255" : col(C_GREY);
    time_t s = iso_time(jstr(e, "start"));
    struct tm v = local(s);
    char bold[128], t[200], day[40], at[24], mon[8], no[8];
    int th, lx = x + dp(5), lw = dp(34);
    if (!e)
        return;
    bold_font(bold, sizeof bold);
    fill(cv, "255 255 255", lx, y + dp(4), lw, h - dp(8));     /* a calendar leaf */
    fill(cv, "200 60 50", lx, y + dp(4), lw, g_line);
    outline(cv, "150 150 150", lx, y + dp(4), lw, h - dp(8));
    snprintf(mon, sizeof mon, "%.3s", MONTH[v.tm_mon]);
    snprintf(no, sizeof no, "%d", v.tm_mday);
    draw_text(cv, mon, lx + (lw - text_width(cv, mon, NULL)) / 2, y + dp(4) - 1, 0, NULL, "255 255 255");
    draw_text(cv, no, lx + (lw - text_width(cv, no, bold)) / 2, y + g_line + dp(6), 0, bold, "30 30 30");
    th = draw_text(cv, jstr(e, "title"), x + dp(48), y + dp(4), w - dp(52), bold, jbool(e, "tba") ? grey : ink);
    day_name(s, day, sizeof day);
    clock_time(s, at, sizeof at);
    if (jbool(e, "all_day"))
        copystr(t, sizeof t, day);
    else if (s <= time(NULL))
        copystr(t, sizeof t, "On now");
    else
        snprintf(t, sizeof t, "%s, %s", day, at);
    draw_text(cv, t, x + dp(48), y + dp(4) + 1 + th, w - dp(52), NULL, s <= time(NULL) && !sel ? col(C_OK) : grey);
}

static const char *event_link(const cJSON *e)
{
    const cJSON *l;
    cJSON_ArrayForEach(l, cJSON_GetObjectItem(e, "links")) {
        const char *u = cJSON_IsString(l) ? l->valuestring : jstr(l, "url");
        if (!strncmp(u, "http://", 7) || !strncmp(u, "https://", 8))
            return u;
    }
    return "";
}

static void show_event(int i)
{
    const cJSON *e = i >= 0 && i < g_nev ? g_evrows[i] : NULL, *g;
    char t[2500], day[40], a[24], b[24];
    time_t s = iso_time(jstr(e, "start")), f = iso_time(jstr(e, "end"));
    if (!e) {
        IupSetAttribute(txt_event, "VALUE", "");
        IupSetAttribute(btn_link, "ACTIVE", "NO");
        return;
    }
    g = game_for(jstr(e, "game"), "");
    day_name(s, day, sizeof day);
    clock_time(s, a, sizeof a);
    clock_time(f, b, sizeof b);
    snprintf(t, sizeof t, "%s\n%s%s%s%s%s\n%s%s%s%s%s\n%s%s", jstr(e, "title"), day, jbool(e, "all_day") ? "" : ", ",
             jbool(e, "all_day") ? "" : a, jbool(e, "all_day") ? "" : " - ", jbool(e, "all_day") ? "" : b,
             g ? "Game: " : "", g ? jstr(g, "name") : "", *jstr(e, "where") ? "\nWhere: " : "", jstr(e, "where"),
             jbool(e, "tba") ? "\nThe game isn't announced yet." : "", jbool(e, "repeat") ? "Repeats.\n\n" : "\n",
             jstr(e, "about"));
    IupSetStrAttribute(txt_event, "VALUE", t);
    IupSetAttribute(btn_link, "ACTIVE", *event_link(e) ? "YES" : "NO");
}

static int event_on(const cJSON *e, int key)       /* is it (still) on that day? */
{
    time_t a = iso_time(jstr(e, "start")), b = iso_time(jstr(e, "end"));
    return day_key(a) <= key && key <= day_key(b > a ? b - 1 : a);
}

static int evmonth_draw(Ihandle *ih, float px, float py)
{
    int w, h, d, x, y, cw, ch, today = day_key(time(NULL));
    char bold[128];
    (void)px;
    (void)py;
    month_begin(ih, &w, &h);
    bold_font(bold, sizeof bold);
    for (d = 1; d <= month_days(g_evyear, g_evmon); d++) {
        int key = g_evyear * 10000 + (g_evmon + 1) * 100 + d, n = 0, size;
        const cJSON *e, *first = NULL;
        char t[16];
        month_cell(g_evyear, g_evmon, w, h, d, &x, &y, &cw, &ch);
        cJSON_ArrayForEach(e, cJSON_GetObjectItem(g_events, "events"))
            if (event_on(e, key) && !n++)
                first = e;
        if (n)
            fill(ih, g_dark ? "92 58 32" : "255 226 200", x + 1, y + 1, cw - 2, ch - 2);
        snprintf(t, sizeof t, "%d", d);
        draw_text(ih, t, x + 4, y + 1, 0, key == today ? bold : NULL, n || key == today ? txt_fg() : col(C_GREY));
        size = ch - 6 < cw - dp(24) ? ch - 6 : cw - dp(24);     /* the first one's game, right of the number */
        if (n && size >= 12) {
            const cJSON *g = *jstr(first, "game") ? game_for(jstr(first, "game"), "") : NULL;
            draw_cover(ih, g, g ? jstr(g, "name") : jstr(first, "title"), x + cw - size - 3, y + 3, size);
        }
        if (n > 1 && ch >= 2 * g_line) {
            snprintf(t, sizeof t, "+%d", n - 1);
            draw_text(ih, t, x + 4, y + ch - g_line - 1, 0, NULL, txt_fg());
        }
        if (key == g_evday)
            outline(ih, sel_bg(), x, y, cw - 1, ch - 1);
        else if (key == today)
            outline(ih, "150 150 150", x + 1, y + 1, cw - 2, ch - 2);
    }
    outline(ih, "160 160 160", 0, 0, w, h);
    IupDrawEnd(ih);
    return IUP_DEFAULT;
}

/* the list: the chosen day's, else what's coming up (this month), else the month's */
static void fill_events(void)
{
    const cJSON *e;
    time_t now = time(NULL);
    int sel = g_evlist.sel, month = g_evyear * 100 + g_evmon + 1, soon = !g_evday && month == day_key(now) / 100;
    char t[80];
    g_nev = 0;
    cJSON_ArrayForEach(e, cJSON_GetObjectItem(g_events, "events")) {
        int key = day_key(iso_time(jstr(e, "start")));
        if (g_nev < (int)(sizeof g_evrows / sizeof g_evrows[0]) &&
            (g_evday ? event_on(e, g_evday) : soon ? iso_time(jstr(e, "end")) >= now : key / 100 == month))
            g_evrows[g_nev++] = e;
    }
    snprintf(t, sizeof t, "%s %d", MONTH[g_evmon], g_evyear);
    IupSetStrAttribute(lbl_evmonth, "TITLE", t);
    if (g_evday)
        snprintf(t, sizeof t, "%.3s %d (click it again for all):", MONTH[g_evmon], g_evday % 100);
    else
        snprintf(t, sizeof t, soon ? "Coming up:" : "In %s:", MONTH[g_evmon]);
    IupSetStrAttribute(lbl_evday, "TITLE", t);
    g_evlist.empty = !g_events ? "Loading events..." : g_evday ? "No events that day." : "No events announced.";
    clist_set(&g_evlist, g_nev, sel >= 0 && sel < g_nev ? sel : 0);
    show_event(g_evlist.sel);
    IupUpdate(cv_evmonth);
}

static int evmonth_button(Ihandle *ih, int but, int pressed, int px, int py, char *status)
{
    int d = but == IUP_BUTTON1 && pressed ? month_hit(ih, g_evyear, g_evmon, px, py) : 0;
    int key = g_evyear * 10000 + (g_evmon + 1) * 100 + d;
    (void)status;
    if (d) {
        g_evday = key == g_evday ? 0 : key;
        g_evlist.sel = 0;
        fill_events();
    }
    return IUP_DEFAULT;
}

static void evmonth_step(int by)
{
    month_add(&g_evyear, &g_evmon, by);
    g_evday = 0;
    g_evlist.sel = 0;
    fill_events();
}

static int evmonth_prev(Ihandle *ih) { (void)ih; evmonth_step(-1); return IUP_DEFAULT; }
static int evmonth_next(Ihandle *ih) { (void)ih; evmonth_step(1); return IUP_DEFAULT; }

static int do_link(Ihandle *ih)
{
    (void)ih;
    if (g_evlist.sel >= 0 && g_evlist.sel < g_nev)
        IupHelp(event_link(g_evrows[g_evlist.sel]));
    return IUP_DEFAULT;
}

static int do_calendar(Ihandle *ih) { (void)ih; IupHelp("https://dreamcastlive.net/"); return IUP_DEFAULT; }

Ihandle *build_events_tab(void)
{
    Ihandle *body, *side, *foot, *left, *nav;
    struct tm v = local(time(NULL));
    g_evyear = v.tm_year + 1900;
    g_evmon = v.tm_mon;
    nav = month_nav(&lbl_evmonth, (Icallback)evmonth_prev, (Icallback)evmonth_next);
    cv_evmonth = IupCanvas(NULL);
    IupSetAttribute(cv_evmonth, "BORDER", "NO");
    IupSetStrf(cv_evmonth, "RASTERSIZE", "%dx%d", dp(300), 6 * 2 * g_line + g_line);
    IupSetAttribute(cv_evmonth, "EXPAND", "YES");
    IupSetCallback(cv_evmonth, "ACTION", (Icallback)evmonth_draw);
    IupSetCallback(cv_evmonth, "BUTTON_CB", (Icallback)evmonth_button);
    pics_canvas(cv_evmonth);
    lbl_evday = IupLabel("");
    IupSetAttribute(lbl_evday, "EXPAND", "HORIZONTAL");
    g_evlist.cell_h = 2 * g_line + dp(14);
    g_evlist.draw = draw_event;
    g_evlist.pick = show_event;
    g_evlist.empty = "Loading events...";
    clist_new(&g_evlist, 300, 80);
    left = IupVbox(nav, cv_evmonth, lbl_evday, g_evlist.cv, NULL);
    IupSetAttribute(left, "NGAP", "5");
    txt_event = textbox(5);
    IupSetAttribute(txt_event, "EXPAND", "VERTICAL");
    IupSetStrf(txt_event, "RASTERSIZE", "%dx", dp(260));
    btn_link = button("Open its link", (Icallback)do_link);
    IupSetAttribute(btn_link, "ACTIVE", "NO");
    side = IupVbox(txt_event, btn_link, NULL);
    IupSetAttribute(side, "NGAP", "6");
    body = IupHbox(left, side, NULL);
    IupSetAttribute(body, "NGAP", "8");
    foot = IupHbox(IupLabel("From the Dreamcast Live calendar, in your time zone."), IupFill(),
                   button("Open dreamcastlive.net", (Icallback)do_calendar), NULL);
    IupSetAttribute(foot, "ALIGNMENT", "ACENTER");
    return page(IupVbox(body, foot, NULL));
}

/* ------------------------------------------------------------------ my play */

#define NSTATS 8
static const char *STAT_NAMES[NSTATS] = {"All time", "This week", "Last 30 days", "Sessions", "Longest",
                                         "Usual hours", "Days in a row", "Top speed"};
static Ihandle *lbl_stat[NSTATS], *lbl_month, *cv_month, *lbl_day;
static CList g_daylist;
static int g_year, g_mon, g_day;        /* the month shown; the chosen day's key, 0 = whole month */
typedef struct { char name[96], id[48]; double secs, first, last; int n; } Played;
static Played g_rowsp[64];
static int g_nplayed;

/* the shortest run of hours holding 60% of the play time of the last 60 days */
static void usual_hours(char *out, size_t n)
{
    double bin[24] = {0}, tot = 0, best = 0;
    const cJSON *x, *list = cJSON_GetObjectItem(g_play, "recent");
    double since = (double)time(NULL) - 60 * 86400.0;
    int count = 0, len, st, i, bst = 0, blen = 0, b;
    cJSON_ArrayForEach(x, list) if (jnum(x, "start") > since) count++;
    if (count < 3) {
        since = 0;
        if (cJSON_GetArraySize(list) < 3) {
            copystr(out, n, "-");
            return;
        }
    }
    cJSON_ArrayForEach(x, list) {
        time_t t = (time_t)jnum(x, "start"), end = t + (time_t)jnum(x, "secs");
        if (jnum(x, "start") <= since)
            continue;
        while (t < end) {
            struct tm v = local(t);
            time_t next = t + 3600 - v.tm_min * 60 - v.tm_sec;
            if (next > end)
                next = end;
            bin[v.tm_hour] += (double)(next - t);
            tot += (double)(next - t);
            t = next;
        }
    }
    if (tot <= 0) {
        copystr(out, n, "-");
        return;
    }
    for (len = 1; len <= 24 && !blen; len++)
        for (st = 0; st < 24; st++) {
            double sum = 0;
            for (i = 0; i < len; i++)
                sum += bin[(st + i) % 24];
            if (sum >= tot * 0.6 && sum > best) {
                best = sum;
                bst = st;
                blen = len;
            }
        }
    b = (bst + blen) % 24;
    if (blen >= 20)
        copystr(out, n, "Any time");
    else
        snprintf(out, n, "%d %s - %d %s", bst % 12 ? bst % 12 : 12, bst < 12 ? "AM" : "PM", b % 12 ? b % 12 : 12,
                 b < 12 ? "AM" : "PM");
}

static double day_secs(int key)
{
    char k[16];
    snprintf(k, sizeof k, "%04d-%02d-%02d", key / 10000, key / 100 % 100, key % 100);
    return jnum(cJSON_GetObjectItem(g_play, "days"), k);
}

static int month_draw(Ihandle *ih, float px, float py)
{
    int w, h, d, x, y, cw, ch, n = month_days(g_year, g_mon), today = day_key(time(NULL));
    double most = 1;
    char bold[128];
    (void)px;
    (void)py;
    month_begin(ih, &w, &h);
    bold_font(bold, sizeof bold);
    for (d = 1; d <= n; d++) {
        double s = day_secs(g_year * 10000 + (g_mon + 1) * 100 + d);
        if (s > most)
            most = s;
    }
    for (d = 1; d <= n; d++) {
        int key = g_year * 10000 + (g_mon + 1) * 100 + d, lv;
        double s = day_secs(key);
        char t[24], c[24];
        month_cell(g_year, g_mon, w, h, d, &x, &y, &cw, &ch);
        lv = s > 0 ? 1 + (int)(3.99 * s / most) : 0;
        if (lv) {                       /* greener = longer */
            static const char *LIGHT[] = {"214 240 214", "170 220 172", "122 196 128", "76 168 88"};
            static const char *DARK[] = {"32 62 36", "40 88 46", "48 114 58", "58 142 70"};
            fill(ih, (g_dark ? DARK : LIGHT)[lv > 4 ? 3 : lv - 1], x + 1, y + 1, cw - 2, ch - 2);
        }
        snprintf(t, sizeof t, "%d", d);
        draw_text(ih, t, x + 4, y + 1, 0, key == today ? bold : NULL, lv || key == today ? txt_fg() : col(C_GREY));
        if (s > 0 && ch >= 2 * g_line) {
            play_time(s, c, sizeof c);
            draw_text(ih, c, x + 4, y + ch - g_line - 1, cw - 6, NULL, txt_fg());
        }
        if (key == g_day)
            outline(ih, sel_bg(), x, y, cw - 1, ch - 1);
        else if (key == today)
            outline(ih, "150 150 150", x + 1, y + 1, cw - 2, ch - 2);
    }
    outline(ih, "160 160 160", 0, 0, w, h);
    IupDrawEnd(ih);
    return IUP_DEFAULT;
}

static void draw_played(Ihandle *cv, int i, int x, int y, int w, int h, int sel)
{
    const Played *p = &g_rowsp[i];
    const char *ink = sel ? "255 255 255" : txt_fg(), *grey = sel ? "225 232 255" : col(C_GREY);
    char bold[128], dur[24], t[120], a[24], b[24];
    int th, dw;
    bold_font(bold, sizeof bold);
    play_time(p->secs, dur, sizeof dur);
    dw = text_width(cv, dur, bold);
    draw_cover(cv, game_for(p->id, p->name), p->name, x + dp(4), y + (h - dp(30)) / 2, dp(30));
    th = draw_text(cv, p->name, x + dp(42), y + dp(3), w - dw - dp(54), bold, ink);
    draw_text(cv, dur, x + w - dw - dp(6), y + dp(3), 0, bold, ink);
    clock_time((time_t)p->first, a, sizeof a);
    clock_time((time_t)p->last, b, sizeof b);
    if (g_day && p->n < 2)
        snprintf(t, sizeof t, "%s - %s", a, b);
    else if (g_day)
        snprintf(t, sizeof t, "%d sessions, %s - %s", p->n, a, b);
    else
        snprintf(t, sizeof t, "%d session%s", p->n > 1 ? p->n : 1, p->n <= 1 ? "" : "s");
    draw_text(cv, t, x + dp(42), y + dp(3) + th, w - dp(48), NULL, grey);
}

static int played_cmp(const void *a, const void *b)
{
    double d = ((const Played *)b)->secs - ((const Played *)a)->secs;
    return d > 0 ? 1 : d < 0 ? -1 : 0;
}

static void fill_day(void)
{
    const cJSON *x, *g;
    double total = 0;
    char t[120], dur[24], day[40];
    int i, days = 0, d;
    g_nplayed = 0;
    cJSON_ArrayForEach(x, cJSON_GetObjectItem(g_play, "recent")) {
        int key = day_key((time_t)jnum(x, "start"));
        const char *name;
        if (g_day ? key != g_day : key / 100 != g_year * 100 + g_mon + 1)
            continue;
        g = game_for(jstr(x, "gid"), jstr(x, "game"));
        name = g ? jstr(g, "name") : *jstr(x, "game") ? jstr(x, "game") : "Unknown game";
        for (i = 0; i < g_nplayed && strcmp(g_rowsp[i].name, name); i++)
            ;
        if (i == (int)(sizeof g_rowsp / sizeof g_rowsp[0]))
            continue;
        if (i == g_nplayed) {
            memset(&g_rowsp[i], 0, sizeof g_rowsp[i]);
            copystr(g_rowsp[i].name, sizeof g_rowsp[i].name, name);
            copystr(g_rowsp[i].id, sizeof g_rowsp[i].id, g ? jstr(g, "id") : "");
            g_rowsp[i].first = jnum(x, "start");
            g_nplayed++;
        }
        g_rowsp[i].secs += jnum(x, "secs");
        g_rowsp[i].n += !cJSON_IsFalse(cJSON_GetObjectItem(x, "counts"));     /* not a quick reconnect */
        if (jnum(x, "start") < g_rowsp[i].first)
            g_rowsp[i].first = jnum(x, "start");
        if (jnum(x, "end") > g_rowsp[i].last)
            g_rowsp[i].last = jnum(x, "end");
    }
    qsort(g_rowsp, (size_t)g_nplayed, sizeof *g_rowsp, played_cmp);
    for (d = 1; d <= month_days(g_year, g_mon); d++) {
        double s = day_secs(g_year * 10000 + (g_mon + 1) * 100 + d);
        if (s > 0 && !g_day)
            days++;
        if (!g_day || g_day % 100 == d)
            total += s;
    }
    play_time(total, dur, sizeof dur);
    if (total <= 0)
        copystr(dur, sizeof dur, "nothing played");
    if (g_day)
        snprintf(day, sizeof day, "%.3s %d", MONTH[g_day / 100 % 100 - 1], g_day % 100);
    else
        copystr(day, sizeof day, MONTH[g_mon]);
    if (g_day || !days)
        snprintf(t, sizeof t, "%s: %s", day, dur);
    else
        snprintf(t, sizeof t, "%s: %s on %d day%s (click a day for its games)", day, dur, days, days == 1 ? "" : "s");
    IupSetStrAttribute(lbl_day, "TITLE", t);
    snprintf(t, sizeof t, "%s %d", MONTH[g_mon], g_year);
    IupSetStrAttribute(lbl_month, "TITLE", t);
    g_daylist.empty = jnum(g_play, "count") > 0 ? "Nothing played." : "No play time yet. Every session you play "
                                                                     "online shows up here.";
    clist_set(&g_daylist, g_nplayed, -1);
    IupUpdate(cv_month);
}

static void fill_play(void)
{
    char t[NSTATS][40];
    const cJSON *lg = cJSON_GetObjectItem(g_play, "longest");
    int i, k = (int)jnum(g_play, "top_speed");
    play_time(jnum(g_play, "total"), t[0], sizeof t[0]);
    play_time(jnum(g_play, "week"), t[1], sizeof t[1]);
    play_time(jnum(g_play, "month"), t[2], sizeof t[2]);
    snprintf(t[3], sizeof t[3], "%d", (int)jnum(g_play, "count"));
    play_time(jnum(lg, "secs"), t[4], sizeof t[4]);
    usual_hours(t[5], sizeof t[5]);
    snprintf(t[6], sizeof t[6], "%d", (int)jnum(g_play, "consecutive"));
    if (k)
        snprintf(t[7], sizeof t[7], k % 1000 ? "%.1fK" : "%.0fK", k / 1000.0);
    else
        copystr(t[7], sizeof t[7], "-");
    for (i = 0; i < NSTATS; i++)
        IupSetStrAttribute(lbl_stat[i], "TITLE", jnum(g_play, "count") > 0 ? t[i] : "-");
    fill_day();
}

static int month_button(Ihandle *ih, int but, int pressed, int px, int py, char *status)
{
    int d = but == IUP_BUTTON1 && pressed ? month_hit(ih, g_year, g_mon, px, py) : 0;
    int key = g_year * 10000 + (g_mon + 1) * 100 + d;
    (void)status;
    if (d) {
        g_day = key == g_day ? 0 : key;     /* again: back to the month */
        fill_day();
    }
    return IUP_DEFAULT;
}

static void month_step(int by)
{
    month_add(&g_year, &g_mon, by);
    g_day = 0;
    fill_day();
}

static int month_prev(Ihandle *ih) { (void)ih; month_step(-1); return IUP_DEFAULT; }
static int month_next(Ihandle *ih) { (void)ih; month_step(1); return IUP_DEFAULT; }

Ihandle *build_play_tab(void)
{
    Ihandle *g = IupGridBox(NULL), *nav, *right, *body, *stats;
    struct tm v = local(time(NULL));
    int i;
    g_year = v.tm_year + 1900;
    g_mon = v.tm_mon;
    for (i = 0; i < NSTATS; i++) {
        IupAppend(g, IupLabel(STAT_NAMES[i]));
        lbl_stat[i] = IupLabel("-");
        IupSetAttribute(lbl_stat[i], "FONTSTYLE", "Bold");
        IupSetStrf(lbl_stat[i], "RASTERSIZE", "%dx", dp(96));
        IupAppend(g, lbl_stat[i]);
    }
    grid2(g);
    IupSetAttribute(g, "GAPLIN", "8");
    stats = frame("Play time", g);
    IupSetAttribute(stats, "EXPAND", "NO");
    nav = month_nav(&lbl_month, (Icallback)month_prev, (Icallback)month_next);
    cv_month = IupCanvas(NULL);
    IupSetAttribute(cv_month, "BORDER", "NO");
    IupSetStrf(cv_month, "RASTERSIZE", "%dx%d", dp(300), 6 * 2 * g_line + g_line);
    IupSetAttribute(cv_month, "EXPAND", "YES");
    IupSetCallback(cv_month, "ACTION", (Icallback)month_draw);
    IupSetCallback(cv_month, "BUTTON_CB", (Icallback)month_button);
    lbl_day = IupLabel("");
    IupSetAttribute(lbl_day, "EXPAND", "HORIZONTAL");
    g_daylist.cell_h = 2 * g_line + dp(8);
    g_daylist.draw = draw_played;
    g_daylist.empty = "Loading...";
    clist_new(&g_daylist, 300, 80);
    right = IupVbox(nav, cv_month, lbl_day, g_daylist.cv, NULL);
    IupSetAttribute(right, "NGAP", "5");
    body = IupHbox(stats, right, NULL);
    IupSetAttribute(body, "NGAP", "10");
    return page(IupVbox(body, NULL));
}

/* ------------------------------------------------------------------ Sylverant */

static Ihandle *lbl_syl;
static CList g_ships;

static void draw_ship(Ihandle *cv, int i, int x, int y, int w, int h, int sel)
{
    const cJSON *s = cJSON_GetArrayItem(cJSON_GetObjectItem(g_syl, "ships"), i);
    const cJSON *name = cJSON_GetArrayItem(s, 0), *n = cJSON_GetArrayItem(s, 1);
    char t[60];
    int k = cJSON_IsNumber(n) ? (int)n->valuedouble : 0;
    (void)h;
    snprintf(t, sizeof t, "%d hunter%s", k, k == 1 ? "" : "s");
    draw_text(cv, cJSON_IsString(name) ? name->valuestring : "?", x + dp(10), y + dp(5), w / 2 - dp(10), NULL, sel ? "255 255 255" : txt_fg());
    draw_text(cv, t, x + w / 2, y + dp(5), w / 2, NULL, sel ? "255 255 255" : k ? col(C_OK) : col(C_GREY));
}

static int do_syl(Ihandle *ih) { IupHelp(IupGetAttribute(ih, "URL")); return IUP_DEFAULT; }

Ihandle *build_sylverant_tab(void)
{
    static const char *LINKS[][2] = {
        {"Website", "https://sylverant.net/"}, {"Server status", "https://account.sylverant.net/status"},
        {"Quests", "https://sylverant.net/quest-list/"}, {"Commands", "https://sylverant.net/server-commands/"},
        {"Account", "https://account.sylverant.net/"}};
    Ihandle *row = IupHbox(NULL);
    int i;
    lbl_syl = IupLabel("Asking Sylverant...");
    IupSetAttribute(lbl_syl, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_syl, "FONTSTYLE", "Bold");
    g_ships.cell_h = g_line + dp(10);
    g_ships.draw = draw_ship;
    g_ships.empty = "No ships listed.";
    clist_new(&g_ships, 300, 120);
    for (i = 0; i < 5; i++) {
        Ihandle *b = button(LINKS[i][0], (Icallback)do_syl);
        IupSetAttribute(b, "URL", LINKS[i][1]);
        IupAppend(row, b);
    }
    IupSetAttribute(row, "NGAP", "4");
    return page(IupVbox(IupLabel("Sylverant is the Phantasy Star Online server the Dreamcast connects to."), lbl_syl,
                        g_ships.cv, IupLabel("These open in your web browser:"), row, NULL));
}

static void fill_syl(void)
{
    char t[80];
    int n = (int)jnum(g_syl, "total");
    snprintf(t, sizeof t, "%d hunter%s online", n, n == 1 ? "" : "s");
    IupSetStrAttribute(lbl_syl, "TITLE", g_syl ? t : "Can't reach Sylverant right now.");
    clist_set(&g_ships, cJSON_GetArraySize(cJSON_GetObjectItem(g_syl, "ships")), -1);
}

/* ------------------------------------------------------------------ the log's welcome */

void welcome_games(void)                /* the same lines as the modern window's */
{
    const cJSON *e, *next = NULL, *last = cJSON_GetArrayItem(cJSON_GetObjectItem(g_play, "recent"), 0);
    time_t now = time(NULL), first = 0;
    char key[60], text[400], t[24];
    int n = 0;
    cJSON_ArrayForEach(e, cJSON_GetObjectItem(g_events, "events")) {
        time_t a = iso_time(jstr(e, "start")), b = iso_time(jstr(e, "end"));
        if (jbool(e, "tba"))
            continue;
        if (a <= now && b > now && n++ < 2) {
            clock_time(b, t, sizeof t);
            if (jbool(e, "all_day"))
                snprintf(text, sizeof text, ": %s.", jstr(e, "title"));
            else
                snprintf(text, sizeof text, ": %s (until %s).", jstr(e, "title"), t);
            welcome_line("", "On now", C_WARN, text);
        } else if (a > now && (!next || a < first)) {
            next = e;
            first = a;
        }
    }
    if (next) {
        struct tm v = local(first);
        const char *day = day_key(first) == day_key(now) ? (v.tm_hour >= 17 ? "Tonight" : "Today")
                          : day_key(first) == day_key(now + 86400) ? "Tomorrow" : WDAY[v.tm_wday];
        clock_time(first, t, sizeof t);
        snprintf(key, sizeof key, "%s%s%s", day, jbool(next, "all_day") ? "" : " ", jbool(next, "all_day") ? "" : t);
        snprintf(text, sizeof text, ": %s.", jstr(next, "title"));
        welcome_line("", key, C_WARN, text);
    }
    if (last) {
        time_t at = (time_t)jnum(last, "start");
        struct tm v = local(at);
        if (day_key(at) == day_key(now))
            copystr(text, sizeof text, "Last call today: ");
        else if (day_key(at) == day_key(now - 86400))
            copystr(text, sizeof text, "Last call yesterday: ");
        else if (now - at < 6 * 86400)
            snprintf(text, sizeof text, "Last call on %s: ", WDAY[v.tm_wday]);
        else
            snprintf(text, sizeof text, "Last call on %.3s %d: ", MONTH[v.tm_mon], v.tm_mday);
        play_time(jnum(last, "secs"), key, sizeof key);
        welcome_line(text, key, C_OK, ".");
    }
}

/* ------------------------------------------------------------------ messages */

static int take(cJSON **to, const cJSON *m, const char *list)
{
    const cJSON *d = cJSON_GetObjectItem(m, "data");
    if (!d || !cJSON_GetObjectItem(d, list))
        return 0;
    cJSON_Delete(*to);
    *to = cJSON_Duplicate(d, 1);
    return 1;
}

int games_message(const char *type, const cJSON *m)
{
    if (!strcmp(type, "_games")) {
        g_nrows = 0;                    /* the rows point into the old list */
        if (take(&g_games, m, "games")) {
            name_periods();
            fill_games();
            fill_day();
            IupUpdate(cv_evmonth);      /* its covers */
        } else if (!g_games) {
            g_list.empty = "Couldn't load the games list.";
            clist_set(&g_list, 0, -1);
            g_missing |= 1;
        }
        if (g_games && !g_nrows)
            fill_games();
    } else if (!strcmp(type, "_events")) {
        g_nev = 0;                      /* these too */
        if (take(&g_events, m, "events") || g_events) {
            fill_events();
        } else {
            g_evlist.empty = "Couldn't load the events.";
            clist_set(&g_evlist, 0, -1);
            g_missing |= 2;
        }
    } else if (!strcmp(type, "_play")) {
        if (take(&g_play, m, "days"))
            fill_play();
    } else if (!strcmp(type, "_syl")) {
        if (!take(&g_syl, m, "ships")) {
            cJSON_Delete(g_syl);
            g_syl = NULL;
        }
        fill_syl();
    } else {
        return 0;
    }
    return 1;
}

void games_tick(void)                   /* every 15 s: ask again for what didn't come */
{
    if (g_missing & 1)
        fetch("GET", "/api/games", "_games", NULL);
    if (g_missing & 2)
        fetch("GET", "/api/events", "_events", NULL);
    g_missing = 0;
}

void games_refresh(void)
{
    fetch("GET", "/api/games", "_games", NULL);
    fetch("GET", "/api/events", "_events", NULL);
    fetch("GET", "/api/playtime", "_play", NULL);
    fetch("GET", "/api/sylverant", "_syl", NULL);
}
