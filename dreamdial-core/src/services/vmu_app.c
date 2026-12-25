/* SPDX-License-Identifier: MPL-2.0 */
/* vmu_app.c - the app's VMU tab (dreamdial-gui): dreamdial_vmu.py's VmuStore -
 * overview, VMUs, moving/copying saves, files to and from the PC. See vmu.h. */
#define _POSIX_C_SOURCE 200809L

#include "vmu.h"
#include "vmu_internal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../util/json.h"
#include "../app/log.h"
#include "../platform/plat.h"

/* ===================================================================== */
/* The app's VMU tab (dreamdial-gui): dreamdial_vmu.py's VmuStore -       */
/* overview, VMUs, moving/copying saves, files to and from the PC.        */
/* Error texts are Python's, word for word (the page shows them).         */
/* ===================================================================== */

static void now_time(vmu_time *w)
{
    vmu_time_from(w, time(NULL));
}

/* datetime() accepts it (VMI / BCD dates from files) */
static int ok_date(const vmu_time *t)
{
    return t->year <= 9999 && vmu_valid_time(t);
}

static int monday_weekday(const vmu_time *t)   /* datetime.weekday(): 0 = Monday */
{
    return (vmu_weekday(t->year, t->month, t->day) + 6) % 7;
}

/* ---- text ---- */

static void put_utf8(sb_t *b, unsigned u)
{
    if (u < 0x80) {
        vmu_sb_u8(b, u);
    } else if (u < 0x800) {
        vmu_sb_u8(b, 0xC0 | (u >> 6));
        vmu_sb_u8(b, 0x80 | (u & 63));
    } else {
        vmu_sb_u8(b, 0xE0 | (u >> 12));
        vmu_sb_u8(b, 0x80 | ((u >> 6) & 63));
        vmu_sb_u8(b, 0x80 | (u & 63));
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
            vmu_sb_u8(&b, c);
        } else if (c >= 0xA1 && c <= 0xDF) {
            put_utf8(&b, 0xFF61 + (unsigned)(c - 0xA1));
        } else if ((u = vmu_sjis_pair(p + i, n - i)) != 0) {
            put_utf8(&b, u == 0x3000 ? ' ' : u);
            i++;
        } else {
            put_utf8(&b, 0xFFFD);       /* one byte, then on with the next (Python's decoder) */
        }
    }
    vmu_sb_u8(&b, 0);
    if (b.err) {
        free(b.p);
        return NULL;
    }
    end = b.len - 1;
    while (end && vmu_py_space(b.p[end - 1]))
        end--;
    while (start < end && vmu_py_space(b.p[start]))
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
    if (vmu_is_icondata(s->vmi.vmu_name)) {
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
    return vmu_is_icondata(s->vmi.vmu_name) ? "icon" : s->vmi.game ? "game" : "data";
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
    json_set_bool(o, "no_vmi", s->vmi.no_vmi);
    json_set_str(o, "short", shortd ? shortd : "");
    json_set_str(o, "long", longd ? longd : "");
    json_set_int(o, "blocks", vmu_blocks_of(s->len));
    json_set_int(o, "size", (int64_t)s->len);
    json_set_int(o, "frames", e->in.nframes);
    json_set_str(o, "date", date);
    json_set_str(o, "weekday", VMU_WEEKDAYS[vmu_weekday(w->year, w->month, w->day)]);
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
        *blocks += vmu_blocks_of(e[i].s.len);
    }
    return a;
}

/* What an incomplete list means for the user: "can't read SONIC.VMI and 2 more" */
static void problem_text(const vmu_problem *pr, char *out, size_t cap)
{
    if (pr->n < 0)
        snprintf(out, cap, "can't read its folder");
    else if (pr->n == 1)
        snprintf(out, cap, "can't read %s", pr->name);
    else
        snprintf(out, cap, "can't read %s and %d more", pr->name, pr->n - 1);
}

static void push_problem(json *list, const char *where, const vmu_problem *pr)
{
    char why[100], line[180];
    if (!pr->n)
        return;
    problem_text(pr, why, sizeof why);
    snprintf(line, sizeof line, "%s: %s", where, why);
    json_push(list, json_new_str(line));
}

json *vmu_overview(const vmu_store *st)
{
    json *o = json_new(JSON_OBJ), *vmus = json_new(JSON_ARR), *every = json_new(JSON_ARR), *uns;
    json *bad = json_new(JSON_ARR);
    vmu_problem pr;
    vmu_folder *f;
    entry_t *e;
    size_t nf = 0, n = 0, i, k;
    unsigned blocks, total = 0;
    if (!o || !vmus || !every || !bad) {
        json_free(bad);
        json_free(o);
        json_free(vmus);
        json_free(every);
        return NULL;
    }
    f = vmu_list_vmus(st, &nf);
    for (i = 0; f && i < nf; i++) {
        json *v = json_new(JSON_OBJ), *saves;
        e = vmu_folder_entries(st, f[i].id, &n, &pr);
        push_problem(bad, f[i].name, &pr);
        saves = entries_json(e, n, f[i].id, &blocks);
        vmu_free_entries(e, n);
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
    e = vmu_folder_entries(st, "", &n, &pr);
    push_problem(bad, "Unsorted", &pr);
    uns = entries_json(e, n, "", &blocks);
    vmu_free_entries(e, n);
    for (k = 0; uns && k < uns->len; k++)
        json_push(every, json_copy(&uns->items[k]));
    total += blocks;
    json_set_str(o, "dir", st->dir);
    json_set(o, "vmus", vmus);
    json_set(o, "unsorted", uns);
    json_set(o, "saves", every);
    json_set_int(o, "blocks", total);
    if (bad->len)
        json_set(o, "unreadable", bad);
    else
        json_free(bad);
    return o;
}

int vmu_exists(const vmu_store *st, const char *vmu)
{
    vmu_folder f;
    return vmu[0] && vmu_read_folder(st, vmu, &f) == 0;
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
    unsigned need = vmu_blocks_of(s->len);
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
        vmu_problem pr;
        if (vmu_read_folder(st, vmu, &meta) < 0) {
            snprintf(err, errcap, "that VMU is gone");
            return -1;
        }
        e = vmu_folder_entries(st, vmu, &n, &pr);
        if (pr.n < 0) {
            snprintf(err, errcap, "couldn't read the saves on %s", meta.name);
            return -1;
        }
        for (k = 0; k < n; k++) {
            if (replacing && !strcmp(e[k].s.stem, replacing))
                continue;
            clash |= !strcmp(e[k].s.vmi.vmu_name, name);
            game |= !strcmp(save_type(&e[k].s), "game");
            used += vmu_blocks_of(e[k].s.len);
        }
        vmu_free_entries(e, n);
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
    if (vmu_add_to(st, vmu, &copy, stem, sizeof stem) < 0) {
        snprintf(err, errcap, "couldn't write the save");
        return -1;
    }
    if (replacing) {
        char old[2 * VMU_MAX_STEM + 2];
        snprintf(old, sizeof old, "%s%s%s", vmu, vmu[0] ? "/" : "", replacing);
        if (!vmu_delete(st, old)) {
            snprintf(old, sizeof old, "%s%s%s", vmu, vmu[0] ? "/" : "", stem);
            vmu_delete(st, old);
            snprintf(err, errcap, "couldn't replace the save that's there");
            return -1;
        }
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
    out->no_vmi = s->vmi.no_vmi;
}

/* ---- VMUs ---- */

int vmu_create(vmu_store *st, const char *name, const char *colour, char *id, size_t cap)
{
    return vmu_create_vmu(st, name ? name : "", colour ? colour : "", id, cap);
}

/* VmuStore.edit_vmu. name/colour NULL = leave; size VMU_SIZE_KEEP = leave,
 * VMU_SIZE_BAD = not a size. 0 ok, -1 with err (a sentence). */
int vmu_edit(vmu_store *st, const char *vmu, const char *name, const char *colour, long size,
             char *id, size_t idcap, char *err, size_t errcap)
{
    vmu_folder meta;
    char dir[PATH_CAP], clean[VMU_MAX_STEM + 1], now[VMU_MAX_STEM + 1], old_name[VMU_MAX_STEM + 1];
    size_t k;
    if (vmu_read_folder(st, vmu, &meta) < 0) {
        snprintf(err, errcap, "That VMU is gone.");
        return -1;
    }
    snprintf(now, sizeof now, "%s", meta.id);
    snprintf(old_name, sizeof old_name, "%s", meta.name);
    if (name) {
        vmu_clean_name(name, clean);
        if (clean[0])
            snprintf(meta.name, sizeof meta.name, "%s", clean);
    }
    if (colour) {
        for (k = 0; k < 10 && strcmp(colour, VMU_META_COLOURS[k]); k++)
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
            vmu_problem pr;
            entry_t *e = vmu_folder_entries(st, vmu, &n, &pr);
            unsigned used = vmu_blocks_used(e, n);
            vmu_free_entries(e, n);
            if (pr.n && (unsigned)size < meta.size) {
                problem_text(&pr, clean, sizeof clean);
                snprintf(err, errcap, "Couldn't check that its saves fit: %s.", clean);
                return -1;
            }
            if (used > (unsigned)size) {
                snprintf(err, errcap, "Move %u blocks of saves out first: this one has %u.", used - (unsigned)size, used);
                return -1;
            }
        }
        meta.size = (unsigned)size;
    }
    if (strcmp(meta.name, old_name) && vmu_rename_vmu(st, now, sizeof now, meta.name) < 0) {
        snprintf(err, errcap, "Couldn't rename the VMU's folder. Close any program that has it open, then try again.");
        return -1;
    }
    if (id)
        snprintf(id, idcap, "%s", now);
    if (vmu_dir(st, now, dir, sizeof dir) < 0 || vmu_write_meta(dir, meta.name, meta.colour, meta.size) < 0) {
        snprintf(err, errcap, "Couldn't save the VMU's settings.");
        return -1;
    }
    return 0;
}

/* VmuStore.remove_vmu: its saves go to Unsorted. Every save is read first, and one is only
 * deleted here once it's there: when something fails, the VMU stays with what's left in it. */
int vmu_remove(vmu_store *st, const char *vmu, char *err, size_t errcap)
{
    char dir[PATH_CAP], meta[PATH_CAP], stem[VMU_MAX_STEM + 1], id[2 * VMU_MAX_STEM + 2];
    entry_t *e;
    size_t n = 0, k;
    vmu_folder f;
    vmu_problem pr;
    if (vmu_read_folder(st, vmu, &f) < 0 || vmu_dir(st, vmu, dir, sizeof dir) < 0) {
        snprintf(err, errcap, "That VMU is gone.");
        return -1;
    }
    e = vmu_folder_entries(st, vmu, &n, &pr);
    if (pr.n) {
        char why[100];
        problem_text(&pr, why, sizeof why);
        snprintf(err, errcap, "The VMU wasn't deleted: %s.", why);
        vmu_free_entries(e, n);
        return -1;
    }
    for (k = 0; k < n; k++) {
        vmu_save s;
        save_from(&s, &e[k].s);
        stem[0] = 0;
        snprintf(id, sizeof id, "%s/%s", vmu, e[k].s.stem);
        if (vmu_add_to(st, "", &s, stem, sizeof stem) < 0 || !vmu_delete(st, id)) {
            snprintf(err, errcap, "The VMU wasn't deleted: couldn't move %s to Unsorted.", e[k].s.vmi.vmu_name);
            if (vmu_load_id(st, id, &e[k].s) == 0 && stem[0] && vmu_exists(st, vmu))
                vmu_delete(st, stem);       /* the original is still there: no second copy */
            vmu_free_entries(e, n);
            return -1;
        }
    }
    vmu_free_entries(e, n);
    if (vmu_join(meta, sizeof meta, dir, "vmu.json") < 0 || remove(meta) != 0) {
        snprintf(err, errcap, "Its saves are in Unsorted, but the empty VMU couldn't be deleted.");
        return -1;
    }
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
    if (!id || vmu_split_id(id, vmu, stem) < 0 || !mode || (!move && strcmp(mode, "copy"))) {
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
    if (vmu_load_id(st, id, &s) < 0) {
        json_set_str(r, "error", "That save is gone.");
        return r;
    }
    if (to[0]) {
        size_t n = 0, k;
        entry_t *e = vmu_folder_entries(st, to, &n, NULL);     /* store_add checks it was read */
        for (k = 0; k < n; k++)
            if (!strcmp(e[k].s.vmi.vmu_name, s.vmi.vmu_name)) {
                if (!replace) {
                    json_set(r, "clash", entry_json(&e[k], to));
                    vmu_free_entries(e, n);
                    vmu_unload(&s);
                    return r;
                }
                snprintf(clash_stem, sizeof clash_stem, "%s", e[k].s.stem);
                break;
            }
        vmu_free_entries(e, n);
    }
    save_from(&sv, &s);
    if (store_add(st, to, &sv, clash_stem[0] ? clash_stem : NULL, nid, sizeof nid, err, sizeof err) < 0) {
        char msg[200];
        snprintf(msg, sizeof msg, "%c%s.", toupper((unsigned char)err[0]), err + 1);
        json_set_str(r, "error", msg);
    } else {
        if (move && !vmu_delete(st, id))
            json_set_str(r, "error", "The save was copied, but the original couldn't be deleted.");
        json_set_str(r, "id", nid);
    }
    vmu_unload(&s);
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
    vmu_put16le(e + 2, first);
    vmu_fixed(e + 4, s->vmu_name, strlen(s->vmu_name), 12);
    e[16] = (uint8_t)bcd(s->when.year / 100);
    e[17] = (uint8_t)bcd(s->when.year % 100);
    e[18] = (uint8_t)bcd(s->when.month);
    e[19] = (uint8_t)bcd(s->when.day);
    e[20] = (uint8_t)bcd(s->when.hour);
    e[21] = (uint8_t)bcd(s->when.minute);
    e[22] = (uint8_t)bcd(s->when.second);
    e[23] = (uint8_t)monday_weekday(&s->when);
    vmu_put16le(e + 24, blocks);
    vmu_put16le(e + 26, s->game ? 1 : 0);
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
    blocks = vmu_le16(d + 24);
    if (blocks * VMU_BLOCK > body) {
        free(out->vms);
        out->vms = NULL;
        snprintf(err, errcap, "incomplete DCI file (%u of %u blocks)", (unsigned)(body / VMU_BLOCK), (unsigned)blocks);
        return -1;
    }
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
    return vmu_le16(root + 0x46) == FAT_BLOCK && vmu_le16(root + 0x48) == 1 &&
           vmu_le16(root + 0x4A) == DIR_BLOCK && vmu_le16(root + 0x4C) == DIR_BLOCKS;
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
            unsigned first = vmu_le16(e + 2), size = vmu_le16(e + 24), blk = first, chain[256], got = 0, k;
            int seen;
            if (e[0] != 0x33 && e[0] != 0xCC)
                continue;
            while (blk < 256 && got < size) {
                for (seen = 0, k = 0; k < got && !seen; k++)
                    seen = chain[k] == blk;
                if (seen)
                    break;
                chain[got++] = blk;
                blk = vmu_le16(d + FAT_BLOCK * VMU_BLOCK + 2 * blk);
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
        need += vmu_blocks_of(saves[i].len);
        games += saves[i].game != 0;
        if (saves[i].game)
            game_blocks = vmu_blocks_of(saves[i].len);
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
            vmu_put16le(root + 0x40 + 2 * b, info[b]);
    }
    top = (int)user - 1;
    for (pass = 0; pass < 2; pass++)          /* the mini-game first, then the rest in order */
        for (i = 0; i < n; i++) {
            const vmu_save *s = &saves[i];
            unsigned nb = vmu_blocks_of(s->len), k, blocks[256];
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
        vmu_put16le(img + FAT_BLOCK * VMU_BLOCK + 2 * b, fat[b]);
    return img;
}

/* ---- import and export ---- */

/* a plausible VMS file header at this offset? */
static int looks_like_header(const uint8_t *vms, size_t len, size_t hdr)
{
    size_t i;
    if (len < hdr + 0x80 || vmu_le16(vms + hdr + 0x40) > 16 || vmu_le16(vms + hdr + 0x44) > 3)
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

/* A .VMI added on its own: the save in this VMU that came without it (marked no_vmi, named
 * after the file, same size) gets its real name, date and flags back (VmuStore._attach_vmi) */
static int attach_vmi(vmu_store *st, const char *vmu, const char *key, const uint8_t *d, size_t len,
                      char *id, size_t idcap, char *err, size_t errcap)
{
    entry_t *e;
    size_t n = 0, k, j;
    char res[9];
    vmi_t v;
    int r = -1, found = 0;
    if (len < 108 || vmu_parse_vmi(d, len, &v) < 0) {
        snprintf(err, errcap, "VMI file too short");
        return -1;
    }
    for (j = 0; j < 8 && d[80 + j]; j++)
        res[j] = (char)d[80 + j];
    res[j] = 0;
    upper(res);
    e = vmu_folder_entries(st, vmu, &n, NULL);
    for (k = 0; k < n && !found; k++) {
        const loaded_t *x = &e[k].s;
        vmu_save s;
        if (!x->vmi.no_vmi || x->len != vmu_le32(d + 104) ||
            (vmu_strcasecmp_ascii(x->vmi.vmu_name, key) && vmu_strcasecmp_ascii(x->vmi.vmu_name, res)))
            continue;
        found = 1;
        save_from(&s, x);
        memset(s.vmu_name, 0, sizeof s.vmu_name);
        for (j = 0; j < 12 && d[88 + j]; j++)
            s.vmu_name[j] = (char)d[88 + j];
        if (!s.vmu_name[0])
            snprintf(s.vmu_name, sizeof s.vmu_name, "%s", x->vmi.vmu_name);
        if (v.when.year && ok_date(&v.when))
            s.when = v.when;
        s.game = v.game;
        s.protect = v.protect;
        s.no_vmi = 0;
        r = store_add(st, vmu, &s, x->stem, id, idcap, err, errcap);
    }
    vmu_free_entries(e, n);
    if (!found)
        snprintf(err, errcap, "add its .VMS first, then this .VMI");
    return r;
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
                } else if (vmu_le32(vmi->data + 104) > vms->len) {
                    snprintf(err, sizeof err, "incomplete save: %lu of %lu bytes", (unsigned long)vms->len,
                             (unsigned long)vmu_le32(vmi->data + 104));
                } else {
                    vmi_t v;
                    size_t j;
                    vmu_parse_vmi(vmi->data, vmi->len, &v);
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
                /* no VMI: guess, and mark it (shown on the save) until its .VMI is added.
                 * Game files have their header in the second block. */
                s.game = !looks_like_header(s.vms, s.len, 0) && looks_like_header(s.vms, s.len, VMU_BLOCK);
                name_from_utf8(x->key, s.vmu_name);
                now_time(&s.when);
                s.no_vmi = 1;
                r = store_add(st, vmu, &s, NULL, id, sizeof id, err, sizeof err);
            }
        } else if (vmi) {
            r = attach_vmi(st, vmu, x->key, vmi->data, vmi->len, id, sizeof id, err, sizeof err);
            if (r != 0) {
                add_error(errors, vmi->name, err);
                continue;
            }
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
    vmu_clean_name(name, name);
    if (vmu_create_vmu(st, name[0] ? name : "Imported VMU", "white", vid, sizeof vid) < 0) {
        add_error(errors, f->name, "couldn't make a VMU for it");
        free_saves(saves, n);
        return;
    }
    json_push(vmus, json_new_str(vid));
    for (i = 0; i < n; i++)
        used += vmu_blocks_of(saves[i].len);
    if (used > 200)
        vmu_edit(st, vid, NULL, NULL, used <= 241 ? 241 : 0, NULL, 0, err, sizeof err);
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
    return vmu_ieq(ext, ".bin") || vmu_ieq(ext, ".vmu") || vmu_ieq(ext, ".dcm");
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
    if (vmu_load_id(st, id, &s) < 0)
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
    vmu_unload(&s);
    return out;
}

uint8_t *vmu_export_image(const vmu_store *st, const char *vmu, char *fname, size_t fcap, char *err, size_t errcap)
{
    vmu_folder meta;
    entry_t *e;
    vmu_save *saves;
    size_t n = 0, i, k = 0, start;
    uint8_t *img;
    vmu_problem pr;
    if (vmu_read_folder(st, vmu, &meta) < 0) {
        snprintf(err, errcap, "that VMU is gone");
        return NULL;
    }
    e = vmu_folder_entries(st, vmu, &n, &pr);
    if (pr.n) {
        problem_text(&pr, err, errcap);
        vmu_free_entries(e, n);
        return NULL;
    }
    saves = calloc(n ? n : 1, sizeof *saves);
    if (!saves) {
        vmu_free_entries(e, n);
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    for (i = 0; i < n; i++)
        save_from(&saves[i], &e[i].s);
    img = make_image(saves, n, err, errcap);
    free(saves);
    vmu_free_entries(e, n);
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
    if (vmu_load_id(st, id, &s) < 0)
        return NULL;
    gif = vmu_icon_gif(s.vms, s.len, s.vmi.game, s.vmi.vmu_name, 1, -1, len);
    vmu_unload(&s);
    return gif;
}
