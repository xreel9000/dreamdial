/* SPDX-License-Identifier: MPL-2.0 */
/* pics.c - the server's pictures (VMUs, save icons, covers) in the legacy window.
 * One thread at a time fetches, decodes and shrinks them; the GUI thread makes the IUP
 * images, so a slow or missing picture never holds the window up. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "legacy.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF
#define STBI_NO_STDIO
#define STBI_NO_THREAD_LOCALS       /* one decoding thread; XP has trouble with them */
#define STBI_MAX_DIMENSIONS 4096
#if defined(__GNUC__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "stb_image.h"
#if defined(__GNUC__)
#  pragma GCC diagnostic pop
#endif

enum { P_WANTED, P_LOADED, P_SHOWN, P_LATER, P_NONE };
typedef struct Pic {
    char path[200], name[24];
    int w, h, iw, ih, state, tries;
    unsigned char *rgba;
    time_t again;
    struct Pic *next;
} Pic;

static Pic *g_pics;                 /* list and states under net_lock */
static int g_busy, g_npics, g_ncanvas;
static Ihandle *g_canvas[16];

/* average the source pixels under each new one; clear pixels don't tint the edges */
static unsigned char *shrink(const unsigned char *src, int sw, int sh, int dw, int dh)
{
    unsigned char *out = malloc((size_t)dw * (size_t)dh * 4);
    int x, y, i, j;
    if (!out)
        return NULL;
    for (y = 0; y < dh; y++)
        for (x = 0; x < dw; x++) {
            int x0 = x * sw / dw, x1 = (x + 1) * sw / dw, y0 = y * sh / dh, y1 = (y + 1) * sh / dh;
            unsigned long r = 0, g = 0, b = 0, a = 0, n = 0;
            unsigned char *o = out + ((size_t)y * (size_t)dw + (size_t)x) * 4;
            if (x1 <= x0) x1 = x0 + 1;
            if (y1 <= y0) y1 = y0 + 1;
            for (j = y0; j < y1; j++)
                for (i = x0; i < x1; i++) {
                    const unsigned char *p = src + ((size_t)j * (size_t)sw + (size_t)i) * 4;
                    r += (unsigned long)p[0] * p[3];
                    g += (unsigned long)p[1] * p[3];
                    b += (unsigned long)p[2] * p[3];
                    a += p[3];
                    n++;
                }
            o[0] = (unsigned char)(a ? r / a : 0);
            o[1] = (unsigned char)(a ? g / a : 0);
            o[2] = (unsigned char)(a ? b / a : 0);
            o[3] = (unsigned char)(a / n);
        }
    return out;
}

static void load_one(Pic *p)        /* path, w and h never change once it's in the list */
{
    size_t len = 0;
    int status = 0, sw, sh, comp, dw = 0, dh = 0;
    char *data = http_get(p->path, &len, &status, NULL, 0);
    unsigned char *px = NULL, *small = NULL;
    if (data && status == 200 && len < (8u << 20))
        px = stbi_load_from_memory((unsigned char *)data, (int)len, &sw, &sh, &comp, 4);
    free(data);
    if (px) {
        dw = p->w;
        dh = sh * p->w / sw;
        if (dh > p->h) {
            dh = p->h;
            dw = sw * p->h / sh;
        }
        if (dw >= sw || dh >= sh) {     /* never bigger than it is */
            dw = sw;
            dh = sh;
        }
        small = shrink(px, sw, sh, dw < 1 ? 1 : dw, dh < 1 ? 1 : dh);
        stbi_image_free(px);
    }
    net_lock();
    if (small) {
        p->rgba = small;
        p->iw = dw < 1 ? 1 : dw;
        p->ih = dh < 1 ? 1 : dh;
        p->state = P_LOADED;
    } else if ((status == 302 || !status) && ++p->tries < 8) {
        p->state = P_LATER;             /* a cover the server is still fetching */
        p->again = time(NULL) + 2 + p->tries;
    } else {
        p->state = P_NONE;
    }
    net_unlock();
}

static void worker(void *unused)
{
    (void)unused;
    for (;;) {
        Pic *p;
        net_lock();
        for (p = g_pics; p && p->state != P_WANTED; p = p->next)
            ;
        if (!p)
            g_busy = 0;
        net_unlock();
        if (!p)
            return;
        load_one(p);
    }
}

static void wake(void)
{
    int start;
    net_lock();
    start = !g_busy;
    g_busy = 1;
    net_unlock();
    if (start)
        run_thread(worker, NULL);
}

int pic_draw(Ihandle *cv, const char *path, int x, int y, int w, int h)
{
    Pic *p;                             /* only this thread changes the list */
    int state;
    for (p = g_pics; p; p = p->next)
        if (p->w == w && p->h == h && !strcmp(p->path, path))
            break;
    if (!p) {
        if (!(p = calloc(1, sizeof *p)))
            return 0;
        copystr(p->path, sizeof p->path, path);
        snprintf(p->name, sizeof p->name, "ddpic%d", g_npics++);
        p->w = w;
        p->h = h;
        net_lock();
        p->next = g_pics;
        g_pics = p;
        net_unlock();
        wake();
        return 0;
    }
    net_lock();
    state = p->state;
    net_unlock();
    if (state != P_SHOWN)
        return 0;
    IupDrawImage(cv, p->name, x + (w - p->iw) / 2, y + (h - p->ih) / 2, p->iw, p->ih);
    return 1;
}

void pics_canvas(Ihandle *cv)
{
    if (g_ncanvas < (int)(sizeof g_canvas / sizeof g_canvas[0]))
        g_canvas[g_ncanvas++] = cv;
}

void pics_canvas_gone(Ihandle *cv)
{
    int i;
    for (i = 0; i < g_ncanvas; i++)
        if (g_canvas[i] == cv)
            g_canvas[i--] = g_canvas[--g_ncanvas];
}

void pics_pump(void)
{
    Pic *p;
    int fresh = 0, want = 0, i;
    time_t now = time(NULL);
    for (p = g_pics; p; p = p->next) {
        unsigned char *px = NULL;
        net_lock();
        if (p->state == P_LOADED) {
            px = p->rgba;
            p->rgba = NULL;
            p->state = P_SHOWN;
        } else if (p->state == P_LATER && now >= p->again) {
            p->state = P_WANTED;
            want = 1;
        }
        net_unlock();
        if (px) {
            IupSetHandle(p->name, IupImageRGBA(p->iw, p->ih, px));
            free(px);
            fresh = 1;
        }
    }
    if (want)
        wake();
    for (i = 0; fresh && i < g_ncanvas; i++)
        IupUpdate(g_canvas[i]);
}

/* dreamcast.online's ".../covers/US/ID.jpg" and Dreamcast Live's "2020/07/name.jpg",
 * both kept by the server */
int cover_path(const cJSON *game, char *out, size_t n)
{
    const char *u = jstr(game, "cover"), *id = strrchr(u, '/'), *dcl;
    size_t l = strlen(u);
    if (strstr(u, "dreamcast.online/") && id && l > 4 && !strcmp(u + l - 4, ".jpg")) {
        snprintf(out, n, "/cover/%s", id + 1);
        return 1;
    }
    dcl = strstr(u, "/uploads/");
    dcl = dcl ? dcl + 9 : jstr(game, "dcl_cover");
    if (*dcl && !strstr(dcl, "..")) {
        snprintf(out, n, "/cover/dcl/%s", dcl);
        return 1;
    }
    return 0;
}
