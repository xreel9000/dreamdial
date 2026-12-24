/* SPDX-License-Identifier: MPL-2.0 */
/* vmu.h - the VMU saves page for the Dreamcast's web browser (http://vmu.local
 * while dialled in): back saves up from the VMU to a folder on the PC and
 * write them back. A C port of dreamdial_vmu.py's (archive/python-app) Dreamcast side;
 * the folder layout (NAME.VMS + NAME.VMI) is the same, so the Python GUI,
 * dreamdial_engine.py and this program share saves.
 *
 * The page is served in-process through nat.h's service hook (port 80 on the
 * PC's link address). Text in saves is Shift-JIS and the page is sent as
 * Shift-JIS, so save names pass through untouched. */
#ifndef DPC_VMU_H
#define DPC_VMU_H

#include <stddef.h>
#include <stdint.h>

#include "../util/json.h"

#define VMU_BLOCK 512
#define VMU_MAX_SAVE (200 * VMU_BLOCK)
#define VMU_MAX_REQUEST (1024 * 1024 + 16384)   /* body cap 1 MB, like the Python page */
#define VMU_MAX_STEM 32

typedef struct {
    char dir[480];
    void *ctx;
    /* "uploaded STEM" / "deleted STEM" (the GUI's VMU list refreshes) */
    void (*on_change)(void *ctx, const char *what);
} vmu_store;

void vmu_init(vmu_store *st, const char *dir);

/* nat_service_t.handle for the page */
int vmu_http(void *ctx, const uint8_t *req, size_t n, int eof, uint8_t **reply, size_t *reply_len);

/* ---- the app's VMU tab (dreamdial-gui; dreamdial_vmu.py's VmuStore) ----
 * Saves are NAME.VMS + NAME.VMI in the folder ("Unsorted") or in a VMU: a
 * subfolder with a vmu.json (name, colour, size). Save ids: "STEM" or
 * "VMUID/STEM". Error texts are the Python version's. */

/* {"dir", "vmus": [{id, name, colour, size, saves, blocks}], "unsorted",
 *  "saves" (all), "blocks"}; caller frees */
json *vmu_overview(const vmu_store *st);
int vmu_exists(const vmu_store *st, const char *vmu);
/* new empty VMU (name/colour NULL = defaults); id gets its folder name. 0 ok */
int vmu_create(vmu_store *st, const char *name, const char *colour, char *id, size_t cap);
#define VMU_SIZE_KEEP (-1L)
#define VMU_SIZE_BAD (-2L)
/* change a VMU: NULL / VMU_SIZE_KEEP = leave as is. A new name renames the folder too, and gets a number if
 * another VMU has it; id (VMU_MAX_STEM + 1 or more, NULL = not wanted) gets the folder. 0 ok, -1 with err */
int vmu_edit(vmu_store *st, const char *vmu, const char *name, const char *colour, long size,
             char *id, size_t idcap, char *err, size_t errcap);
/* once per saves folder: folders renamed after their VMU (older versions left them). Returns how many */
int vmu_name_folders(vmu_store *st);
/* delete a VMU, its saves go to Unsorted. 0 ok; -1 with err: the VMU and what's still in it stay */
int vmu_remove(vmu_store *st, const char *vmu, char *err, size_t errcap);
/* move or copy a save to a VMU ("" = Unsorted): {"id"} | {"clash": save} | {"error"} */
json *vmu_transfer(vmu_store *st, const char *id, const char *to, const char *mode, int replace);

typedef struct {
    const char *name;           /* the file's name on the PC */
    const uint8_t *data;
    size_t len;
} vmu_file;
/* .VMS (+ .VMI), .DCI into vmu ("" = Unsorted); whole-VMU files (.bin .vmu
 * .dcm) each become a new VMU. {"added": ids, "errors": texts, "vmus": ids} */
/* a .VMS without its .VMI is added marked no_vmi; that .VMI added later puts its real name back */
json *vmu_import(vmu_store *st, const vmu_file *files, size_t n, const char *vmu);
/* a save as "vms", "vmi" or "dci" (malloc'd; fname = the download's name) */
uint8_t *vmu_export(const vmu_store *st, const char *id, const char *fmt, char *fname, size_t fcap,
                    const char **mime, size_t *len);
/* a VMU as one raw 128 KB VMU file; NULL with err when it can't be one */
uint8_t *vmu_export_image(const vmu_store *st, const char *vmu, char *fname, size_t fcap, char *err, size_t errcap);
#define VMU_IMAGE_SIZE (256 * VMU_BLOCK)
/* a save's icon for the app (scale 1, transparent); NULL = none */
uint8_t *vmu_icon(const vmu_store *st, const char *id, size_t *len);

/* ---- pieces, exposed for the tests ---- */

typedef struct {
    int year, month, day, hour, minute, second;
} vmu_time;

typedef struct {
    uint8_t *vms;          /* malloc'd */
    size_t len;
    char vmu_name[13];
    vmu_time when;
    int game, protect;
    int no_vmi;            /* came without its .VMI: the name is a guess (shown on the save) */
} vmu_save;

/* The browser's vmFile field -> save. 0 ok; -1 with a reason in err. */
int vmu_decode_upload(const uint8_t *text, size_t n, vmu_save *out, char *err, size_t errlen);

/* Store a save; stem gets the file name used. 0 ok, -1 on error. */
int vmu_add(vmu_store *st, const vmu_save *s, char *stem, size_t stemcap);
/* 1 = the save's files are gone; 0 = no such save, or it couldn't be deleted (then it's still whole) */
int vmu_delete(vmu_store *st, const char *stem);

/* GIF89a of a save's icon (animated when it has frames), scaled, flattened
 * onto bg (0xRRGGBB) when bg >= 0. malloc'd, NULL if the save has no icon. */
uint8_t *vmu_icon_gif(const uint8_t *vms, size_t len, int game, const char *vmu_name,
                      int scale, long bg, size_t *gif_len);

void vmu_make_vmi(uint8_t out[108], const char *stem, const char *vmu_name, uint32_t size,
                  const vmu_time *when, int game, int protect, int no_vmi, const uint8_t *desc, size_t desc_len);

#endif
