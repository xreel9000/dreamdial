/* SPDX-License-Identifier: MPL-2.0 */
/* json.c - see json.h. */
#include "json.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "buf.h"

#define JSON_MAX_STR (16u * 1024 * 1024)
#define JSON_MAX_ITEMS (1u << 20)

/* ------------------------------------------------------------------ */
/* reader                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    rd_t r;
    const char *why;
} jp;

static int peek(jp *p)
{
    return rd_left(&p->r) ? p->r.p[p->r.pos] : -1;
}

static void skip_ws(jp *p)
{
    int c;
    while ((c = peek(p)) == ' ' || c == '\t' || c == '\n' || c == '\r')
        rd_u8(&p->r);
}

static int fail(jp *p, const char *why)
{
    if (!p->why)
        p->why = why;
    return -1;
}

static int lit(jp *p, const char *word)
{
    size_t n = strlen(word);
    const uint8_t *q = rd_bytes(&p->r, n);
    if (!q || memcmp(q, word, n) != 0)
        return fail(p, "unknown word");
    return 0;
}

static int hex4(jp *p, unsigned *out)
{
    unsigned v = 0;
    int i;
    for (i = 0; i < 4; i++) {
        int c = rd_left(&p->r) ? rd_u8(&p->r) : -1;
        v <<= 4;
        if (c >= '0' && c <= '9')
            v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f')
            v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            v |= (unsigned)(c - 'A' + 10);
        else
            return fail(p, "bad \\u escape");
    }
    *out = v;
    return 0;
}

static void put_utf8(jbuf *b, unsigned cp)
{
    char t[4];
    size_t n;
    if (cp < 0x80) {
        t[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800) {
        t[0] = (char)(0xC0 | (cp >> 6));
        t[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        t[0] = (char)(0xE0 | (cp >> 12));
        t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        t[0] = (char)(0xF0 | (cp >> 18));
        t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        t[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    jb_add(b, t, n);
}

/* Length of the valid UTF-8 sequence at s (1..4), or 0 if it isn't one.
 * Rejects overlong forms, surrogates and code points above U+10FFFF. */
static size_t utf8_len(const uint8_t *s, size_t left)
{
    uint8_t c = s[0];
    if (c < 0x80)
        return 1;
    if (c >= 0xC2 && c <= 0xDF)
        return left >= 2 && (s[1] & 0xC0) == 0x80 ? 2 : 0;
    if (c >= 0xE0 && c <= 0xEF) {
        if (left < 3 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80)
            return 0;
        if (c == 0xE0 && s[1] < 0xA0)
            return 0;
        if (c == 0xED && s[1] >= 0xA0)
            return 0;
        return 3;
    }
    if (c >= 0xF0 && c <= 0xF4) {
        if (left < 4 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80)
            return 0;
        if (c == 0xF0 && s[1] < 0x90)
            return 0;
        if (c == 0xF4 && s[1] >= 0x90)
            return 0;
        return 4;
    }
    return 0;
}

static int parse_string(jp *p, char **out, size_t *outlen)
{
    jbuf b;
    jb_init(&b);
    if (rd_u8(&p->r) != '"')
        return fail(p, "expected a string");
    for (;;) {
        int c;
        if (!rd_left(&p->r)) {
            jb_free(&b);
            return fail(p, "unfinished string");
        }
        c = p->r.p[p->r.pos];
        if (c == '"') {
            rd_u8(&p->r);
            break;
        }
        if (c < 0x20) {
            jb_free(&b);
            return fail(p, "control character in a string");
        }
        if (c == '\\') {
            int e;
            rd_u8(&p->r);
            e = rd_left(&p->r) ? rd_u8(&p->r) : -1;
            switch (e) {
            case '"': jb_add(&b, "\"", 1); break;
            case '\\': jb_add(&b, "\\", 1); break;
            case '/': jb_add(&b, "/", 1); break;
            case 'b': jb_add(&b, "\b", 1); break;
            case 'f': jb_add(&b, "\f", 1); break;
            case 'n': jb_add(&b, "\n", 1); break;
            case 'r': jb_add(&b, "\r", 1); break;
            case 't': jb_add(&b, "\t", 1); break;
            case 'u': {
                unsigned cp, lo;
                if (hex4(p, &cp) < 0) {
                    jb_free(&b);
                    return -1;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    /* a high surrogate: join with a following \uDC00..DFFF */
                    if (rd_left(&p->r) >= 6 && p->r.p[p->r.pos] == '\\' && p->r.p[p->r.pos + 1] == 'u') {
                        size_t save = p->r.pos;
                        rd_bytes(&p->r, 2);
                        if (hex4(p, &lo) < 0) {
                            jb_free(&b);
                            return -1;
                        }
                        if (lo >= 0xDC00 && lo <= 0xDFFF)
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else {
                            cp = 0xFFFD;
                            p->r.pos = save;      /* the second escape stands alone */
                        }
                    } else {
                        cp = 0xFFFD;
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    cp = 0xFFFD;
                }
                put_utf8(&b, cp);
                break;
            }
            default:
                jb_free(&b);
                return fail(p, "bad escape in a string");
            }
        } else {
            size_t n = utf8_len(p->r.p + p->r.pos, rd_left(&p->r));
            if (!n) {
                jb_free(&b);
                return fail(p, "string is not UTF-8");
            }
            jb_add(&b, (const char *)rd_bytes(&p->r, n), n);
        }
        if (b.len > JSON_MAX_STR) {
            jb_free(&b);
            return fail(p, "string too long");
        }
    }
    jb_add(&b, "", 1);          /* NUL */
    if (b.err) {
        jb_free(&b);
        return fail(p, "out of memory");
    }
    *out = b.p;
    *outlen = b.len - 1;
    return 0;
}

static int is_digit(int c) { return c >= '0' && c <= '9'; }

static int parse_number(jp *p, json *v)
{
    size_t start = p->r.pos, n;
    char tmp[64];
    int frac = 0;
    if (peek(p) == '-')
        rd_u8(&p->r);
    if (peek(p) == '0') {
        rd_u8(&p->r);
    } else if (is_digit(peek(p))) {
        while (is_digit(peek(p)))
            rd_u8(&p->r);
    } else {
        return fail(p, "bad number");
    }
    if (peek(p) == '.') {
        frac = 1;
        rd_u8(&p->r);
        if (!is_digit(peek(p)))
            return fail(p, "bad number");
        while (is_digit(peek(p)))
            rd_u8(&p->r);
    }
    if (peek(p) == 'e' || peek(p) == 'E') {
        frac = 1;
        rd_u8(&p->r);
        if (peek(p) == '+' || peek(p) == '-')
            rd_u8(&p->r);
        if (!is_digit(peek(p)))
            return fail(p, "bad number");
        while (is_digit(peek(p)))
            rd_u8(&p->r);
    }
    n = p->r.pos - start;
    if (n >= sizeof tmp)
        return fail(p, "number too long");
    memcpy(tmp, p->r.p + start, n);
    tmp[n] = 0;
    v->type = JSON_NUM;
    v->num = strtod(tmp, NULL);
    if (!isfinite(v->num))
        return fail(p, "number out of range");
    if (!frac) {
        /* up to 18 digits always fits int64 */
        size_t digits = n - (tmp[0] == '-');
        if (digits <= 18) {
            v->is_int = 1;
            v->i = strtoll(tmp, NULL, 10);
        }
    }
    return 0;
}

static int grow(json *v)
{
    size_t ncap;
    json *ni;
    if (v->len < v->cap)
        return 0;
    if (v->cap >= JSON_MAX_ITEMS)
        return -1;
    ncap = v->cap ? v->cap * 2 : 4;
    ni = realloc(v->items, ncap * sizeof *ni);
    if (!ni)
        return -1;
    v->items = ni;
    if (v->type == JSON_OBJ) {
        char **nk = realloc(v->keys, ncap * sizeof *nk);
        if (!nk)
            return -1;
        v->keys = nk;
    }
    v->cap = ncap;
    return 0;
}

static void clear(json *v);

static int parse_value(jp *p, json *v, int depth);

static int parse_array(jp *p, json *v, int depth)
{
    v->type = JSON_ARR;
    rd_u8(&p->r);                       /* [ */
    skip_ws(p);
    if (peek(p) == ']') {
        rd_u8(&p->r);
        return 0;
    }
    for (;;) {
        json item;
        memset(&item, 0, sizeof item);
        skip_ws(p);
        if (parse_value(p, &item, depth + 1) < 0) {
            clear(&item);
            return -1;
        }
        if (grow(v) < 0) {
            clear(&item);
            return fail(p, "too many items");
        }
        v->items[v->len++] = item;
        skip_ws(p);
        if (peek(p) == ',') {
            rd_u8(&p->r);
            continue;
        }
        if (peek(p) == ']') {
            rd_u8(&p->r);
            return 0;
        }
        return fail(p, "expected , or ]");
    }
}

static int parse_object(jp *p, json *v, int depth)
{
    v->type = JSON_OBJ;
    rd_u8(&p->r);                       /* { */
    skip_ws(p);
    if (peek(p) == '}') {
        rd_u8(&p->r);
        return 0;
    }
    for (;;) {
        json item;
        char *key = NULL;
        size_t klen, i;
        memset(&item, 0, sizeof item);
        skip_ws(p);
        if (peek(p) != '"')
            return fail(p, "expected a key");
        if (parse_string(p, &key, &klen) < 0)
            return -1;
        skip_ws(p);
        if (peek(p) != ':') {
            free(key);
            return fail(p, "expected :");
        }
        rd_u8(&p->r);
        skip_ws(p);
        if (parse_value(p, &item, depth + 1) < 0) {
            free(key);
            clear(&item);
            return -1;
        }
        for (i = 0; i < v->len; i++)
            if (strcmp(v->keys[i], key) == 0)
                break;
        if (i < v->len) {               /* repeated key: the last one wins */
            clear(&v->items[i]);
            v->items[i] = item;
            free(key);
        } else {
            if (grow(v) < 0) {
                free(key);
                clear(&item);
                return fail(p, "too many items");
            }
            v->keys[v->len] = key;
            v->items[v->len++] = item;
        }
        skip_ws(p);
        if (peek(p) == ',') {
            rd_u8(&p->r);
            continue;
        }
        if (peek(p) == '}') {
            rd_u8(&p->r);
            return 0;
        }
        return fail(p, "expected , or }");
    }
}

static int parse_value(jp *p, json *v, int depth)
{
    int c = peek(p);
    if (depth > JSON_MAX_DEPTH)
        return fail(p, "nested too deep");
    switch (c) {
    case '{': return parse_object(p, v, depth);
    case '[': return parse_array(p, v, depth);
    case '"':
        v->type = JSON_STR;
        return parse_string(p, &v->str, &v->len);
    case 't': v->type = JSON_BOOL; v->b = 1; return lit(p, "true");
    case 'f': v->type = JSON_BOOL; v->b = 0; return lit(p, "false");
    case 'n': v->type = JSON_NULL; return lit(p, "null");
    default:
        if (c == '-' || is_digit(c))
            return parse_number(p, v);
        return fail(p, c < 0 ? "unexpected end" : "unexpected character");
    }
}

json *json_parse(const char *text, size_t n, char *err, size_t errlen)
{
    jp p;
    json *v = calloc(1, sizeof *v);
    if (err && errlen)
        err[0] = 0;
    if (!v) {
        if (err && errlen)
            snprintf(err, errlen, "out of memory");
        return NULL;
    }
    p.r = rd_init((const uint8_t *)text, n);
    p.why = NULL;
    skip_ws(&p);
    if (parse_value(&p, v, 0) == 0) {
        skip_ws(&p);
        if (!p.r.err && rd_left(&p.r) == 0)
            return v;
        fail(&p, "extra text after the value");
    }
    if (err && errlen)
        snprintf(err, errlen, "%s at byte %lu", p.why ? p.why : "syntax error", (unsigned long)p.r.pos);
    json_free(v);
    return NULL;
}

static void clear(json *v)
{
    size_t i;
    if (!v)
        return;
    if (v->type == JSON_ARR || v->type == JSON_OBJ) {
        for (i = 0; i < v->len; i++) {
            clear(&v->items[i]);
            if (v->type == JSON_OBJ)
                free(v->keys[i]);
        }
        free(v->items);
        free(v->keys);
    }
    free(v->str);
    memset(v, 0, sizeof *v);
}

void json_free(json *v)
{
    if (!v)
        return;
    clear(v);
    free(v);
}

/* ------------------------------------------------------------------ */
/* getters and building                                                */
/* ------------------------------------------------------------------ */

json *json_get(const json *obj, const char *key)
{
    size_t i;
    if (!obj || obj->type != JSON_OBJ)
        return NULL;
    for (i = 0; i < obj->len; i++)
        if (strcmp(obj->keys[i], key) == 0)
            return &obj->items[i];
    return NULL;
}

const char *json_get_str(const json *obj, const char *key, const char *fallback)
{
    json *v = json_get(obj, key);
    return v && v->type == JSON_STR ? v->str : fallback;
}

int json_get_bool(const json *obj, const char *key, int fallback)
{
    json *v = json_get(obj, key);
    return v && v->type == JSON_BOOL ? v->b : fallback;
}

int64_t json_get_int(const json *obj, const char *key, int64_t fallback)
{
    json *v = json_get(obj, key);
    return v && v->type == JSON_NUM && v->is_int ? v->i : fallback;
}

json *json_new(json_type t)
{
    json *v = calloc(1, sizeof *v);
    if (v)
        v->type = t;
    return v;
}

json *json_new_strn(const char *s, size_t n)
{
    json *v = json_new(JSON_STR);
    if (!v)
        return NULL;
    v->str = malloc(n + 1);
    if (!v->str) {
        free(v);
        return NULL;
    }
    memcpy(v->str, s, n);
    v->str[n] = 0;
    v->len = n;
    return v;
}

json *json_new_str(const char *s)
{
    return json_new_strn(s ? s : "", s ? strlen(s) : 0);
}

json *json_new_int(int64_t i)
{
    json *v = json_new(JSON_NUM);
    if (v) {
        v->is_int = 1;
        v->i = i;
        v->num = (double)i;
    }
    return v;
}

json *json_new_bool(int b)
{
    json *v = json_new(JSON_BOOL);
    if (v)
        v->b = !!b;
    return v;
}

static int copy_into(json *dst, const json *src)
{
    size_t i;
    *dst = *src;
    dst->str = NULL;
    dst->items = NULL;
    dst->keys = NULL;
    dst->cap = 0;
    dst->len = 0;
    if (src->type == JSON_STR) {
        dst->str = malloc(src->len + 1);
        if (!dst->str)
            return -1;
        memcpy(dst->str, src->str, src->len + 1);
        dst->len = src->len;
        return 0;
    }
    if (src->type != JSON_ARR && src->type != JSON_OBJ)
        return 0;
    for (i = 0; i < src->len; i++) {
        if (grow(dst) < 0)
            return -1;
        memset(&dst->items[i], 0, sizeof dst->items[i]);
        if (src->type == JSON_OBJ) {
            dst->keys[i] = malloc(strlen(src->keys[i]) + 1);
            if (!dst->keys[i])
                return -1;
            strcpy(dst->keys[i], src->keys[i]);
        }
        dst->len = i + 1;
        if (copy_into(&dst->items[i], &src->items[i]) < 0)
            return -1;
    }
    return 0;
}

json *json_copy(const json *v)
{
    json *c;
    if (!v)
        return NULL;
    c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    if (copy_into(c, v) < 0) {
        json_free(c);
        return NULL;
    }
    return c;
}

int json_set(json *obj, const char *key, json *v)
{
    size_t i;
    char *k;
    if (!v)
        return -1;
    if (!obj || obj->type != JSON_OBJ) {
        json_free(v);
        return -1;
    }
    for (i = 0; i < obj->len; i++) {
        if (strcmp(obj->keys[i], key) == 0) {
            clear(&obj->items[i]);
            obj->items[i] = *v;
            free(v);
            return 0;
        }
    }
    k = malloc(strlen(key) + 1);
    if (!k || grow(obj) < 0) {
        free(k);
        json_free(v);
        return -1;
    }
    strcpy(k, key);
    obj->keys[obj->len] = k;
    obj->items[obj->len++] = *v;
    free(v);
    return 0;
}

int json_set_str(json *obj, const char *key, const char *s) { return json_set(obj, key, json_new_str(s)); }
int json_set_int(json *obj, const char *key, int64_t i) { return json_set(obj, key, json_new_int(i)); }
int json_set_bool(json *obj, const char *key, int b) { return json_set(obj, key, json_new_bool(b)); }
int json_set_null(json *obj, const char *key) { return json_set(obj, key, json_new(JSON_NULL)); }

int json_push(json *arr, json *v)
{
    if (!v)
        return -1;
    if (!arr || arr->type != JSON_ARR || grow(arr) < 0) {
        json_free(v);
        return -1;
    }
    arr->items[arr->len++] = *v;
    free(v);
    return 0;
}

int json_remove(json *obj, const char *key)
{
    size_t i;
    if (!obj || obj->type != JSON_OBJ)
        return 0;
    for (i = 0; i < obj->len; i++) {
        if (strcmp(obj->keys[i], key) == 0) {
            clear(&obj->items[i]);
            free(obj->keys[i]);
            memmove(&obj->items[i], &obj->items[i + 1], (obj->len - i - 1) * sizeof *obj->items);
            memmove(&obj->keys[i], &obj->keys[i + 1], (obj->len - i - 1) * sizeof *obj->keys);
            obj->len--;
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* writer                                                              */
/* ------------------------------------------------------------------ */

void jb_init(jbuf *b)
{
    memset(b, 0, sizeof *b);
}

void jb_free(jbuf *b)
{
    free(b->p);
    memset(b, 0, sizeof *b);
}

void jb_add(jbuf *b, const char *s, size_t n)
{
    if (b->err || !n)
        return;
    if (n > ((size_t)-1) / 2 - b->len) {
        b->err = 1;
        return;
    }
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap : 256;
        char *np;
        while (ncap < b->len + n + 1)
            ncap *= 2;
        np = realloc(b->p, ncap);
        if (!np) {
            b->err = 1;
            return;
        }
        b->p = np;
        b->cap = ncap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

void jb_puts(jbuf *b, const char *s)
{
    jb_add(b, s, strlen(s));
}

void jb_printf(jbuf *b, const char *fmt, ...)
{
    char small[256];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(small, sizeof small, fmt, ap);
    va_end(ap);
    if (n < 0) {
        b->err = 1;
        return;
    }
    if ((size_t)n < sizeof small) {
        jb_add(b, small, (size_t)n);
        return;
    }
    {
        char *big = malloc((size_t)n + 1);
        if (!big) {
            b->err = 1;
            return;
        }
        va_start(ap, fmt);
        vsnprintf(big, (size_t)n + 1, fmt, ap);
        va_end(ap);
        jb_add(b, big, (size_t)n);
        free(big);
    }
}

void jb_str(jbuf *b, const char *s, size_t n)
{
    const uint8_t *u = (const uint8_t *)s;
    size_t i = 0, run = 0;
    jb_add(b, "\"", 1);
    while (i < n) {
        uint8_t c = u[i];
        const char *esc = NULL;
        char tmp[8];
        size_t l;
        switch (c) {
        case '"': esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\n': esc = "\\n"; break;
        case '\r': esc = "\\r"; break;
        case '\t': esc = "\\t"; break;
        case '<': esc = "\\u003c"; break;
        case '>': esc = "\\u003e"; break;
        case '&': esc = "\\u0026"; break;
        default:
            if (c < 0x20 || c == 0x7F) {
                snprintf(tmp, sizeof tmp, "\\u%04x", c);
                esc = tmp;
            }
        }
        if (esc) {
            jb_add(b, s + run, i - run);
            jb_puts(b, esc);
            run = ++i;
            continue;
        }
        l = utf8_len(u + i, n - i);
        if (!l) {
            jb_add(b, s + run, i - run);
            jb_puts(b, "\xEF\xBF\xBD");     /* U+FFFD */
            run = ++i;
            continue;
        }
        i += l;
    }
    jb_add(b, s + run, i - run);
    jb_add(b, "\"", 1);
}

static void newline(jbuf *b, int indent, int level)
{
    int i;
    if (indent <= 0)
        return;
    jb_add(b, "\n", 1);
    for (i = 0; i < indent * level; i++)
        jb_add(b, " ", 1);
}

static void write_value(jbuf *b, const json *v, int indent, int level)
{
    size_t i;
    switch (v->type) {
    case JSON_NULL: jb_puts(b, "null"); break;
    case JSON_BOOL: jb_puts(b, v->b ? "true" : "false"); break;
    case JSON_NUM:
        if (v->is_int)
            jb_printf(b, "%lld", (long long)v->i);
        else if (v->num == 0)
            jb_puts(b, "0");            /* not "-0": that reads back as the integer 0 */
        else if (isfinite(v->num))
            jb_printf(b, "%.17g", v->num);
        else
            jb_puts(b, "null");
        break;
    case JSON_STR: jb_str(b, v->str, v->len); break;
    case JSON_ARR:
    case JSON_OBJ:
        jb_add(b, v->type == JSON_ARR ? "[" : "{", 1);
        for (i = 0; i < v->len; i++) {
            if (i)
                jb_add(b, ",", 1);
            newline(b, indent, level + 1);
            if (v->type == JSON_OBJ) {
                jb_str(b, v->keys[i], strlen(v->keys[i]));
                jb_puts(b, indent > 0 ? ": " : ":");
            }
            write_value(b, &v->items[i], indent, level + 1);
        }
        if (v->len)
            newline(b, indent, level);
        jb_add(b, v->type == JSON_ARR ? "]" : "}", 1);
        break;
    }
}

void json_write(jbuf *b, const json *v, int indent)
{
    if (!v) {
        jb_puts(b, "null");
        return;
    }
    write_value(b, v, indent, 0);
}

char *json_dump(const json *v, int indent)
{
    jbuf b;
    jb_init(&b);
    json_write(&b, v, indent);
    if (b.err) {
        jb_free(&b);
        return NULL;
    }
    return b.p;
}
