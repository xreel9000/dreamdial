/* SPDX-License-Identifier: MPL-2.0 */
/* vmu_tab.c - VMU Cloud: the VMUs with their pictures, and the saves on the chosen one */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "legacy.h"
#ifdef _WIN32
#include <windows.h>
#endif

static cJSON *g_vmu;                    /* /api/vmu */
static char g_cur[128];                 /* the open VMU's id, "" = Unsorted */
static CList g_tiles, g_saves;
static Ihandle *lbl_hint, *lbl_title, *btn_edit, *btn_move, *btn_get, *btn_del;

/* the engine's colour names; 2D has no clear ones, so orange and purple take two places */
#define NCOLOURS 10
static const char *COLOURS[NCOLOURS][3] = {
    {"white", "White", "White"}, {"red", "Clear red", "Red"}, {"blue", "Clear blue", "Blue"},
    {"green", "Clear green", "Green"}, {"yellow", "Clear yellow", "Yellow"}, {"black", "Black", "Black"},
    {"crystal", "Clear", "Orange"}, {"smoke", "Clear black", "Purple"}, {"aqua", "Clear aqua", "Aqua"},
    {"rose", "Clear pink", "Pink"},
};

static int flat(void) { return strcmp(jstr(g_settings, "vmu_style"), "real") != 0; }

static void art_path(const char *colour, char *out, size_t n)
{
    if (!flat())
        snprintf(out, n, "/vmu-art/vmu-%s.png", colour);
    else
        snprintf(out, n, "/vmu-art/vmu-flat-%s.png",
                 !strcmp(colour, "crystal") ? "orange" : !strcmp(colour, "smoke") ? "purple" : colour);
}

static cJSON *vmus(void) { return cJSON_GetObjectItem(g_vmu, "vmus"); }
static int nvmus(void) { return cJSON_GetArraySize(vmus()); }

static cJSON *vmu_by_id(const char *id)
{
    cJSON *v;
    cJSON_ArrayForEach(v, vmus()) if (!strcmp(jstr(v, "id"), id)) return v;
    return NULL;
}

static cJSON *cur_saves(void)
{
    return *g_cur ? cJSON_GetObjectItem(vmu_by_id(g_cur), "saves") : cJSON_GetObjectItem(g_vmu, "unsorted");
}

static cJSON *cur_save(void) { return g_saves.sel < 0 ? NULL : cJSON_GetArrayItem(cur_saves(), g_saves.sel); }

static const char *save_title(const cJSON *s)
{
    return *jstr(s, "long") ? jstr(s, "long") : *jstr(s, "short") ? jstr(s, "short") : jstr(s, "vmu_name");
}

static void plural(char *out, size_t n, int k, const char *word)
{
    snprintf(out, n, "%d %s%s", k, word, k == 1 ? "" : "s");
}

/* ------------------------------------------------------------------ drawing */

static void draw_tray(Ihandle *cv, int x, int y)        /* Unsorted: a small tray of papers */
{
    int i;
    for (i = 0; i < 3; i++) {
        fill(cv, "255 255 255", x + dp(4 + i * 2), y + dp(14 - i * 6), dp(30), dp(26));
        outline(cv, "150 150 150", x + dp(4 + i * 2), y + dp(14 - i * 6), dp(30), dp(26));
    }
    fill(cv, "214 189 134", x, y + dp(26), dp(42), dp(18));
    outline(cv, "150 120 60", x, y + dp(26), dp(42), dp(18));
    fill(cv, "150 120 60", x + dp(14), y + dp(33), dp(14), dp(3));
}

static void centred(Ihandle *cv, const char *text, int x, int y, int w, const char *font, const char *colour)
{
    int tw = text_width(cv, text, font);
    draw_text(cv, text, tw < w ? x + (w - tw) / 2 : x, y, w, font, colour);
}

static void draw_tile(Ihandle *cv, int i, int x, int y, int w, int h, int sel)
{
    const cJSON *v = cJSON_GetArrayItem(vmus(), i);
    const char *ink = sel ? "255 255 255" : txt_fg(), *grey = sel ? "225 232 255" : col(C_GREY);
    char t[64], path[80];
    (void)h;
    if (!v) {
        draw_tray(cv, x + (w - dp(42)) / 2, y + dp(20));
        centred(cv, "Unsorted", x + 3, y + dp(74), w - 6, NULL, ink);
        plural(t, sizeof t, cJSON_GetArraySize(cJSON_GetObjectItem(g_vmu, "unsorted")), "save");
        centred(cv, t, x + 3, y + dp(84) + g_line, w - 6, NULL, grey);
        return;
    }
    art_path(jstr(v, "colour"), path, sizeof path);
    pic_draw(cv, path, x + (w - dp(48)) / 2, y + dp(4), dp(48), dp(67));
    centred(cv, jstr(v, "name"), x + 3, y + dp(74), w - 6, NULL, ink);
    {
        int size = (int)jnum(v, "size"), used = (int)jnum(v, "blocks"), bw = w - dp(20), full;
        full = size > 0 ? (used >= size ? bw - 2 : used * (bw - 2) / size) : 0;
        fill(cv, "255 255 255", x + dp(10), y + dp(77) + g_line, bw, dp(6));
        outline(cv, "140 140 140", x + dp(10), y + dp(77) + g_line, bw, dp(6));
        fill(cv, size && used >= size ? "200 40 40" : size && used * 100 > size * 85 ? "220 150 30" : "60 160 70",
             x + dp(10) + 1, y + dp(77) + 1 + g_line, full, dp(6) - 2);
        if (size)
            snprintf(t, sizeof t, "%d / %d", used, size);
        else
            snprintf(t, sizeof t, "%d blocks", used);
        centred(cv, t, x + 3, y + dp(84) + g_line, w - 6, NULL, grey);
    }
}

static void draw_save(Ihandle *cv, int i, int x, int y, int w, int h, int sel)
{
    const cJSON *s = cJSON_GetArrayItem(cur_saves(), i);
    const char *ink = sel ? "255 255 255" : txt_fg(), *grey = sel ? "225 232 255" : col(C_GREY);
    char t[300], bold[128];
    int th;
    if (!s)
        return;
    bold_font(bold, sizeof bold);
    if (jnum(s, "frames") > 0)
        snprintf(t, sizeof t, "/vmu/icon/%s.gif?v=%.0f", jstr(s, "id"), jnum(s, "mtime"));
    if (!(jnum(s, "frames") > 0) || !pic_draw(cv, t, x + dp(5), y + (h - dp(32)) / 2, dp(32), dp(32)))
        outline(cv, "180 180 180", x + dp(5), y + (h - dp(32)) / 2, dp(32), dp(32));
    th = draw_text(cv, save_title(s), x + dp(44), y + dp(3), w - dp(50), bold, ink);
    snprintf(t, sizeof t, "%s \xc2\xb7 %s \xc2\xb7 %d blocks%s%s%s", jstr(s, "vmu_name"), jstr(s, "date"),
             (int)jnum(s, "blocks"), !strcmp(jstr(s, "type"), "game") ? " \xc2\xb7 mini-game" : "",
             jbool(s, "protected") ? " \xc2\xb7 no copy" : "", jbool(s, "no_vmi") ? " \xc2\xb7 missing .VMI" : "");
    draw_text(cv, t, x + dp(44), y + dp(3) + 1 + th, w - dp(50), NULL, grey);
}

/* ------------------------------------------------------------------ what's shown */

static void buttons(void)
{
    const char *on = cur_save() ? "YES" : "NO";
    IupSetAttribute(btn_move, "ACTIVE", on);
    IupSetAttribute(btn_get, "ACTIVE", on);
    IupSetAttribute(btn_del, "ACTIVE", on);
    IupSetAttribute(btn_edit, "ACTIVE", *g_cur ? "YES" : "NO");
}

static void show_saves(int sel)
{
    char t[300], n[40];
    const cJSON *v = *g_cur ? vmu_by_id(g_cur) : NULL;
    int size = (int)jnum(v, "size"), used = (int)jnum(v, "blocks"), count = cJSON_GetArraySize(cur_saves());
    plural(n, sizeof n, count, "save");
    if (v && size)
        snprintf(t, sizeof t, "%s: %s, %d of %d blocks free", jstr(v, "name"), n, size > used ? size - used : 0, size);
    else if (v)
        snprintf(t, sizeof t, "%s: %s, %d blocks, no limit", jstr(v, "name"), n, used);
    else
        snprintf(t, sizeof t, "Unsorted: %s that aren't in any VMU", n);
    IupSetStrAttribute(lbl_title, "TITLE", t);
    g_saves.empty = v ? "This VMU is empty." : "Nothing here.";
    clist_set(&g_saves, count, sel);
    buttons();
}

static void open_vmu(const char *id)
{
    int i = 0, sel = nvmus();
    const cJSON *v;
    cJSON_ArrayForEach(v, vmus()) {
        if (!strcmp(jstr(v, "id"), id))
            sel = i;
        i++;
    }
    copystr(g_cur, sizeof g_cur, sel < nvmus() ? id : "");
    clist_set(&g_tiles, nvmus() + 1, sel);
    clist_show(&g_tiles, sel);
    show_saves(-1);
}

static void load(cJSON *data)
{
    static int loaded;
    char save[160];
    const cJSON *s;
    int i = 0, sel = -1;
    copystr(save, sizeof save, jstr(cur_save(), "id"));
    cJSON_Delete(g_vmu);
    g_vmu = data;
    vmu_tidy();         /* says what couldn't be read */
    if (!loaded || (*g_cur && !vmu_by_id(g_cur))) {     /* first time: the first VMU */
        loaded = 1;
        open_vmu(jstr(cJSON_GetArrayItem(vmus(), 0), "id"));
        return;
    }
    open_vmu(g_cur);
    cJSON_ArrayForEach(s, cur_saves()) {
        if (*save && !strcmp(jstr(s, "id"), save))
            sel = i;
        i++;
    }
    show_saves(sel);
}

static void reload(void)
{
    cJSON *d = api("GET", "/api/vmu", NULL);
    if (d && cJSON_IsArray(cJSON_GetObjectItem(d, "vmus")))
        load(d);
    else
        cJSON_Delete(d);
}

static void pick_tile(int i)
{
    copystr(g_cur, sizeof g_cur, jstr(cJSON_GetArrayItem(vmus(), i), "id"));
    show_saves(-1);
}

static void pick_save(int i) { (void)i; buttons(); }

/* ------------------------------------------------------------------ saves */

static cJSON *post(const char *path, cJSON *body)
{
    cJSON *r = api("POST", path, body);
    cJSON_Delete(body);
    return r;
}

static int do_move(Ihandle *ih)
{
    cJSON *s = cur_save(), *v, *b, *r;
    Ihandle *list, *d, *box;
    char id[160], name[80], title[200], date[40], ids[64][128], t[700], to[80];
    double sort = jnum(s, "sort");
    int n = 0, go, which;
    (void)ih;
    if (!s)
        return IUP_DEFAULT;
    copystr(id, sizeof id, jstr(s, "id"));
    copystr(name, sizeof name, jstr(s, "vmu_name"));
    copystr(title, sizeof title, save_title(s));
    copystr(date, sizeof date, jstr(s, "date"));
    list = IupList(NULL);
    IupSetAttribute(list, "DROPDOWN", "YES");
    IupSetAttribute(list, "EXPAND", "HORIZONTAL");
    IupSetAttribute(list, "VISIBLEITEMS", "12");
    cJSON_ArrayForEach(v, vmus()) if (n < 63 && strcmp(jstr(v, "id"), g_cur)) {
        copystr(ids[n], sizeof ids[n], jstr(v, "id"));
        IupSetStrAttributeId(list, "", ++n, jstr(v, "name"));
    }
    if (*g_cur) {
        ids[n][0] = 0;
        IupSetStrAttributeId(list, "", ++n, "Unsorted");
    }
    if (!n) {
        IupDestroy(list);
        IupMessage("Move or copy", "There's no other VMU yet: press New first.");
        return IUP_DEFAULT;
    }
    IupSetInt(list, "VALUE", 1);
    box = IupVbox(IupLabel(title), IupHbox(IupLabel("To:"), list, NULL), NULL);
    IupSetAttribute(IupGetChild(box, 1), "ALIGNMENT", "ACENTER");
    IupSetAttribute(IupGetChild(box, 1), "NGAP", "6");
    IupSetAttribute(box, "NGAP", "8");
    d = modal("Move or copy a save", box, "Move", "Copy", "Cancel");
    go = modal_run(d);
    which = IupGetInt(list, "VALUE") - 1;
    IupDestroy(d);
    if ((go != 1 && go != 2) || which < 0 || which >= n)
        return IUP_DEFAULT;
    copystr(to, sizeof to, ids[which][0] ? jstr(vmu_by_id(ids[which]), "name") : "Unsorted");
    b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "id", id);
    cJSON_AddStringToObject(b, "to", ids[which]);
    cJSON_AddStringToObject(b, "mode", go == 1 ? "move" : "copy");
    r = api("POST", "/api/vmu/transfer", b);
    if (cJSON_IsObject(v = cJSON_GetObjectItem(r, "clash"))) {
        snprintf(t, sizeof t, "%s already has a save called %s, and a VMU can't hold two with the same name.\n\n"
                 "There: %s, %s%s\nThis one: %s, %s%s\n\nReplace the one on %s? It will be deleted.",
                 to, name, save_title(v), jstr(v, "date"), jnum(v, "sort") > sort ? " (newer)" : "",
                 title, date, jnum(v, "sort") < sort ? " (newer)" : "", to);
        cJSON_Delete(r);
        r = NULL;
        if (IupAlarm("Already there", t, "Replace", "Cancel", NULL) != 1) {
            cJSON_Delete(b);
            return IUP_DEFAULT;
        }
        cJSON_AddBoolToObject(b, "replace", 1);
        r = api("POST", "/api/vmu/transfer", b);
    }
    cJSON_Delete(b);
    if (!r || *jstr(r, "error"))
        IupMessage("Move or copy", r ? jstr(r, "error") : "DreamDial didn't answer.");
    cJSON_Delete(r);
    reload();
    return IUP_DEFAULT;
}

/* a over b, whether b is there or not */
static int put_over(const char *a, const char *b)
{
#ifdef _WIN32
    return MoveFileExA(a, b, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
    return rename(a, b);
#endif
}

static int file_there(const char *file)
{
    FILE *f = fopen(file, "rb");
    if (f)
        fclose(f);
    return f != NULL;
}

/* fetch path into file.part (put_over then makes it file); says so if it can't */
static int fetch_part(const char *path, const char *file)
{
    size_t len = 0;
    int status = 0, ok = 0;
    char part[1110], *data = http_get(path, &len, &status, NULL, 0);
    snprintf(part, sizeof part, "%s.part", file);
    if (data && status == 200) {
        FILE *f = fopen(part, "wb");
        ok = f && fwrite(data, 1, len, f) == len;
        if (f && fclose(f) != 0)
            ok = 0;
        if (!ok) {
            remove(part);
            IupMessage("Save on this PC", "Couldn't write the file there.");
        }
    } else {
        cJSON *e = data ? cJSON_Parse(data) : NULL;
        IupMessage("Save on this PC", e && *jstr(e, "error") ? jstr(e, "error") : "Couldn't read it.");
        cJSON_Delete(e);
    }
    free(data);
    return ok;
}

static int save_file(const char *path, const char *file)
{
    char part[1110];
    if (!fetch_part(path, file))
        return 0;
    snprintf(part, sizeof part, "%s.part", file);
    if (put_over(part, file) == 0)
        return 1;
    remove(part);
    IupMessage("Save on this PC", "Couldn't write the file there.");
    return 0;
}

/* A save's two files: both or neither. What was there before comes back if the second can't be written. */
static void save_pair(const char *id, const char *vms, const char *vmi)
{
    char path[220], p1[1110], p2[1110], old[1110];
    int had = file_there(vms), ok;
    snprintf(p1, sizeof p1, "%s.part", vms);
    snprintf(p2, sizeof p2, "%s.part", vmi);
    snprintf(old, sizeof old, "%s.old", vms);
    snprintf(path, sizeof path, "/vmu/file/%s.vms", id);
    if (!fetch_part(path, vms))
        return;
    snprintf(path, sizeof path, "/vmu/file/%s.vmi", id);
    if (!fetch_part(path, vmi)) {
        remove(p1);
        return;
    }
    ok = !had || put_over(vms, old) == 0;
    if (ok && put_over(p1, vms) != 0) {
        ok = 0;
        if (had)
            put_over(old, vms);
    } else if (ok && put_over(p2, vmi) != 0) {
        ok = 0;
        remove(vms);
        if (had)
            put_over(old, vms);
    }
    if (ok) {
        if (had)
            remove(old);
        return;
    }
    remove(p1);
    remove(p2);
    IupMessage("Save on this PC", "Couldn't write the files there. Nothing was changed.");
}

static int ask_file(const char *title, const char *name, char *out, size_t n)
{
    Ihandle *d = IupFileDlg();
    int ok;
    IupSetAttribute(d, "DIALOGTYPE", "SAVE");
    IupSetStrAttribute(d, "TITLE", title);
    IupSetStrAttribute(d, "FILE", name);
    IupSetAttributeHandle(d, "PARENTDIALOG", dlg);
    IupPopup(d, IUP_CENTERPARENT, IUP_CENTERPARENT);
    ok = IupGetInt(d, "STATUS") >= 0;
    copystr(out, n, ok ? IupGetAttribute(d, "VALUE") : "");
    IupDestroy(d);
    return ok && *out;
}

static int do_get(Ihandle *ih)
{
    const cJSON *s = cur_save();
    char id[160], stem[64], path[220], name[80], file[1100], *dot;
    int how;
    (void)ih;
    if (!s)
        return IUP_DEFAULT;
    copystr(id, sizeof id, jstr(s, "id"));      /* the list may be read again while we ask */
    copystr(stem, sizeof stem, jstr(s, "stem"));
    how = IupAlarm("Save on this PC", "DCI: one file, for DreamShell and emulators.\n"
                   "VMS + VMI: the two files the Dreamcast's web browser uses.", "DCI", "VMS + VMI", "Cancel");
    if (how != 1 && how != 2)
        return IUP_DEFAULT;
    snprintf(name, sizeof name, "%s.%s", stem, how == 1 ? "DCI" : "VMS");
    if (!ask_file("Save on this PC", name, file, sizeof file))
        return IUP_DEFAULT;
    snprintf(path, sizeof path, "/vmu/file/%s.%s", id, how == 1 ? "dci" : "vms");
    if (how == 1) {
        save_file(path, file);
    } else {
        char vmi[1100];
        int other;
        dot = strrchr(file, '.');
        if (!dot || strchr(dot, '/') || strchr(dot, '\\'))
            dot = file + strlen(file);
        snprintf(vmi, sizeof vmi, "%.*s.VMI", (int)(dot - file), file);
        /* the pair is always NAME.VMS + NAME.VMI, whatever was typed at the end */
        other = strcmp(dot, ".vms") && strcmp(dot, ".VMS");
        if (other)
            snprintf(dot, sizeof file - (size_t)(dot - file), ".VMS");
        other = other && file_there(file);      /* not the file the dialog asked about */
        copystr(name, sizeof name, strrchr(vmi, '/') ? strrchr(vmi, '/') + 1 : strrchr(vmi, '\\') ? strrchr(vmi, '\\') + 1 : vmi);
        if (other || file_there(vmi)) {
            char t[200];
            if (other)
                snprintf(t, sizeof t, "The .VMS and .VMI files with this name are there already. Replace them?");
            else
                snprintf(t, sizeof t, "%s is there too. Replace it?", name);
            if (IupAlarm("Save on this PC", t, "Replace", "Cancel", NULL) != 1)
                return IUP_DEFAULT;
        }
        save_pair(id, file, vmi);
    }
    return IUP_DEFAULT;
}

static int do_delete(Ihandle *ih)
{
    const cJSON *s = cur_save();
    cJSON *b;
    char t[400];
    (void)ih;
    if (!s)
        return IUP_DEFAULT;
    b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "id", jstr(s, "id"));
    snprintf(t, sizeof t, "Delete \"%s\" (%s) from this PC?\nThis can't be undone.", save_title(s), jstr(s, "vmu_name"));
    if (IupAlarm("Delete save", t, "Delete", "Cancel", NULL) == 1) {
        cJSON *r = api("POST", "/api/vmu/delete", b);
        if (!jbool(r, "ok"))
            IupMessage("Delete save", r && *jstr(r, "error") ? jstr(r, "error") : "DreamDial didn't answer.");
        cJSON_Delete(r);
        reload();
    }
    cJSON_Delete(b);
    return IUP_DEFAULT;
}

/* ------------------------------------------------------------------ files from the PC */

static char *base64(const unsigned char *in, size_t n)
{
    static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = malloc((n + 2) / 3 * 4 + 1), *o = out;
    size_t i;
    if (!out)
        return NULL;
    for (i = 0; i < n; i += 3) {
        unsigned v = (unsigned)in[i] << 16 | (i + 1 < n ? (unsigned)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        *o++ = A[v >> 18];
        *o++ = A[v >> 12 & 63];
        *o++ = i + 1 < n ? A[v >> 6 & 63] : '=';
        *o++ = i + 2 < n ? A[v & 63] : '=';
    }
    *o = 0;
    return out;
}

static void add_file(cJSON *list, const char *path)
{
    unsigned char *data = malloc(1 << 20);
    const char *name = path, *p;
    size_t n = 0;
    char *b64 = NULL;
    FILE *f = data ? fopen(path, "rb") : NULL;
    if (f) {
        n = fread(data, 1, 1 << 20, f);
        fclose(f);
        b64 = base64(data, n);
    }
    free(data);
    for (p = path; *p; p++)
        if (*p == '/' || *p == '\\')
            name = p + 1;
    if (b64) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", name);
        cJSON_AddStringToObject(o, "data", b64);
        cJSON_AddItemToArray(list, o);
    }
    free(b64);
}

static void import(const char *title, const char *filter, const char *to)
{
    Ihandle *d = IupFileDlg();
    cJSON *list = cJSON_CreateArray(), *b, *r, *e, *nv;
    int i, n;
    IupSetAttribute(d, "DIALOGTYPE", "OPEN");
    IupSetAttribute(d, "MULTIPLEFILES", "YES");
    IupSetStrAttribute(d, "TITLE", title);
    IupSetStrAttribute(d, "EXTFILTER", filter);
    IupSetAttributeHandle(d, "PARENTDIALOG", dlg);
    IupPopup(d, IUP_CENTERPARENT, IUP_CENTERPARENT);
    if (IupGetInt(d, "STATUS") >= 0) {
        n = IupGetInt(d, "MULTIVALUECOUNT");       /* the folder, then each file */
        if (n < 2)
            add_file(list, IupGetAttribute(d, "VALUE"));
        for (i = 1; i < n; i++) {
            char path[1200], dir[1000];
            size_t l;
            copystr(dir, sizeof dir, IupGetAttributeId(d, "MULTIVALUE", 0));
            l = strlen(dir);
            snprintf(path, sizeof path, "%s%s%s", dir, l && (dir[l - 1] == '/' || dir[l - 1] == '\\') ? "" : "/",
                     IupGetAttributeId(d, "MULTIVALUE", i));
            add_file(list, path);
        }
    }
    IupDestroy(d);
    if (!cJSON_GetArraySize(list)) {
        cJSON_Delete(list);
        return;
    }
    b = cJSON_CreateObject();
    cJSON_AddItemToObject(b, "files", list);
    cJSON_AddStringToObject(b, "vmu", to);
    r = post("/api/vmu/import", b);
    reload();
    if (!r) {
        IupMessage(title, "DreamDial didn't answer.");
        return;
    }
    if (cJSON_GetArraySize(cJSON_GetObjectItem(r, "errors"))) {
        char t[1500];
        size_t o = (size_t)snprintf(t, sizeof t, "Added %d. Couldn't add:\n",
                                    cJSON_GetArraySize(cJSON_GetObjectItem(r, "added")));
        cJSON_ArrayForEach(e, cJSON_GetObjectItem(r, "errors"))
            if (cJSON_IsString(e) && o < sizeof t)
                o += (size_t)snprintf(t + o, sizeof t - o, "%s\n", e->valuestring);
        IupMessage(title, t);
    }
    nv = cJSON_GetArrayItem(cJSON_GetObjectItem(r, "vmus"), 0);
    if (cJSON_IsString(nv))
        open_vmu(nv->valuestring);
    cJSON_Delete(r);
}

static int do_add(Ihandle *ih)
{
    char to[128];
    (void)ih;
    copystr(to, sizeof to, g_cur);
    import("Add saves", "Dreamcast saves|*.vms;*.vmi;*.dci;*.VMS;*.VMI;*.DCI|All files|*.*|", to);
    return IUP_DEFAULT;
}

static int do_add_vmu(Ihandle *ih)
{
    (void)ih;
    import("Add a whole VMU", "VMU files|*.bin;*.vmu;*.dcm;*.BIN;*.VMU;*.DCM|All files|*.*|", "");
    return IUP_DEFAULT;
}

/* ------------------------------------------------------------------ the VMUs themselves */

static CList g_shades;                  /* the colour picker in New / Edit */
static Ihandle *lbl_shade;

static void draw_shade(Ihandle *cv, int i, int x, int y, int w, int h, int sel)
{
    char path[80];
    (void)sel;
    art_path(COLOURS[i][0], path, sizeof path);
    pic_draw(cv, path, x + (w - dp(36)) / 2, y + (h - dp(50)) / 2, dp(36), dp(50));
}

static void pick_shade(int i)
{
    IupSetStrAttribute(lbl_shade, "TITLE", COLOURS[i][flat() ? 2 : 1]);
}

/* the form New and Edit share; 1 if OK was pressed */
static int vmu_form(const char *title, char *name, size_t n, int *colour, int *size)
{
    static const char *SIZES[] = {"200 blocks (fits any VMU)", "241 blocks (extra blocks unlocked)", "No limit"};
    static const int VALUES[] = {200, 241, 0};
    Ihandle *txt = IupText(NULL), *sz = droplist(SIZES, 3, NULL), *g, *box, *d, *cv;
    int ok, i;
    IupSetAttribute(txt, "NC", "24");
    IupSetAttribute(txt, "EXPAND", "HORIZONTAL");
    IupSetStrAttribute(txt, "VALUE", name);
    for (i = 0; i < 3; i++)
        if (VALUES[i] == *size)
            IupSetInt(sz, "VALUE", i + 1);
    IupSetAttribute(sz, "TIP", "This only limits what DreamDial keeps here; your real VMU isn't touched.");
    g = grid2(IupGridBox(IupLabel("Name:"), txt, IupLabel("Size:"), sz, IupLabel("Colour:"),
                         lbl_shade = IupLabel(""), NULL));
    IupSetAttribute(lbl_shade, "EXPAND", "HORIZONTAL");
    memset(&g_shades, 0, sizeof g_shades);
    g_shades.cell_h = dp(60);
    g_shades.min_w = dp(56);
    g_shades.draw = draw_shade;
    g_shades.pick = pick_shade;
    cv = clist_new(&g_shades, 5 * 56 + 10, 2 * 60 + 4);
    IupSetAttribute(cv, "SCROLLBAR", "NO");
    IupSetAttribute(cv, "EXPAND", "NO");
    box = IupVbox(g, cv, NULL);
    IupSetAttribute(box, "NGAP", "8");
    d = modal(title, box, "OK", "Cancel", NULL);
    g_shades.n = NCOLOURS;
    g_shades.sel = *colour;
    pick_shade(*colour);
    ok = modal_run(d) == 1;
    copystr(name, n, IupGetAttribute(txt, "VALUE"));
    *colour = g_shades.sel;
    i = IupGetInt(sz, "VALUE") - 1;
    *size = VALUES[i >= 0 && i < 3 ? i : 0];
    pics_canvas_gone(cv);
    IupDestroy(d);
    return ok;
}

static void vmu_change(const char *id, const char *name, int colour, int size)
{
    cJSON *b = cJSON_CreateObject(), *r;
    cJSON_AddStringToObject(b, "vmu", id);
    if (*name)
        cJSON_AddStringToObject(b, "name", name);
    cJSON_AddStringToObject(b, "colour", COLOURS[colour][0]);
    cJSON_AddNumberToObject(b, "size", size);
    r = post("/api/vmu/edit", b);
    if (!r || *jstr(r, "error"))
        IupMessage("VMU", r ? jstr(r, "error") : "DreamDial didn't answer.");
    else if (*jstr(r, "id") && !strcmp(g_cur, id))      /* a rename moves the folder, which is the id */
        copystr(g_cur, sizeof g_cur, jstr(r, "id"));
    cJSON_Delete(r);
    reload();
}

static int do_new(Ihandle *ih)
{
    char name[64], id[128];
    int n = nvmus() + 1, colour = 0, size = 200, i, taken;
    const cJSON *v;
    cJSON *b, *r;
    (void)ih;
    do {                                /* the first free "VMU n" and colour */
        snprintf(name, sizeof name, "VMU %d", n++);
        taken = 0;
        cJSON_ArrayForEach(v, vmus()) if (!strcmp(jstr(v, "name"), name)) taken = 1;
    } while (taken);
    for (i = NCOLOURS - 1; i >= 0; i--) {
        taken = 0;
        cJSON_ArrayForEach(v, vmus()) if (!strcmp(jstr(v, "colour"), COLOURS[i][0])) taken = 1;
        if (!taken)
            colour = i;
    }
    if (!vmu_form("New VMU", name, sizeof name, &colour, &size))
        return IUP_DEFAULT;
    b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "name", *name ? name : "VMU");
    cJSON_AddStringToObject(b, "colour", COLOURS[colour][0]);
    r = post("/api/vmu/new", b);
    copystr(id, sizeof id, jstr(r, "id"));
    if (!*id)
        IupMessage("New VMU", r && *jstr(r, "error") ? jstr(r, "error") : "DreamDial didn't answer.");
    cJSON_Delete(r);
    if (!*id)
        return IUP_DEFAULT;
    if (size != 200)
        vmu_change(id, "", colour, size);
    else
        reload();
    open_vmu(id);
    return IUP_DEFAULT;
}

static int do_edit(Ihandle *ih)
{
    const cJSON *v = *g_cur ? vmu_by_id(g_cur) : NULL;
    char name[64], id[128];
    int colour = 0, size, i;
    (void)ih;
    if (!v)
        return IUP_DEFAULT;
    copystr(id, sizeof id, g_cur);
    copystr(name, sizeof name, jstr(v, "name"));
    size = (int)jnum(v, "size");
    for (i = 0; i < NCOLOURS; i++)
        if (!strcmp(COLOURS[i][0], jstr(v, "colour")))
            colour = i;
    if (vmu_form("Edit VMU", name, sizeof name, &colour, &size))
        vmu_change(id, name, colour, size);
    return IUP_DEFAULT;
}

static int do_remove(Ihandle *ih)
{
    const cJSON *v = *g_cur ? vmu_by_id(g_cur) : NULL;
    char t[300];
    int n = cJSON_GetArraySize(cJSON_GetObjectItem(v, "saves"));
    cJSON *b, *r;
    (void)ih;
    if (!v)
        return IUP_DEFAULT;
    snprintf(t, sizeof t, n ? "Delete %s? Its saves move to Unsorted; nothing else is deleted."
                            : "Delete %s? It's empty.", jstr(v, "name"));
    b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "vmu", g_cur);
    if (IupAlarm("Delete VMU", t, "Delete VMU", "Cancel", NULL) != 1) {
        cJSON_Delete(b);
        return IUP_DEFAULT;
    }
    r = post("/api/vmu/remove", b);
    if (!jbool(r, "ok"))
        IupMessage("Delete VMU", r && *jstr(r, "error") ? jstr(r, "error") : "DreamDial didn't answer.");
    cJSON_Delete(r);
    reload();
    return IUP_DEFAULT;
}

static int do_image(Ihandle *ih)
{
    const cJSON *v = *g_cur ? vmu_by_id(g_cur) : NULL;
    char path[200], name[80], file[1100];
    (void)ih;
    if (!v)
        return IUP_DEFAULT;
    if (!cJSON_GetArraySize(cJSON_GetObjectItem(v, "saves")) || jnum(v, "blocks") > 241) {
        IupMessage("Save as a VMU file", jnum(v, "blocks") > 241
                   ? "A VMU file holds at most 241 blocks. Move some saves out first." : "This VMU is empty.");
        return IUP_DEFAULT;
    }
    snprintf(name, sizeof name, "%s.bin", jstr(v, "name"));
    snprintf(path, sizeof path, "/vmu/image/%s.bin", g_cur);
    if (ask_file("Save as a VMU file", name, file, sizeof file))
        save_file(path, file);
    return IUP_DEFAULT;
}

static int do_folder(Ihandle *ih)
{
    (void)ih;
    fetch("POST", "/api/vmu/folder", "_folder", NULL);
    return IUP_DEFAULT;
}

static int do_refresh(Ihandle *ih) { (void)ih; reload(); return IUP_DEFAULT; }

static int do_dead(Ihandle *ih)
{
    (void)ih;
    save_setting("vmu_dead_sites", cJSON_CreateBool(!jbool(g_settings, "vmu_dead_sites")));
    sync_settings();
    return IUP_DEFAULT;
}

static Ihandle *item(const char *title, Icallback cb, int on)
{
    Ihandle *i = IupItem(title, NULL);
    IupSetCallback(i, "ACTION", cb);
    IupSetAttribute(i, "ACTIVE", on ? "YES" : "NO");
    return i;
}

static void popup(Ihandle *menu)
{
    IupPopup(menu, IUP_MOUSEPOS, IUP_MOUSEPOS);
    IupDestroy(menu);
}

static void tile_menu(int i)
{
    int v = i < nvmus();
    popup(IupMenu(item("Edit...", (Icallback)do_edit, v), item("Add saves...", (Icallback)do_add, 1),
                  item("Save as a VMU file...", (Icallback)do_image, v), IupSeparator(),
                  item("Delete VMU...", (Icallback)do_remove, v), NULL));
}

static void save_menu(int i)
{
    (void)i;
    popup(IupMenu(item("Move or copy...", (Icallback)do_move, 1), item("Save on this PC...", (Icallback)do_get, 1),
                  IupSeparator(), item("Delete...", (Icallback)do_delete, 1), NULL));
}

static int do_more(Ihandle *ih)
{
    Ihandle *dead = item("In-game browser redirect (until hang-up)", (Icallback)do_dead, 1);
    int v = *g_cur != 0;
    (void)ih;
    IupSetAttribute(dead, "VALUE", jbool(g_settings, "vmu_dead_sites") ? "ON" : "OFF");
    popup(IupMenu(item("Add a whole VMU (.bin)...", (Icallback)do_add_vmu, 1),
                  item("Save this VMU as a file...", (Icallback)do_image, v),
                  item("Delete this VMU...", (Icallback)do_remove, v), IupSeparator(), dead, IupSeparator(),
                  item("Open the saves folder", (Icallback)do_folder, 1),
                  item("Refresh", (Icallback)do_refresh, 1), NULL));
    return IUP_DEFAULT;
}

/* ------------------------------------------------------------------ the tab */

void vmu_tidy(void)
{
    const char *url = g_running ? jstr(g_info, "vmu") : "";
    char t[400], name[120];
    size_t l;
    if (!strncmp(url, "http://", 7))
        url += 7;
    copystr(name, sizeof name, *url ? url : "vmu");
    l = strlen(name);
    if (l && name[l - 1] == '/')
        name[l - 1] = 0;
    if (jbool(g_settings, "vmu_dead_sites"))
        copystr(t, sizeof t, "In-game browser redirect is on until hang-up: links in a game's browser open VMU Cloud.");
    else
        snprintf(t, sizeof t, "%s http://%s (or just %s) in your Dreamcast's browser.",
                 g_running ? "Ready: open" : "Press Start, then open", name, name);
    {
        const cJSON *bad = cJSON_GetObjectItem(g_vmu, "unreadable");
        if (cJSON_GetArraySize(bad) > 0) {      /* comes before how to open the page */
            const cJSON *first = cJSON_GetArrayItem(bad, 0);
            int more = cJSON_GetArraySize(bad) - 1;
            snprintf(t, sizeof t, more ? "\xe2\x9a\xa0 %.300s (and %d more)" : "\xe2\x9a\xa0 %.300s",
                     cJSON_IsString(first) ? first->valuestring : "Some saves can't be read", more);
        }
    }
    IupSetStrAttribute(lbl_hint, "TITLE", t);
}

void vmu_sync(void)
{
    vmu_tidy();
    IupUpdate(g_tiles.cv);              /* the picture style may have changed */
}

int vmu_message(const char *type, const cJSON *m)
{
    if (!strcmp(type, "vmu")) {
        fetch("GET", "/api/vmu", "_vmu", NULL);
    } else if (!strcmp(type, "_vmu")) {
        const cJSON *d = cJSON_GetObjectItem(m, "data");
        if (d && cJSON_IsArray(cJSON_GetObjectItem(d, "vmus"))) {
            load(cJSON_Duplicate(d, 1));
        } else {
            g_saves.empty = "Couldn't read the saves folder.";
            IupUpdate(g_saves.cv);
        }
    } else {
        return 0;
    }
    return 1;
}

Ihandle *build_vmu_tab(void)
{
    Ihandle *left, *right, *body, *row1, *row2;
    lbl_hint = IupLabel("");
    IupSetAttribute(lbl_hint, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_hint, "ELLIPSIS", "YES");
    IupSetAttribute(lbl_hint, "FONTSTYLE", "Bold");
    IupSetInt(lbl_hint, "FONTSIZE", IupGetInt(lbl_hint, "FONTSIZE") * 6 / 5);
    lbl_title = IupLabel("Loading saves...");
    IupSetAttribute(lbl_title, "EXPAND", "HORIZONTAL");
    IupSetAttribute(lbl_title, "ELLIPSIS", "YES");
    IupSetAttribute(lbl_title, "FONTSTYLE", "Bold");

    g_tiles.cell_h = dp(88) + 2 * g_line;
    g_tiles.min_w = dp(78);
    g_tiles.draw = draw_tile;
    g_tiles.pick = pick_tile;
    g_tiles.menu = tile_menu;
    clist_new(&g_tiles, 256, 120);
    IupSetAttribute(g_tiles.cv, "EXPAND", "VERTICAL");
    g_saves.cell_h = 2 * g_line + dp(12);
    g_saves.draw = draw_save;
    g_saves.pick = pick_save;
    g_saves.menu = save_menu;
    clist_new(&g_saves, 260, 120);

    btn_edit = button("Edit...", (Icallback)do_edit);
    IupSetAttribute(btn_edit, "TIP", "This VMU's name, colour and size.");
    btn_move = button("Move / copy...", (Icallback)do_move);
    btn_get = button("Save on PC...", (Icallback)do_get);
    btn_del = button("Delete...", (Icallback)do_delete);
    row1 = IupHbox(button("New...", (Icallback)do_new), btn_edit, button("More...", (Icallback)do_more), NULL);
    row2 = IupHbox(button("Add...", (Icallback)do_add), IupFill(), btn_move, btn_get, btn_del, NULL);
    IupSetAttribute(IupGetChild(row2, 0), "TIP", "Add save files (.vms + .vmi, or .dci) to this VMU.");
    IupSetAttribute(row1, "NGAP", "4");
    IupSetAttribute(row2, "NGAP", "4");
    left = IupVbox(g_tiles.cv, row1, NULL);
    right = IupVbox(lbl_title, g_saves.cv, row2, NULL);
    IupSetAttribute(left, "NGAP", "5");
    IupSetAttribute(right, "NGAP", "5");
    body = IupHbox(left, right, NULL);
    IupSetAttribute(body, "NGAP", "8");
    g_saves.empty = "Loading...";
    return page(IupVbox(lbl_hint, body, NULL));
}
