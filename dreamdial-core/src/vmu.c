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

/* Text field of a save (Shift-JIS, padded with NULs or spaces): cut at NUL,
 * ideographic space -> space, broken bytes -> '?', trimmed. */
static void sjis_text(const uint8_t *p, size_t n, char *out, size_t cap)
{
    size_t i, k = 0;
    for (i = 0; i < n && p[i] && k + 3 < cap; i++) {
        uint8_t c = p[i];
        if ((c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC)) {
            if (i + 1 < n && p[i + 1] >= 0x40 && p[i + 1] <= 0xFC && p[i + 1] != 0x7F) {
                if (c == 0x81 && p[i + 1] == 0x40) {
                    out[k++] = ' ';
                } else {
                    out[k++] = (char)c;
                    out[k++] = (char)p[i + 1];
                }
                i++;
            } else {
                out[k++] = '?';
            }
        } else if (c < 0x20 || c == 0x7F) {
            out[k++] = ' ';
        } else if (c == 0x80 || c == 0xA0 || c >= 0xFD) {
            out[k++] = '?';
        } else {
            out[k++] = (char)c;
        }
    }
    while (k && out[k - 1] == ' ')
        k--;
    out[k] = 0;
    for (i = 0; out[i] == ' '; i++)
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
    for (i = 0; v && i < l.n; i++) {
        char dir[PATH_CAP], meta[PATH_CAP];
        uint8_t *raw;
        size_t len, k;
        json *j;
        if (!valid_stem(l.names[i]) || vmu_dir(st, l.names[i], dir, sizeof dir) < 0 ||
            join(meta, sizeof meta, dir, "vmu.json") < 0)
            continue;
        snprintf(v[n].id, sizeof v[n].id, "%s", l.names[i]);
        v[n].name[0] = 0;
        if ((raw = read_file(meta, &len)) != NULL) {
            if ((j = json_parse((const char *)raw, len, NULL, 0)) != NULL) {
                if (j->type == JSON_OBJ)
                    clean_name(json_get_str(j, "name", ""), v[n].name);
                json_free(j);
            }
            free(raw);
        }
        if (!v[n].name[0])
            snprintf(v[n].name, sizeof v[n].name, "%s", v[n].id);
        for (k = 0; v[n].name[k]; k++)
            v[n].key[k] = (char)tolower((unsigned char)v[n].name[k]);
        v[n].key[k] = 0;
        n++;
    }
    free(l.names);
    if (v)
        qsort(v, n, sizeof *v, folder_cmp);
    *count = n;
    return v;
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

/* Uploads from the Dreamcast always go to the store's own folder (Unsorted). */
int vmu_add(vmu_store *st, const vmu_save *s, char *stem, size_t stemcap)
{
    char name[13], fname[48];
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
    l = list_files(st->dir);
    if (!l.names)
        return -1;
    if (new_stem(&l, name, stem, stemcap) == 0) {
        vmu_make_vmi(vmi, stem, name, (uint32_t)s->len, &s->when, s->game, s->protect,
                     (const uint8_t *)desc, strlen(desc));
        snprintf(fname, sizeof fname, "%s.VMS", stem);
        if (write_file(st->dir, fname, s->vms, s->len) == 0) {
            snprintf(fname, sizeof fname, "%s.VMI", stem);
            r = write_file(st->dir, fname, vmi, sizeof vmi);
        }
    }
    free(l.names);
    if (r == 0)
        dpc_log(LOG_INFO, "VMU: stored %s (%s, %u blocks)", name, stem,
                (unsigned)((s->len + VMU_BLOCK - 1) / VMU_BLOCK));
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

/* a VMU's name and totals above its saves (dreamdial_vmu.py's _dc_heading) */
static void dc_heading(const char *name, const entry_t *e, size_t n, sb_t *rows)
{
    size_t i;
    unsigned blocks = 0;
    for (i = 0; i < n; i++)
        blocks += blocks_of(e[i].s.len);
    sb_puts(rows, "<table width='598' cellspacing='0' cellpadding='4' border='0'><tr><td bgcolor='#dcdcdc'><b>");
    sb_esc(rows, name);
    sb_printf(rows, "</b> <font size='2'>%u save%s, %u block%s</font></td></tr></table>",
              (unsigned)n, n == 1 ? "" : "s", blocks, blocks == 1 ? "" : "s");
}

static void dc_page(const vmu_store *st, const char *message, sb_t *b)
{
    size_t nv = 0, nu = 0, total = 0, i;
    unsigned used = 0;
    vmu_folder *vmus = list_vmus(st, &nv);
    entry_t *loose = load_entries(st->dir, "", &nu);
    sb_t rows = { 0 };
    if (nv) {
        /* one group per VMU, then Unsorted */
        for (i = 0; i < nv; i++) {
            char dir[PATH_CAP];
            size_t n = 0;
            entry_t *e = vmu_dir(st, vmus[i].id, dir, sizeof dir) == 0 ? load_entries(dir, vmus[i].id, &n) : NULL;
            dc_heading(vmus[i].name, e, n, &rows);
            if (n)
                used += dc_rows(e, n, &rows);
            else
                sb_puts(&rows, "<p><font size='2'>No saves.</font></p>");
            sb_puts(&rows, "<br>");
            total += n;
            free_entries(e, n);
        }
        if (nu) {
            dc_heading("Unsorted", loose, nu, &rows);
            used += dc_rows(loose, nu, &rows);
            sb_puts(&rows, "<br>");
        }
    } else {
        used += dc_rows(loose, nu, &rows);
    }
    total += nu;
    if (!total)
        sb_puts(&rows, "<p>No saves yet. Upload one from your VMU above.</p>");
    sb_printf(b, "<html><head><meta http-equiv='Content-Type' content='text/html; charset=Shift_JIS'>"
              "<title>DreamDial VMU</title></head>"
              "<body bgcolor='#f0ffff' text='#000000' link='#0000cc' vlink='#0000cc'>"
              "<center><table width='598' cellpadding='4' cellspacing='0'><tr><td>"
              "<h1><font size='7' color='#f0661c'>DreamDial VMU</font></h1>"
              "<font size='2'>Saves kept on your PC. %u save%s, %u blocks.</font>"
              "</td></tr></table>", (unsigned)total, total == 1 ? "" : "s", used);
    if (message && message[0]) {
        sb_puts(b, "<table width='598' cellpadding='4'><tr><td bgcolor='#ffffcc'>");
        sb_esc(b, message);
        sb_puts(b, "</td></tr></table>");
    }
    sb_puts(b, "<table width='598' bgcolor='#dcdcdc' cellspacing='4' cellpadding='4'><tr><td>"
            "<form method='post' action='/upload' enctype='multipart/form-data'>"
            "<b>Back up a save:</b> <input type='vmfile' name='vmFile'> "
            "<input type='submit' value='Upload'></form>"
            "</td></tr></table><br>");
    sb_put(b, rows.p, rows.len);
    if (rows.err)
        b->err = 1;
    sb_puts(b, "</center></body></html>");
    free(rows.p);
    free_entries(loose, nu);
    free(vmus);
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
            "<td><form method='get' action='/'><input type='submit' value='Cancel'></form></td></tr></table>"
            "</td></tr></table></center></body></html>");
    unload(&s);
}

/* ------------------------------------------------------------- HTTP */

static int respond(int code, const char *ctype, const uint8_t *body, size_t len, int head_only,
                   const char *location, uint8_t **reply, size_t *reply_len)
{
    const char *text = code == 200 ? "OK" : code == 302 ? "Found" : code == 400 ? "Bad Request" :
                       code == 404 ? "Not Found" : code == 501 ? "Not Implemented" : "Error";
    sb_t b = { 0 };
    sb_printf(&b, "HTTP/1.0 %d %s\r\nServer: DreamDial-VMU\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
              "Cache-Control: no-cache\r\nPragma: no-cache\r\n", code, text, ctype, (unsigned)len);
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
        char stem[2 * VMU_MAX_STEM + 2], ext[4];
        if (!strcmp(path, "/") || !strcmp(path, "/index.html") || !strcmp(path, "/index.php")) {
            const char *msg = "";
            form_str((const uint8_t *)query, strlen(query), "m", value, sizeof value);
            if (!strcmp(value, "ok"))
                msg = "Saved to the PC.";
            else if (!strcmp(value, "del"))
                msg = "Deleted.";
            return simple_page(st, 200, msg, head_only, reply, reply_len);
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
                char err[160], stem[VMU_MAX_STEM + 1], what[64];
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
                if (vmu_decode_upload(payload, (size_t)pl, &sv, err, sizeof err) < 0 ||
                    (vmu_add(st, &sv, stem, sizeof stem) < 0 && snprintf(err, sizeof err, "could not write the save file") > 0)) {
                    char msg[200];
                    free(dec);
                    free(sv.vms);
                    dpc_log(LOG_WARN, "VMU: upload failed: %s", err);
                    snprintf(msg, sizeof msg, "Upload failed: %s", err);
                    return simple_page(st, 200, msg, 0, reply, reply_len);
                }
                free(dec);
                free(sv.vms);
                if (st->on_change) {
                    snprintf(what, sizeof what, "uploaded %s", stem);
                    st->on_change(st->ctx, what);
                }
                return redirect_to("/?m=ok", reply, reply_len);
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
                return redirect_to("/?m=del", reply, reply_len);
            }
        }
        return simple_page(st, 404, "Page not found.", 0, reply, reply_len);
    }
    {
        static const char msg[] = "Unsupported method";
        return respond(501, "text/plain", (const uint8_t *)msg, sizeof msg - 1, 0, NULL, reply, reply_len);
    }
}
