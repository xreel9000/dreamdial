/* SPDX-License-Identifier: MPL-2.0 */
/* feeds_util.h - helpers shared by the feeds_*.c files (not for the rest of
 * the app: feeds.h is the feeds' interface). */
#ifndef DPC_FEEDS_UTIL_H
#define DPC_FEEDS_UTIL_H

#include <stddef.h>
#include <stdint.h>

#include "../util/json.h"

/* Dreamcast Now */
#define FEEDS_COVER_URL "https://dreamcast.online/static/img/games/covers/US/%s.jpg"   /* the game id */
#define FEEDS_DCL_UPLOADS "https://dreamcastlive.net/wp-content/uploads/"     /* + "YYYY/MM/name.jpg" */
#define FEEDS_DCNOW_LIST "https://dreamcast.online/now/"

/* a jbuf's text, or NULL (and freed) if it ran out of memory; "" when empty */
char *feeds_take(jbuf *b);
/* malloc'd copy of n bytes, NUL-terminated */
char *feeds_dupn(const char *s, size_t n);
/* append code point c as UTF-8 */
void feeds_put_cp(jbuf *b, unsigned c);
/* the code point at s[i] (valid UTF-8 from feeds_utf8); *len = its bytes */
unsigned feeds_cp_at(const char *s, size_t i, size_t *len);
/* the whitespace character at s[i]: its length, 0 if it isn't one */
size_t feeds_space_at(const char *s, size_t i);
/* str.strip() (in place) */
char *feeds_py_strip(char *s);
/* re.sub(r"\s+", " ", s) */
char *feeds_collapse_space(const char *s);
/* re.sub(r"<[^>]+>", repl, s) */
char *feeds_strip_tags(const char *s, const char *repl);
/* _clean: html.unescape(re.sub(r"\s+", " ", re.sub(r"<[^>]+>", "", s))).strip() */
char *feeds_clean_fragment(const char *s, size_t n);
/* a / b rounded down (Python's //) */
int64_t feeds_floor_div(int64_t a, int64_t b);
/* day number -> "YYYY-MM-DD" */
void feeds_iso_day(int64_t day, char out[16]);
/* arr has a string val (key: in the objects' key; NULL: the items themselves) */
int feeds_has_str(const json *arr, const char *key, const char *val);
/* o[key] = s ("" if NULL), then frees s */
void feeds_set_owned_str(json *o, const char *key, char *s);
/* json value as a string when it's a non-empty string (Python's "x or ...") */
const char *feeds_truthy_str(const json *o, const char *key);
/* malloc'd copy with A-Z lowered (UTF-8 left alone) */
char *feeds_ascii_lower(const char *s);
/* o[key] as a number (bools count); missing = fallback, anything else: *ok = 0 */
double feeds_pt_num_of(const json *o, const char *key, double fallback, int *ok);

#endif
