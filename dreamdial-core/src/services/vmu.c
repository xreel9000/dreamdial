/* SPDX-License-Identifier: MPL-2.0 */
/* vmu.c - see vmu.h. The folder of saves, the VMUs, browser uploads; the rest
 * is in vmu_util.c, vmu_format.c, vmu_page.c (the Dreamcast's side) and
 * vmu_app.c (the app's VMU tab). Formats (all Sega's):
 *   .VMS  the raw save file, as stored on the VMU
 *   .VMI  108-byte descriptor the browser downloads first; it names the .VMS
 * Browser uploads arrive as a form field holding a query-string header, a
 * blank line, and the file in base64 with a shuffled alphabet (decoding after
 * dreamcast-cloud-vmu by Robert Dale Smith and dreamuploader by ticky, MIT).
 * Page layout after dreamcast-cloud-vmu, same as dreamdial_vmu.py. */
#define _POSIX_C_SOURCE 200809L

#include "vmu.h"
#include "vmu_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "../util/json.h"
#include "../app/log.h"
#include "../platform/plat.h"

#define MAX_FILE_READ (2 * 1024 * 1024)
/* the browser's base64 alphabet: index = 6-bit value */
static const char DC_B64[] = "AZOLYNdnETmP6ci3Sze9IyXBhDgfQq7l5batM4rpKJj8CusxRF+k2V0wUGo1vWH/";

/* ---------------------------------------------------- the folder of saves */

/* Saves are NAME.VMS + NAME.VMI in the store's folder ("Unsorted") or in a
 * VMU: a subfolder with a vmu.json (name, colour, size) written by the app.
 * Save ids: "STEM" or "VMUID/STEM" (dreamdial_vmu.py's vmu_split_id). */

#define VMU_NAME_MAX 24

void vmu_init(vmu_store *st, const char *dir)
{
    memset(st, 0, sizeof *st);
    snprintf(st->dir, sizeof st->dir, "%s", dir);
}

int vmu_valid_stem(const char *s)
{
    size_t i;
    for (i = 0; s[i]; i++)
        if (i >= VMU_MAX_STEM || !(isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '-'))
            return 0;
    return i > 0;
}

int vmu_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b))
            return 0;
    return *a == *b;
}

int vmu_iends(const char *s, const char *ext)
{
    size_t n = strlen(s), e = strlen(ext);
    return n >= e && vmu_ieq(s + n - e, ext);
}

typedef struct {
    char (*names)[64];
    size_t n, cap;
    int short_list;         /* out of memory part way: the list is incomplete */
} name_list;

static void collect(void *ctx, const char *name)
{
    name_list *l = ctx;
    if (strlen(name) >= 64)
        return;
    if (l->n == l->cap) {
        size_t cap = l->cap * 2;
        char (*v)[64] = realloc(l->names, sizeof *v * cap);
        if (!v) {
            l->short_list = 1;
            return;
        }
        l->names = v;
        l->cap = cap;
    }
    snprintf(l->names[l->n++], 64, "%s", name);
}

/* a folder's file names (malloc'd list, every entry: a name missing from it
 * could be picked again and overwrite a save). names is NULL on failure. */
static name_list list_files(const char *dir)
{
    name_list l;
    l.n = 0;
    l.cap = 256;
    l.short_list = 0;
    l.names = malloc(sizeof *l.names * l.cap);
    if (l.names && (plat_list_dir(dir, collect, &l) < 0 || l.short_list)) {
        free(l.names);
        l.names = NULL;
    }
    return l;
}

int vmu_join(char *out, size_t cap, const char *dir, const char *name)
{
    int n = snprintf(out, cap, "%s%c%s", dir, PLAT_DIRSEP, name);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* the whole file (malloc'd); NULL if any of it couldn't be read */
static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *buf = NULL;
    long size;
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) >= 0 && size <= MAX_FILE_READ && fseek(f, 0, SEEK_SET) == 0 &&
        (buf = malloc((size_t)size + 1)) != NULL) {
        *len = fread(buf, 1, (size_t)size, f);
        if (*len != (size_t)size || ferror(f)) {
            free(buf);
            buf = NULL;
        }
    }
    fclose(f);
    return buf;
}

/* The folder of a VMU id ("" = the store's own folder); -1 if there's no such VMU. */
int vmu_dir(const vmu_store *st, const char *vmu, char *out, size_t cap)
{
    char meta[PATH_CAP];
    FILE *f;
    if (!vmu[0]) {
        snprintf(out, cap, "%s", st->dir);
        return 0;
    }
    if (!vmu_valid_stem(vmu) || vmu_join(out, cap, st->dir, vmu) < 0 || vmu_join(meta, sizeof meta, out, "vmu.json") < 0)
        return -1;
    if (!(f = fopen(meta, "rb")))
        return -1;
    fclose(f);
    return 0;
}

/* "STEM" or "VMUID/STEM" -> vmu ("" for Unsorted) + stem. 0 ok. */
int vmu_split_id(const char *id, char *vmu, char *stem)
{
    const char *slash = strchr(id, '/');
    vmu[0] = stem[0] = 0;
    if (!slash) {
        if (strlen(id) > VMU_MAX_STEM)
            return -1;
        snprintf(stem, VMU_MAX_STEM + 1, "%s", id);
        return vmu_valid_stem(stem) ? 0 : -1;
    }
    if (slash == id || (size_t)(slash - id) > VMU_MAX_STEM || strlen(slash + 1) > VMU_MAX_STEM)
        return -1;
    memcpy(vmu, id, (size_t)(slash - id));
    vmu[slash - id] = 0;
    snprintf(stem, VMU_MAX_STEM + 1, "%s", slash + 1);
    return vmu_valid_stem(vmu) && vmu_valid_stem(stem) ? 0 : -1;
}

/* path of STEM+EXT in a folder, any case; -1 if not there */
static int find_file(const char *dir, const name_list *l, const char *stem, const char *ext,
                     char *path, size_t cap)
{
    char want[80];
    size_t i;
    snprintf(want, sizeof want, "%s%s", stem, ext);
    for (i = 0; i < l->n; i++)
        if (vmu_ieq(l->names[i], want))
            return vmu_join(path, cap, dir, l->names[i]);
    return -1;
}


void vmu_unload(loaded_t *s)
{
    free(s->vms);
    free(s->vmi_raw);
    memset(s, 0, sizeof *s);
}

static int load(const char *dir, const char *vmu, const name_list *l, const char *stem, loaded_t *out)
{
    char vmi_p[PATH_CAP], vms_p[PATH_CAP];
    memset(out, 0, sizeof *out);
    if (!vmu_valid_stem(stem) || find_file(dir, l, stem, ".VMI", vmi_p, sizeof vmi_p) < 0 ||
        find_file(dir, l, stem, ".VMS", vms_p, sizeof vms_p) < 0)
        return -1;
    snprintf(out->stem, sizeof out->stem, "%s", stem);
    if (vmu[0])
        snprintf(out->id, sizeof out->id, "%s/%s", vmu, stem);
    else
        snprintf(out->id, sizeof out->id, "%s", stem);
    out->vmi_raw = read_file(vmi_p, &out->vmi_len);
    out->vms = read_file(vms_p, &out->len);
    if (!out->vmi_raw || !out->vms || vmu_parse_vmi(out->vmi_raw, out->vmi_len, &out->vmi) < 0 ||
        vmu_le32(out->vmi_raw + 104) > out->len) {      /* the .VMI knows the size: part of the save is missing */
        vmu_unload(out);
        return -1;
    }
    if (!out->vmi.when.year)
        vmu_time_from(&out->vmi.when, (time_t)plat_file_mtime(vmi_p));
    out->mtime = plat_file_mtime(vms_p);
    return 0;
}

/* load a save by id ("STEM" or "VMUID/STEM") */
int vmu_load_id(const vmu_store *st, const char *id, loaded_t *out)
{
    char vmu[VMU_MAX_STEM + 1], stem[VMU_MAX_STEM + 1], dir[PATH_CAP];
    name_list l;
    int r;
    memset(out, 0, sizeof *out);
    if (vmu_split_id(id, vmu, stem) < 0 || vmu_dir(st, vmu, dir, sizeof dir) < 0)
        return -1;
    l = list_files(dir);
    if (!l.names)
        return -1;
    r = load(dir, vmu, &l, stem, out);
    free(l.names);
    return r;
}

/* ---- VMUs (the app makes them; the Dreamcast's page only lists them) ---- */


/* the same as dreamdial_vmu.py's clean_vmu_name: printable ASCII, one space between words, 24 chars */
void vmu_clean_name(const char *in, char *out)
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

const char *const VMU_META_COLOURS[] = { "white", "red", "blue", "green", "yellow", "black", "crystal", "smoke", "aqua", "rose" };
/* what the Dreamcast pages show for them (COLOUR_LABELS below) */
static const char *const META_COLOUR_LABELS[] = { "White", "Red", "Blue", "Green", "Yellow", "Black", "Clear", "Smoke", "Aqua", "Pink" };

int vmu_strcasecmp_ascii(const char *a, const char *b)
{
    for (; *a && tolower((unsigned char)*a) == tolower((unsigned char)*b); a++, b++) {
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

/* one VMU's vmu.json (dreamdial_vmu.py's vmu_meta); -1 if there's no such VMU */
int vmu_read_folder(const vmu_store *st, const char *id, vmu_folder *v)
{
    char dir[PATH_CAP], meta[PATH_CAP];
    uint8_t *raw;
    size_t len, k;
    json *j;
    memset(v, 0, sizeof *v);
    if (!vmu_valid_stem(id) || vmu_dir(st, id, dir, sizeof dir) < 0 || vmu_join(meta, sizeof meta, dir, "vmu.json") < 0)
        return -1;
    snprintf(v->id, sizeof v->id, "%s", id);
    snprintf(v->colour, sizeof v->colour, "white");
    v->size = 200;
    if ((raw = read_file(meta, &len)) != NULL) {
        if ((j = json_parse((const char *)raw, len, NULL, 0)) != NULL) {
            if (j->type == JSON_OBJ) {
                const json *sz = json_get(j, "size");
                const char *c = json_get_str(j, "colour", "");
                vmu_clean_name(json_get_str(j, "name", ""), v->name);
                for (k = 0; k < 10; k++)
                    if (!strcmp(c, VMU_META_COLOURS[k]))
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
vmu_folder *vmu_list_vmus(const vmu_store *st, size_t *count)
{
    name_list l = list_files(st->dir);
    vmu_folder *v;
    size_t i, n = 0;
    *count = 0;
    if (!l.names)
        return NULL;
    v = calloc(l.n ? l.n : 1, sizeof *v);
    for (i = 0; v && i < l.n; i++)
        if (vmu_read_folder(st, l.names[i], &v[n]) == 0)
            n++;
    free(l.names);
    if (v)
        qsort(v, n, sizeof *v, folder_cmp);
    *count = n;
    return v;
}

/* A VMU picked on a Dreamcast page: the form sends its id, but some browsers
 * send an option's text instead, so a VMU's name works too. Not found = "". */
void vmu_by_id_or_name(const vmu_store *st, char *v, size_t cap)
{
    vmu_folder meta, *all;
    size_t n = 0, i;
    if (!v[0] || (vmu_valid_stem(v) && vmu_read_folder(st, v, &meta) == 0))
        return;
    all = vmu_list_vmus(st, &n);
    for (i = 0; i < n; i++)
        if (!vmu_strcasecmp_ascii(all[i].name, v))
            break;
    if (i < n)
        snprintf(v, cap, "%s", all[i].id);
    else
        v[0] = 0;
    free(all);
}

static int write_file(const char *dir, const char *name, const uint8_t *d, size_t n)
{
    char path[PATH_CAP], tmp[PATH_CAP + 8];
    FILE *f;
    if (vmu_join(path, sizeof path, dir, name) < 0)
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

/* A new file, never over one that's there (the app and the Dreamcast's page can
 * both be adding saves). 0 ok, 1 = the name is taken, -1 = failed, nothing left behind. */
static int write_new(const char *dir, const char *name, const uint8_t *d, size_t n)
{
    char path[PATH_CAP];
    FILE *f;
    int fd, ok;
    if (vmu_join(path, sizeof path, dir, name) < 0)
        return -1;
#ifdef _WIN32
    fd = _open(path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
#endif
    if (fd < 0)
        return errno == EEXIST ? 1 : -1;
#ifdef _WIN32
    f = _fdopen(fd, "wb");
#else
    f = fdopen(fd, "wb");
#endif
    if (!f) {
#ifdef _WIN32
        _close(fd);
#else
        close(fd);
#endif
        remove(path);
        return -1;
    }
    ok = fwrite(d, 1, n, f) == n && fflush(f) == 0;
    /* on the disk before a move deletes the original */
#ifdef _WIN32
    ok = ok && _commit(fd) == 0;
#else
    ok = ok && fsync(fd) == 0;
#endif
    ok = fclose(f) == 0 && ok;
    if (!ok)
        remove(path);
    return ok ? 0 : -1;
}

static int new_stem(const name_list *l, const char *vmu_name, char *out, size_t cap)
{
    char base[9];
    size_t i, k = 0, cl;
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
        cl = strlen(cand);
        for (i = 0; i < l->n && !taken; i++) {
            const char *f = l->names[i];
            size_t fl = strlen(f);
            if (fl == cl + 4 && toupper((unsigned char)f[cl - 1]) == cand[cl - 1] &&     /* (cheap first: folders of thousands) */
                (vmu_iends(f, ".VMI") || vmu_iends(f, ".VMS"))) {
                char st[64];
                memcpy(st, f, fl - 4);
                st[fl - 4] = 0;
                taken = vmu_ieq(st, cand);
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
int vmu_add_to(vmu_store *st, const char *vmu, const vmu_save *s, char *stem, size_t stemcap)
{
    char name[13], fname[48], dir[PATH_CAP];
    vms_info_t in;
    const char *desc;
    uint8_t vmi[108];
    name_list l;
    size_t i;
    int r = 1, tries;

    if (!s->vms || !s->len || s->len > VMU_MAX_SAVE)
        return -1;
    for (i = 0; i < 12 && s->vmu_name[i]; i++)
        name[i] = (s->vmu_name[i] >= 0x20 && s->vmu_name[i] < 0x7F) ? s->vmu_name[i] : '_';
    name[i] = 0;
    if (!i)
        strcpy(name, "SAVE");
    vmu_vms_info(s->vms, s->len, s->game, name, &in);
    desc = in.longd[0] ? in.longd : in.shortd[0] ? in.shortd : name;
    plat_mkdirs(st->dir);
    if (vmu_dir(st, vmu, dir, sizeof dir) < 0)
        return -1;
    l = list_files(dir);
    if (!l.names)
        return -1;
    for (tries = 0; r == 1 && tries < 50 && new_stem(&l, name, stem, stemcap) == 0; tries++) {
        vmu_make_vmi(vmi, stem, name, (uint32_t)s->len, &s->when, s->game, s->protect, s->no_vmi,
                     (const uint8_t *)desc, strlen(desc));
        snprintf(fname, sizeof fname, "%s.VMS", stem);
        if ((r = write_new(dir, fname, s->vms, s->len)) == 0) {
            snprintf(fname, sizeof fname, "%s.VMI", stem);
            if ((r = write_new(dir, fname, vmi, sizeof vmi)) != 0) {
                char path[PATH_CAP], vms[48];
                snprintf(vms, sizeof vms, "%s.VMS", stem);
                if (vmu_join(path, sizeof path, dir, vms) == 0)
                    remove(path);
            }
        }
        if (r == 1)
            collect(&l, fname);     /* it came since we looked: the next name */
    }
    if (r)
        r = -1;
    free(l.names);
    if (r == 0)
        dpc_log(LOG_INFO, "VMU: stored %s (%s, %u blocks)", name, stem,
                (unsigned)((s->len + VMU_BLOCK - 1) / VMU_BLOCK));
    return r;
}

/* Uploads with no VMU chosen go to the store's own folder (Unsorted). */
int vmu_add(vmu_store *st, const vmu_save *s, char *stem, size_t stemcap)
{
    return vmu_add_to(st, "", s, stem, stemcap);
}

/* vmu.json as dreamdial_vmu.py's _write_meta writes it (json.dump: ", " and ": ") */
int vmu_write_meta(const char *dir, const char *name, const char *colour, unsigned size)
{
    sb_t meta = { 0 };
    size_t i;
    int r;
    vmu_sb_puts(&meta, "{\"name\": \"");
    for (i = 0; name[i]; i++) {
        if (name[i] == '"' || name[i] == '\\')
            vmu_sb_u8(&meta, '\\');
        vmu_sb_u8(&meta, (unsigned char)name[i]);
    }
    vmu_sb_printf(&meta, "\", \"colour\": \"%s\", \"size\": %u}", colour, size);
    r = meta.err ? -1 : write_file(dir, "vmu.json", meta.p, meta.len);
    free(meta.p);
    return r;
}

/* A VMU's folder name for a display name: letters, digits, _ and -, 24 at most. */
static void folder_base(const char *name, char *base, size_t cap)
{
    char slug[128];
    size_t i, k = 0, n;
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
    snprintf(base, cap, "%.*s", (int)n, slug + i);
    if (!base[0])
        snprintf(base, cap, "VMU");
}

/* Are these the same folder? Windows doesn't tell capitals apart. */
static int same_folder(const char *a, const char *b)
{
#ifdef _WIN32
    return vmu_ieq(a, b);
#else
    return !strcmp(a, b);
#endif
}

/* The folder for a name: its base, or base-2, base-3... past what's there. own = the VMU's present
 * folder, which doesn't count as taken ("" = none). 0 ok. */
static int free_folder(const vmu_store *st, const char *name, const char *own, char *id, size_t cap)
{
    char base[32];
    unsigned long num = 1;
    size_t i;
    name_list l = list_files(st->dir);
    if (!l.names)
        return -1;
    folder_base(name, base, sizeof base);
    snprintf(id, cap, "%s", base);
    for (;;) {
        int taken = 0;
        for (i = 0; i < l.n && !taken; i++)
            taken = same_folder(l.names[i], id) && !same_folder(l.names[i], own);
        if (!taken)
            break;
        snprintf(id, cap, "%s-%lu", base, ++num);
    }
    free(l.names);
    return 0;
}

/* "Pomni" -> "Pomni 2" when another VMU (not own) has that name, whatever the case */
static void free_name(const vmu_store *st, char *name, const char *own)
{
    char want[VMU_MAX_STEM + 1], tail[24];
    size_t n = 0, i, keep;
    unsigned num = 1;
    vmu_folder *v = vmu_list_vmus(st, &n);
    snprintf(want, sizeof want, "%s", name);
    for (;;) {
        int used = 0;
        for (i = 0; v && i < n && !used; i++)
            used = !same_folder(v[i].id, own) && !vmu_strcasecmp_ascii(v[i].name, name);
        if (!used)
            break;
        keep = VMU_NAME_MAX - (size_t)snprintf(tail, sizeof tail, " %u", ++num);
        if (strlen(want) < keep)
            keep = strlen(want);
        while (keep && want[keep - 1] == ' ')
            keep--;
        snprintf(name, VMU_MAX_STEM + 1, "%.*s%s", (int)keep, want, tail);
    }
    free(v);
}

/* A new empty VMU: the id (folder) is made from the name. 0 ok. */
int vmu_create_vmu(vmu_store *st, const char *name_in, const char *colour_in, char *id, size_t cap)
{
    char name[VMU_MAX_STEM + 1], dir[PATH_CAP];
    const char *colour = "white";
    size_t i;
    int r;
    vmu_clean_name(name_in, name);
    if (!name[0])
        strcpy(name, "VMU");
    for (i = 0; i < 10; i++)        /* the value, or the label the Dreamcast's browser may send */
        if (!vmu_strcasecmp_ascii(colour_in, VMU_META_COLOURS[i]) || !vmu_strcasecmp_ascii(colour_in, META_COLOUR_LABELS[i]))
            colour = VMU_META_COLOURS[i];
    plat_mkdirs(st->dir);
    free_name(st, name, "");
    if (free_folder(st, name, "", id, cap) < 0 || vmu_join(dir, sizeof dir, st->dir, id) < 0)
        return -1;
    if (plat_mkdir(dir) != 0)
        return -1;
    r = vmu_write_meta(dir, name, colour, 200);
    if (r == 0)
        dpc_log(LOG_INFO, "VMU: new VMU %s (%s)", name, id);
    return r;
}

/* Give VMU id the folder that goes with name; id gets the new one. 0 ok, -1 = still the old one. */
static int move_folder(const vmu_store *st, char *id, size_t cap, const char *name)
{
    char to[VMU_MAX_STEM + 1], from_dir[PATH_CAP], to_dir[PATH_CAP];
    if (free_folder(st, name, id, to, sizeof to) < 0)
        return -1;
    if (same_folder(to, id))        /* only capitals differ on Windows: the folder stays as it is */
        return 0;
    if (vmu_join(from_dir, sizeof from_dir, st->dir, id) < 0 || vmu_join(to_dir, sizeof to_dir, st->dir, to) < 0 ||
        plat_replace_file(from_dir, to_dir) != 0)
        return -1;
    snprintf(id, cap, "%s", to);
    return 0;
}

/* New name (cleaned, made unique in place) for VMU id, and its folder with it. 0 ok, -1 = nothing changed. */
int vmu_rename_vmu(vmu_store *st, char *id, size_t cap, char *name)
{
    char old[VMU_MAX_STEM + 1];
    snprintf(old, sizeof old, "%s", id);
    free_name(st, name, id);
    if (move_folder(st, id, cap, name) < 0)
        return -1;
    dpc_log(LOG_INFO, "VMU: %s is now %s (%s)", old, name, id);
    return 0;
}

/* Folders from before a rename moved them too: named after their VMU, once per saves folder
 * (.folders-named marks it done). Saves aren't touched. Returns how many moved. */
int vmu_name_folders(vmu_store *st)
{
    char mark[PATH_CAP];
    size_t n = 0, i;
    int pass, moved = 0, failed = 0;
    FILE *f;
    vmu_folder *v;
    if (vmu_join(mark, sizeof mark, st->dir, ".folders-named") < 0)
        return 0;
    if ((f = fopen(mark, "rb")) != NULL) {
        fclose(f);
        return 0;
    }
    for (pass = 0; pass < 2; pass++) {      /* twice: the first can free a name the second wants */
        v = vmu_list_vmus(st, &n);
        failed = 0;
        for (i = 0; v && i < n; i++) {
            char id[VMU_MAX_STEM + 1];
            snprintf(id, sizeof id, "%s", v[i].id);
            if (move_folder(st, id, sizeof id, v[i].name) < 0)
                failed = 1;
            else if (strcmp(id, v[i].id)) {
                dpc_log(LOG_INFO, "VMU: folder %s renamed to %s", v[i].id, id);
                moved++;
            }
        }
        free(v);
    }
    if (n && !failed)
        write_file(st->dir, ".folders-named", (const uint8_t *)"1\n", 2);
    return moved;
}

int vmu_delete(vmu_store *st, const char *id)
{
    char vmu[VMU_MAX_STEM + 1], stem[VMU_MAX_STEM + 1], dir[PATH_CAP];
    char vmi[PATH_CAP], vms[PATH_CAP], gif[PATH_CAP], aside[PATH_CAP + 8];
    name_list l;
    int has_vmi, has_vms, gone = 0;
    if (vmu_split_id(id, vmu, stem) < 0 || vmu_dir(st, vmu, dir, sizeof dir) < 0)
        return 0;
    l = list_files(dir);
    if (!l.names)
        return 0;
    has_vmi = find_file(dir, &l, stem, ".VMI", vmi, sizeof vmi) == 0;
    has_vms = find_file(dir, &l, stem, ".VMS", vms, sizeof vms) == 0;
    if (has_vmi && has_vms) {       /* both or neither: the .VMI steps aside until the .VMS is gone */
        snprintf(aside, sizeof aside, "%s.del", vmi);
        if (plat_replace_file(vmi, aside) == 0) {
            if (remove(vms) == 0) {
                remove(aside);
                gone = 1;
            } else if (plat_replace_file(aside, vmi) != 0) {
                dpc_log(LOG_WARN, "VMU: couldn't put %s back (it's now %s)", vmi, aside);
            }
        }
    } else if (has_vmi || has_vms) {
        gone = remove(has_vmi ? vmi : vms) == 0;
    }
    if (gone && find_file(dir, &l, stem, ".gif", gif, sizeof gif) == 0)
        remove(gif);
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
long vmu_form_get(const uint8_t *s, size_t n, const char *key, uint8_t *out, size_t cap)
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

long vmu_form_str(const uint8_t *s, size_t n, const char *key, char *out, size_t cap)
{
    long r = vmu_form_get(s, n, key, (uint8_t *)out, cap - 1);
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
    vmu_form_str(head, hl, "filename", name, sizeof name);
    vmu_form_str(head, hl, "fs", fs_s, sizeof fs_s);
    vmu_form_str(head, hl, "tm", tm, sizeof tm);
    vmu_form_str(head, hl, "tp", tp, sizeof tp);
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
            ok = vmu_valid_time(&w);
            if (ok)
                out->when = w;
        }
        if (!ok)
            vmu_time_from(&out->when, time(NULL));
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
long vmu_multipart_get(const char *ctype, const uint8_t *body, size_t n, const char *field,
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


static int entry_cmp(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;
    return x->key < y->key ? 1 : x->key > y->key ? -1 : strcmp(x->s.stem, y->s.stem);
}

static void note_problem(vmu_problem *pr, const char *name)
{
    if (!pr->n++)
        snprintf(pr->name, sizeof pr->name, "%s", name);
}

/* a folder's saves, newest first (malloc'd; free with vmu_free_entries) */
entry_t *vmu_load_entries(const char *dir, const char *vmu, size_t *count, vmu_problem *pr)
{
    name_list l;
    entry_t *e;
    size_t i, n = 0;
    vmu_problem none;
    char path[PATH_CAP];
    if (!pr)
        pr = &none;
    memset(pr, 0, sizeof *pr);
    *count = 0;
    l = list_files(dir);
    e = l.names ? calloc(l.n ? l.n : 1, sizeof *e) : NULL;
    if (!e) {
        free(l.names);
        if (plat_file_mtime(dir) >= 0)      /* no folder yet = no saves */
            pr->n = -1;
        return NULL;
    }
    for (i = 0; i < l.n; i++) {             /* a save's data whose .VMI is missing: not in the list below */
        char stem[64];
        size_t fl = strlen(l.names[i]);
        if (!vmu_iends(l.names[i], ".VMS"))
            continue;
        memcpy(stem, l.names[i], fl - 4);
        stem[fl - 4] = 0;
        if (vmu_valid_stem(stem) && find_file(dir, &l, stem, ".VMI", path, sizeof path) < 0)
            note_problem(pr, l.names[i]);
    }
    for (i = 0; i < l.n; i++) {
        char stem[64];
        size_t fl = strlen(l.names[i]);
        if (!vmu_iends(l.names[i], ".VMI") || fl - 4 > VMU_MAX_STEM)
            continue;
        memcpy(stem, l.names[i], fl - 4);
        stem[fl - 4] = 0;
        if (load(dir, vmu, &l, stem, &e[n].s) < 0) {
            if (vmu_valid_stem(stem) && find_file(dir, &l, stem, ".VMS", path, sizeof path) == 0)
                note_problem(pr, l.names[i]);
            continue;
        }
        vmu_vms_info(e[n].s.vms, e[n].s.len, e[n].s.vmi.game, e[n].s.vmi.vmu_name, &e[n].in);
        e[n].key = vmu_time_key(&e[n].s.vmi.when);
        n++;
    }
    free(l.names);
    qsort(e, n, sizeof *e, entry_cmp);
    *count = n;
    return e;
}

void vmu_free_entries(entry_t *e, size_t n)
{
    size_t i;
    for (i = 0; e && i < n; i++)
        vmu_unload(&e[i].s);
    free(e);
}

unsigned vmu_blocks_of(size_t len)
{
    return (unsigned)((len + VMU_BLOCK - 1) / VMU_BLOCK);
}
unsigned vmu_blocks_used(const entry_t *e, size_t n)
{
    size_t i;
    unsigned used = 0;
    for (i = 0; i < n; i++)
        used += vmu_blocks_of(e[i].s.len);
    return used;
}

entry_t *vmu_folder_entries(const vmu_store *st, const char *vmu, size_t *n, vmu_problem *pr)
{
    char dir[PATH_CAP];
    *n = 0;
    if (vmu_dir(st, vmu, dir, sizeof dir) == 0)
        return vmu_load_entries(dir, vmu, n, pr);
    if (pr) {
        memset(pr, 0, sizeof *pr);
        pr->n = -1;
    }
    return NULL;
}
