/* SPDX-License-Identifier: MPL-2.0 */
/* legacy.h - what the legacy window's files share. main.c: start, status, players and
 * the helpers; settings_tab.c; ata_tab.c: Settings > Phone adapter; vmu_tab.c;
 * games_tab.c: Games, Events, My play, Sylverant; clist.c: drawn lists; pics.c: pictures. */
#ifndef DREAMDIAL_LEGACY_H
#define DREAMDIAL_LEGACY_H

#include <stddef.h>
#include <time.h>
#include "iup.h"
#include "iupdraw.h"
#include "cJSON.h"
#include "net.h"

/* ---- main.c ---- */
extern Ihandle *dlg;
extern cJSON *g_settings, *g_info;
extern int g_running, g_dark;
extern int g_syncing;                   /* controls are being filled in: ignore their callbacks */
extern char g_id[96];                   /* Dreamcast Now ID */
extern int g_own_id;
extern int g_line;                      /* a text line's height */
int dp(int n);                          /* n pixels at 100% (96 dpi), on this screen */

enum { C_OK, C_ERR, C_BUSY, C_READY, C_CMD, C_WARN, C_GREY };
const char *col(int c);
const char *txt_bg(void);
const char *txt_fg(void);
const char *sel_bg(void);
void bold_font(char *out, size_t n);

const char *jstr(const cJSON *o, const char *k);
int jbool(const cJSON *o, const char *k);
double jnum(const cJSON *o, const char *k);
void copystr(char *dst, size_t n, const char *src);
int has_nocase(const char *text, const char *part);

cJSON *api(const char *method, const char *path, cJSON *body);     /* waits; frees nothing */
/* on a thread; the reply comes to the tabs' ..._message() as {"type":tag,"data":...} */
void fetch(const char *method, const char *path, const char *tag, cJSON *body);
void take_settings(cJSON *reply);       /* a reply's "settings" replace ours */
void save_setting(const char *key, cJSON *value);                  /* takes value */
void sync_settings(void);
void welcome_line(const char *a, const char *key, int colour, const char *b);     /* one more, key in colour */
void welcome_update(const char *version);
void refill_log(void);                  /* after the log layout changed */
cJSON *player_named(const char *name);  /* from the last player list, or NULL */
void show_tab(int n);
int switch_modern(Ihandle *ih);

/* small builders */
Ihandle *frame(const char *title, Ihandle *child);
Ihandle *button(const char *title, Icallback cb);
Ihandle *droplist(const char *const *names, int n, Icallback cb);
Ihandle *grid2(Ihandle *g);             /* a grid box: label, control per line */
Ihandle *note(const char *text, int lines);                        /* wrapping text */
Ihandle *textbox(int lines);            /* read-only, scrolls */
Ihandle *page(Ihandle *vbox);           /* a tab's margins */
void set_shown(Ihandle *ih, int on);    /* hidden: takes no room */

/* a question or small form: modal_run gives the button's number from 1, 0 if closed */
Ihandle *modal(const char *title, Ihandle *content, const char *b1, const char *b2, const char *b3);
int modal_run(Ihandle *d);
void show_text(const char *title, const char *text);               /* a long text in a window */

/* ---- pics.c ---- */
/* Draws the server's picture at path centred in the box, smaller if it doesn't fit.
 * 0 if it isn't there (yet: it's asked for, and the lists are drawn again when it is). */
int pic_draw(Ihandle *cv, const char *path, int x, int y, int w, int h);
void pics_canvas(Ihandle *cv);          /* a canvas to draw again when pictures arrive */
void pics_canvas_gone(Ihandle *cv);     /* before it's destroyed */
void pics_pump(void);
int cover_path(const cJSON *game, char *out, size_t n);            /* 1 if it has a cover */

/* ---- clist.c: a scrolling list (or grid, with min_w) whose cells are drawn by hand ---- */
typedef struct CList {
    Ihandle *cv;
    int n, sel, cell_h, min_w;          /* min_w 0: one column */
    void (*draw)(Ihandle *cv, int i, int x, int y, int w, int h, int sel);
    void (*pick)(int i);                /* the selection changed */
    void (*open)(int i);                /* double click or Enter */
    void (*menu)(int i);                /* right click */
    const char *empty;                  /* shown when n is 0 */
} CList;
Ihandle *clist_new(CList *l, int w, int h);
void clist_set(CList *l, int n, int sel);
void clist_show(CList *l, int i);       /* scroll to it */
/* text cut with "..." to fit w; returns its height */
int draw_text(Ihandle *cv, const char *text, int x, int y, int w, const char *font, const char *colour);
int text_width(Ihandle *cv, const char *text, const char *font);
void fill(Ihandle *cv, const char *colour, int x, int y, int w, int h);
void outline(Ihandle *cv, const char *colour, int x, int y, int w, int h);

/* ---- the tabs: build, fill in from g_settings, and take a message (1 if it was theirs) ---- */
Ihandle *build_settings_tab(void);
void settings_sync(void);
int settings_message(const char *type, const cJSON *m);

Ihandle *build_ata_tab(void);
void ata_sync(void);
int ata_message(const char *type, const cJSON *m);
void ata_tick(void);                    /* every second */

Ihandle *build_vmu_tab(void);
void vmu_sync(void);
void vmu_tidy(void);                    /* the address or "running" changed */
int vmu_message(const char *type, const cJSON *m);

void welcome_games(void);               /* welcome lines: events and the last call */
Ihandle *build_games_tab(void);
Ihandle *build_events_tab(void);
Ihandle *build_play_tab(void);
Ihandle *build_sylverant_tab(void);
int games_message(const char *type, const cJSON *m);
void games_refresh(void);
void games_tick(void);
void play_time(double secs, char *out, size_t n);                  /* "1h 05m" */

#endif
