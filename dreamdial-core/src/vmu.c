/* vmu.c - see vmu.h. Formats (all Sega's):
 *   .VMS  the raw save file, as stored on the VMU
 *   .VMI  108-byte descriptor the browser downloads first; it names the .VMS
 * Browser uploads arrive as a form field holding a query-string header, a
 * blank line, and the file in base64 with a shuffled alphabet (decoding after
 * dreamcast-cloud-vmu by Robert Dale Smith and dreamuploader by ticky, MIT).
 * Page layout after dreamcast-cloud-vmu, same as dreamdial_vmu.py. */
#define _POSIX_C_SOURCE 200809L

#include "vmu.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "json.h"
#include "log.h"
#include "plat.h"
#include "sjis_table.h"
#include "vmu_pics.h"

#define MAX_FILES 4000
#define MAX_FILE_READ (2 * 1024 * 1024)
#define MAX_HEADER 16384
#define MAX_BODY (1024 * 1024)
#define PAGE_BG 0xF0FFFFL

static const char VMS_MIME[] = "application/x-dreamcast-vms";
static const char VMI_MIME[] = "application/x-dreamcast-vms-info";
static const char HTML_MIME[] = "text/html; charset=Shift_JIS";
static const char *const WEEKDAYS[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
/* the browser's base64 alphabet: index = 6-bit value */
static const char DC_B64[] = "AZOLYNdnETmP6ci3Sze9IyXBhDgfQq7l5batM4rpKJj8CusxRF+k2V0wUGo1vWH/";

/* ------------------------------------------------------------ helpers */

typedef struct {
    uint8_t *p;
    size_t len, cap;
    int err;
} sb_t;

static void sb_put(sb_t *b, const void *d, size_t n)
{
    if (b->err || !n)
        return;
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        uint8_t *np;
        while (cap < b->len + n)
            cap *= 2;
        if (!(np = realloc(b->p, cap))) {
            b->err = 1;
            return;
        }
        b->p = np;
        b->cap = cap;
    }
    memcpy(b->p + b->len, d, n);
    b->len += n;
}

static void sb_puts(sb_t *b, const char *s)
{
    sb_put(b, s, strlen(s));
}

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static void sb_printf(sb_t *b, const char *fmt, ...)
{
    char tmp[2048];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp)
        b->err = 1;
    else
        sb_put(b, tmp, (size_t)n);
}

static void sb_u8(sb_t *b, unsigned v)
{
    uint8_t c = (uint8_t)v;
    sb_put(b, &c, 1);
}

static void sb_le16(sb_t *b, unsigned v)
{
    sb_u8(b, v & 255);
    sb_u8(b, (v >> 8) & 255);
}

/* HTML-escape (& < > " '). Safe byte by byte on Shift-JIS: trail bytes are >= 0x40. */
static void sb_esc(sb_t *b, const char *s)
{
    for (; *s; s++) {
        switch (*s) {
        case '&': sb_puts(b, "&amp;"); break;
        case '<': sb_puts(b, "&lt;"); break;
        case '>': sb_puts(b, "&gt;"); break;
        case '"': sb_puts(b, "&quot;"); break;
        case '\'': sb_puts(b, "&#x27;"); break;
        default: sb_put(b, s, 1);
        }
    }
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static void put16le(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32le(uint8_t *p, uint32_t v) { put16le(p, v & 0xFFFF); put16le(p + 2, v >> 16); }

static int weekday(int y, int m, int d)   /* 0 = Sunday */
{
    static const int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3)
        y -= 1;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

static int valid_time(const vmu_time *t)
{
    static const int mdays[] = { 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int leap = (t->year % 4 == 0 && t->year % 100 != 0) || t->year % 400 == 0;
    if (t->year < 1 || t->month < 1 || t->month > 12 || t->day < 1 || t->hour > 23 || t->hour < 0 ||
        t->minute < 0 || t->minute > 59 || t->second < 0 || t->second > 59)
        return 0;
    return t->day <= mdays[t->month - 1] - (t->month == 2 && !leap);
}

static void time_from(vmu_time *out, time_t t)
{
    struct tm tmv;
    memset(out, 0, sizeof *out);
#ifdef _WIN32
    if (localtime_s(&tmv, &t) != 0)
        return;
#else
    if (!localtime_r(&t, &tmv))
        return;
#endif
    out->year = tmv.tm_year + 1900;
    out->month = tmv.tm_mon + 1;
    out->day = tmv.tm_mday;
    out->hour = tmv.tm_hour;
    out->minute = tmv.tm_min;
    out->second = tmv.tm_sec;
}

static uint64_t time_key(const vmu_time *t)
{
    return ((((uint64_t)t->year * 13 + (uint64_t)t->month) * 32 + (uint64_t)t->day) * 24 + (uint64_t)t->hour) * 3600 +
           (uint64_t)t->minute * 60 + (uint64_t)t->second;
}

static int py_space(uint8_t c)   /* str.strip()'s whitespace, as far as Shift-JIS text can hold it */
{
    return c == ' ' || (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x1F);
}

/* the Unicode character of a Shift-JIS pair (Python's shift_jis codec), 0 = none */
static unsigned sjis_pair(const uint8_t *p, size_t left)
{
    int row = p[0] >= 0x81 && p[0] <= 0x9F ? p[0] - 0x81 : p[0] >= 0xE0 && p[0] <= 0xEA ? p[0] - 0xE0 + 31 : -1;
    if (row < 0 || left < 2 || p[1] < 0x40 || p[1] > 0xFC)
        return 0;
    return SJIS_PAIR[row][p[1] - 0x40];
}

/* Text field of a save, as dreamdial_vmu.py's sjis() then .encode("shift_jis",
 * "replace"): cut at NUL, what Python can't decode -> '?', the ideographic
 * space -> space, stripped. Stays Shift-JIS (the Dreamcast's page is). */
static void sjis_text(const uint8_t *p, size_t n, char *out, size_t cap)
{
    size_t i, k = 0;
    for (i = 0; i < n && p[i] && k + 3 < cap; i++) {
        uint8_t c = p[i];
        unsigned u;
        if (c < 0x80 || (c >= 0xA1 && c <= 0xDF)) {
            out[k++] = (char)c;
        } else if ((u = sjis_pair(p + i, n - i)) != 0) {
            if (u == 0x3000) {
                out[k++] = ' ';
            } else {
                out[k++] = (char)c;
                out[k++] = (char)p[i + 1];
            }
            i++;
        } else {
            out[k++] = '?';     /* one byte, then on with the next (Python's decoder) */
        }
    }
    while (k && py_space((uint8_t)out[k - 1]))
        k--;
    out[k] = 0;
    for (i = 0; py_space((uint8_t)out[i]); i++)
        ;
    if (i)
        memmove(out, out + i, k - i + 1);
}

/* ---------------------------------------------------- VMS header + icon */

typedef struct {
    char shortd[40], longd[72], app[40];
    int nframes, speed;
    uint8_t pal[16][4];            /* r, g, b, transparent */
    int npal;
    const uint8_t *frame[16];      /* packed nibbles (512 bytes) */
    const uint8_t *mono;           /* 128-byte bitmap (ICONDATA_VMS) */
} vms_info_t;

static int is_icondata(const char *vmu_name)
{
    char u[13];
    size_t i;
    for (i = 0; i < 12 && vmu_name[i]; i++)
        u[i] = (char)toupper((unsigned char)vmu_name[i]);
    u[i] = 0;
    return !strcmp(u, "ICONDATA_VMS");
}

static void read_palette(vms_info_t *in, const uint8_t *raw)
{
    int i;
    for (i = 0; i < 16; i++) {
        unsigned c = le16(raw + 2 * i);
        in->pal[i][0] = (uint8_t)(((c >> 8) & 15) * 17);
        in->pal[i][1] = (uint8_t)(((c >> 4) & 15) * 17);
        in->pal[i][2] = (uint8_t)((c & 15) * 17);
        in->pal[i][3] = ((c >> 12) & 15) == 0;
    }
    in->npal = 16;
}

static void vms_info(const uint8_t *vms, size_t len, int game, const char *vmu_name, vms_info_t *in)
{
    size_t hdr = game ? VMU_BLOCK : 0;
    unsigned count, i;
    memset(in, 0, sizeof *in);
    if (is_icondata(vmu_name)) {
        /* icon for the Dreamcast's memory card menu: mono always, colour optional */
        uint32_t mono, color;
        if (len < 0x18)
            return;
        sjis_text(vms, 16, in->shortd, sizeof in->shortd);
        mono = le32(vms + 0x10);
        color = le32(vms + 0x14);
        if (color && (size_t)color + 32 + 512 <= len) {
            read_palette(in, vms + color);
            in->frame[0] = vms + color + 32;
            in->nframes = 1;
        } else if (mono && (size_t)mono + 128 <= len) {
            static const uint8_t bw[2][4] = { { 255, 255, 255, 0 }, { 0, 0, 0, 0 } };
            memcpy(in->pal, bw, sizeof bw);
            in->npal = 2;
            in->mono = vms + mono;
            in->nframes = 1;
        }
        return;
    }
    if (len < hdr + 0x80)
        return;
    sjis_text(vms + hdr, 16, in->shortd, sizeof in->shortd);
    sjis_text(vms + hdr + 16, 32, in->longd, sizeof in->longd);
    sjis_text(vms + hdr + 48, 16, in->app, sizeof in->app);
    count = le16(vms + hdr + 0x40);
    in->speed = le16(vms + hdr + 0x42);
    if (count > (len - hdr - 0x80) / 512)
        count = (unsigned)((len - hdr - 0x80) / 512);
    if (count > 16)
        count = 16;
    if (count) {
        read_palette(in, vms + hdr + 0x60);
        for (i = 0; i < count; i++)
            in->frame[i] = vms + hdr + 0x80 + i * 512;
        in->nframes = (int)count;
    }
}

/* GIF LZW, the same variant as dreamdial_vmu.py's _lzw (identical output). */
typedef struct {
    sb_t *out;
    uint32_t acc;
    int nbits, size;
} lzw_bits;

static void lzw_emit(lzw_bits *b, unsigned code)
{
    b->acc |= (uint32_t)code << b->nbits;
    b->nbits += b->size;
    while (b->nbits >= 8) {
        sb_u8(b->out, b->acc & 0xFF);
        b->acc >>= 8;
        b->nbits -= 8;
    }
}

static void lzw(sb_t *out, const uint8_t *px, size_t n, int min_size)
{
    static uint16_t child[4096][16];   /* (prefix, pixel) -> code; 0 = none */
    unsigned clear = 1u << min_size, eoi = clear + 1, nxt = eoi + 1, prefix;
    lzw_bits b;
    size_t i;
    memset(&b, 0, sizeof b);
    b.out = out;
    b.size = min_size + 1;
    memset(child, 0, sizeof child);
    lzw_emit(&b, clear);
    prefix = px[0];
    for (i = 1; i < n; i++) {
        unsigned k = px[i] & 15;
        if (child[prefix][k]) {
            prefix = child[prefix][k];
            continue;
        }
        lzw_emit(&b, prefix);
        if (nxt < 4096) {
            if (nxt >= (1u << b.size) && b.size < 12)
                b.size++;
            child[prefix][k] = (uint16_t)nxt++;
        } else {
            lzw_emit(&b, clear);
            memset(child, 0, sizeof child);
            nxt = eoi + 1;
            b.size = min_size + 1;
        }
        prefix = k;
    }
    lzw_emit(&b, prefix);
    if (nxt >= (1u << b.size) && b.size < 12)
        b.size++;
    lzw_emit(&b, eoi);
    if (b.nbits)
        sb_u8(out, b.acc & 0xFF);
}

uint8_t *vmu_icon_gif(const uint8_t *vms, size_t len, int game, const char *vmu_name,
                      int scale, long bg, size_t *gif_len)
{
    vms_info_t in;
    uint8_t pal[16][4];
    int trans = -1, i, f, size;
    unsigned delay = 0;
    sb_t b = { 0 };
    static uint8_t px[128 * 128], big[128 * 128];

    vms_info(vms, len, game, vmu_name, &in);
    if (!in.nframes || !in.npal || scale < 1 || scale > 4)
        return NULL;
    for (i = 0; i < 16; i++) {
        if (i < in.npal)
            memcpy(pal[i], in.pal[i], 4);
        else
            pal[i][0] = pal[i][1] = pal[i][2] = 0, pal[i][3] = 1;
        if (pal[i][3] && trans < 0)
            trans = i;
    }
    if (bg >= 0 && trans >= 0) {
        /* flatten onto a background colour (old browsers draw transparency badly) */
        for (i = 0; i < 16; i++)
            if (pal[i][3]) {
                pal[i][0] = (uint8_t)(bg >> 16);
                pal[i][1] = (uint8_t)(bg >> 8);
                pal[i][2] = (uint8_t)bg;
                pal[i][3] = 0;
            }
        trans = -1;
    }
    size = 32 * scale;
    sb_puts(&b, "GIF89a");
    sb_le16(&b, (unsigned)size);
    sb_le16(&b, (unsigned)size);
    sb_u8(&b, 0xF3);
    sb_u8(&b, 0);
    sb_u8(&b, 0);
    for (i = 0; i < 16; i++)
        sb_put(&b, pal[i], 3);
    if (in.nframes > 1) {
        static const uint8_t loop[] = { 0x21, 0xFF, 0x0B, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0',
                                        0x03, 0x01, 0x00, 0x00, 0x00 };
        int sp = in.speed ? in.speed : 10;
        sb_put(&b, loop, sizeof loop);
        /* console speed is in 1/30 s, GIF delays in 1/100 s (never a tie, so this rounds like Python) */
        delay = (unsigned)((sp * 100 + 15) / 30);
        if (delay < 6)
            delay = 6;
    }
    for (f = 0; f < in.nframes; f++) {
        int p, y, x;
        for (p = 0; p < 1024; p++) {
            int v = in.mono ? (in.mono[p / 8] >> (7 - p % 8)) & 1
                            : (p % 2 ? in.frame[f][p / 2] & 15 : in.frame[f][p / 2] >> 4);
            if (trans >= 0 && pal[v][3])
                v = trans;
            px[p] = (uint8_t)v;
        }
        for (y = 0; y < size; y++)
            for (x = 0; x < size; x++)
                big[y * size + x] = px[(y / scale) * 32 + x / scale];
        sb_u8(&b, 0x21);
        sb_u8(&b, 0xF9);
        sb_u8(&b, 4);
        sb_u8(&b, (2 << 2) | (trans >= 0 ? 1 : 0));
        sb_le16(&b, delay);
        sb_u8(&b, trans >= 0 ? (unsigned)trans : 0);
        sb_u8(&b, 0);
        sb_u8(&b, 0x2C);
        sb_le16(&b, 0);
        sb_le16(&b, 0);
        sb_le16(&b, (unsigned)size);
        sb_le16(&b, (unsigned)size);
        sb_u8(&b, 0);
        sb_u8(&b, 4);
        {
            sb_t d = { 0 };
            size_t o;
            lzw(&d, big, (size_t)size * size, 4);
            for (o = 0; o < d.len; o += 255) {
                size_t c = d.len - o < 255 ? d.len - o : 255;
                sb_u8(&b, (unsigned)c);
                sb_put(&b, d.p + o, c);
            }
            if (d.err)
                b.err = 1;
            free(d.p);
        }
        sb_u8(&b, 0);
    }
    sb_u8(&b, 0x3B);
    if (b.err) {
        free(b.p);
        return NULL;
    }
    *gif_len = b.len;
    return b.p;
}

/* ---------------------------------------------------------------- VMI */

static void fixed(uint8_t *dst, const void *src, size_t srclen, size_t n)
{
    memset(dst, 0, n);
    memcpy(dst, src, srclen < n ? srclen : n);
}

void vmu_make_vmi(uint8_t out[108], const char *stem, const char *vmu_name, uint32_t size,
                  const vmu_time *when, int game, int protect, const uint8_t *desc, size_t desc_len)
{
    static const char copyr[] = "DreamDial";
    uint8_t res[8];
    uint32_t ck;
    memset(out, 0, 108);
    fixed(res, stem, strlen(stem), 8);
    ck = (uint32_t)(res[0] & 'S') | (uint32_t)(res[1] & 'E') << 8 | (uint32_t)(res[2] & 'G') << 16 |
         (uint32_t)(res[3] & 'A') << 24;
    put32le(out, ck);
    fixed(out + 4, desc, desc_len, 32);
    fixed(out + 36, copyr, sizeof copyr - 1, 32);
    put16le(out + 68, (unsigned)when->year);
    out[70] = (uint8_t)when->month;
    out[71] = (uint8_t)when->day;
    out[72] = (uint8_t)when->hour;
    out[73] = (uint8_t)when->minute;
    out[74] = (uint8_t)when->second;
    out[75] = (uint8_t)weekday(when->year, when->month, when->day);   /* VMI: 0 = Sunday */
    put16le(out + 76, 0);
    put16le(out + 78, 1);
    memcpy(out + 80, res, 8);
    fixed(out + 88, vmu_name, strlen(vmu_name), 12);
    put16le(out + 100, (game ? 2u : 0u) | (protect ? 1u : 0u));
    put16le(out + 102, 0);
    put32le(out + 104, size);
}

typedef struct {
    char vmu_name[13];
    vmu_time when;         /* year 0 = invalid */
    int game, protect;
} vmi_t;

static int parse_vmi(const uint8_t *d, size_t n, vmi_t *v)
{
    size_t i;
    if (n < 108)
        return -1;
    memset(v, 0, sizeof *v);
    v->when.year = le16(d + 68);
    v->when.month = d[70];
    v->when.day = d[71];
    v->when.hour = d[72];
    v->when.minute = d[73];
    v->when.second = d[74];
    if (!valid_time(&v->when))
        v->when.year = 0;
    for (i = 0; i < 12 && d[88 + i]; i++)
        v->vmu_name[i] = (d[88 + i] >= 0x20 && d[88 + i] < 0x7F) ? (char)d[88 + i] : '?';
    v->game = (le16(d + 100) & 2) != 0;
    v->protect = (le16(d + 100) & 1) != 0;
    return 0;
}

/* ---------------------------------------------------- the folder of saves */

/* Saves are NAME.VMS + NAME.VMI in the store's folder ("Unsorted") or in a
 * VMU: a subfolder with a vmu.json (name, colour, size) written by the app.
 * Save ids: "STEM" or "VMUID/STEM" (dreamdial_vmu.py's split_id). */

#define PATH_CAP 640
#define VMU_NAME_MAX 24

void vmu_init(vmu_store *st, const char *dir)
{
    memset(st, 0, sizeof *st);
    snprintf(st->dir, sizeof st->dir, "%s", dir);
}

static int valid_stem(const char *s)
{
    size_t i;
    for (i = 0; s[i]; i++)
        if (i >= VMU_MAX_STEM || !(isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '-'))
            return 0;
    return i > 0;
}

static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b))
            return 0;
    return *a == *b;
}

static int iends(const char *s, const char *ext)
{
    size_t n = strlen(s), e = strlen(ext);
    return n >= e && ieq(s + n - e, ext);
}

typedef struct {
    char (*names)[64];
    size_t n;
} name_list;

static void collect(void *ctx, const char *name)
{
    name_list *l = ctx;
    if (l->n < MAX_FILES && strlen(name) < 64)
        snprintf(l->names[l->n++], 64, "%s", name);
}

/* a folder's file names (malloc'd list) */
static name_list list_files(const char *dir)
{
    name_list l;
    l.n = 0;
    l.names = malloc(sizeof *l.names * MAX_FILES);
    if (l.names && plat_list_dir(dir, collect, &l) < 0)
        l.n = 0;
    return l;
}

static int join(char *out, size_t cap, const char *dir, const char *name)
{
    int n = snprintf(out, cap, "%s%c%s", dir, PLAT_DIRSEP, name);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *buf;
    size_t n;
    if (!f)
        return NULL;
    buf = malloc(MAX_FILE_READ);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    n = fread(buf, 1, MAX_FILE_READ, f);
    fclose(f);
    *len = n;
    return buf;
}

/* The folder of a VMU id ("" = the store's own folder); -1 if there's no such VMU. */
static int vmu_dir(const vmu_store *st, const char *vmu, char *out, size_t cap)
{
    char meta[PATH_CAP];
    FILE *f;
    if (!vmu[0]) {
        snprintf(out, cap, "%s", st->dir);
        return 0;
    }
    if (!valid_stem(vmu) || join(out, cap, st->dir, vmu) < 0 || join(meta, sizeof meta, out, "vmu.json") < 0)
        return -1;
    if (!(f = fopen(meta, "rb")))
        return -1;
    fclose(f);
    return 0;
}

/* "STEM" or "VMUID/STEM" -> vmu ("" for Unsorted) + stem. 0 ok. */
static int split_id(const char *id, char *vmu, char *stem)
{
    const char *slash = strchr(id, '/');
    vmu[0] = stem[0] = 0;
    if (!slash) {
        if (strlen(id) > VMU_MAX_STEM)
            return -1;
        snprintf(stem, VMU_MAX_STEM + 1, "%s", id);
        return valid_stem(stem) ? 0 : -1;
    }
    if (slash == id || (size_t)(slash - id) > VMU_MAX_STEM || strlen(slash + 1) > VMU_MAX_STEM)
        return -1;
    memcpy(vmu, id, (size_t)(slash - id));
    vmu[slash - id] = 0;
    snprintf(stem, VMU_MAX_STEM + 1, "%s", slash + 1);
    return valid_stem(vmu) && valid_stem(stem) ? 0 : -1;
}

/* path of STEM+EXT in a folder, any case; -1 if not there */
static int find_file(const char *dir, const name_list *l, const char *stem, const char *ext,
                     char *path, size_t cap)
{
    char want[80];
    size_t i;
    snprintf(want, sizeof want, "%s%s", stem, ext);
    for (i = 0; i < l->n; i++)
        if (ieq(l->names[i], want))
            return join(path, cap, dir, l->names[i]);
    return -1;
}

typedef struct {
    char stem[VMU_MAX_STEM + 1];
    char id[2 * VMU_MAX_STEM + 2];        /* "STEM" or "VMUID/STEM" */
    uint8_t *vms;
    size_t len;
    vmi_t vmi;
    uint8_t *vmi_raw;
    size_t vmi_len;
    int64_t mtime;         /* the .VMS file's */
} loaded_t;

static void unload(loaded_t *s)
{
    free(s->vms);
    free(s->vmi_raw);
    memset(s, 0, sizeof *s);
}

static int load(const char *dir, const char *vmu, const name_list *l, const char *stem, loaded_t *out)
{
    char vmi_p[PATH_CAP], vms_p[PATH_CAP];
    memset(out, 0, sizeof *out);
    if (!valid_stem(stem) || find_file(dir, l, stem, ".VMI", vmi_p, sizeof vmi_p) < 0 ||
        find_file(dir, l, stem, ".VMS", vms_p, sizeof vms_p) < 0)
        return -1;
    snprintf(out->stem, sizeof out->stem, "%s", stem);
    if (vmu[0])
        snprintf(out->id, sizeof out->id, "%s/%s", vmu, stem);
    else
        snprintf(out->id, sizeof out->id, "%s", stem);
    out->vmi_raw = read_file(vmi_p, &out->vmi_len);
    out->vms = read_file(vms_p, &out->len);
    if (!out->vmi_raw || !out->vms || parse_vmi(out->vmi_raw, out->vmi_len, &out->vmi) < 0) {
        unload(out);
        return -1;
    }
    if (!out->vmi.when.year)
        time_from(&out->vmi.when, (time_t)plat_file_mtime(vmi_p));
    out->mtime = plat_file_mtime(vms_p);
    return 0;
}

/* load a save by id ("STEM" or "VMUID/STEM") */
static int load_id(const vmu_store *st, const char *id, loaded_t *out)
{
    char vmu[VMU_MAX_STEM + 1], stem[VMU_MAX_STEM + 1], dir[PATH_CAP];
    name_list l;
    int r;
    memset(out, 0, sizeof *out);
    if (split_id(id, vmu, stem) < 0 || vmu_dir(st, vmu, dir, sizeof dir) < 0)
        return -1;
    l = list_files(dir);
    if (!l.names)
        return -1;
    r = load(dir, vmu, &l, stem, out);
    free(l.names);
    return r;
}

/* ---- VMUs (the app makes them; the Dreamcast's page only lists them) ---- */

typedef struct {
    char id[VMU_MAX_STEM + 1];
    char name[VMU_MAX_STEM + 1];          /* the id when vmu.json has no name */
    char key[VMU_MAX_STEM + 1];           /* name in lower case, for sorting */
    char colour[16];
    unsigned size;                        /* 200, 241 or 0 = no limit */
} vmu_folder;

/* the same as dreamdial_vmu.py's clean_vmu_name: printable ASCII, one space between words, 24 chars */
static void clean_name(const char *in, char *out)
{
    char tmp[256];
    size_t i, k = 0;
    int space = 0;
    for (i = 0; in[i] && k + 1 < sizeof tmp; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c < 0x20 || c > 0x7E)
            continue;
        if (c == ' ') {
            space = 1;
            continue;
        }
        if (space && k)
            tmp[k++] = ' ';
        space = 0;
        tmp[k++] = (char)c;
    }
    tmp[k] = 0;
    if (k > VMU_NAME_MAX)
        k = VMU_NAME_MAX;
    while (k && tmp[k - 1] == ' ')
        k--;
    memcpy(out, tmp, k);
    out[k] = 0;
}

static const char *const META_COLOURS[] = { "white", "black", "crystal", "smoke", "blue", "aqua", "green", "yellow", "red", "rose" };
/* what the Dreamcast pages show for them (COLOUR_LABELS below) */
static const char *const META_COLOUR_LABELS[] = { "White", "Black", "Clear", "Smoke", "Blue", "Aqua", "Green", "Yellow", "Red", "Pink" };

static int strcasecmp_ascii(const char *a, const char *b)
{
    for (; *a && tolower((unsigned char)*a) == tolower((unsigned char)*b); a++, b++) {
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

/* one VMU's vmu.json (dreamdial_vmu.py's vmu_meta); -1 if there's no such VMU */
static int read_folder(const vmu_store *st, const char *id, vmu_folder *v)
{
    char dir[PATH_CAP], meta[PATH_CAP];
    uint8_t *raw;
    size_t len, k;
    json *j;
    memset(v, 0, sizeof *v);
    if (!valid_stem(id) || vmu_dir(st, id, dir, sizeof dir) < 0 || join(meta, sizeof meta, dir, "vmu.json") < 0)
        return -1;
    snprintf(v->id, sizeof v->id, "%s", id);
    snprintf(v->colour, sizeof v->colour, "white");
    v->size = 200;
    if ((raw = read_file(meta, &len)) != NULL) {
        if ((j = json_parse((const char *)raw, len, NULL, 0)) != NULL) {
            if (j->type == JSON_OBJ) {
                const json *sz = json_get(j, "size");
                const char *c = json_get_str(j, "colour", "");
                clean_name(json_get_str(j, "name", ""), v->name);
                for (k = 0; k < 10; k++)
                    if (!strcmp(c, META_COLOURS[k]))
                        snprintf(v->colour, sizeof v->colour, "%s", c);
                if (sz && sz->type == JSON_NUM && (sz->num == 200 || sz->num == 241 || sz->num == 0))
                    v->size = (unsigned)sz->num;
            }
            json_free(j);
        }
        free(raw);
    }
    if (!v->name[0])
        snprintf(v->name, sizeof v->name, "%s", v->id);
    for (k = 0; v->name[k]; k++)
        v->key[k] = (char)tolower((unsigned char)v->name[k]);
    v->key[k] = 0;
    return 0;
}

static int folder_cmp(const void *a, const void *b)
{
    const vmu_folder *x = a, *y = b;
    int c = strcmp(x->key, y->key);
    return c ? c : strcmp(x->id, y->id);
}

/* all VMUs, by name then id (malloc'd) */
static vmu_folder *list_vmus(const vmu_store *st, size_t *count)
{
    name_list l = list_files(st->dir);
    vmu_folder *v;
    size_t i, n = 0;
    *count = 0;
    if (!l.names)
        return NULL;
    v = calloc(l.n ? l.n : 1, sizeof *v);
    for (i = 0; v && i < l.n; i++)
        if (read_folder(st, l.names[i], &v[n]) == 0)
            n++;
    free(l.names);
    if (v)
        qsort(v, n, sizeof *v, folder_cmp);
    *count = n;
    return v;
}

/* A VMU picked on a Dreamcast page: the form sends its id, but some browsers
 * send an option's text instead, so a VMU's name works too. Not found = "". */
static void vmu_by_id_or_name(const vmu_store *st, char *v, size_t cap)
{
    vmu_folder meta, *all;
    size_t n = 0, i;
    if (!v[0] || (valid_stem(v) && read_folder(st, v, &meta) == 0))
        return;
    all = list_vmus(st, &n);
    for (i = 0; i < n; i++)
        if (!strcasecmp_ascii(all[i].name, v))
            break;
    if (i < n)
        snprintf(v, cap, "%s", all[i].id);
    else
        v[0] = 0;
    free(all);
}

static int mkdirs(const char *path)
{
    char tmp[480];
    size_t i;
    snprintf(tmp, sizeof tmp, "%s", path);
    for (i = 1; tmp[i]; i++)
        if (tmp[i] == '/' || tmp[i] == '\\') {
            char c = tmp[i];
            if (i == 2 && tmp[1] == ':')   /* C:\ */
                continue;
            tmp[i] = 0;
            plat_mkdir(tmp);
            tmp[i] = c;
        }
    return plat_mkdir(tmp);
}

static int write_file(const char *dir, const char *name, const uint8_t *d, size_t n)
{
    char path[PATH_CAP], tmp[PATH_CAP + 8];
    FILE *f;
    if (join(path, sizeof path, dir, name) < 0)
        return -1;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!(f = fopen(tmp, "wb")))
        return -1;
    if (fwrite(d, 1, n, f) != n) {
        fclose(f);
        remove(tmp);
        return -1;
    }
    if (fclose(f) != 0 || plat_replace_file(tmp, path) < 0) {
        remove(tmp);
        return -1;
    }
    return 0;
}

static int new_stem(const name_list *l, const char *vmu_name, char *out, size_t cap)
{
    char base[9];
    size_t i, k = 0;
    unsigned long n;
    for (i = 0; vmu_name[i] && k < 8; i++) {
        char c = (char)toupper((unsigned char)vmu_name[i]);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            base[k++] = c;
    }
    base[k] = 0;
    if (!k)
        strcpy(base, "SAVE");
    for (n = 0; n < 1000000; n++) {
        char cand[16], digits[12];
        int taken = 0;
        if (n == 0) {
            snprintf(cand, sizeof cand, "%s", base);
        } else {
            int dl = snprintf(digits, sizeof digits, "%lu", n);
            snprintf(cand, sizeof cand, "%.*s%s", 8 - dl, base, digits);
        }
        for (i = 0; i < l->n && !taken; i++) {
            const char *f = l->names[i];
            size_t fl = strlen(f);
            if (fl > 4 && (iends(f, ".VMI") || iends(f, ".VMS")) && fl - 4 == strlen(cand)) {
                char st[64];
                memcpy(st, f, fl - 4);
                st[fl - 4] = 0;
                taken = ieq(st, cand);
            }
        }
        if (!taken) {
            snprintf(out, cap, "%s", cand);
            return 0;
        }
    }
    return -1;
}

/* store a save in VMU vmu ("" = Unsorted) */
static int add_to(vmu_store *st, const char *vmu, const vmu_save *s, char *stem, size_t stemcap)
{
    char name[13], fname[48], dir[PATH_CAP];
    vms_info_t in;
    const char *desc;
    uint8_t vmi[108];
    name_list l;
    size_t i;
    int r = -1;

    if (!s->vms || !s->len || s->len > VMU_MAX_SAVE)
        return -1;
    for (i = 0; i < 12 && s->vmu_name[i]; i++)
        name[i] = (s->vmu_name[i] >= 0x20 && s->vmu_name[i] < 0x7F) ? s->vmu_name[i] : '_';
    name[i] = 0;
    if (!i)
        strcpy(name, "SAVE");
    vms_info(s->vms, s->len, s->game, name, &in);
    desc = in.longd[0] ? in.longd : in.shortd[0] ? in.shortd : name;
    mkdirs(st->dir);
    if (vmu_dir(st, vmu, dir, sizeof dir) < 0)
        return -1;
    l = list_files(dir);
    if (!l.names)
        return -1;
    if (new_stem(&l, name, stem, stemcap) == 0) {
        vmu_make_vmi(vmi, stem, name, (uint32_t)s->len, &s->when, s->game, s->protect,
                     (const uint8_t *)desc, strlen(desc));
        snprintf(fname, sizeof fname, "%s.VMS", stem);
        if (write_file(dir, fname, s->vms, s->len) == 0) {
            snprintf(fname, sizeof fname, "%s.VMI", stem);
            r = write_file(dir, fname, vmi, sizeof vmi);
        }
    }
    free(l.names);
    if (r == 0)
        dpc_log(LOG_INFO, "VMU: stored %s (%s, %u blocks)", name, stem,
                (unsigned)((s->len + VMU_BLOCK - 1) / VMU_BLOCK));
    return r;
}

/* Uploads with no VMU chosen go to the store's own folder (Unsorted). */
int vmu_add(vmu_store *st, const vmu_save *s, char *stem, size_t stemcap)
{
    return add_to(st, "", s, stem, stemcap);
}

/* vmu.json as dreamdial_vmu.py's _write_meta writes it (json.dump: ", " and ": ") */
static int write_meta(const char *dir, const char *name, const char *colour, unsigned size)
{
    sb_t meta = { 0 };
    size_t i;
    int r;
    sb_puts(&meta, "{\"name\": \"");
    for (i = 0; name[i]; i++) {
        if (name[i] == '"' || name[i] == '\\')
            sb_u8(&meta, '\\');
        sb_u8(&meta, (unsigned char)name[i]);
    }
    sb_printf(&meta, "\", \"colour\": \"%s\", \"size\": %u}", colour, size);
    r = meta.err ? -1 : write_file(dir, "vmu.json", meta.p, meta.len);
    free(meta.p);
    return r;
}

/* A new empty VMU, as dreamdial_vmu.py's create_vmu: the id is made from the name. 0 ok. */
static int create_vmu(vmu_store *st, const char *name_in, const char *colour_in, char *id, size_t cap)
{
    char name[VMU_MAX_STEM + 1], slug[128], base[32], dir[PATH_CAP];
    const char *colour = "white";
    size_t i, k = 0, n;
    unsigned long num = 1;
    name_list l;
    int r;
    clean_name(name_in, name);
    if (!name[0])
        strcpy(name, "VMU");
    for (i = 0; i < 10; i++)        /* the value, or the label the Dreamcast's browser may send */
        if (!strcasecmp_ascii(colour_in, META_COLOURS[i]) || !strcasecmp_ascii(colour_in, META_COLOUR_LABELS[i]))
            colour = META_COLOURS[i];
    for (i = 0; name[i] && k + 1 < sizeof slug; i++) {
        char c = name[i];
        if (!(isalnum((unsigned char)c) || c == '_' || c == '-'))
            c = '-';
        if (c == '-' && k && slug[k - 1] == '-')
            continue;
        slug[k++] = c;
    }
    slug[k] = 0;
    i = 0;
    while (slug[i] == '-')
        i++;
    n = strlen(slug + i);
    while (n && slug[i + n - 1] == '-')
        n--;
    if (n > 24)
        n = 24;
    memcpy(base, slug + i, n);
    base[n] = 0;
    if (!base[0])
        strcpy(base, "VMU");
    mkdirs(st->dir);
    l = list_files(st->dir);
    if (!l.names)
        return -1;
    snprintf(id, cap, "%s", base);
    for (;;) {
        int taken = 0;
        for (i = 0; i < l.n && !taken; i++)
#ifdef _WIN32
            taken = ieq(l.names[i], id);
#else
            taken = !strcmp(l.names[i], id);
#endif
        if (!taken)
            break;
        snprintf(id, cap, "%s-%lu", base, ++num);
    }
    free(l.names);
    if (join(dir, sizeof dir, st->dir, id) < 0)
        return -1;
    plat_mkdir(dir);
    r = write_meta(dir, name, colour, 200);
    if (r == 0)
        dpc_log(LOG_INFO, "VMU: new VMU %s (%s)", name, id);
    return r;
}

int vmu_delete(vmu_store *st, const char *id)
{
    static const char *const exts[] = { ".VMI", ".VMS", ".gif" };
    char vmu[VMU_MAX_STEM + 1], stem[VMU_MAX_STEM + 1], dir[PATH_CAP], path[PATH_CAP];
    name_list l;
    size_t i;
    int gone = 0;
    if (split_id(id, vmu, stem) < 0 || vmu_dir(st, vmu, dir, sizeof dir) < 0)
        return 0;
    l = list_files(dir);
    if (!l.names)
        return 0;
    for (i = 0; i < 3; i++)
        if (find_file(dir, &l, stem, exts[i], path, sizeof path) == 0 && remove(path) == 0)
            gone = 1;
    free(l.names);
    return gone;
}

/* ------------------------------------------------------ browser uploads */

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* One field of a query string / urlencoded body ("+" = space, %XX).
 * Returns the decoded length, or -1 if the key isn't there. Last one wins. */
static long form_get(const uint8_t *s, size_t n, const char *key, uint8_t *out, size_t cap)
{
    size_t i = 0, kl = strlen(key);
    long found = -1;
    while (i <= n) {
        size_t j = i, eq;
        while (j < n && s[j] != '&')
            j++;
        for (eq = i; eq < j && s[eq] != '='; eq++)
            ;
        /* keys here are plain ASCII words; compare them undecoded */
        if (eq - i == kl && !memcmp(s + i, key, kl)) {
            size_t k = 0, p;
            for (p = eq + 1; p < j && k < cap; p++) {
                int hi, lo;
                if (s[p] == '+') {
                    out[k++] = ' ';
                } else if (s[p] == '%' && p + 2 < j &&
                           (hi = hexval(s[p + 1])) >= 0 && (lo = hexval(s[p + 2])) >= 0) {
                    out[k++] = (uint8_t)(hi << 4 | lo);
                    p += 2;
                } else {
                    out[k++] = s[p];
                }
            }
            found = (long)k;
        }
        i = j + 1;
    }
    return found;
}

static long form_str(const uint8_t *s, size_t n, const char *key, char *out, size_t cap)
{
    long r = form_get(s, n, key, (uint8_t *)out, cap - 1);
    out[r < 0 ? 0 : r] = 0;
    return r;
}

static void strip(char *s)
{
    size_t n = strlen(s), i = 0;
    while (n && isspace((unsigned char)s[n - 1]))
        s[--n] = 0;
    while (isspace((unsigned char)s[i]))
        i++;
    memmove(s, s + i, n - i + 1);
}

int vmu_decode_upload(const uint8_t *text, size_t n, vmu_save *out, char *err, size_t errlen)
{
    uint8_t *t, *head;
    size_t tl = 0, i, hl, body;
    char name[64], fs_s[32], tm[40], tp[8];
    uint32_t acc = 0;
    int bits = 0, sextets = 0;
    long fs;

    memset(out, 0, sizeof *out);
    if (!(t = malloc(n + 1)) || !(head = malloc(n + 1))) {
        free(t);
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    /* newlines -> \n, leading newlines dropped */
    for (i = 0; i < n; i++) {
        uint8_t c = text[i];
        if (c == '\r') {
            if (i + 1 < n && text[i + 1] == '\n')
                continue;
            c = '\n';
        }
        if (c == '\n' && tl == 0)
            continue;
        t[tl++] = c;
    }
    for (i = 0; i + 1 < tl && !(t[i] == '\n' && t[i + 1] == '\n'); i++)
        ;
    if (i + 1 < tl) {
        hl = i;
        body = i + 2;
    } else {
        for (i = 0; i < tl && t[i] != '\n'; i++)
            ;
        hl = i;
        body = i < tl ? i + 1 : tl;
    }
    for (i = 0; i < hl; i++)
        head[i] = t[i] == '\n' ? '&' : t[i];
    form_str(head, hl, "filename", name, sizeof name);
    form_str(head, hl, "fs", fs_s, sizeof fs_s);
    form_str(head, hl, "tm", tm, sizeof tm);
    form_str(head, hl, "tp", tp, sizeof tp);
    free(head);
    strip(name);
    if (!name[0]) {
        free(t);
        snprintf(err, errlen, "the upload didn't include a file name");
        return -1;
    }
    out->vms = malloc(tl - body + 4);
    if (!out->vms) {
        free(t);
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    for (i = body; i < tl; i++) {
        const char *p;
        if (t[i] == '=')
            break;
        if (!t[i] || !(p = strchr(DC_B64, t[i])))
            continue;                         /* whitespace and stray bytes */
        acc = acc << 6 | (uint32_t)(p - DC_B64);
        bits += 6;
        sextets++;
        if (bits >= 8) {
            bits -= 8;
            out->vms[out->len++] = (uint8_t)(acc >> bits);
        }
    }
    free(t);
    if (sextets % 4 == 1) {
        snprintf(err, errlen, "the save data was damaged (bad base64)");
        goto fail;
    }
    fs = strtol(fs_s, NULL, 10);
    if (fs > 0 && (size_t)fs <= out->len)
        out->len = (size_t)fs;
    if (out->len < VMU_BLOCK) {
        snprintf(err, errlen, "the save data was too short (%u bytes)", (unsigned)out->len);
        goto fail;
    }
    if (out->len > VMU_MAX_SAVE) {
        snprintf(err, errlen, "the save data was too large");
        goto fail;
    }
    snprintf(out->vmu_name, sizeof out->vmu_name, "%.12s", name);
    {
        size_t tml = strlen(tm);
        int ok = tml == 14 || tml == 15;
        for (i = 0; ok && i < tml; i++)
            ok = tm[i] >= '0' && tm[i] <= '9';
        if (ok) {
            vmu_time w;
            sscanf(tm, "%4d%2d%2d%2d%2d%2d", &w.year, &w.month, &w.day, &w.hour, &w.minute, &w.second);
            ok = valid_time(&w);
            if (ok)
                out->when = w;
        }
        if (!ok)
            time_from(&out->when, time(NULL));
    }
    out->game = !strcmp(tp, "1");
    return 0;
fail:
    free(out->vms);
    out->vms = NULL;
    return -1;
}

/* multipart/form-data field (Dream Passport writes boundary lines without
 * the leading "--"). Points into body; -1 if not found. */
static long multipart_get(const char *ctype, const uint8_t *body, size_t n, const char *field,
                          const uint8_t **val)
{
    char bnd[128];
    const char *b = strstr(ctype, "boundary=");
    size_t bl, pos, i;
    int pass, dp_style = 1;
    long found = -1;
    if (!b)
        return -1;
    b += 9;
    if (*b == '"')
        b++;
    for (bl = 0; b[bl] && b[bl] != '"' && b[bl] != ';' && bl + 3 < sizeof bnd; bl++)
        bnd[bl] = b[bl];
    bnd[bl] = 0;
    if (!bl)
        return -1;

    /* a delimiter line: "--B" / "--B--" (or "B" / "B--" when the browser left the dashes off) */
    for (pass = 0; pass < 2; pass++) {
        size_t part = 0;
        int in_part = 0;
        pos = 0;
        while (pos <= n) {
            size_t e = pos, ls, le;
            int delim = 0;
            while (e < n && body[e] != '\n')
                e++;
            ls = pos;
            le = e;
            while (ls < le && isspace(body[ls]))
                ls++;
            while (le > ls && isspace(body[le - 1]))
                le--;
            if (pass == 0 || !dp_style) {
                if (le - ls >= bl + 2 && body[ls] == '-' && body[ls + 1] == '-' && !memcmp(body + ls + 2, bnd, bl) &&
                    (le - ls == bl + 2 || (le - ls == bl + 4 && body[le - 1] == '-' && body[le - 2] == '-')))
                    delim = 1;
            } else {
                if (le - ls >= bl && !memcmp(body + ls, bnd, bl) &&
                    (le - ls == bl || (le - ls == bl + 2 && body[le - 1] == '-' && body[le - 2] == '-')))
                    delim = 1;
            }
            if (delim) {
                if (pass == 0) {
                    dp_style = 0;     /* normal multipart: pass 1 uses "--B" lines */
                    break;
                }
                if (in_part) {
                    /* part = body[part .. pos), minus the line break before the delimiter */
                    size_t end = pos, hs = part, he;
                    if (end > part && body[end - 1] == '\n')
                        end--;
                    if (end > part && body[end - 1] == '\r')
                        end--;
                    /* headers end at the first empty line */
                    for (he = hs; he < end;) {
                        size_t x = he;
                        while (x < end && body[x] != '\n')
                            x++;
                        if (x == he || (x == he + 1 && body[he] == '\r')) {
                            char hdrs[1024];
                            size_t hn = he - hs < sizeof hdrs - 1 ? he - hs : sizeof hdrs - 1;
                            const char *nm;
                            memcpy(hdrs, body + hs, hn);
                            hdrs[hn] = 0;
                            for (i = 0; i < hn; i++)
                                if (!hdrs[i])
                                    hdrs[i] = ' ';
                            /* name="..." as its own parameter (not filename=) */
                            for (nm = hdrs; (nm = strstr(nm, "name=")) != NULL; nm += 5) {
                                if (nm > hdrs && nm[-1] != ';' && nm[-1] != ' ' && nm[-1] != '\t')
                                    continue;
                                nm += 5;
                                {
                                    char v[64];
                                    size_t k = 0;
                                    int q = *nm == '"';
                                    if (q)
                                        nm++;
                                    while (*nm && k < sizeof v - 1 && (q ? *nm != '"' : (*nm != ';' && !isspace((unsigned char)*nm))))
                                        v[k++] = *nm++;
                                    v[k] = 0;
                                    if (!strcmp(v, field)) {
                                        size_t cs = x < end ? x + 1 : end;
                                        *val = body + cs;
                                        found = (long)(end - cs);
                                    }
                                }
                                break;
                            }
                            break;
                        }
                        he = x + 1;
                    }
                }
                in_part = 1;
                part = e + 1;
            }
            pos = e + 1;
        }
        /* pass 0 only checks for proper "--B" lines; if there are none, pass 1 reads "B" lines */
    }
    return found;
}

/* ------------------------------------------------------------ the page */

typedef struct {
    loaded_t s;
    vms_info_t in;
    uint64_t key;
} entry_t;

static int entry_cmp(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;
    return x->key < y->key ? 1 : x->key > y->key ? -1 : strcmp(x->s.stem, y->s.stem);
}

/* a folder's saves, newest first (malloc'd; free with free_entries) */
static entry_t *load_entries(const char *dir, const char *vmu, size_t *count)
{
    name_list l = list_files(dir);
    entry_t *e;
    size_t i, n = 0;
    *count = 0;
    if (!l.names)
        return NULL;
    e = calloc(l.n ? l.n : 1, sizeof *e);
    for (i = 0; e && i < l.n; i++) {
        char stem[64];
        size_t fl = strlen(l.names[i]);
        if (!iends(l.names[i], ".VMI") || fl - 4 > VMU_MAX_STEM)
            continue;
        memcpy(stem, l.names[i], fl - 4);
        stem[fl - 4] = 0;
        if (load(dir, vmu, &l, stem, &e[n].s) < 0)
            continue;
        vms_info(e[n].s.vms, e[n].s.len, e[n].s.vmi.game, e[n].s.vmi.vmu_name, &e[n].in);
        e[n].key = time_key(&e[n].s.vmi.when);
        n++;
    }
    free(l.names);
    if (e)
        qsort(e, n, sizeof *e, entry_cmp);
    *count = n;
    return e;
}

static void free_entries(entry_t *e, size_t n)
{
    size_t i;
    for (i = 0; e && i < n; i++)
        unload(&e[i].s);
    free(e);
}

static unsigned blocks_of(size_t len)
{
    return (unsigned)((len + VMU_BLOCK - 1) / VMU_BLOCK);
}

/* one table per save (dreamdial_vmu.py's _dc_rows); returns the blocks used */
static unsigned dc_rows(const entry_t *e, size_t n, sb_t *rows)
{
    size_t i;
    unsigned used = 0;
    for (i = 0; i < n; i++) {
        const entry_t *x = &e[i];
        const vmu_time *w = &x->s.vmi.when;
        const char *title = x->in.longd[0] ? x->in.longd : x->in.shortd[0] ? x->in.shortd : x->s.vmi.vmu_name;
        const char *kind = is_icondata(x->s.vmi.vmu_name) ? "ICON" : x->s.vmi.game ? "GAME" : "DATA";
        unsigned blocks = blocks_of(x->s.len);
        used += blocks;
        sb_printf(rows, "<table width='598' cellspacing='0' cellpadding='2' border='0'><tr%s>"
                  "<td width='68' align='center'>", i % 2 == 0 ? " bgcolor='#eeeeee'" : "");
        if (x->in.nframes)
            sb_printf(rows, "<img src='/icon/%s.gif' width='64' height='64' alt='' border='0'>", x->s.id);
        else
            sb_puts(rows, "&nbsp;");
        sb_puts(rows, "</td><td><table width='100%' cellspacing='0' cellpadding='0' border='0'><tr><td>");
        sb_esc(rows, title);
        sb_printf(rows, " <font size='2' color='#666666'>%s</font></td></tr><tr><td><strong>", kind);
        sb_esc(rows, x->s.vmi.vmu_name);
        sb_puts(rows, "</strong> <font size='2'>");
        sb_esc(rows, x->in.shortd);
        sb_printf(rows, "</font></td></tr><tr><td><font size='2'>%04d-%02d-%02d %02d:%02d (%s) &nbsp; %u block%s</font>"
                  "</td></tr></table></td><td width='70' align='right'>"
                  "<form method='get' action='/dl/%s.VMI'><input type='submit' value='Save'></form>"
                  "<form method='get' action='/delete'><input type='hidden' name='f' value='%s'>"
                  "<input type='submit' value='Delete'></form></td></tr></table>",
                  w->year, w->month, w->day, w->hour, w->minute, WEEKDAYS[weekday(w->year, w->month, w->day)],
                  blocks, blocks == 1 ? "" : "s", x->s.id, x->s.id);
    }
    return used;
}

/* ---- the pages (dreamdial_vmu.py's dc_*; byte for byte the same) ---- */

static const char *const COLOURS[] = { "white", "black", "crystal", "smoke", "blue", "aqua", "green", "yellow", "red", "rose" };
static const char *const COLOUR_LABELS[] = { "White", "Black", "Clear", "Smoke", "Blue", "Aqua", "Green", "Yellow", "Red", "Pink" };
#define N_COLOURS 10

static const char DC_HEAD[] = "<html><head><meta http-equiv='Content-Type' content='text/html; charset=Shift_JIS'>"
                              "<title>DreamDial VMU Cloud</title></head>"
                              "<body bgcolor='#f0ffff' text='#000000' link='#0000cc' vlink='#0000cc'><center>";
static const char DC_TAIL[] = "</center></body></html>";

static void sb_pl(sb_t *b, unsigned n, const char *word)
{
    sb_printf(b, "%u %s%s", n, word, n == 1 ? "" : "s");
}

/* a storage bar made of table cells (no images) */
static void dc_meter(sb_t *b, unsigned used, unsigned size, unsigned width, unsigned height)
{
    unsigned fill;
    const char *colour;
    if (!size) {
        sb_printf(b, "<table width='%u' cellspacing='0' cellpadding='0' border='0'><tr>"
                  "<td bgcolor='#9a978f' height='%u'></td></tr></table>", width, height);
        return;
    }
    fill = (2 * width * used + size) / (2 * size);
    if (fill > width)
        fill = width;
    colour = used >= size ? "#d8232c" : used * 100 > size * 85 ? "#e0a800" : "#2fa84f";
    sb_printf(b, "<table width='%u' cellspacing='0' cellpadding='0' border='0'><tr>", width);
    if (fill)
        sb_printf(b, "<td width='%u' bgcolor='%s' height='%u'></td>", fill, colour, height);
    if (width - fill)
        sb_printf(b, "<td width='%u' bgcolor='#cfcfcf' height='%u'></td>", width - fill, height);
    sb_puts(b, "</tr></table>");
}

static void dc_message_box(sb_t *b, const char *msg)
{
    if (!msg || !msg[0])
        return;
    sb_puts(b, "<table width='598' cellpadding='4'><tr><td bgcolor='#ffffcc'>");
    sb_esc(b, msg);
    sb_puts(b, "</td></tr></table>");
}

static void dc_upload_form(sb_t *b, const vmu_folder *v, size_t nv, const char *to, int whole_link)
{
    sb_puts(b, "<table width='598' bgcolor='#dcdcdc' cellspacing='4' cellpadding='4'><tr><td>"
            "<form method='post' action='/upload' enctype='multipart/form-data'>"
            "<b>Back up a save:</b> <input type='vmfile' name='vmFile'>");
    /* no drop-down: the Dreamcast's browser sends the preselected item whatever
     * you pick. A VMU's own page backs up into it; the main page into Unsorted. */
    (void)v;
    if (to[0])
        sb_printf(b, "<input type='hidden' name='to' value='%s'>", to);
    sb_puts(b, " <input type='submit' value='Upload'></form>");
    if (nv && whole_link)
        sb_puts(b, "<font size='2'>This goes to Unsorted. To back up into a VMU, open it below first.</font><br>");
    if (whole_link)
        sb_puts(b, "<font size='2'><a href='/whole'>Back up a whole VMU</a> &nbsp;(all its saves, one after another)</font>");
    sb_puts(b, "</td></tr></table><br>");
}

static void dc_blocks(sb_t *b, unsigned used, unsigned size)
{
    if (size)
        sb_printf(b, "%u / %u blocks", used, size);
    else
        sb_printf(b, "%u blocks, no limit", used);
}

/* the note after an upload or a delete (dreamdial_vmu.py's dc_message) */
static void dc_message(const char *code, const char *save_in, const char *vmu_name, char *out, size_t cap)
{
    const char *save = "the save";
    size_t i, n = strlen(save_in);
    int ok = n >= 1 && n <= 12;
    for (i = 0; ok && i < n; i++)
        ok = (unsigned char)save_in[i] >= 0x20 && (unsigned char)save_in[i] <= 0x7E;
    if (ok)
        save = save_in;
    out[0] = 0;
    if (!strcmp(code, "ok")) {
        if (vmu_name[0])
            snprintf(out, cap, "Backed up %s to %s.", save, vmu_name);
        else
            snprintf(out, cap, "Backed up %s.", save);
    } else if (!strcmp(code, "same")) {
        snprintf(out, cap, "%s is already here and unchanged: skipped.", save);
    } else if (!strcmp(code, "name")) {
        snprintf(out, cap, "%s already has a save named %s, so this one went to Unsorted.", vmu_name, save);
    } else if (!strcmp(code, "game")) {
        snprintf(out, cap, "%s already has a mini-game, so this one went to Unsorted.", vmu_name);
    } else if (!strcmp(code, "full")) {
        snprintf(out, cap, "%s doesn't have room for %s, so it went to Unsorted.", vmu_name, save);
    } else if (!strcmp(code, "gone")) {
        snprintf(out, cap, "That VMU is gone, so %s went to Unsorted.", save);
    } else if (!strcmp(code, "del")) {
        snprintf(out, cap, "Deleted.");
    }
}

static unsigned blocks_used(const entry_t *e, size_t n)
{
    size_t i;
    unsigned used = 0;
    for (i = 0; i < n; i++)
        used += blocks_of(e[i].s.len);
    return used;
}

static entry_t *folder_entries(const vmu_store *st, const char *vmu, size_t *n)
{
    char dir[PATH_CAP];
    *n = 0;
    return vmu_dir(st, vmu, dir, sizeof dir) == 0 ? load_entries(dir, vmu, n) : NULL;
}

/* the home page: VMU pictures (or, with no VMUs yet, the saves themselves) */
static void dc_page(const vmu_store *st, const char *message, sb_t *b)
{
    size_t nv = 0, nu = 0, total = 0, i;
    vmu_folder *vmus = list_vmus(st, &nv);
    entry_t *loose = load_entries(st->dir, "", &nu);
    sb_t cells[1] = { { 0 } };
    unsigned cell = 0;

    sb_puts(b, DC_HEAD);
    if (!nv) {
        sb_puts(b, "<table width='598' cellpadding='4' cellspacing='0'><tr><td>"
                "<font size='6'><b>Dream<font color='#f0661c'>Dial</font> VMU Cloud</b></font><br>"
                "<font size='2'>Saves kept on your PC: ");
        sb_pl(b, (unsigned)nu, "save");
        sb_puts(b, ".</font></td></tr></table>");
        dc_message_box(b, message);
        dc_upload_form(b, NULL, 0, "", 1);
        if (nu)
            dc_rows(loose, nu, b);
        else
            sb_puts(b, "<p>No saves yet. Upload one from your VMU above.</p>");
        sb_puts(b, DC_TAIL);
        free_entries(loose, nu);
        free(vmus);
        return;
    }
    for (i = 0; i < nv; i++) {
        size_t n;
        entry_t *e = folder_entries(st, vmus[i].id, &n);
        unsigned used = blocks_used(e, n);
        total += n;
        if (cell % 4 == 0)
            sb_puts(cells, "<tr align='center' valign='top'>");
        sb_printf(cells, "<td width='25%%'><a href='/v/%s'><img src='/pic/%s.gif' width='40' height='58' border='0' alt=''><br>",
                  vmus[i].id, vmus[i].colour);
        sb_esc(cells, vmus[i].name);
        sb_puts(cells, "</a><center>");
        dc_meter(cells, used, vmus[i].size, 100, 6);
        sb_puts(cells, "</center><font size='2'>");
        if (n)
            sb_pl(cells, (unsigned)n, "save");
        else
            sb_puts(cells, "empty");
        sb_puts(cells, " &middot; ");
        dc_blocks(cells, used, vmus[i].size);
        sb_puts(cells, "</font></td>");
        if (cell % 4 == 3)
            sb_puts(cells, "</tr>");
        cell++;
        free_entries(e, n);
    }
    total += nu;
    if (cell % 4 == 0)
        sb_puts(cells, "<tr align='center' valign='top'>");
    sb_puts(cells, "<td width='25%'><a href='/v/'><img src='/pic/unsorted.gif' width='40' height='58' border='0' alt=''>"
            "<br>Unsorted</a><br><font size='2'>");
    if (nu)
        sb_pl(cells, (unsigned)nu, "save");
    else
        sb_puts(cells, "empty");
    sb_puts(cells, "</font></td></tr>");

    sb_puts(b, "<table width='598' cellpadding='4' cellspacing='0'><tr><td>"
            "<font size='6'><b>Dream<font color='#f0661c'>Dial</font> VMU Cloud</b></font><br>"
            "<font size='2'>Saves kept on your PC: ");
    sb_pl(b, (unsigned)nv, "VMU");
    sb_puts(b, ", ");
    sb_pl(b, (unsigned)total, "save");
    sb_puts(b, ".</font></td></tr></table>");
    dc_message_box(b, message);
    dc_upload_form(b, vmus, nv, "", 1);
    sb_puts(b, "<table width='598' cellspacing='6' cellpadding='2'>");
    sb_put(b, cells->p, cells->len);
    if (cells->err)
        b->err = 1;
    sb_puts(b, "</table>");
    sb_puts(b, DC_TAIL);
    free(cells->p);
    free_entries(loose, nu);
    free(vmus);
}

/* one VMU's saves (vmu "" = Unsorted); -1 if that VMU is gone */
static int dc_vmu_page(const vmu_store *st, const char *vmu, const char *code, const char *save, sb_t *b)
{
    size_t nv = 0, n = 0, i;
    vmu_folder *vmus = list_vmus(st, &nv), meta;
    entry_t *e;
    unsigned used;
    char msg[200];
    int first = 1;

    if (!nv) {
        free(vmus);
        dc_message(code, save, "", msg, sizeof msg);
        dc_page(st, msg, b);
        return 0;
    }
    if (vmu[0] && read_folder(st, vmu, &meta) < 0) {
        free(vmus);
        return -1;
    }
    e = folder_entries(st, vmu, &n);
    used = blocks_used(e, n);
    sb_puts(b, DC_HEAD);
    sb_puts(b, "<table width='598' cellpadding='4' cellspacing='0'><tr>");
    if (vmu[0]) {
        sb_printf(b, "<td width='52'><img src='/pic/%s.gif' width='40' height='58' alt=''></td><td><font size='5'><b>", meta.colour);
        sb_esc(b, meta.name);
        sb_puts(b, "</b></font><br>");
        dc_meter(b, used, meta.size, 260, 8);
        sb_puts(b, "<font size='2'>");
        sb_pl(b, (unsigned)n, "save");
        if (meta.size) {
            sb_printf(b, ", %u of %u blocks used", used, meta.size);
        } else {
            sb_puts(b, ", ");
            sb_pl(b, used, "block");
            sb_puts(b, ", no limit");
        }
        sb_puts(b, "</font></td>");
    } else {
        sb_puts(b, "<td width='52'><img src='/pic/unsorted.gif' width='40' height='58' alt=''></td>"
                "<td><font size='5'><b>Unsorted</b></font><br><font size='2'>");
        sb_pl(b, (unsigned)n, "save");
        sb_puts(b, " that aren't in any VMU</font></td>");
    }
    sb_puts(b, "<td align='right' valign='top'><a href='/'>&lt; All VMUs</a></td></tr></table>");
    dc_message(code, save, vmu[0] ? meta.name : "", msg, sizeof msg);
    dc_message_box(b, msg);
    dc_upload_form(b, vmus, nv, vmu, 0);
    if (n)
        dc_rows(e, n, b);
    else
        sb_puts(b, "<p>No saves here yet.</p>");
    sb_puts(b, "<br><table width='598'><tr><td><font size='2'>Other VMUs: ");
    for (i = 0; i < nv; i++) {
        if (!strcmp(vmus[i].id, vmu))
            continue;
        sb_printf(b, "%s<a href='/v/%s'>", first ? "" : " | ", vmus[i].id);
        sb_esc(b, vmus[i].name);
        sb_puts(b, "</a>");
        first = 0;
    }
    if (vmu[0])
        sb_printf(b, "%s<a href='/v/'>Unsorted</a>", first ? "" : " | ");
    sb_puts(b, "</font></td></tr></table>");
    sb_puts(b, DC_TAIL);
    free_entries(e, n);
    free(vmus);
    return 0;
}

/* back up a whole VMU, step 1: into a new VMU or one that's here */
/* back up a whole VMU, step 1: into a new VMU or one that's here. No drop-downs
 * or radio buttons (the Dreamcast's browser sends the preselected one): the
 * colour is picked with links (?c=), the old VMUs are links to step 2. */
static void dc_whole_start(const vmu_store *st, const char *message, const char *want, sb_t *b)
{
    size_t nv = 0, i, c;
    vmu_folder *vmus = list_vmus(st, &nv);
    const char *pick = COLOURS[0];
    for (c = 0; c < N_COLOURS; c++) {
        int taken = 0;
        for (i = 0; i < nv && !taken; i++)
            taken = !strcmp(vmus[i].colour, COLOURS[c]);
        if (!taken) {
            pick = COLOURS[c];
            break;
        }
    }
    for (c = 0; want && c < N_COLOURS; c++)
        if (!strcmp(want, COLOURS[c]))
            pick = COLOURS[c];
    sb_puts(b, DC_HEAD);
    sb_puts(b, "<table width='598' cellpadding='4' cellspacing='0'><tr><td><font size='5'><b>Back up a whole VMU</b></font><br>"
            "<font size='2'>Every save on your VMU goes into one VMU here, one after another.</font></td>"
            "<td align='right' valign='top'><a href='/'>&lt; Cancel</a></td></tr></table>");
    dc_message_box(b, message);
    sb_puts(b, "<table width='598' bgcolor='#dcdcdc' cellspacing='0' cellpadding='8'>"
            "<tr><td><b>Into a new VMU</b><br><font size='2'>Its colour (click one):</font>"
            "<table cellspacing='2' cellpadding='3'><tr align='center'>");
    for (c = 0; c < N_COLOURS; c++)
        sb_printf(b, "<td%s><a href='/whole?c=%s'><img src='/pic/%s.gif' width='28' height='41' border='0' alt=''></a>"
                  "<br><font size='1'>%s</font></td>",
                  COLOURS[c] == pick ? " bgcolor='#f0661c'" : "", COLOURS[c], COLOURS[c], COLOUR_LABELS[c]);
    sb_printf(b, "</tr></table><form method='post' action='/whole'><input type='hidden' name='mode' value='new'>"
              "<input type='hidden' name='colour' value='%s'>"
              "Name: <input type='text' name='name' value='VMU %u' size='20' maxlength='24'> "
              "<input type='submit' value='Start'></form></td></tr>", pick, (unsigned)nv + 1);
    if (nv) {
        sb_puts(b, "<tr><td><b>Into a VMU that's already here</b> <font size='2'>(saves it already has are skipped)</font><br>");
        for (i = 0; i < nv; i++) {
            sb_printf(b, "%s<a href='/whole?v=%s'>", i ? " | " : "", vmus[i].id);
            sb_esc(b, vmus[i].name);
            sb_puts(b, "</a>");
        }
        sb_puts(b, "</td></tr>");
    }
    sb_puts(b, "</table><br>"
            "<table width='598'><tr><td><font size='2'>New VMUs hold 200 blocks, like a real one. You can change that, "
            "the name and colour later in DreamDial on the PC.</font></td></tr></table>");
    sb_puts(b, DC_TAIL);
    free(vmus);
}

/* back up a whole VMU, step 2 (repeated); -1 if that VMU is gone */
static int dc_whole_page(const vmu_store *st, const char *vmu, const char *code, const char *save, sb_t *b)
{
    vmu_folder meta;
    entry_t *e;
    size_t n = 0, i;
    char msg[200];
    if (!vmu[0] || read_folder(st, vmu, &meta) < 0)
        return -1;
    e = folder_entries(st, vmu, &n);
    sb_puts(b, DC_HEAD);
    sb_printf(b, "<table width='598' cellpadding='4' cellspacing='0'><tr>"
              "<td width='52'><img src='/pic/%s.gif' width='40' height='58' alt=''></td><td><font size='5'><b>", meta.colour);
    sb_esc(b, meta.name);
    sb_puts(b, "</b></font><br><font size='2'>Backing up a whole VMU: ");
    sb_pl(b, (unsigned)n, "save");
    sb_puts(b, " so far, ");
    sb_pl(b, blocks_used(e, n), "block");
    sb_printf(b, "</font></td><td align='right' valign='top'><a href='/v/%s'>Done</a></td></tr></table>", vmu);
    dc_message(code, save, meta.name, msg, sizeof msg);
    dc_message_box(b, msg);
    sb_printf(b, "<form method='post' action='/upload' enctype='multipart/form-data'>"
              "<input type='hidden' name='to' value='%s'><input type='hidden' name='w' value='1'>"
              "<table width='598' bgcolor='#dcdcdc' cellspacing='0' cellpadding='6'><tr><td>"
              "<b>Next save:</b> <input type='vmfile' name='vmFile'> <input type='submit' value='Upload'>"
              "</td></tr></table></form><br>", vmu);
    sb_puts(b, "<table width='598' cellspacing='0' cellpadding='3'><tr><td colspan='3'><b>In ");
    sb_esc(b, meta.name);
    sb_puts(b, " so far</b></td></tr>");
    for (i = 0; i < n; i++) {
        const entry_t *x = &e[i];
        sb_printf(b, "<tr%s><td><b>", i % 2 == 0 ? " bgcolor='#eeeeee'" : "");
        sb_esc(b, x->s.vmi.vmu_name);
        sb_puts(b, "</b></td><td><font size='2'>");
        sb_esc(b, x->in.longd[0] ? x->in.longd : x->in.shortd[0] ? x->in.shortd : x->s.vmi.vmu_name);
        sb_puts(b, "</font></td><td align='right'><font size='2'>");
        sb_pl(b, blocks_of(x->s.len), "block");
        sb_puts(b, "</font></td></tr>");
    }
    if (!n)
        sb_puts(b, "<tr><td colspan='3'><font size='2'>Nothing yet.</font></td></tr>");
    sb_puts(b, "</table>");
    sb_puts(b, DC_TAIL);
    free_entries(e, n);
    return 0;
}

/* A save from the Dreamcast into VMU to ("" = Unsorted). Never overwrites: a name
 * clash, a full VMU or a second mini-game puts it in Unsorted instead (dc_upload).
 * code gets ok/same/name/game/full/gone; id the stored save ("" when skipped). */
static int dc_upload(vmu_store *st, const vmu_save *s, const char *to, char *code, char *id, size_t idcap)
{
    char name[13], stem[VMU_MAX_STEM + 1];
    const char *where = "";
    size_t i;
    snprintf(code, 8, "ok");
    id[0] = 0;
    for (i = 0; i < 12 && s->vmu_name[i]; i++)
        name[i] = (s->vmu_name[i] >= 0x20 && s->vmu_name[i] < 0x7F) ? s->vmu_name[i] : '_';
    name[i] = 0;
    if (!i)
        strcpy(name, "SAVE");
    if (to[0]) {
        vmu_folder meta;
        if (read_folder(st, to, &meta) < 0) {
            snprintf(code, 8, "gone");
        } else {
            size_t n = 0, k;
            entry_t *e = folder_entries(st, to, &n);
            int found = -1, game = 0;
            for (k = 0; k < n; k++) {
                if (found < 0 && !strcmp(e[k].s.vmi.vmu_name, name))
                    found = (int)k;
                if (e[k].s.vmi.game && !is_icondata(e[k].s.vmi.vmu_name))
                    game = 1;
            }
            if (found >= 0) {
                if (e[found].s.len == s->len && !memcmp(e[found].s.vms, s->vms, s->len)) {
                    free_entries(e, n);
                    snprintf(code, 8, "same");
                    return 0;
                }
                snprintf(code, 8, "name");
            } else if (s->game && game) {
                snprintf(code, 8, "game");
            } else if (meta.size && blocks_used(e, n) + blocks_of(s->len) > meta.size) {
                snprintf(code, 8, "full");
            }
            free_entries(e, n);
        }
        if (!strcmp(code, "ok"))
            where = to;
    }
    if (add_to(st, where, s, stem, sizeof stem) < 0)
        return -1;
    if (where[0])
        snprintf(id, idcap, "%s/%s", where, stem);
    else
        snprintf(id, idcap, "%s", stem);
    return 0;
}

/* percent-encode like Python's urllib.parse.quote(s, safe="") */
static void url_quote(const char *s, char *out, size_t cap)
{
    size_t k = 0;
    for (; *s && k + 4 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '_' || c == '.' || c == '-' || c == '~')
            out[k++] = (char)c;
        else
            k += (size_t)snprintf(out + k, cap - k, "%%%02X", c);
    }
    out[k] = 0;
}

static void dc_confirm_page(const vmu_store *st, const char *id, sb_t *b)
{
    loaded_t s;
    vms_info_t in;
    if (load_id(st, id, &s) < 0) {
        dc_page(st, "That save is gone.", b);
        return;
    }
    vms_info(s.vms, s.len, s.vmi.game, s.vmi.vmu_name, &in);
    sb_puts(b, "<html><head><meta http-equiv='Content-Type' content='text/html; charset=Shift_JIS'>"
            "<title>Delete save?</title></head><body bgcolor='#f0ffff'><center>"
            "<table width='598' cellpadding='8'><tr><td bgcolor='#dcdcdc' align='center'>"
            "<p>Delete <b>");
    sb_esc(b, in.longd[0] ? in.longd : in.shortd[0] ? in.shortd : s.vmi.vmu_name);
    sb_puts(b, "</b> (");
    sb_esc(b, s.vmi.vmu_name);
    sb_puts(b, ") from the PC?</p>"
            "<table><tr><td><form method='post' action='/delete'><input type='hidden' name='f' value='");
    sb_esc(b, id);
    sb_puts(b, "'><input type='submit' value='Delete'></form></td>"
            "<td><form method='get' action='/v/");
    {
        char vmu[VMU_MAX_STEM + 1], stem[VMU_MAX_STEM + 1];
        if (split_id(id, vmu, stem) == 0)
            sb_puts(b, vmu);
    }
    sb_puts(b, "'><input type='submit' value='Cancel'></form></td></tr></table>"
            "</td></tr></table></center></body></html>");
    unload(&s);
}

/* ------------------------------------------------------------- HTTP */

static int respond_ex(int code, const char *ctype, const uint8_t *body, size_t len, int head_only,
                      const char *location, int cache, uint8_t **reply, size_t *reply_len)
{
    const char *text = code == 200 ? "OK" : code == 302 ? "Found" : code == 400 ? "Bad Request" :
                       code == 404 ? "Not Found" : code == 501 ? "Not Implemented" : "Error";
    sb_t b = { 0 };
    sb_printf(&b, "HTTP/1.0 %d %s\r\nServer: DreamDial-VMU\r\nContent-Type: %s\r\nContent-Length: %u\r\n%s",
              code, text, ctype, (unsigned)len,
              cache ? "Cache-Control: max-age=86400\r\n"     /* the VMU pictures: quicker pages over dial-up */
                    : "Cache-Control: no-cache\r\nPragma: no-cache\r\n");
    if (location)
        sb_printf(&b, "Location: %s\r\n", location);
    sb_puts(&b, "\r\n");
    if (!head_only)
        sb_put(&b, body, len);
    if (b.err) {
        free(b.p);
        return -1;
    }
    *reply = b.p;
    *reply_len = b.len;
    return 1;
}

static int respond(int code, const char *ctype, const uint8_t *body, size_t len, int head_only,
                   const char *location, uint8_t **reply, size_t *reply_len)
{
    return respond_ex(code, ctype, body, len, head_only, location, 0, reply, reply_len);
}

static int respond_page(int code, sb_t *page, int head_only, uint8_t **reply, size_t *reply_len)
{
    int r = page->err ? -1 : respond(code, HTML_MIME, page->p, page->len, head_only, NULL, reply, reply_len);
    free(page->p);
    return r;
}

static int simple_page(const vmu_store *st, int code, const char *msg, int head_only,
                       uint8_t **reply, size_t *reply_len)
{
    sb_t p = { 0 };
    dc_page(st, msg, &p);
    return respond_page(code, &p, head_only, reply, reply_len);
}

static int redirect_to(const char *where, uint8_t **reply, size_t *reply_len)
{
    static const char body[] = "<a href='/'>Continue</a>";
    return respond(302, HTML_MIME, (const uint8_t *)body, sizeof body - 1, 0, where, reply, reply_len);
}

/* "/dl/STEM.VMI" or "/dl/VMUID/STEM.VMI" etc. (prefix compared without case, like the
 * Python regex); stem gets the save id */
static int match_file(const char *path, const char *prefix, const char *ext1, const char *ext2,
                      char *stem, char *ext)
{
    size_t pl = strlen(prefix), n = strlen(path), sl;
    const char *dot;
    if (n <= pl || !(dot = strrchr(path, '.')) || dot < path + pl)
        return 0;
    {
        char pre[16];
        if (pl >= sizeof pre)
            return 0;
        memcpy(pre, path, pl);
        pre[pl] = 0;
        if (!ieq(pre, prefix))
            return 0;
    }
    sl = (size_t)(dot - path) - pl;
    if (sl < 1 || sl > 2 * VMU_MAX_STEM + 1)
        return 0;
    memcpy(stem, path + pl, sl);
    stem[sl] = 0;
    {
        char v[VMU_MAX_STEM + 1], s2[VMU_MAX_STEM + 1];
        if (split_id(stem, v, s2) < 0)
            return 0;
    }
    if (ieq(dot + 1, ext1))
        snprintf(ext, 4, "%s", ext1);
    else if (ext2 && ieq(dot + 1, ext2))
        snprintf(ext, 4, "%s", ext2);
    else
        return 0;
    return 1;
}

static int header_value(const char *hdrs, const char *name, char *out, size_t cap)
{
    const char *p = hdrs;
    size_t nl = strlen(name);
    out[0] = 0;
    while (p && *p) {
        const char *e = strchr(p, '\n');
        size_t ll = e ? (size_t)(e - p) : strlen(p);
        if (ll > nl && p[nl] == ':') {
            char h[64];
            if (nl < sizeof h) {
                memcpy(h, p, nl);
                h[nl] = 0;
                if (ieq(h, name)) {
                    size_t s = nl + 1, k = 0;
                    while (s < ll && (p[s] == ' ' || p[s] == '\t'))
                        s++;
                    while (s < ll && p[s] != '\r' && k + 1 < cap)
                        out[k++] = p[s++];
                    out[k] = 0;
                    return 1;
                }
            }
        }
        p = e ? e + 1 : NULL;
    }
    return 0;
}

/* letters, digits, _ and - only (any length; "" too) */
static int id_chars(const char *s)
{
    for (; *s; s++)
        if (!(isalnum((unsigned char)*s) || *s == '_' || *s == '-'))
            return 0;
    return 1;
}

/* one form field, multipart or urlencoded, as text ("" when missing) */
static void post_field(int multipart, const char *ctype, const uint8_t *body, size_t n, const char *key,
                       char *out, size_t cap)
{
    out[0] = 0;
    if (multipart) {
        const uint8_t *v = NULL;
        long vl = multipart_get(ctype, body, n, key, &v);
        if (vl > 0)
            snprintf(out, cap, "%.*s", (int)((size_t)vl < cap ? vl : (long)cap - 1), (const char *)v);
    } else {
        form_str(body, n, key, out, cap);
    }
}

int vmu_http(void *ctx, const uint8_t *req, size_t n, int eof, uint8_t **reply, size_t *reply_len)
{
    vmu_store *st = ctx;
    char hdrs[MAX_HEADER + 1], method[16], target[1024], path[1024], query[1024], value[256];
    size_t hend = 0, hlen, i;
    int head_only;

    /* the request header must be complete */
    for (i = 0; i + 1 < n && i < MAX_HEADER; i++) {
        if (req[i] == '\n' && req[i + 1] == '\n') {
            hlen = i + 1;
            hend = i + 2;
            break;
        }
        if (i + 3 < n && !memcmp(req + i, "\r\n\r\n", 4)) {
            hlen = i + 2;
            hend = i + 4;
            break;
        }
    }
    if (!hend)
        return (n >= MAX_HEADER || eof) ? -1 : 0;
    memcpy(hdrs, req, hlen);
    hdrs[hlen] = 0;
    for (i = 0; i < hlen; i++)
        if (!hdrs[i])
            hdrs[i] = ' ';
    if (sscanf(hdrs, "%15s %1023s", method, target) != 2)
        return -1;
    head_only = !strcmp(method, "HEAD");

    /* "http://vmu.local/x?y" or "/x?y" */
    {
        const char *t = target, *q;
        size_t pl;
        if (!strncmp(t, "http://", 7)) {
            t = strchr(t + 7, '/');
            if (!t)
                t = "/";
        }
        q = strchr(t, '?');
        pl = q ? (size_t)(q - t) : strlen(t);
        snprintf(path, sizeof path, "%.*s", (int)pl, t);
        snprintf(query, sizeof query, "%s", q ? q + 1 : "");
        if ((q = strchr(query, '#')) != NULL)
            query[q - query] = 0;
        if (strchr(path, '#'))
            *strchr(path, '#') = 0;
    }
    dpc_log(LOG_DEBUG, "VMU web: %s %s", method, target);

    if (!strcmp(method, "GET") || head_only) {
        char stem[2 * VMU_MAX_STEM + 2], ext[4], code[16], save[64], msg[200];
        form_str((const uint8_t *)query, strlen(query), "m", code, sizeof code);
        form_str((const uint8_t *)query, strlen(query), "s", save, sizeof save);
        if (!strcmp(path, "/") || !strcmp(path, "/index.html") || !strcmp(path, "/index.php")) {
            dc_message(code, save, "", msg, sizeof msg);
            return simple_page(st, 200, msg, head_only, reply, reply_len);
        }
        if (!strncmp(path, "/v/", 3) && id_chars(path + 3)) {
            sb_t p = { 0 };
            if (strlen(path + 3) > VMU_MAX_STEM || dc_vmu_page(st, path + 3, code, save, &p) < 0) {
                free(p.p);
                return simple_page(st, 404, "That VMU is gone.", head_only, reply, reply_len);
            }
            return respond_page(200, &p, head_only, reply, reply_len);
        }
        if (!strcmp(path, "/whole")) {
            sb_t p = { 0 };
            char want[16];
            form_str((const uint8_t *)query, strlen(query), "v", value, sizeof value);
            form_str((const uint8_t *)query, strlen(query), "c", want, sizeof want);
            if (!value[0])
                dc_whole_start(st, "", want, &p);
            else if (!valid_stem(value) || dc_whole_page(st, value, code, save, &p) < 0) {
                free(p.p);
                memset(&p, 0, sizeof p);
                dc_whole_start(st, "That VMU is gone.", NULL, &p);
            }
            return respond_page(200, &p, head_only, reply, reply_len);
        }
        if (!strncmp(path, "/pic/", 5) && strlen(path) < 40 && iends(path, ".gif") && !strcmp(path + strlen(path) - 4, ".gif")) {
            char name[40];
            size_t k, nl = strlen(path) - 9;
            int ok = nl > 0;
            memcpy(name, path + 5, nl);
            name[nl] = 0;
            for (k = 0; k < nl; k++)
                ok = ok && name[k] >= 'a' && name[k] <= 'z';
            for (k = 0; ok && k < sizeof VMU_PICS / sizeof VMU_PICS[0]; k++)
                if (!strcmp(VMU_PICS[k].name, name))
                    return respond_ex(200, "image/gif", VMU_PICS[k].gif, VMU_PICS[k].len, head_only, NULL, 1,
                                      reply, reply_len);
            if (ok)
                return respond(404, "image/gif", NULL, 0, head_only, NULL, reply, reply_len);
        }
        if (!strncmp(path, "/icon/", 6) && match_file(path, "/icon/", "gif", NULL, stem, ext) &&
            !strcmp(strrchr(path, '.'), ".gif")) {
            loaded_t s;
            uint8_t *gif = NULL;
            size_t gl = 0;
            int r;
            if (load_id(st, stem, &s) == 0) {
                gif = vmu_icon_gif(s.vms, s.len, s.vmi.game, s.vmi.vmu_name, 2, PAGE_BG, &gl);
                unload(&s);
            }
            if (!gif)
                return respond(404, "image/gif", NULL, 0, head_only, NULL, reply, reply_len);
            r = respond(200, "image/gif", gif, gl, head_only, NULL, reply, reply_len);
            free(gif);
            return r;
        }
        if (match_file(path, "/dl/", "VMI", "VMS", stem, ext) || match_file(path, "/uploads/", "VMI", "VMS", stem, ext)) {
            loaded_t s;
            int r;
            if (load_id(st, stem, &s) < 0)
                return simple_page(st, 404, "That save is gone.", head_only, reply, reply_len);
            dpc_log(LOG_INFO, "VMU: Dreamcast downloading %s.%s", s.id, ext);
            if (!strcmp(ext, "VMS"))
                r = respond(200, VMS_MIME, s.vms, s.len, head_only, NULL, reply, reply_len);
            else
                r = respond(200, VMI_MIME, s.vmi_raw, s.vmi_len, head_only, NULL, reply, reply_len);
            unload(&s);
            return r;
        }
        if (!strcmp(path, "/delete")) {
            sb_t p = { 0 };
            form_str((const uint8_t *)query, strlen(query), "f", value, sizeof value);
            dc_confirm_page(st, value, &p);
            return respond_page(200, &p, head_only, reply, reply_len);
        }
        /* any other page (a game's old home page sent here, a typo) opens the
         * home page; a missing picture or file stays a 404 */
        if (!iends(path, ".gif") && !iends(path, ".jpg") && !iends(path, ".jpeg") && !iends(path, ".png") &&
            !iends(path, ".vms") && !iends(path, ".vmi") && !iends(path, ".dci") && !iends(path, ".bin"))
            return simple_page(st, 200, "", head_only, reply, reply_len);
        return simple_page(st, 404, "Page not found.", head_only, reply, reply_len);
    }

    if (!strcmp(method, "POST")) {
        char ctype[256], clen[32];
        long length = 0;
        const uint8_t *body = req + hend;
        if (header_value(hdrs, "Content-Length", clen, sizeof clen))
            length = strtol(clen, NULL, 10);
        if (length <= 0 || length > MAX_BODY)
            return simple_page(st, 400, "Upload was empty or too large.", 0, reply, reply_len);
        if (n - hend < (size_t)length)
            return eof ? -1 : 0;
        header_value(hdrs, "Content-Type", ctype, sizeof ctype);
        {
            int multipart = !strncmp(ctype, "multipart/", 10) || !strncmp(ctype, "Multipart/", 10);
            if (!strcmp(path, "/upload") || !strcmp(path, "/upload.php")) {
                const uint8_t *payload = NULL;
                uint8_t *dec = NULL;
                long pl = -1;
                vmu_save sv;
                char err[160], to[VMU_MAX_STEM + 1], w[8], code[8], id[2 * VMU_MAX_STEM + 2], where[160], quoted[64], what[112];
                if (multipart) {
                    pl = multipart_get(ctype, body, (size_t)length, "vmFile", &payload);
                    if (pl < 0)
                        pl = multipart_get(ctype, body, (size_t)length, "vmfile", &payload);
                } else if ((dec = malloc((size_t)length + 1)) != NULL) {
                    pl = form_get(body, (size_t)length, "vmFile", dec, (size_t)length);
                    if (pl < 0)
                        pl = form_get(body, (size_t)length, "vmfile", dec, (size_t)length);
                    payload = dec;
                }
                if (pl < 0) {
                    pl = 0;
                    payload = (const uint8_t *)"";
                }
                post_field(multipart, ctype, body, (size_t)length, "to", to, sizeof to);
                post_field(multipart, ctype, body, (size_t)length, "w", w, sizeof w);
                vmu_by_id_or_name(st, to, sizeof to);
                if (vmu_decode_upload(payload, (size_t)pl, &sv, err, sizeof err) < 0 ||
                    (dc_upload(st, &sv, to, code, id, sizeof id) < 0 && snprintf(err, sizeof err, "could not write the save file") > 0)) {
                    char msg[200];
                    free(dec);
                    free(sv.vms);
                    dpc_log(LOG_WARN, "VMU: upload failed: %s", err);
                    snprintf(msg, sizeof msg, "Upload failed: %s", err);
                    return simple_page(st, 200, msg, 0, reply, reply_len);
                }
                free(dec);
                {
                    char name[13];
                    size_t k;
                    for (k = 0; k < 12 && sv.vmu_name[k]; k++)
                        name[k] = (sv.vmu_name[k] >= 0x20 && sv.vmu_name[k] < 0x7F) ? sv.vmu_name[k] : '_';
                    name[k] = 0;
                    url_quote(k ? name : "SAVE", quoted, sizeof quoted);
                }
                free(sv.vms);
                if (id[0] && st->on_change) {
                    snprintf(what, sizeof what, "uploaded %s", id);
                    st->on_change(st->ctx, what);
                }
                if (!strcmp(w, "1") && to[0])
                    snprintf(where, sizeof where, "/whole?v=%s&m=%s&s=%s", to, code, quoted);
                else
                    snprintf(where, sizeof where, "/v/%s?m=%s&s=%s", to, code, quoted);
                return redirect_to(where, reply, reply_len);
            }
            if (!strcmp(path, "/whole")) {
                char mode[16], vmu[64], name[256], colour[32], id[VMU_MAX_STEM + 16], where[96], what[96];
                vmu_folder meta;
                post_field(multipart, ctype, body, (size_t)length, "mode", mode, sizeof mode);
                post_field(multipart, ctype, body, (size_t)length, "vmu", vmu, sizeof vmu);
                vmu_by_id_or_name(st, vmu, sizeof vmu);
                if (!strcmp(mode, "old") && vmu[0] && read_folder(st, vmu, &meta) == 0) {
                    snprintf(where, sizeof where, "/whole?v=%s", vmu);
                    return redirect_to(where, reply, reply_len);
                }
                post_field(multipart, ctype, body, (size_t)length, "name", name, sizeof name);
                post_field(multipart, ctype, body, (size_t)length, "colour", colour, sizeof colour);
                dpc_log(LOG_DEBUG, "VMU web: new VMU, colour '%s' from the form", colour);
                if (create_vmu(st, name, colour, id, sizeof id) < 0)
                    return simple_page(st, 200, "Couldn't make a VMU on the PC.", 0, reply, reply_len);
                if (st->on_change) {
                    snprintf(what, sizeof what, "new VMU %s", id);
                    st->on_change(st->ctx, what);
                }
                snprintf(where, sizeof where, "/whole?v=%s", id);
                return redirect_to(where, reply, reply_len);
            }
            if (!strcmp(path, "/delete") || !strcmp(path, "/delete.php")) {
                const uint8_t *v = NULL;
                long vl;
                char stem[2 * VMU_MAX_STEM + 2] = "";
                if (multipart) {
                    vl = multipart_get(ctype, body, (size_t)length, "f", &v);
                    if (vl < 0)
                        vl = multipart_get(ctype, body, (size_t)length, "file", &v);
                    if (vl > 0 && (size_t)vl < sizeof stem)
                        snprintf(stem, sizeof stem, "%.*s", (int)vl, (const char *)v);
                } else if (form_str(body, (size_t)length, "f", stem, sizeof stem) < 0) {
                    form_str(body, (size_t)length, "file", stem, sizeof stem);
                }
                if (vmu_delete(st, stem)) {
                    char what[112];
                    dpc_log(LOG_INFO, "VMU: Dreamcast deleted %s", stem);
                    if (st->on_change) {
                        snprintf(what, sizeof what, "deleted %s", stem);
                        st->on_change(st->ctx, what);
                    }
                }
                {
                    char vmu[VMU_MAX_STEM + 1], s2[VMU_MAX_STEM + 1], where[64];
                    if (split_id(stem, vmu, s2) < 0)
                        vmu[0] = 0;
                    snprintf(where, sizeof where, "/v/%s?m=del", vmu);
                    return redirect_to(where, reply, reply_len);
                }
            }
        }
        return simple_page(st, 404, "Page not found.", 0, reply, reply_len);
    }
    {
        static const char msg[] = "Unsupported method";
        return respond(501, "text/plain", (const uint8_t *)msg, sizeof msg - 1, 0, NULL, reply, reply_len);
    }
}

/* ===================================================================== */
/* The app's VMU tab (dreamdial-gui): dreamdial_vmu.py's VmuStore -       */
/* overview, VMUs, moving/copying saves, files to and from the PC.        */
/* Error texts are Python's, word for word (the page shows them).         */
/* ===================================================================== */

static void now_time(vmu_time *w)
{
    time_from(w, time(NULL));
}

/* datetime() accepts it (VMI / BCD dates from files) */
static int ok_date(const vmu_time *t)
{
    return t->year <= 9999 && valid_time(t);
}

static int monday_weekday(const vmu_time *t)   /* datetime.weekday(): 0 = Monday */
{
    return (weekday(t->year, t->month, t->day) + 6) % 7;
}

/* ---- text ---- */

static void put_utf8(sb_t *b, unsigned u)
{
    if (u < 0x80) {
        sb_u8(b, u);
    } else if (u < 0x800) {
        sb_u8(b, 0xC0 | (u >> 6));
        sb_u8(b, 0x80 | (u & 63));
    } else {
        sb_u8(b, 0xE0 | (u >> 12));
        sb_u8(b, 0x80 | ((u >> 6) & 63));
        sb_u8(b, 0x80 | (u & 63));
    }
}

/* A save's text field as UTF-8, as dreamdial_vmu.py's sjis(): cut at NUL,
 * Python's shift_jis codec with errors="replace", U+3000 -> space, stripped.
 * out: malloc'd, NULL on out of memory. */
static char *sjis_utf8(const uint8_t *p, size_t n)
{
    sb_t b = { 0 };
    size_t i, start = 0, end;
    for (i = 0; i < n && p[i]; i++) {
        uint8_t c = p[i];
        unsigned u;
        if (c < 0x80) {
            sb_u8(&b, c);
        } else if (c >= 0xA1 && c <= 0xDF) {
            put_utf8(&b, 0xFF61 + (unsigned)(c - 0xA1));
        } else if ((u = sjis_pair(p + i, n - i)) != 0) {
            put_utf8(&b, u == 0x3000 ? ' ' : u);
            i++;
        } else {
            put_utf8(&b, 0xFFFD);       /* one byte, then on with the next (Python's decoder) */
        }
    }
    sb_u8(&b, 0);
    if (b.err) {
        free(b.p);
        return NULL;
    }
    end = b.len - 1;
    while (end && py_space(b.p[end - 1]))
        end--;
    while (start < end && py_space(b.p[start]))
        start++;
    memmove(b.p, b.p + start, end - start);
    b.p[end - start] = 0;
    return (char *)b.p;
}

/* where a save's short and long descriptions are (vms_info's offsets) */
static void desc_fields(const loaded_t *s, const uint8_t **sp, size_t *sn, const uint8_t **lp, size_t *ln)
{
    size_t hdr = s->vmi.game ? VMU_BLOCK : 0;
    *sp = *lp = s->vms;
    *sn = *ln = 0;
    if (is_icondata(s->vmi.vmu_name)) {
        if (s->len >= 0x18)
            *sn = 16;
        return;
    }
    if (s->len < hdr + 0x80)
        return;
    *sp = s->vms + hdr;
    *sn = 16;
    *lp = s->vms + hdr + 16;
    *ln = 32;
}

static int64_t local_ts(const vmu_time *w)
{
    struct tm t;
    memset(&t, 0, sizeof t);
    t.tm_year = w->year - 1900;
    t.tm_mon = w->month - 1;
    t.tm_mday = w->day;
    t.tm_hour = w->hour;
    t.tm_min = w->minute;
    t.tm_sec = w->second;
    t.tm_isdst = -1;
    return (int64_t)mktime(&t);
}

static const char *save_type(const loaded_t *s)
{
    return is_icondata(s->vmi.vmu_name) ? "icon" : s->vmi.game ? "game" : "data";
}

/* one save as the page wants it (VmuStore.entries) */
static json *entry_json(const entry_t *e, const char *vmu)
{
    const loaded_t *s = &e->s;
    const vmu_time *w = &s->vmi.when;
    const uint8_t *sp, *lp;
    size_t sn, ln;
    char *shortd, *longd, date[32];
    json *o = json_new(JSON_OBJ);
    if (!o)
        return NULL;
    desc_fields(s, &sp, &sn, &lp, &ln);
    shortd = sjis_utf8(sp, sn);
    longd = sjis_utf8(lp, ln);
    snprintf(date, sizeof date, "%04d-%02d-%02d %02d:%02d", w->year, w->month, w->day, w->hour, w->minute);
    json_set_str(o, "id", s->id);
    json_set_str(o, "stem", s->stem);
    json_set_str(o, "vmu", vmu);
    json_set_str(o, "vmu_name", s->vmi.vmu_name);
    json_set_str(o, "type", save_type(s));
    json_set_bool(o, "protected", s->vmi.protect);
    json_set_str(o, "short", shortd ? shortd : "");
    json_set_str(o, "long", longd ? longd : "");
    json_set_int(o, "blocks", blocks_of(s->len));
    json_set_int(o, "size", (int64_t)s->len);
    json_set_int(o, "frames", e->in.nframes);
    json_set_str(o, "date", date);
    json_set_str(o, "weekday", WEEKDAYS[weekday(w->year, w->month, w->day)]);
    json_set_int(o, "sort", local_ts(w));
    json_set_int(o, "mtime", s->mtime);
    free(shortd);
    free(longd);
    return o;
}

static json *entries_json(const entry_t *e, size_t n, const char *vmu, unsigned *blocks)
{
    json *a = json_new(JSON_ARR);
    size_t i;
    *blocks = 0;
    for (i = 0; a && i < n; i++) {
        json_push(a, entry_json(&e[i], vmu));
        *blocks += blocks_of(e[i].s.len);
    }
    return a;
}

json *vmu_overview(const vmu_store *st)
{
    json *o = json_new(JSON_OBJ), *vmus = json_new(JSON_ARR), *every = json_new(JSON_ARR), *uns;
    vmu_folder *f;
    entry_t *e;
    size_t nf = 0, n = 0, i, k;
    unsigned blocks, total = 0;
    if (!o || !vmus || !every) {
        json_free(o);
        json_free(vmus);
        json_free(every);
        return NULL;
    }
    f = list_vmus(st, &nf);
    for (i = 0; f && i < nf; i++) {
        json *v = json_new(JSON_OBJ), *saves;
        e = folder_entries(st, f[i].id, &n);
        saves = entries_json(e, n, f[i].id, &blocks);
        free_entries(e, n);
        for (k = 0; saves && k < saves->len; k++)
            json_push(every, json_copy(&saves->items[k]));
        total += blocks;
        json_set_str(v, "id", f[i].id);
        json_set_str(v, "name", f[i].name);
        json_set_str(v, "colour", f[i].colour);
        json_set_int(v, "size", f[i].size);
        json_set(v, "saves", saves);
        json_set_int(v, "blocks", blocks);
        json_push(vmus, v);
    }
    free(f);
    e = folder_entries(st, "", &n);
    uns = entries_json(e, n, "", &blocks);
    free_entries(e, n);
    for (k = 0; uns && k < uns->len; k++)
        json_push(every, json_copy(&uns->items[k]));
    total += blocks;
    json_set_str(o, "dir", st->dir);
    json_set(o, "vmus", vmus);
    json_set(o, "unsorted", uns);
    json_set(o, "saves", every);
    json_set_int(o, "blocks", total);
    return o;
}

int vmu_exists(const vmu_store *st, const char *vmu)
{
    vmu_folder f;
    return vmu[0] && read_folder(st, vmu, &f) == 0;
}

/* ---- adding with the checks (VmuStore.add + _check_room) ---- */

static void safe_name(const char *in, char out[13])
{
    size_t i;
    for (i = 0; i < 12 && in[i]; i++)
        out[i] = (in[i] >= 0x20 && in[i] < 0x7F) ? in[i] : '_';
    out[i] = 0;
    if (!i)
        strcpy(out, "SAVE");
}

static void pl(char *out, size_t cap, unsigned n, const char *word)
{
    snprintf(out, cap, "%u %s%s", n, word, n == 1 ? "" : "s");
}

/* Store a save in vmu ("" = Unsorted). In a VMU: no two saves with one name,
 * one mini-game, and it has to fit. replacing: the stem of a save there that
 * goes once this one is in (NULL = none). 0 ok (id = the new save's id),
 * -1 with err (lower case, as Python's ValueError). */
static int store_add(vmu_store *st, const char *vmu, const vmu_save *s, const char *replacing,
                     char *id, size_t idcap, char *err, size_t errcap)
{
    char name[13], stem[VMU_MAX_STEM + 1];
    unsigned need = blocks_of(s->len);
    vmu_save copy = *s;
    safe_name(s->vmu_name, name);
    if (!s->vms || !s->len || s->len > VMU_MAX_SAVE) {
        snprintf(err, errcap, "save is empty or too large");
        return -1;
    }
    if (vmu[0]) {
        vmu_folder meta;
        entry_t *e;
        size_t n = 0, k;
        unsigned used = 0;
        int clash = 0, game = 0;
        if (read_folder(st, vmu, &meta) < 0) {
            snprintf(err, errcap, "that VMU is gone");
            return -1;
        }
        e = folder_entries(st, vmu, &n);
        for (k = 0; k < n; k++) {
            if (replacing && !strcmp(e[k].s.stem, replacing))
                continue;
            clash |= !strcmp(e[k].s.vmi.vmu_name, name);
            game |= !strcmp(save_type(&e[k].s), "game");
            used += blocks_of(e[k].s.len);
        }
        free_entries(e, n);
        if (clash) {
            snprintf(err, errcap, "%s already has a save named %s", meta.name, name);
            return -1;
        }
        if (s->game && game) {
            snprintf(err, errcap, "%s already has a mini-game; a VMU holds only one", meta.name);
            return -1;
        }
        if (meta.size && used + need > meta.size) {
            char a[32];
            pl(a, sizeof a, need, "block");
            snprintf(err, errcap, "doesn't fit: needs %s, %s has %u free", a, meta.name,
                     used < meta.size ? meta.size - used : 0);
            return -1;
        }
    }
    memcpy(copy.vmu_name, name, sizeof name);
    if (add_to(st, vmu, &copy, stem, sizeof stem) < 0) {
        snprintf(err, errcap, "couldn't write the save");
        return -1;
    }
    if (replacing) {
        char old[2 * VMU_MAX_STEM + 2];
        snprintf(old, sizeof old, "%s%s%s", vmu, vmu[0] ? "/" : "", replacing);
        vmu_delete(st, old);
    }
    snprintf(id, idcap, "%s%s%s", vmu, vmu[0] ? "/" : "", stem);
    return 0;
}

static void save_from(vmu_save *out, const loaded_t *s)
{
    memset(out, 0, sizeof *out);
    out->vms = s->vms;
    out->len = s->len;
    snprintf(out->vmu_name, sizeof out->vmu_name, "%s", s->vmi.vmu_name);
    out->when = s->vmi.when;
    out->game = s->vmi.game;
    out->protect = s->vmi.protect;
}

/* ---- VMUs ---- */

int vmu_create(vmu_store *st, const char *name, const char *colour, char *id, size_t cap)
{
    return create_vmu(st, name ? name : "", colour ? colour : "", id, cap);
}

/* VmuStore.edit_vmu. name/colour NULL = leave; size VMU_SIZE_KEEP = leave,
 * VMU_SIZE_BAD = not a size. 0 ok, -1 with err (a sentence). */
int vmu_edit(vmu_store *st, const char *vmu, const char *name, const char *colour, long size,
             char *err, size_t errcap)
{
    vmu_folder meta;
    char dir[PATH_CAP], clean[VMU_MAX_STEM + 1];
    size_t k;
    if (read_folder(st, vmu, &meta) < 0) {
        snprintf(err, errcap, "That VMU is gone.");
        return -1;
    }
    if (name) {
        clean_name(name, clean);
        if (clean[0])
            snprintf(meta.name, sizeof meta.name, "%s", clean);
    }
    if (colour) {
        for (k = 0; k < 10 && strcmp(colour, META_COLOURS[k]); k++)
            ;
        if (k == 10) {
            snprintf(err, errcap, "Unknown colour.");
            return -1;
        }
        snprintf(meta.colour, sizeof meta.colour, "%s", colour);
    }
    if (size != VMU_SIZE_KEEP) {
        if (size != 200 && size != 241 && size != 0) {
            snprintf(err, errcap, "Unknown size.");
            return -1;
        }
        if (size) {
            size_t n = 0;
            entry_t *e = folder_entries(st, vmu, &n);
            unsigned used = blocks_used(e, n);
            free_entries(e, n);
            if (used > (unsigned)size) {
                snprintf(err, errcap, "Move %u blocks of saves out first: this one has %u.", used - (unsigned)size, used);
                return -1;
            }
        }
        meta.size = (unsigned)size;
    }
    if (vmu_dir(st, vmu, dir, sizeof dir) < 0 || write_meta(dir, meta.name, meta.colour, meta.size) < 0) {
        snprintf(err, errcap, "Couldn't save the VMU's settings.");
        return -1;
    }
    return 0;
}

/* VmuStore.remove_vmu: its saves go to Unsorted. 0 ok, -1 no such VMU (or a save couldn't move). */
int vmu_remove(vmu_store *st, const char *vmu)
{
    char dir[PATH_CAP], meta[PATH_CAP], stem[VMU_MAX_STEM + 1], id[2 * VMU_MAX_STEM + 2];
    entry_t *e;
    size_t n = 0, k;
    vmu_folder f;
    if (read_folder(st, vmu, &f) < 0 || vmu_dir(st, vmu, dir, sizeof dir) < 0)
        return -1;
    e = folder_entries(st, vmu, &n);
    for (k = 0; k < n; k++) {
        vmu_save s;
        save_from(&s, &e[k].s);
        if (add_to(st, "", &s, stem, sizeof stem) < 0) {
            free_entries(e, n);
            return -1;
        }
        snprintf(id, sizeof id, "%s/%s", vmu, e[k].s.stem);
        vmu_delete(st, id);
    }
    free_entries(e, n);
    if (join(meta, sizeof meta, dir, "vmu.json") < 0 || remove(meta) != 0)
        return -1;
    plat_rmdir(dir);        /* something else in there: the folder stays */
    dpc_log(LOG_INFO, "VMU: removed VMU %s", vmu);
    return 0;
}

/* VmuStore.transfer: -> {"id"} | {"clash": the save already there} | {"error"} */
json *vmu_transfer(vmu_store *st, const char *id, const char *to, const char *mode, int replace)
{
    char vmu[VMU_MAX_STEM + 1], stem[VMU_MAX_STEM + 1], err[160], nid[2 * VMU_MAX_STEM + 2];
    char clash_stem[VMU_MAX_STEM + 1] = "";
    json *r = json_new(JSON_OBJ);
    loaded_t s;
    vmu_save sv;
    int move = mode && !strcmp(mode, "move");
    if (!r)
        return NULL;
    if (!id || split_id(id, vmu, stem) < 0 || !mode || (!move && strcmp(mode, "copy"))) {
        json_set_str(r, "error", "Bad request.");
        return r;
    }
    if (to[0] && !vmu_exists(st, to)) {
        json_set_str(r, "error", "That VMU is gone.");
        return r;
    }
    if (!strcmp(to, vmu)) {
        json_set_str(r, "id", id);
        return r;
    }
    if (load_id(st, id, &s) < 0) {
        json_set_str(r, "error", "That save is gone.");
        return r;
    }
    if (to[0]) {
        size_t n = 0, k;
        entry_t *e = folder_entries(st, to, &n);
        for (k = 0; k < n; k++)
            if (!strcmp(e[k].s.vmi.vmu_name, s.vmi.vmu_name)) {
                if (!replace) {
                    json_set(r, "clash", entry_json(&e[k], to));
                    free_entries(e, n);
                    unload(&s);
                    return r;
                }
                snprintf(clash_stem, sizeof clash_stem, "%s", e[k].s.stem);
                break;
            }
        free_entries(e, n);
    }
    save_from(&sv, &s);
    if (store_add(st, to, &sv, clash_stem[0] ? clash_stem : NULL, nid, sizeof nid, err, sizeof err) < 0) {
        char msg[200];
        snprintf(msg, sizeof msg, "%c%s.", toupper((unsigned char)err[0]), err + 1);
        json_set_str(r, "error", msg);
    } else {
        if (move)
            vmu_delete(st, id);
        json_set_str(r, "id", nid);
    }
    unload(&s);
    return r;
}

/* ---- files from emulators and tools ---- */

/* 32-bit words byte-swapped (DCI, .dcm); out holds n rounded up to 4 */
static void swap32(const uint8_t *in, size_t n, uint8_t *out)
{
    size_t i, k;
    for (i = 0; i < n; i += 4)
        for (k = 0; k < 4; k++)
            out[i + k] = i + 3 - k < n ? in[i + 3 - k] : 0;
}

static unsigned bcd(int n) { return (unsigned)(((n / 10) << 4) | (n % 10)); }
static int unbcd(uint8_t b) { return (b >> 4) * 10 + (b & 15); }

/* the 32-byte directory entry (a DCI's header, a VMU image's directory) */
static void dir_entry(uint8_t e[32], const vmu_save *s, unsigned first, unsigned blocks)
{
    memset(e, 0, 32);
    e[0] = s->game ? 0xCC : 0x33;
    e[1] = s->protect ? 0xFF : 0x00;
    put16le(e + 2, first);
    fixed(e + 4, s->vmu_name, strlen(s->vmu_name), 12);
    e[16] = (uint8_t)bcd(s->when.year / 100);
    e[17] = (uint8_t)bcd(s->when.year % 100);
    e[18] = (uint8_t)bcd(s->when.month);
    e[19] = (uint8_t)bcd(s->when.day);
    e[20] = (uint8_t)bcd(s->when.hour);
    e[21] = (uint8_t)bcd(s->when.minute);
    e[22] = (uint8_t)bcd(s->when.second);
    e[23] = (uint8_t)monday_weekday(&s->when);
    put16le(e + 24, blocks);
    put16le(e + 26, s->game ? 1 : 0);
}

static void entry_save(const uint8_t *e, vmu_save *s)
{
    size_t i;
    memset(s, 0, sizeof *s);
    for (i = 0; i < 12 && e[4 + i]; i++)
        s->vmu_name[i] = (char)e[4 + i];
    s->when.year = unbcd(e[16]) * 100 + unbcd(e[17]);
    s->when.month = unbcd(e[18]);
    s->when.day = unbcd(e[19]);
    s->when.hour = unbcd(e[20]);
    s->when.minute = unbcd(e[21]);
    s->when.second = unbcd(e[22]);
    if (!ok_date(&s->when))
        now_time(&s->when);
    s->game = e[0] == 0xCC;
    s->protect = e[1] == 0xFF;
}

static int parse_dci(const uint8_t *d, size_t n, vmu_save *out, char *err, size_t errcap)
{
    size_t body, blocks;
    memset(out, 0, sizeof *out);
    if (n < 32 + VMU_BLOCK) {
        snprintf(err, errcap, "DCI file too short");
        return -1;
    }
    if (d[0] != 0x33 && d[0] != 0xCC) {
        snprintf(err, errcap, "not a DCI save (unknown file type 0x%02X)", d[0]);
        return -1;
    }
    entry_save(d, out);
    body = n - 32;
    if (!(out->vms = malloc((body + 3) & ~(size_t)3))) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    swap32(d + 32, body, out->vms);
    out->len = (body + 3) & ~(size_t)3;
    blocks = le16(d + 24);
    if (blocks && blocks * VMU_BLOCK < out->len)
        out->len = blocks * VMU_BLOCK;
    return 0;
}

static uint8_t *make_dci(const loaded_t *s, size_t *len)
{
    size_t padded = (s->len + VMU_BLOCK - 1) / VMU_BLOCK * VMU_BLOCK;
    uint8_t *out = calloc(1, 32 + padded), *tmp = calloc(1, padded ? padded : 1);
    vmu_save sv;
    if (!out || !tmp) {
        free(out);
        free(tmp);
        return NULL;
    }
    save_from(&sv, s);
    dir_entry(out, &sv, 0, (unsigned)(padded / VMU_BLOCK));
    memcpy(tmp, s->vms, s->len);
    swap32(tmp, padded, out + 32);
    free(tmp);
    *len = 32 + padded;
    return out;
}

/* ---- whole VMU files: 256 blocks; 255 = root, 254 = FAT (0xFFFC free,
 * 0xFFFA end), 253..241 = directory. A mini-game starts at block 0; data
 * files go from the top of the user area down. .dcm = byte-swapped. ---- */

#define IMAGE_SIZE (256 * VMU_BLOCK)
#define FAT_FREE 0xFFFC
#define FAT_END 0xFFFA
#define ROOT_BLOCK 255
#define FAT_BLOCK 254
#define DIR_BLOCK 253
#define DIR_BLOCKS 13

static int image_ok(const uint8_t *d)
{
    const uint8_t *root = d + ROOT_BLOCK * VMU_BLOCK;
    int i;
    for (i = 0; i < 16; i++)
        if (root[i] != 0x55)
            return 0;
    return le16(root + 0x46) == FAT_BLOCK && le16(root + 0x48) == 1 &&
           le16(root + 0x4A) == DIR_BLOCK && le16(root + 0x4C) == DIR_BLOCKS;
}

static void free_saves(vmu_save *s, size_t n)
{
    size_t i;
    for (i = 0; s && i < n; i++)
        free(s[i].vms);
    free(s);
}

/* parse_vmu_image: the saves in a whole-VMU file (malloc'd, each vms too) */
static vmu_save *parse_image(const uint8_t *data, size_t n, size_t *count, char *err, size_t errcap)
{
    uint8_t *d;
    vmu_save *out;
    size_t found = 0;
    int b, i;
    *count = 0;
    if (n != IMAGE_SIZE) {
        snprintf(err, errcap, "not a VMU file (a VMU file is exactly 128 KB)");
        return NULL;
    }
    if (!(d = malloc(IMAGE_SIZE)) || !(out = calloc(DIR_BLOCKS * 16, sizeof *out))) {
        free(d);
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    memcpy(d, data, IMAGE_SIZE);
    if (!image_ok(d)) {
        swap32(data, IMAGE_SIZE, d);
        if (!image_ok(d)) {
            free(d);
            free(out);
            snprintf(err, errcap, "not a VMU file (no VMU file system in it)");
            return NULL;
        }
    }
    for (b = DIR_BLOCK; b > DIR_BLOCK - DIR_BLOCKS; b--)
        for (i = 0; i < VMU_BLOCK / 32; i++) {
            const uint8_t *e = d + b * VMU_BLOCK + i * 32;
            unsigned first = le16(e + 2), size = le16(e + 24), blk = first, chain[256], got = 0, k;
            int seen;
            if (e[0] != 0x33 && e[0] != 0xCC)
                continue;
            while (blk < 256 && got < size) {
                for (seen = 0, k = 0; k < got && !seen; k++)
                    seen = chain[k] == blk;
                if (seen)
                    break;
                chain[got++] = blk;
                blk = le16(d + FAT_BLOCK * VMU_BLOCK + 2 * blk);
            }
            if (!size || got != size) {
                free_saves(out, found);
                free(d);
                snprintf(err, errcap, "damaged VMU file (a save's blocks are missing)");
                return NULL;
            }
            entry_save(e, &out[found]);
            if (!(out[found].vms = malloc((size_t)size * VMU_BLOCK))) {
                free_saves(out, found);
                free(d);
                snprintf(err, errcap, "out of memory");
                return NULL;
            }
            for (k = 0; k < size; k++)
                memcpy(out[found].vms + (size_t)k * VMU_BLOCK, d + (size_t)chain[k] * VMU_BLOCK, VMU_BLOCK);
            out[found].len = (size_t)size * VMU_BLOCK;
            found++;
        }
    free(d);
    *count = found;
    return out;
}

/* make_vmu_image: a raw 128 KB VMU file holding saves (200 user blocks, or 241 if needed) */
static uint8_t *make_image(const vmu_save *saves, size_t n, char *err, size_t errcap)
{
    unsigned need = 0, games = 0, user, fat[256], game_blocks = 0;
    int top, slot = 0, pass, b;
    size_t i;
    uint8_t *img, *root;
    vmu_time now;
    for (i = 0; i < n; i++) {
        need += blocks_of(saves[i].len);
        games += saves[i].game != 0;
        if (saves[i].game)
            game_blocks = blocks_of(saves[i].len);
    }
    if (need > 241) {
        snprintf(err, errcap, "too big for one VMU (%u blocks, a VMU holds at most 241)", need);
        return NULL;
    }
    if (n > DIR_BLOCKS * VMU_BLOCK / 32) {
        snprintf(err, errcap, "too many saves for one VMU");
        return NULL;
    }
    if (games > 1) {
        snprintf(err, errcap, "a VMU holds only one mini-game");
        return NULL;
    }
    for (i = 0; i < n; i++)
        if (!saves[i].len) {
            snprintf(err, errcap, "a save in it is empty");
            return NULL;
        }
    user = need <= 200 ? 200 : 241;
    if (!(img = calloc(1, IMAGE_SIZE))) {
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    for (b = 0; b < 256; b++)
        fat[b] = FAT_FREE;
    fat[ROOT_BLOCK] = fat[FAT_BLOCK] = FAT_END;
    for (b = DIR_BLOCK; b > DIR_BLOCK - DIR_BLOCKS; b--)
        fat[b] = b > DIR_BLOCK - DIR_BLOCKS + 1 ? (unsigned)b - 1 : FAT_END;
    now_time(&now);
    root = img + ROOT_BLOCK * VMU_BLOCK;
    memset(root, 0x55, 16);
    root[0x30] = (uint8_t)bcd(now.year / 100);
    root[0x31] = (uint8_t)bcd(now.year % 100);
    root[0x32] = (uint8_t)bcd(now.month);
    root[0x33] = (uint8_t)bcd(now.day);
    root[0x34] = (uint8_t)bcd(now.hour);
    root[0x35] = (uint8_t)bcd(now.minute);
    root[0x36] = (uint8_t)bcd(now.second);
    root[0x37] = (uint8_t)monday_weekday(&now);
    {
        const unsigned info[12] = { 255, 0, 255, FAT_BLOCK, 1, DIR_BLOCK, DIR_BLOCKS, 0, user, 31, 0, 128 };
        for (b = 0; b < 12; b++)
            put16le(root + 0x40 + 2 * b, info[b]);
    }
    top = (int)user - 1;
    for (pass = 0; pass < 2; pass++)          /* the mini-game first, then the rest in order */
        for (i = 0; i < n; i++) {
            const vmu_save *s = &saves[i];
            unsigned nb = blocks_of(s->len), k, blocks[256];
            uint8_t *e;
            if ((pass == 0) != (s->game != 0))
                continue;
            for (k = 0; k < nb; k++)
                blocks[k] = s->game ? k : (unsigned)(top - (int)k);
            if (!s->game)
                top -= (int)nb;
            if (top < -1) {
                free(img);
                snprintf(err, errcap, "doesn't fit in one VMU");
                return NULL;
            }
            for (k = 0; k < nb; k++) {
                size_t off = (size_t)k * VMU_BLOCK, m = s->len - off < VMU_BLOCK ? s->len - off : VMU_BLOCK;
                memcpy(img + (size_t)blocks[k] * VMU_BLOCK, s->vms + off, m);
                fat[blocks[k]] = k + 1 < nb ? blocks[k + 1] : FAT_END;
            }
            e = img + (size_t)(DIR_BLOCK - slot / 16) * VMU_BLOCK + (size_t)(slot % 16) * 32;
            dir_entry(e, s, blocks[0], nb);
            slot++;
        }
    if (top < (int)game_blocks - 1) {
        free(img);
        snprintf(err, errcap, "doesn't fit in one VMU");
        return NULL;
    }
    for (b = 0; b < 256; b++)
        put16le(img + FAT_BLOCK * VMU_BLOCK + 2 * b, fat[b]);
    return img;
}

/* ---- import and export ---- */

/* a plausible VMS file header at this offset? */
static int looks_like_header(const uint8_t *vms, size_t len, size_t hdr)
{
    size_t i;
    if (len < hdr + 0x80 || le16(vms + hdr + 0x40) > 16 || le16(vms + hdr + 0x44) > 3)
        return 0;
    for (i = 0; i < 48; i++)
        if (vms[hdr + i] && vms[hdr + i] < 0x20)
            return 0;
    return 1;
}

/* os.path.basename + splitext */
static void split_name(const char *path, char *stem, size_t scap, char *ext, size_t ecap)
{
    const char *base = path, *p, *dot = NULL;
    for (p = path; *p; p++)
        if (*p == '/' || *p == '\\')
            base = p + 1;
    for (p = base; *p == '.'; p++)
        ;
    for (; *p; p++)
        if (*p == '.')
            dot = p;
    if (dot) {
        snprintf(stem, scap, "%.*s", (int)(dot - base), base);
        snprintf(ext, ecap, "%s", dot);
    } else {
        snprintf(stem, scap, "%s", base);
        ext[0] = 0;
    }
}

static void upper(char *s)
{
    for (; *s; s++)
        *s = (char)toupper((unsigned char)*s);
}

/* the file name's first 12 characters as a save name (one '_' per non-ASCII character) */
static void name_from_utf8(const char *s, char out[13])
{
    size_t k = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && k < 12) {
        if (*p < 0x80) {
            out[k++] = (char)*p++;
            continue;
        }
        out[k++] = '_';
        p++;
        while ((*p & 0xC0) == 0x80)
            p++;
    }
    out[k] = 0;
}

static void add_error(json *errors, const char *who, const char *what)
{
    jbuf b;
    jb_init(&b);
    jb_printf(&b, "%s: %s", who, what);
    if (!b.err)
        json_push(errors, json_new_strn(b.p, b.len));
    jb_free(&b);
}

typedef struct {
    char key[256];                  /* the stem, upper case */
    struct { char ext[16]; const vmu_file *f; } part[8];
    size_t nparts;
} group_t;

static const vmu_file *part_of(const group_t *g, const char *ext)
{
    size_t i;
    for (i = 0; i < g->nparts; i++)
        if (!strcmp(g->part[i].ext, ext))
            return g->part[i].f;
    return NULL;
}

/* VmuStore.import_files: .DCI, .VMS (+ .VMI) */
static void import_saves(vmu_store *st, const vmu_file *files, size_t nfiles, const char *vmu, json *added, json *errors)
{
    group_t *g = calloc(nfiles ? nfiles : 1, sizeof *g);
    size_t ng = 0, i, k;
    char id[2 * VMU_MAX_STEM + 2], err[200];
    if (!g)
        return;
    for (i = 0; i < nfiles; i++) {
        char stem[256], ext[256];
        split_name(files[i].name, stem, sizeof stem, ext, sizeof ext);
        upper(stem);
        upper(ext);
        for (k = 0; k < ng && strcmp(g[k].key, stem); k++)
            ;
        if (k == ng)
            snprintf(g[ng++].key, sizeof g->key, "%s", stem);
        {
            group_t *x = &g[k];
            size_t j;
            for (j = 0; j < x->nparts && strcmp(x->part[j].ext, ext); j++)
                ;
            if (j == x->nparts && x->nparts < 8)
                snprintf(x->part[x->nparts++].ext, sizeof x->part->ext, "%.15s", ext);
            if (j < 8)
                x->part[j].f = &files[i];      /* a repeat replaces the earlier one, in its place */
        }
    }
    for (i = 0; i < ng; i++) {
        const group_t *x = &g[i];
        const vmu_file *dci = part_of(x, ".DCI"), *vms = part_of(x, ".VMS"), *vmi = part_of(x, ".VMI");
        vmu_save s;
        int r = -1;
        memset(&s, 0, sizeof s);
        err[0] = 0;
        if (dci) {
            if (parse_dci(dci->data, dci->len, &s, err, sizeof err) == 0) {
                r = store_add(st, vmu, &s, NULL, id, sizeof id, err, sizeof err);
                free(s.vms);
            }
        } else if (vms) {
            s.vms = (uint8_t *)vms->data;
            s.len = vms->len;
            if (vmi) {
                if (vmi->len < 108) {
                    snprintf(err, sizeof err, "VMI file too short");
                } else {
                    vmi_t v;
                    size_t j;
                    parse_vmi(vmi->data, vmi->len, &v);
                    for (j = 0; j < 12 && vmi->data[88 + j]; j++)
                        s.vmu_name[j] = (char)vmi->data[88 + j];
                    if (!s.vmu_name[0])
                        name_from_utf8(x->key, s.vmu_name);
                    s.when = v.when;
                    if (!s.when.year || !ok_date(&s.when))
                        now_time(&s.when);
                    s.game = v.game;
                    s.protect = v.protect;
                    r = store_add(st, vmu, &s, NULL, id, sizeof id, err, sizeof err);
                }
            } else {
                /* no VMI: guess. Game files have their header in the second block. */
                s.game = !looks_like_header(s.vms, s.len, 0) && looks_like_header(s.vms, s.len, VMU_BLOCK);
                name_from_utf8(x->key, s.vmu_name);
                now_time(&s.when);
                r = store_add(st, vmu, &s, NULL, id, sizeof id, err, sizeof err);
            }
        } else if (vmi) {
            add_error(errors, vmi->name, "needs its .VMS file too");
            continue;
        } else {
            for (k = 0; k < x->nparts; k++)
                add_error(errors, x->part[k].f->name, "not a VMU save (.VMS, .VMI or .DCI)");
            continue;
        }
        if (r == 0)
            json_push(added, json_new_str(id));
        else
            add_error(errors, x->part[0].f->name, err);
    }
    free(g);
}

/* VmuStore.import_image: a whole-VMU file becomes a new VMU named after the file */
static void import_image(vmu_store *st, const vmu_file *f, json *added, json *errors, json *vmus)
{
    char err[200], stem[256], ext[256], name[256], vid[VMU_MAX_STEM + 1], id[2 * VMU_MAX_STEM + 2];
    size_t n = 0, i, k = 0;
    unsigned used = 0;
    vmu_save *saves = parse_image(f->data, f->len, &n, err, sizeof err);
    if (!saves) {
        add_error(errors, f->name, err);
        return;
    }
    split_name(f->name, stem, sizeof stem, ext, sizeof ext);
    for (i = 0; stem[i]; i++) {             /* runs of '_' -> one space */
        if (stem[i] == '_') {
            while (stem[i + 1] == '_')
                i++;
            name[k++] = ' ';
        } else {
            name[k++] = stem[i];
        }
    }
    name[k] = 0;
    clean_name(name, name);
    if (create_vmu(st, name[0] ? name : "Imported VMU", "white", vid, sizeof vid) < 0) {
        add_error(errors, f->name, "couldn't make a VMU for it");
        free_saves(saves, n);
        return;
    }
    json_push(vmus, json_new_str(vid));
    for (i = 0; i < n; i++)
        used += blocks_of(saves[i].len);
    if (used > 200)
        vmu_edit(st, vid, NULL, NULL, used <= 241 ? 241 : 0, err, sizeof err);
    for (i = 0; i < n; i++) {
        if (store_add(st, vid, &saves[i], NULL, id, sizeof id, err, sizeof err) == 0) {
            json_push(added, json_new_str(id));
        } else {
            jbuf b;
            jb_init(&b);
            jb_printf(&b, "%s: %s", saves[i].vmu_name, err);
            if (!b.err)
                add_error(errors, f->name, b.p);
            jb_free(&b);
        }
    }
    free_saves(saves, n);
}

static int is_image_name(const char *name)
{
    char stem[256], ext[256];
    split_name(name, stem, sizeof stem, ext, sizeof ext);
    return ieq(ext, ".bin") || ieq(ext, ".vmu") || ieq(ext, ".dcm");
}

json *vmu_import(vmu_store *st, const vmu_file *files, size_t n, const char *vmu)
{
    json *r = json_new(JSON_OBJ), *added = json_new(JSON_ARR), *errors = json_new(JSON_ARR), *vmus = json_new(JSON_ARR);
    vmu_file *plain = calloc(n ? n : 1, sizeof *plain);
    size_t i, np = 0;
    if (!r || !added || !errors || !vmus || !plain) {
        json_free(r);
        json_free(added);
        json_free(errors);
        json_free(vmus);
        free(plain);
        return NULL;
    }
    if (vmu[0] && !vmu_exists(st, vmu)) {
        json_push(errors, json_new_str("That VMU is gone."));
        json_free(vmus);
        vmus = NULL;
    } else {
        for (i = 0; i < n; i++)
            if (!is_image_name(files[i].name))
                plain[np++] = files[i];
        if (np)
            import_saves(st, plain, np, vmu, added, errors);
        for (i = 0; i < n; i++)
            if (is_image_name(files[i].name))
                import_image(st, &files[i], added, errors, vmus);
    }
    free(plain);
    json_set(r, "added", added);
    json_set(r, "errors", errors);
    if (vmus)
        json_set(r, "vmus", vmus);
    return r;
}

uint8_t *vmu_export(const vmu_store *st, const char *id, const char *fmt, char *fname, size_t fcap,
                    const char **mime, size_t *len)
{
    loaded_t s;
    uint8_t *out = NULL;
    if (load_id(st, id, &s) < 0)
        return NULL;
    if (!strcmp(fmt, "vms")) {
        snprintf(fname, fcap, "%s.VMS", s.stem);
        *mime = VMS_MIME;
        out = s.vms;
        *len = s.len;
        s.vms = NULL;
    } else if (!strcmp(fmt, "vmi")) {
        snprintf(fname, fcap, "%s.VMI", s.stem);
        *mime = VMI_MIME;
        out = s.vmi_raw;
        *len = s.vmi_len;
        s.vmi_raw = NULL;
    } else if (!strcmp(fmt, "dci")) {
        char name[16];
        size_t i;
        for (i = 0; s.vmi.vmu_name[i]; i++)
            name[i] = isalnum((unsigned char)s.vmi.vmu_name[i]) || s.vmi.vmu_name[i] == '_' || s.vmi.vmu_name[i] == '-'
                          ? s.vmi.vmu_name[i] : '_';
        name[i] = 0;
        snprintf(fname, fcap, "%s.DCI", name[0] ? name : s.stem);
        *mime = "application/octet-stream";
        out = make_dci(&s, len);
    }
    unload(&s);
    return out;
}

uint8_t *vmu_export_image(const vmu_store *st, const char *vmu, char *fname, size_t fcap, char *err, size_t errcap)
{
    vmu_folder meta;
    entry_t *e;
    vmu_save *saves;
    size_t n = 0, i, k = 0, start;
    uint8_t *img;
    if (read_folder(st, vmu, &meta) < 0) {
        snprintf(err, errcap, "that VMU is gone");
        return NULL;
    }
    e = folder_entries(st, vmu, &n);
    saves = calloc(n ? n : 1, sizeof *saves);
    if (!saves) {
        free_entries(e, n);
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    for (i = 0; i < n; i++)
        save_from(&saves[i], &e[i].s);
    img = make_image(saves, n, err, errcap);
    free(saves);
    free_entries(e, n);
    /* re.sub(r"[^A-Za-z0-9_\-]", "_", name).strip("_") or "VMU" */
    for (i = 0; meta.name[i] && k + 1 < sizeof meta.key; i++)
        meta.key[k++] = isalnum((unsigned char)meta.name[i]) || meta.name[i] == '-' ? meta.name[i] : '_';
    while (k && meta.key[k - 1] == '_')
        k--;
    meta.key[k] = 0;
    for (start = 0; meta.key[start] == '_'; start++)
        ;
    snprintf(fname, fcap, "%s.bin", meta.key[start] ? meta.key + start : "VMU");
    return img;
}

uint8_t *vmu_icon(const vmu_store *st, const char *id, size_t *len)
{
    loaded_t s;
    uint8_t *gif;
    if (load_id(st, id, &s) < 0)
        return NULL;
    gif = vmu_icon_gif(s.vms, s.len, s.vmi.game, s.vmi.vmu_name, 1, -1, len);
    unload(&s);
    return gif;
}
