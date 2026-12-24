/* SPDX-License-Identifier: MPL-2.0 */
/* pics.c - the server's pictures (VMUs, save icons, covers) in the legacy window.
 * One thread at a time fetches, decodes and shrinks them; the GUI thread makes the IUP
 * images, so a slow or missing picture never holds the window up. */
#ifndef _WIN32
#  define _POSIX_C_SOURCE 200809L
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#  include <windows.h>
#endif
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

#define MAX_FRAMES 16
enum { P_WANTED, P_LOADED, P_SHOWN, P_LATER, P_NONE };
typedef struct Pic {
    char path[200], name[24];
    int w, h, iw, ih, state, tries;
    int frames, frame, delay[MAX_FRAMES];   /* an animated save icon: ms per frame */
    long long turn;                 /* when the next frame is due */
    Ihandle *cv;                    /* where it was last drawn; NULL = not since its last turn */
    unsigned char *rgba;            /* all frames, one after the other */
    time_t again;
    struct Pic *next;
} Pic;

static Pic *g_pics;                 /* list and states under net_lock */
static int g_busy, g_npics, g_ncanvas;
static Ihandle *g_canvas[16];

static long long now_ms(void)
{
#ifdef _WIN32
    static DWORD last;
    static long long high;
    DWORD t = GetTickCount();           /* only the GUI thread asks */
    if (t < last)
        high += 1LL << 32;
    last = t;
    return high + t;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
#endif
}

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
    int status = 0, sw, sh, comp, dw = 0, dh = 0, n = 1, i, *delays = NULL;
    char *data = http_get(p->path, &len, &status, NULL, 0);
    unsigned char *px = NULL, *small = NULL;
    if (data && status == 200 && len < (8u << 20)) {
        if (len > 4 && !memcmp(data, "GIF8", 4))
            px = stbi_load_gif_from_memory((unsigned char *)data, (int)len, &delays, &sw, &sh, &n, &comp, 4);
        else
            px = stbi_load_from_memory((unsigned char *)data, (int)len, &sw, &sh, &comp, 4);
    }
    free(data);
    if (px) {
        dw = p->w;
        dh = sh * p->w / sw;
        if (dh > p->h) {
            dh = p->h;
            dw = sw * p->h / sh;
        }
        if (dw >= sw || dh >= sh) {     /* never bigger than it is, but whole times on a high-dpi screen */
            int k = dw / sw, most = dp(100) / 100;
            k = k > most ? most : k < 1 ? 1 : k;
            dw = sw * k;
            dh = sh * k;
        }
        dw = dw < 1 ? 1 : dw;
        dh = dh < 1 ? 1 : dh;
        n = n < 1 ? 1 : n > MAX_FRAMES ? MAX_FRAMES : n;
        small = malloc((size_t)dw * (size_t)dh * 4 * (size_t)n);
        for (i = 0; small && i < n; i++) {
            unsigned char *one = shrink(px + (size_t)sw * (size_t)sh * 4 * (size_t)i, sw, sh, dw, dh);
            if (one) {
                memcpy(small + (size_t)dw * (size_t)dh * 4 * (size_t)i, one, (size_t)dw * (size_t)dh * 4);
                free(one);
            } else {
                free(small);
                small = NULL;
            }
            p->delay[i] = delays && delays[i] >= 20 ? delays[i] : 100;      /* like browsers */
        }
        stbi_image_free(px);
    }
    stbi_image_free(delays);
    net_lock();
    if (small) {
        p->rgba = small;
        p->iw = dw;
        p->ih = dh;
        p->frames = n;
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
    char name[40];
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
    if (p->frames > 1) {
        p->cv = cv;
        snprintf(name, sizeof name, "%s_%d", p->name, p->frame);
    } else {
        copystr(name, sizeof name, p->name);
    }
    IupDrawImage(cv, name, x + (w - p->iw) / 2, y + (h - p->ih) / 2, p->iw, p->ih);
    return 1;
}

void pics_canvas(Ihandle *cv)
{
    if (g_ncanvas < (int)(sizeof g_canvas / sizeof g_canvas[0]))
        g_canvas[g_ncanvas++] = cv;
}

void pics_canvas_gone(Ihandle *cv)
{
    Pic *p;
    int i;
    for (i = 0; i < g_ncanvas; i++)
        if (g_canvas[i] == cv)
            g_canvas[i--] = g_canvas[--g_ncanvas];
    for (p = g_pics; p; p = p->next)
        if (p->cv == cv)
            p->cv = NULL;
}

void pics_pump(void)
{
    Pic *p;
    Ihandle *moved[16];
    int fresh = 0, want = 0, nmoved = 0, i;
    time_t now = time(NULL);
    long long ms = now_ms();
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
            char name[40];
            for (i = 0; i < p->frames; i++) {
                if (p->frames > 1)
                    snprintf(name, sizeof name, "%s_%d", p->name, i);
                else
                    copystr(name, sizeof name, p->name);
                IupSetHandle(name, IupImageRGBA(p->iw, p->ih, px + (size_t)p->iw * (size_t)p->ih * 4 * (size_t)i));
            }
            free(px);
            p->turn = ms + p->delay[0];
            fresh = 1;
        }
        /* the next frame, only for icons on screen: one drawn since its last turn */
        if (p->cv && ms >= p->turn) {
            p->frame = (p->frame + 1) % p->frames;
            p->turn = ms + p->delay[p->frame];
            for (i = 0; i < nmoved && moved[i] != p->cv; i++)
                ;
            if (i == nmoved && i < (int)(sizeof moved / sizeof moved[0]))
                moved[nmoved++] = p->cv;
            p->cv = NULL;
        }
    }
    if (want)
        wake();
    for (i = 0; fresh && i < g_ncanvas; i++)
        IupUpdate(g_canvas[i]);
    for (i = 0; !fresh && i < nmoved; i++)
        IupUpdate(moved[i]);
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
