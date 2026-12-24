/* SPDX-License-Identifier: MPL-2.0 */
/* clist.c - a list or grid drawn by hand, for rows with pictures; and drawing helpers */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "legacy.h"

void fill(Ihandle *cv, const char *colour, int x, int y, int w, int h)
{
    if (w < 1 || h < 1)
        return;
    IupSetAttribute(cv, "DRAWSTYLE", "FILL");
    IupSetStrAttribute(cv, "DRAWCOLOR", colour);
    IupDrawRectangle(cv, x, y, x + w - 1, y + h - 1);
}

void outline(Ihandle *cv, const char *colour, int x, int y, int w, int h)
{
    IupSetAttribute(cv, "DRAWSTYLE", "STROKE");
    IupSetStrAttribute(cv, "DRAWCOLOR", colour);
    IupDrawRectangle(cv, x, y, x + w - 1, y + h - 1);
    IupSetAttribute(cv, "DRAWSTYLE", "FILL");
}

int text_width(Ihandle *cv, const char *text, const char *font)
{
    int w = 0, h = 0;
    IupSetStrAttribute(cv, "DRAWFONT", font ? font : IupGetGlobal("DEFAULTFONT"));
    IupDrawGetTextSize(cv, text, (int)strlen(text), &w, &h);
    return w;
}

int draw_text(Ihandle *cv, const char *text, int x, int y, int w, const char *font, const char *colour)
{
    char cut[600];
    int tw = 0, th = 0, lo, hi;
    IupSetStrAttribute(cv, "DRAWFONT", font ? font : IupGetGlobal("DEFAULTFONT"));
    IupSetStrAttribute(cv, "DRAWCOLOR", colour);
    copystr(cut, sizeof cut, *text ? text : " ");
    IupDrawGetTextSize(cv, cut, (int)strlen(cut), &tw, &th);
    if (w > 0 && tw > w) {
        lo = 0;
        hi = (int)strlen(cut);
        if (hi > (int)sizeof cut - 4)
            hi = (int)sizeof cut - 4;
        while (lo < hi) {                /* the longest start that fits with "..." */
            char t[sizeof cut + 4];
            int mid = (lo + hi + 1) / 2, k = mid;
            while (k > 0 && ((unsigned char)text[k] & 0xC0) == 0x80)
                k--;                     /* not in the middle of a letter */
            snprintf(t, sizeof t, "%.*s...", k, text);
            IupDrawGetTextSize(cv, t, (int)strlen(t), &tw, NULL);
            if (tw <= w)
                lo = mid;
            else
                hi = mid - 1;
        }
        while (lo > 0 && ((unsigned char)text[lo] & 0xC0) == 0x80)
            lo--;
        snprintf(cut, sizeof cut, "%.*s...", lo, text);
    }
    IupDrawText(cv, cut, (int)strlen(cut), x, y, -1, -1);
    return th;
}

static CList *of(Ihandle *ih) { return (CList *)IupGetAttribute(ih, "CLIST"); }

static int columns(CList *l, int w)
{
    return l->min_w > 0 && w > l->min_w ? w / l->min_w : 1;
}

static void sizes(CList *l, int *w, int *h, int *cols, int *total)
{
    *w = *h = 0;
    IupGetIntInt(l->cv, "DRAWSIZE", w, h);
    *cols = columns(l, *w);
    *total = (l->n + *cols - 1) / *cols * l->cell_h;
}

static void scroll_to(CList *l, int pos)
{
    int w, h, cols, total;
    sizes(l, &w, &h, &cols, &total);
    if (pos > total - h)
        pos = total - h;
    if (pos < 0)
        pos = 0;
    IupSetInt(l->cv, "POSY", pos);
    IupUpdate(l->cv);
}

static void layout(CList *l)
{
    int w, h, cols, total;
    sizes(l, &w, &h, &cols, &total);
    IupSetInt(l->cv, "YMAX", total > 1 ? total : 1);
    IupSetInt(l->cv, "DY", h > 1 ? h : 1);
    IupSetInt(l->cv, "LINEY", l->cell_h / 2);
    scroll_to(l, IupGetInt(l->cv, "POSY"));
}

static int cb_draw(Ihandle *ih, float px, float py)
{
    CList *l = of(ih);
    int w, h, cols, total, i, cw, top;
    (void)px;
    (void)py;
    IupDrawBegin(ih);
    IupDrawGetSize(ih, &w, &h);
    fill(ih, txt_bg(), 0, 0, w, h);
    sizes(l, &cw, &top, &cols, &total);
    top = IupGetInt(ih, "POSY");
    cw = w / cols;
    if (!l->n && l->empty)
        draw_text(ih, l->empty, dp(8), dp(8), w - dp(16), NULL, col(C_GREY));
    for (i = 0; i < l->n; i++) {
        int x = i % cols * cw, y = i / cols * l->cell_h - top;
        if (y + l->cell_h <= 0 || y >= h)
            continue;
        if (i == l->sel)
            fill(ih, sel_bg(), x + 1, y, cw - 2, l->cell_h);
        l->draw(ih, i, x, y, cw, l->cell_h, i == l->sel);
    }
    IupDrawEnd(ih);
    return IUP_DEFAULT;
}

static void choose(CList *l, int i)
{
    if (i < 0 || i >= l->n || i == l->sel)
        return;
    l->sel = i;
    IupUpdate(l->cv);
    if (l->pick)
        l->pick(i);
}

static int cb_button(Ihandle *ih, int but, int pressed, int x, int y, char *status)
{
    CList *l = of(ih);
    int w, h, cols, total, i, c;
    if (!pressed || (but != IUP_BUTTON1 && but != IUP_BUTTON3))
        return IUP_DEFAULT;
    sizes(l, &w, &h, &cols, &total);
    c = x / (w / cols > 0 ? w / cols : 1);
    i = (y + IupGetInt(ih, "POSY")) / l->cell_h * cols + c;
    if (c >= cols || i < 0 || i >= l->n)
        return IUP_DEFAULT;
    choose(l, i);
    if (but == IUP_BUTTON3 && l->menu)
        l->menu(i);
    else if (but == IUP_BUTTON1 && iup_isdouble(status) && l->open)
        l->open(i);
    return IUP_DEFAULT;
}

static int cb_resize(Ihandle *ih, int w, int h)
{
    (void)w;
    (void)h;
    layout(of(ih));
    return IUP_DEFAULT;
}

static int cb_scroll(Ihandle *ih, int op, float px, float py)
{
    (void)op;
    (void)px;
    (void)py;
    IupUpdate(ih);
    return IUP_DEFAULT;
}

static int cb_wheel(Ihandle *ih, float delta, int x, int y, char *status)
{
    CList *l = of(ih);
    int step = l->cell_h > 4 * g_line ? l->cell_h / 2 : l->cell_h;
    (void)x;
    (void)y;
    (void)status;
    scroll_to(l, IupGetInt(ih, "POSY") - (int)(delta * (float)step));
    return IUP_DEFAULT;
}

static int cb_key(Ihandle *ih, int k)
{
    CList *l = of(ih);
    int w, h, cols, total, i = l->sel;
    sizes(l, &w, &h, &cols, &total);
    switch (k) {
    case K_UP: i -= cols; break;
    case K_DOWN: i = i < 0 ? 0 : i + cols; break;
    case K_LEFT: if (cols > 1) i--; break;
    case K_RIGHT: if (cols > 1) i++; break;
    case K_HOME: i = 0; break;
    case K_END: i = l->n - 1; break;
    case K_PGUP: i -= h / l->cell_h * cols; if (i < 0) i = 0; break;
    case K_PGDN: i += h / l->cell_h * cols; if (i >= l->n) i = l->n - 1; break;
    case K_CR: if (i >= 0 && i < l->n && l->open) l->open(i); return IUP_IGNORE;
    default: return IUP_CONTINUE;
    }
    if (i >= 0 && i < l->n) {
        choose(l, i);
        clist_show(l, i);
    }
    return IUP_IGNORE;
}

Ihandle *clist_new(CList *l, int w, int h)
{
    Ihandle *cv = l->cv = IupCanvas(NULL);
    l->sel = -1;
    IupSetAttribute(cv, "CLIST", (char *)l);
    IupSetAttribute(cv, "EXPAND", "YES");
    IupSetAttribute(cv, "SCROLLBAR", "VERTICAL");
    IupSetAttribute(cv, "BORDER", "YES");
    IupSetAttribute(cv, "YMIN", "0");
    IupSetStrf(cv, "RASTERSIZE", "%dx%d", dp(w), dp(h));
    IupSetCallback(cv, "ACTION", (Icallback)cb_draw);
    IupSetCallback(cv, "BUTTON_CB", (Icallback)cb_button);
    IupSetCallback(cv, "RESIZE_CB", (Icallback)cb_resize);
    IupSetCallback(cv, "SCROLL_CB", (Icallback)cb_scroll);
    IupSetCallback(cv, "WHEEL_CB", (Icallback)cb_wheel);
    IupSetCallback(cv, "K_ANY", (Icallback)cb_key);
    pics_canvas(cv);
    return cv;
}

void clist_set(CList *l, int n, int sel)
{
    l->n = n;
    l->sel = sel < n ? sel : -1;
    layout(l);
}

void clist_show(CList *l, int i)
{
    int w, h, cols, total, y, pos = IupGetInt(l->cv, "POSY");
    sizes(l, &w, &h, &cols, &total);
    y = i / cols * l->cell_h;
    if (y < pos)
        scroll_to(l, y);
    else if (y + l->cell_h > pos + h)
        scroll_to(l, y + l->cell_h - h);
}
