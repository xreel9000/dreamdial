/* buf.h - bounds-checked byte reader and writer.
 *
 * Every parser in dreamdial-core reads packets through rd_* and builds them
 * through wr_*. A read past the end returns 0 and sets ->err; a write past the
 * end is dropped and sets ->err. Callers check ->err once at the end instead of
 * doing pointer arithmetic themselves.
 */
#ifndef DPC_BUF_H
#define DPC_BUF_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t pos;
    int err;
} rd_t;

typedef struct {
    uint8_t *p;
    size_t cap;
    size_t len;
    int err;
} wr_t;

static inline rd_t rd_init(const uint8_t *p, size_t len)
{
    rd_t r;
    r.p = p;
    r.len = len;
    r.pos = 0;
    r.err = 0;
    return r;
}

static inline size_t rd_left(const rd_t *r) { return r->err ? 0 : r->len - r->pos; }

static inline int rd_need(rd_t *r, size_t n)
{
    if (r->err || n > r->len - r->pos) {
        r->err = 1;
        return 0;
    }
    return 1;
}

static inline uint8_t rd_u8(rd_t *r)
{
    if (!rd_need(r, 1))
        return 0;
    return r->p[r->pos++];
}

static inline uint16_t rd_u16(rd_t *r)   /* big-endian */
{
    uint16_t v;
    if (!rd_need(r, 2))
        return 0;
    v = (uint16_t)((r->p[r->pos] << 8) | r->p[r->pos + 1]);
    r->pos += 2;
    return v;
}

static inline uint32_t rd_u32(rd_t *r)   /* big-endian */
{
    uint32_t v;
    if (!rd_need(r, 4))
        return 0;
    v = ((uint32_t)r->p[r->pos] << 24) | ((uint32_t)r->p[r->pos + 1] << 16) |
        ((uint32_t)r->p[r->pos + 2] << 8) | (uint32_t)r->p[r->pos + 3];
    r->pos += 4;
    return v;
}

/* Pointer to the next n bytes (and skip them), or NULL. */
static inline const uint8_t *rd_bytes(rd_t *r, size_t n)
{
    const uint8_t *q;
    if (!rd_need(r, n))
        return NULL;
    q = r->p + r->pos;
    r->pos += n;
    return q;
}

/* A sub-reader over the next n bytes (and skip them in r). */
static inline rd_t rd_sub(rd_t *r, size_t n)
{
    const uint8_t *q = rd_bytes(r, n);
    rd_t s = rd_init(q, q ? n : 0);
    if (!q)
        s.err = 1;
    return s;
}

static inline wr_t wr_init(uint8_t *p, size_t cap)
{
    wr_t w;
    w.p = p;
    w.cap = cap;
    w.len = 0;
    w.err = 0;
    return w;
}

static inline int wr_need(wr_t *w, size_t n)
{
    if (w->err || n > w->cap - w->len) {
        w->err = 1;
        return 0;
    }
    return 1;
}

static inline void wr_u8(wr_t *w, uint8_t v)
{
    if (wr_need(w, 1))
        w->p[w->len++] = v;
}

static inline void wr_u16(wr_t *w, uint16_t v)
{
    if (wr_need(w, 2)) {
        w->p[w->len++] = (uint8_t)(v >> 8);
        w->p[w->len++] = (uint8_t)v;
    }
}

static inline void wr_u32(wr_t *w, uint32_t v)
{
    if (wr_need(w, 4)) {
        w->p[w->len++] = (uint8_t)(v >> 24);
        w->p[w->len++] = (uint8_t)(v >> 16);
        w->p[w->len++] = (uint8_t)(v >> 8);
        w->p[w->len++] = (uint8_t)v;
    }
}

static inline void wr_bytes(wr_t *w, const void *src, size_t n)
{
    if (n && wr_need(w, n)) {
        memcpy(w->p + w->len, src, n);
        w->len += n;
    }
}

/* Write a big-endian u16 at an earlier offset (for length fields). */
static inline void wr_put_u16_at(wr_t *w, size_t off, uint16_t v)
{
    if (w->err || off > w->len || w->len - off < 2) {
        w->err = 1;
        return;
    }
    w->p[off] = (uint8_t)(v >> 8);
    w->p[off + 1] = (uint8_t)v;
}

#endif
