/* SPDX-License-Identifier: MPL-2.0 */
/* vmu_format.c - Sega's file formats: the VMS header and icon (as a GIF),
 * the VMI descriptor. See vmu.h. */
#define _POSIX_C_SOURCE 200809L

#include "vmu.h"
#include "vmu_internal.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------- VMS header + icon */


int vmu_is_icondata(const char *vmu_name)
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
        unsigned c = vmu_le16(raw + 2 * i);
        in->pal[i][0] = (uint8_t)(((c >> 8) & 15) * 17);
        in->pal[i][1] = (uint8_t)(((c >> 4) & 15) * 17);
        in->pal[i][2] = (uint8_t)((c & 15) * 17);
        in->pal[i][3] = ((c >> 12) & 15) == 0;
    }
    in->npal = 16;
}

void vmu_vms_info(const uint8_t *vms, size_t len, int game, const char *vmu_name, vms_info_t *in)
{
    size_t hdr = game ? VMU_BLOCK : 0;
    unsigned count, i;
    memset(in, 0, sizeof *in);
    if (vmu_is_icondata(vmu_name)) {
        /* icon for the Dreamcast's memory card menu: mono always, colour optional */
        uint32_t mono, color;
        if (len < 0x18)
            return;
        vmu_sjis_text(vms, 16, in->shortd, sizeof in->shortd);
        mono = vmu_le32(vms + 0x10);
        color = vmu_le32(vms + 0x14);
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
    vmu_sjis_text(vms + hdr, 16, in->shortd, sizeof in->shortd);
    vmu_sjis_text(vms + hdr + 16, 32, in->longd, sizeof in->longd);
    vmu_sjis_text(vms + hdr + 48, 16, in->app, sizeof in->app);
    count = vmu_le16(vms + hdr + 0x40);
    in->speed = vmu_le16(vms + hdr + 0x42);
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
        vmu_sb_u8(b->out, b->acc & 0xFF);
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
        vmu_sb_u8(out, b.acc & 0xFF);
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

    vmu_vms_info(vms, len, game, vmu_name, &in);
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
    vmu_sb_puts(&b, "GIF89a");
    vmu_sb_le16(&b, (unsigned)size);
    vmu_sb_le16(&b, (unsigned)size);
    vmu_sb_u8(&b, 0xF3);
    vmu_sb_u8(&b, 0);
    vmu_sb_u8(&b, 0);
    for (i = 0; i < 16; i++)
        vmu_sb_put(&b, pal[i], 3);
    if (in.nframes > 1) {
        static const uint8_t loop[] = { 0x21, 0xFF, 0x0B, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0',
                                        0x03, 0x01, 0x00, 0x00, 0x00 };
        int sp = in.speed ? in.speed : 10;
        vmu_sb_put(&b, loop, sizeof loop);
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
        vmu_sb_u8(&b, 0x21);
        vmu_sb_u8(&b, 0xF9);
        vmu_sb_u8(&b, 4);
        vmu_sb_u8(&b, (2 << 2) | (trans >= 0 ? 1 : 0));
        vmu_sb_le16(&b, delay);
        vmu_sb_u8(&b, trans >= 0 ? (unsigned)trans : 0);
        vmu_sb_u8(&b, 0);
        vmu_sb_u8(&b, 0x2C);
        vmu_sb_le16(&b, 0);
        vmu_sb_le16(&b, 0);
        vmu_sb_le16(&b, (unsigned)size);
        vmu_sb_le16(&b, (unsigned)size);
        vmu_sb_u8(&b, 0);
        vmu_sb_u8(&b, 4);
        {
            sb_t d = { 0 };
            size_t o;
            lzw(&d, big, (size_t)size * size, 4);
            for (o = 0; o < d.len; o += 255) {
                size_t c = d.len - o < 255 ? d.len - o : 255;
                vmu_sb_u8(&b, (unsigned)c);
                vmu_sb_put(&b, d.p + o, c);
            }
            if (d.err)
                b.err = 1;
            free(d.p);
        }
        vmu_sb_u8(&b, 0);
    }
    vmu_sb_u8(&b, 0x3B);
    if (b.err) {
        free(b.p);
        return NULL;
    }
    *gif_len = b.len;
    return b.p;
}

/* ---------------------------------------------------------------- VMI */

#define NO_VMI_MARK "DreamDial (no VMI)"   /* dreamdial_vmu.py NO_VMI_MARK */

void vmu_fixed(uint8_t *dst, const void *src, size_t srclen, size_t n)
{
    memset(dst, 0, n);
    memcpy(dst, src, srclen < n ? srclen : n);
}

void vmu_make_vmi(uint8_t out[108], const char *stem, const char *vmu_name, uint32_t size,
                  const vmu_time *when, int game, int protect, int no_vmi, const uint8_t *desc, size_t desc_len)
{
    /* the copyright field (unused by the Dreamcast) marks a save that came without its .VMI */
    const char *copyr = no_vmi ? NO_VMI_MARK : "DreamDial";
    uint8_t res[8];
    uint32_t ck;
    memset(out, 0, 108);
    vmu_fixed(res, stem, strlen(stem), 8);
    ck = (uint32_t)(res[0] & 'S') | (uint32_t)(res[1] & 'E') << 8 | (uint32_t)(res[2] & 'G') << 16 |
         (uint32_t)(res[3] & 'A') << 24;
    vmu_put32le(out, ck);
    vmu_fixed(out + 4, desc, desc_len, 32);
    vmu_fixed(out + 36, copyr, strlen(copyr), 32);
    vmu_put16le(out + 68, (unsigned)when->year);
    out[70] = (uint8_t)when->month;
    out[71] = (uint8_t)when->day;
    out[72] = (uint8_t)when->hour;
    out[73] = (uint8_t)when->minute;
    out[74] = (uint8_t)when->second;
    out[75] = (uint8_t)vmu_weekday(when->year, when->month, when->day);   /* VMI: 0 = Sunday */
    vmu_put16le(out + 76, 0);
    vmu_put16le(out + 78, 1);
    memcpy(out + 80, res, 8);
    vmu_fixed(out + 88, vmu_name, strlen(vmu_name), 12);
    vmu_put16le(out + 100, (game ? 2u : 0u) | (protect ? 1u : 0u));
    vmu_put16le(out + 102, 0);
    vmu_put32le(out + 104, size);
}


int vmu_parse_vmi(const uint8_t *d, size_t n, vmi_t *v)
{
    size_t i;
    if (n < 108)
        return -1;
    memset(v, 0, sizeof *v);
    v->when.year = vmu_le16(d + 68);
    v->when.month = d[70];
    v->when.day = d[71];
    v->when.hour = d[72];
    v->when.minute = d[73];
    v->when.second = d[74];
    if (!vmu_valid_time(&v->when))
        v->when.year = 0;
    for (i = 0; i < 12 && d[88 + i]; i++)
        v->vmu_name[i] = (d[88 + i] >= 0x20 && d[88 + i] < 0x7F) ? (char)d[88 + i] : '?';
    v->game = (vmu_le16(d + 100) & 2) != 0;
    v->protect = (vmu_le16(d + 100) & 1) != 0;
    v->no_vmi = !memcmp(d + 36, NO_VMI_MARK, sizeof NO_VMI_MARK - 1) && !d[36 + sizeof NO_VMI_MARK - 1];
    return 0;
}
