/* SPDX-License-Identifier: MPL-2.0 */
/* vmu_internal.h - what the vmu*.c files share (vmu.h is the interface for
 * the rest of the app). */
#ifndef DPC_VMU_INTERNAL_H
#define DPC_VMU_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "vmu.h"

#define VMS_MIME "application/x-dreamcast-vms"
#define VMI_MIME "application/x-dreamcast-vms-info"
extern const char *const VMU_WEEKDAYS[7];
#define PATH_CAP 640
extern const char *const VMU_META_COLOURS[];

typedef struct {
    uint8_t *p;
    size_t len, cap;
    int err;
} sb_t;

typedef struct {
    char shortd[40], longd[72], app[40];
    int nframes, speed;
    uint8_t pal[16][4];            /* r, g, b, transparent */
    int npal;
    const uint8_t *frame[16];      /* packed nibbles (512 bytes) */
    const uint8_t *mono;           /* 128-byte bitmap (ICONDATA_VMS) */
} vms_info_t;

typedef struct {
    char vmu_name[13];
    vmu_time when;         /* year 0 = invalid */
    int game, protect;
    int no_vmi;            /* our NO_VMI_MARK in the copyright field */
} vmi_t;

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

typedef struct {
    char id[VMU_MAX_STEM + 1];
    char name[VMU_MAX_STEM + 1];          /* the id when vmu.json has no name */
    char key[VMU_MAX_STEM + 1];           /* name in lower case, for sorting */
    char colour[16];
    unsigned size;                        /* 200, 241 or 0 = no limit */
} vmu_folder;

typedef struct {
    loaded_t s;
    vms_info_t in;
    uint64_t key;
} entry_t;

/* What went wrong reading a folder's saves. An incomplete list must never pass
 * for a complete one: exporting or removing a VMU would lose what's missing. */
typedef struct {
    int n;                 /* saves that couldn't be read; -1 = the folder itself */
    char name[64];         /* the first one's file */
} vmu_problem;

/* ---- vmu_util.c ---- */
void vmu_sb_put(sb_t *b, const void *d, size_t n);
void vmu_sb_puts(sb_t *b, const char *s);
void vmu_sb_printf(sb_t *b, const char *fmt, ...);
void vmu_sb_u8(sb_t *b, unsigned v);
void vmu_sb_le16(sb_t *b, unsigned v);
/* HTML-escape (& < > " '). Safe byte by byte on Shift-JIS: trail bytes are >= 0x40. */
void vmu_sb_esc(sb_t *b, const char *s);
uint16_t vmu_le16(const uint8_t *p);
uint32_t vmu_le32(const uint8_t *p);
void vmu_put16le(uint8_t *p, unsigned v);
void vmu_put32le(uint8_t *p, uint32_t v);
/* 0 = Sunday */
int vmu_weekday(int y, int m, int d);
int vmu_valid_time(const vmu_time *t);
void vmu_time_from(vmu_time *out, time_t t);
uint64_t vmu_time_key(const vmu_time *t);
/* str.strip()'s whitespace, as far as Shift-JIS text can hold it */
int vmu_py_space(uint8_t c);
/* the Unicode character of a Shift-JIS pair (Python's shift_jis codec), 0 = none */
unsigned vmu_sjis_pair(const uint8_t *p, size_t left);
/* Text field of a save, as dreamdial_vmu.py's sjis() then .encode("shift_jis",
 * "replace"): cut at NUL, what Python can't decode -> '?', the ideographic
 * space -> space, stripped. Stays Shift-JIS (the Dreamcast's page is). */
void vmu_sjis_text(const uint8_t *p, size_t n, char *out, size_t cap);

/* ---- vmu_format.c ---- */
int vmu_is_icondata(const char *vmu_name);
void vmu_vms_info(const uint8_t *vms, size_t len, int game, const char *vmu_name, vms_info_t *in);
void vmu_fixed(uint8_t *dst, const void *src, size_t srclen, size_t n);
int vmu_parse_vmi(const uint8_t *d, size_t n, vmi_t *v);

/* ---- vmu.c ---- */
int vmu_valid_stem(const char *s);
int vmu_ieq(const char *a, const char *b);
int vmu_iends(const char *s, const char *ext);
int vmu_join(char *out, size_t cap, const char *dir, const char *name);
/* The folder of a VMU id ("" = the store's own folder); -1 if there's no such VMU. */
int vmu_dir(const vmu_store *st, const char *vmu, char *out, size_t cap);
/* "STEM" or "VMUID/STEM" -> vmu ("" for Unsorted) + stem. 0 ok. */
int vmu_split_id(const char *id, char *vmu, char *stem);
void vmu_unload(loaded_t *s);
/* load a save by id ("STEM" or "VMUID/STEM") */
int vmu_load_id(const vmu_store *st, const char *id, loaded_t *out);
/* the same as dreamdial_vmu.py's clean_vmu_name: printable ASCII, one space between words, 24 chars */
void vmu_clean_name(const char *in, char *out);
int vmu_strcasecmp_ascii(const char *a, const char *b);
/* one VMU's vmu.json (dreamdial_vmu.py's vmu_meta); -1 if there's no such VMU */
int vmu_read_folder(const vmu_store *st, const char *id, vmu_folder *v);
/* all VMUs, by name then id (malloc'd) */
vmu_folder *vmu_list_vmus(const vmu_store *st, size_t *count);
/* A VMU picked on a Dreamcast page: the form sends its id, but some browsers
 * send an option's text instead, so a VMU's name works too. Not found = "". */
void vmu_by_id_or_name(const vmu_store *st, char *v, size_t cap);
/* store a save in VMU vmu ("" = Unsorted) */
int vmu_add_to(vmu_store *st, const char *vmu, const vmu_save *s, char *stem, size_t stemcap);
/* vmu.json as dreamdial_vmu.py's _write_meta writes it (json.dump: ", " and ": ") */
int vmu_write_meta(const char *dir, const char *name, const char *colour, unsigned size);
/* A new empty VMU: the id (folder) is made from the name; a name in use gets a number. 0 ok. */
int vmu_create_vmu(vmu_store *st, const char *name_in, const char *colour_in, char *id, size_t cap);
/* rename VMU id and its folder; name (VMU_MAX_STEM + 1) gets a number if it's in use. -1 = nothing changed */
int vmu_rename_vmu(vmu_store *st, char *id, size_t cap, char *name);
/* One field of a query string / urlencoded body ("+" = space, %XX).
 * Returns the decoded length, or -1 if the key isn't there. Last one wins. */
long vmu_form_get(const uint8_t *s, size_t n, const char *key, uint8_t *out, size_t cap);
long vmu_form_str(const uint8_t *s, size_t n, const char *key, char *out, size_t cap);
/* multipart/form-data field (Dream Passport writes boundary lines without
 * the leading "--"). Points into body; -1 if not found. */
long vmu_multipart_get(const char *ctype, const uint8_t *body, size_t n, const char *field,
                          const uint8_t **val);
/* a folder's saves, newest first (malloc'd; free with vmu_free_entries) */
entry_t *vmu_load_entries(const char *dir, const char *vmu, size_t *count, vmu_problem *pr);   /* pr NULL = not wanted */
void vmu_free_entries(entry_t *e, size_t n);
unsigned vmu_blocks_of(size_t len);
unsigned vmu_blocks_used(const entry_t *e, size_t n);
entry_t *vmu_folder_entries(const vmu_store *st, const char *vmu, size_t *n, vmu_problem *pr);

#endif
