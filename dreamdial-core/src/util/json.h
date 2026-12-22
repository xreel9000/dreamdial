/* SPDX-License-Identifier: MPL-2.0 */
/* json.h - a small JSON reader and writer for the GUI backend (settings file,
 * the page's request bodies, the web feeds).
 *
 * The reader builds a tree. Input is untrusted: nesting depth, string length
 * and total size are capped, every read goes through rd_t (buf.h), numbers
 * must be plain RFC 8259 numbers, strings must be valid UTF-8 (\u escapes
 * included, surrogate pairs joined; a lone surrogate becomes U+FFFD).
 *
 * Objects keep their keys in order; a repeated key keeps the last value (as
 * Python's json does). */
#ifndef DPC_JSON_H
#define DPC_JSON_H

#include <stddef.h>
#include <stdint.h>

typedef enum { JSON_NULL, JSON_BOOL, JSON_NUM, JSON_STR, JSON_ARR, JSON_OBJ } json_type;

typedef struct json json;
struct json {
    json_type type;
    int b;              /* JSON_BOOL */
    double num;         /* JSON_NUM */
    int is_int;         /* JSON_NUM written without fraction/exponent and fits int64 */
    int64_t i;          /* JSON_NUM when is_int */
    char *str;          /* JSON_STR (NUL-terminated; may hold \u0000 as a NUL: see len) */
    size_t len;         /* JSON_STR byte length; JSON_ARR / JSON_OBJ item count */
    json *items;        /* JSON_ARR / JSON_OBJ values */
    char **keys;        /* JSON_OBJ keys (same count) */
    size_t cap;
};

#define JSON_MAX_DEPTH 64

/* Parse n bytes. NULL on a syntax error or out of memory (err gets a reason,
 * may be NULL). Whitespace around the value is fine, anything else isn't. */
json *json_parse(const char *text, size_t n, char *err, size_t errlen);
void json_free(json *v);

/* Getters: NULL / the fallback when missing or of another type. */
json *json_get(const json *obj, const char *key);
const char *json_get_str(const json *obj, const char *key, const char *fallback);
int json_get_bool(const json *obj, const char *key, int fallback);
int64_t json_get_int(const json *obj, const char *key, int64_t fallback);

/* Building (out of memory -> NULL / -1). */
json *json_new(json_type t);
json *json_new_str(const char *s);
json *json_new_strn(const char *s, size_t n);
json *json_new_int(int64_t i);
json *json_new_bool(int b);
json *json_copy(const json *v);
/* Puts v into obj under key, replacing an old value; takes ownership of v
 * (freed on failure). */
int json_set(json *obj, const char *key, json *v);
int json_set_str(json *obj, const char *key, const char *s);
int json_set_int(json *obj, const char *key, int64_t i);
int json_set_bool(json *obj, const char *key, int b);
int json_set_null(json *obj, const char *key);
int json_push(json *arr, json *v);     /* takes ownership */
int json_remove(json *obj, const char *key);   /* 1 = was there */

/* A growable text buffer for writing. */
typedef struct {
    char *p;
    size_t len, cap;
    int err;            /* out of memory: further appends are dropped */
} jbuf;
void jb_init(jbuf *b);
void jb_free(jbuf *b);
void jb_add(jbuf *b, const char *s, size_t n);
void jb_puts(jbuf *b, const char *s);
void jb_printf(jbuf *b, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
/* s as a JSON string with quotes; non-ASCII passes through as UTF-8. Invalid
 * UTF-8 bytes become U+FFFD. Also escapes '<', '>' and '&' (safe inside HTML). */
void jb_str(jbuf *b, const char *s, size_t n);

/* Write v compactly (indent 0) or pretty (indent > 0 spaces). */
void json_write(jbuf *b, const json *v, int indent);
/* Write v to a NUL-terminated string (malloc'd), NULL on out of memory. */
char *json_dump(const json *v, int indent);

#endif
