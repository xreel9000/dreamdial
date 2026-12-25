/* SPDX-License-Identifier: MPL-2.0 */
/* vmu_page.c - the Dreamcast's side: the pages its web browser sees
 * (dreamdial_vmu.py's dc_*, byte for byte) and the HTTP server they come from. See vmu.h. */
#define _POSIX_C_SOURCE 200809L

#include "vmu.h"
#include "vmu_internal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../app/log.h"
#include "vmu_pics.h"
#include "../platform/plat.h"

#define MAX_HEADER 16384
#define MAX_BODY (1024 * 1024)
#define PAGE_BG 0xF0FFFFL
static const char HTML_MIME[] = "text/html; charset=Shift_JIS";

/* ------------------------------------------------------------ the page */


/* one table per save (dreamdial_vmu.py's _dc_rows); returns the blocks used */
static unsigned dc_rows(const entry_t *e, size_t n, sb_t *rows)
{
    size_t i;
    unsigned used = 0;
    for (i = 0; i < n; i++) {
        const entry_t *x = &e[i];
        const vmu_time *w = &x->s.vmi.when;
        const char *title = x->in.longd[0] ? x->in.longd : x->in.shortd[0] ? x->in.shortd : x->s.vmi.vmu_name;
        const char *kind = vmu_is_icondata(x->s.vmi.vmu_name) ? "ICON" : x->s.vmi.game ? "GAME" : "DATA";
        unsigned blocks = vmu_blocks_of(x->s.len);
        used += blocks;
        vmu_sb_printf(rows, "<table width='598' cellspacing='0' cellpadding='2' border='0'><tr%s>"
                  "<td width='68' align='center'>", i % 2 == 0 ? " bgcolor='#eeeeee'" : "");
        if (x->in.nframes)
            vmu_sb_printf(rows, "<a href='/dl/%s.VMI'><img src='/icon/%s.gif' width='64' height='64' alt='' border='0'></a>",
                      x->s.id, x->s.id);   /* like dreamcast-cloud-vmu: a plain link to the .VMI */
        else
            vmu_sb_puts(rows, "&nbsp;");
        vmu_sb_puts(rows, "</td><td><table width='100%' cellspacing='0' cellpadding='0' border='0'><tr><td>");
        vmu_sb_esc(rows, title);
        vmu_sb_printf(rows, " <font size='2' color='#666666'>%s</font></td></tr><tr><td><strong>", kind);
        vmu_sb_esc(rows, x->s.vmi.vmu_name);
        vmu_sb_puts(rows, "</strong> <font size='2'>");
        vmu_sb_esc(rows, x->in.shortd);
        vmu_sb_printf(rows, "</font></td></tr><tr><td><font size='2'>%04d-%02d-%02d %02d:%02d (%s) &nbsp; %u block%s</font>"
                  "</td></tr></table></td><td width='110' align='right'>"
                  "<form><input type='button' value='Save to VMU' onclick='window.location.href=\"/dl/%s.VMI\"'></form>"
                  "<form method='get' action='/delete'><input type='hidden' name='f' value='%s'>"
                  "<input type='submit' value='Delete'></form></td></tr></table>",
                  w->year, w->month, w->day, w->hour, w->minute, VMU_WEEKDAYS[vmu_weekday(w->year, w->month, w->day)],
                  blocks, blocks == 1 ? "" : "s", x->s.id, x->s.id);
    }
    return used;
}

/* ---- the pages (dreamdial_vmu.py's dc_*; byte for byte the same) ---- */

static const char *const COLOURS[] = { "white", "red", "blue", "green", "yellow", "black", "crystal", "smoke", "aqua", "rose" };
static const char *const COLOUR_LABELS[] = { "White", "Red", "Blue", "Green", "Yellow", "Black", "Clear", "Smoke", "Aqua", "Pink" };
#define N_COLOURS 10

static const char DC_HEAD[] = "<html><head><meta http-equiv='Content-Type' content='text/html; charset=Shift_JIS'>"
                              "<title>DreamDial VMU Cloud</title></head>"
                              "<body bgcolor='#f0ffff' text='#000000' link='#0000cc' vlink='#0000cc'><center>";
static const char DC_TAIL[] = "</center></body></html>";

static void sb_pl(sb_t *b, unsigned n, const char *word)
{
    vmu_sb_printf(b, "%u %s%s", n, word, n == 1 ? "" : "s");
}

/* a storage bar made of table cells (no images) */
static void dc_meter(sb_t *b, unsigned used, unsigned size, unsigned width, unsigned height)
{
    unsigned fill;
    const char *colour;
    if (!size) {
        vmu_sb_printf(b, "<table width='%u' cellspacing='0' cellpadding='0' border='0'><tr>"
                  "<td bgcolor='#9a978f' height='%u'></td></tr></table>", width, height);
        return;
    }
    fill = (2 * width * used + size) / (2 * size);
    if (fill > width)
        fill = width;
    colour = used >= size ? "#d8232c" : used * 100 > size * 85 ? "#e0a800" : "#2fa84f";
    vmu_sb_printf(b, "<table width='%u' cellspacing='0' cellpadding='0' border='0'><tr>", width);
    if (fill)
        vmu_sb_printf(b, "<td width='%u' bgcolor='%s' height='%u'></td>", fill, colour, height);
    if (width - fill)
        vmu_sb_printf(b, "<td width='%u' bgcolor='#cfcfcf' height='%u'></td>", width - fill, height);
    vmu_sb_puts(b, "</tr></table>");
}

static void dc_message_box(sb_t *b, const char *msg)
{
    if (!msg || !msg[0])
        return;
    vmu_sb_puts(b, "<table width='598' cellpadding='4'><tr><td bgcolor='#ffffcc'>");
    vmu_sb_esc(b, msg);
    vmu_sb_puts(b, "</td></tr></table>");
}

static void dc_upload_form(sb_t *b, const vmu_folder *v, size_t nv, const char *to, int whole_link)
{
    vmu_sb_puts(b, "<table width='598' bgcolor='#dcdcdc' cellspacing='4' cellpadding='4'><tr><td>"
            "<form method='post' action='/upload' enctype='multipart/form-data'>"
            "<b>Back up a save:</b> <input type='vmfile' name='vmFile'>");
    /* no drop-down: the Dreamcast's browser sends the preselected item whatever
     * you pick. A VMU's own page backs up into it; the main page into Unsorted. */
    (void)v;
    if (to[0])
        vmu_sb_printf(b, "<input type='hidden' name='to' value='%s'>", to);
    vmu_sb_puts(b, " <input type='submit' value='Upload to PC'></form>");
    if (nv && whole_link)
        vmu_sb_puts(b, "<font size='2'>This goes to Unsorted. To back up into a VMU, open it below first.</font><br>");
    if (whole_link)
        vmu_sb_puts(b, "<font size='2'><a href='/whole'>Make a new VMU</a> &nbsp;(then add your saves to it one at a time)</font>");
    vmu_sb_puts(b, "</td></tr></table><br>");
}

static void dc_blocks(sb_t *b, unsigned used, unsigned size)
{
    if (size)
        vmu_sb_printf(b, "%u / %u blocks", used, size);
    else
        vmu_sb_printf(b, "%u blocks, no limit", used);
}

/* the note after an upload or a delete (dreamdial_vmu.py's dc_message) */
static void dc_message(const char *code, const char *save_in, const char *vmu_name, char *out, size_t cap)
{
    const char *save = "the save";
    size_t i, n = strlen(save_in);
    int ok = n >= 1 && n <= 12;
    for (i = 0; ok && i < n; i++)
        ok = (unsigned char)save_in[i] >= 0x20 && (unsigned char)save_in[i] <= 0x7E;
    if (ok)
        save = save_in;
    out[0] = 0;
    if (!strcmp(code, "ok")) {
        if (vmu_name[0])
            snprintf(out, cap, "Backed up %s to %s.", save, vmu_name);
        else
            snprintf(out, cap, "Backed up %s.", save);
    } else if (!strcmp(code, "same")) {
        snprintf(out, cap, "%s is already here and unchanged: skipped.", save);
    } else if (!strcmp(code, "name")) {
        snprintf(out, cap, "%s already has a save named %s, so this one went to Unsorted.", vmu_name, save);
    } else if (!strcmp(code, "game")) {
        snprintf(out, cap, "%s already has a mini-game, so this one went to Unsorted.", vmu_name);
    } else if (!strcmp(code, "full")) {
        snprintf(out, cap, "%s doesn't have room for %s, so it went to Unsorted.", vmu_name, save);
    } else if (!strcmp(code, "gone")) {
        snprintf(out, cap, "That VMU is gone, so %s went to Unsorted.", save);
    } else if (!strcmp(code, "del")) {
        snprintf(out, cap, "Deleted.");
    } else if (!strcmp(code, "nodel")) {
        snprintf(out, cap, "The save couldn't be deleted.");
    }
}


/* The two styles have their own addresses: the Dreamcast may keep pictures
 * (in RAM), and a switch in the app must show on the next page. */
static const char *pic_dir(void)
{
    return plat_vmu_2d() ? "/pic/2d/" : "/pic/";
}

/* the app's colour: orange, or blue like PAL Dreamcasts */
static const char *accent(void)
{
    return plat_vmu_blue() ? "#2f6fd0" : "#f0661c";
}

static void dc_logo(sb_t *b)
{
    vmu_sb_printf(b, "<font size='6'><b>Dream<font color='%s'>Dial</font> VMU Cloud</b></font><br>", accent());
}

/* 2D has no clear ones: orange and purple take their two places, as in the app */
static const char *colour_label(int c)
{
    if (plat_vmu_2d() && !strcmp(COLOURS[c], "crystal"))
        return "Orange";
    if (plat_vmu_2d() && !strcmp(COLOURS[c], "smoke"))
        return "Purple";
    return COLOUR_LABELS[c];
}

/* the home page: VMU pictures (or, with no VMUs yet, the saves themselves) */
static void dc_page(const vmu_store *st, const char *message, sb_t *b)
{
    size_t nv = 0, nu = 0, total = 0, i;
    vmu_folder *vmus = vmu_list_vmus(st, &nv);
    entry_t *loose = vmu_load_entries(st->dir, "", &nu, NULL);
    sb_t cells[1] = { { 0 } };
    unsigned cell = 0;

    vmu_sb_puts(b, DC_HEAD);
    if (!nv) {
        vmu_sb_puts(b, "<table width='598' cellpadding='4' cellspacing='0'><tr><td>");
        dc_logo(b);
        vmu_sb_puts(b, "<font size='2'>Saves kept on your PC: ");
        sb_pl(b, (unsigned)nu, "save");
        vmu_sb_puts(b, ".</font></td></tr></table>");
        dc_message_box(b, message);
        dc_upload_form(b, NULL, 0, "", 1);
        if (nu)
            dc_rows(loose, nu, b);
        else
            vmu_sb_puts(b, "<p>No saves yet. Upload one from your VMU above.</p>");
        vmu_sb_puts(b, DC_TAIL);
        vmu_free_entries(loose, nu);
        free(vmus);
        return;
    }
    for (i = 0; i < nv; i++) {
        size_t n;
        entry_t *e = vmu_folder_entries(st, vmus[i].id, &n, NULL);
        unsigned used = vmu_blocks_used(e, n);
        total += n;
        if (cell % 4 == 0)
            vmu_sb_puts(cells, "<tr align='center' valign='top'>");
        vmu_sb_printf(cells, "<td width='25%%'><a href='/v/%s'><img src='%s%s.gif' width='40' height='58' border='0' alt=''><br>",
                  vmus[i].id, pic_dir(), vmus[i].colour);
        vmu_sb_esc(cells, vmus[i].name);
        vmu_sb_puts(cells, "</a><center>");
        dc_meter(cells, used, vmus[i].size, 100, 6);
        vmu_sb_puts(cells, "</center><font size='2'>");
        if (n)
            sb_pl(cells, (unsigned)n, "save");
        else
            vmu_sb_puts(cells, "empty");
        vmu_sb_puts(cells, " &middot; ");
        dc_blocks(cells, used, vmus[i].size);
        vmu_sb_puts(cells, "</font></td>");
        if (cell % 4 == 3)
            vmu_sb_puts(cells, "</tr>");
        cell++;
        vmu_free_entries(e, n);
    }
    total += nu;
    if (cell % 4 == 0)
        vmu_sb_puts(cells, "<tr align='center' valign='top'>");
    vmu_sb_puts(cells, "<td width='25%'><a href='/v/'><img src='/pic/unsorted.gif' width='40' height='58' border='0' alt=''>"
            "<br>Unsorted</a><br><font size='2'>");
    if (nu)
        sb_pl(cells, (unsigned)nu, "save");
    else
        vmu_sb_puts(cells, "empty");
    vmu_sb_puts(cells, "</font></td></tr>");

    vmu_sb_puts(b, "<table width='598' cellpadding='4' cellspacing='0'><tr><td>");
    dc_logo(b);
    vmu_sb_puts(b, "<font size='2'>Saves kept on your PC: ");
    sb_pl(b, (unsigned)nv, "VMU");
    vmu_sb_puts(b, ", ");
    sb_pl(b, (unsigned)total, "save");
    vmu_sb_puts(b, ".</font></td></tr></table>");
    dc_message_box(b, message);
    dc_upload_form(b, vmus, nv, "", 1);
    vmu_sb_puts(b, "<table width='598' cellspacing='6' cellpadding='2'>");
    vmu_sb_put(b, cells->p, cells->len);
    if (cells->err)
        b->err = 1;
    vmu_sb_puts(b, "</table>");
    vmu_sb_puts(b, DC_TAIL);
    free(cells->p);
    vmu_free_entries(loose, nu);
    free(vmus);
}

/* one VMU's saves (vmu "" = Unsorted); -1 if that VMU is gone */
static int dc_vmu_page(const vmu_store *st, const char *vmu, const char *code, const char *save, sb_t *b)
{
    size_t nv = 0, n = 0, i;
    vmu_folder *vmus = vmu_list_vmus(st, &nv), meta;
    entry_t *e;
    unsigned used;
    char msg[200];
    int first = 1;

    if (!nv) {
        free(vmus);
        dc_message(code, save, "", msg, sizeof msg);
        dc_page(st, msg, b);
        return 0;
    }
    if (vmu[0] && vmu_read_folder(st, vmu, &meta) < 0) {
        free(vmus);
        return -1;
    }
    e = vmu_folder_entries(st, vmu, &n, NULL);
    used = vmu_blocks_used(e, n);
    vmu_sb_puts(b, DC_HEAD);
    vmu_sb_puts(b, "<table width='598' cellpadding='4' cellspacing='0'><tr>");
    if (vmu[0]) {
        vmu_sb_printf(b, "<td width='52'><img src='%s%s.gif' width='40' height='58' alt=''></td><td><font size='5'><b>",
                      pic_dir(), meta.colour);
        vmu_sb_esc(b, meta.name);
        vmu_sb_puts(b, "</b></font><br>");
        dc_meter(b, used, meta.size, 260, 8);
        vmu_sb_puts(b, "<font size='2'>");
        sb_pl(b, (unsigned)n, "save");
        if (meta.size) {
            vmu_sb_printf(b, ", %u of %u blocks used", used, meta.size);
        } else {
            vmu_sb_puts(b, ", ");
            sb_pl(b, used, "block");
            vmu_sb_puts(b, ", no limit");
        }
        vmu_sb_puts(b, "</font></td>");
    } else {
        vmu_sb_puts(b, "<td width='52'><img src='/pic/unsorted.gif' width='40' height='58' alt=''></td>"
                "<td><font size='5'><b>Unsorted</b></font><br><font size='2'>");
        sb_pl(b, (unsigned)n, "save");
        vmu_sb_puts(b, " that aren't in any VMU</font></td>");
    }
    vmu_sb_puts(b, "<td align='right' valign='top'><a href='/'>&lt; All VMUs</a></td></tr></table>");
    dc_message(code, save, vmu[0] ? meta.name : "", msg, sizeof msg);
    dc_message_box(b, msg);
    dc_upload_form(b, vmus, nv, vmu, 0);
    if (n)
        dc_rows(e, n, b);
    else
        vmu_sb_puts(b, "<p>No saves here yet.</p>");
    vmu_sb_puts(b, "<br><table width='598'><tr><td><font size='2'>Other VMUs: ");
    for (i = 0; i < nv; i++) {
        if (!strcmp(vmus[i].id, vmu))
            continue;
        vmu_sb_printf(b, "%s<a href='/v/%s'>", first ? "" : " | ", vmus[i].id);
        vmu_sb_esc(b, vmus[i].name);
        vmu_sb_puts(b, "</a>");
        first = 0;
    }
    if (vmu[0])
        vmu_sb_printf(b, "%s<a href='/v/'>Unsorted</a>", first ? "" : " | ");
    vmu_sb_puts(b, "</font></td></tr></table>");
    vmu_sb_puts(b, DC_TAIL);
    vmu_free_entries(e, n);
    free(vmus);
    return 0;
}

/* make a new VMU, step 1: colour and name. No drop-downs or radio buttons (the
 * Dreamcast's browser sends the preselected one): the colour is picked with
 * links (?c=). */
static void dc_whole_start(const vmu_store *st, const char *message, const char *want, sb_t *b)
{
    size_t nv = 0, i, c;
    vmu_folder *vmus = vmu_list_vmus(st, &nv);
    const char *pick = COLOURS[0];
    char free_name[24];
    unsigned n;
    for (c = 0; c < N_COLOURS; c++) {
        int taken = 0;
        for (i = 0; i < nv && !taken; i++)
            taken = !strcmp(vmus[i].colour, COLOURS[c]);
        if (!taken) {
            pick = COLOURS[c];
            break;
        }
    }
    for (c = 0; want && c < N_COLOURS; c++)
        if (!strcmp(want, COLOURS[c]))
            pick = COLOURS[c];
    /* 'VMU n': n = count + 1, moved up past names in use (after a delete, count + 1 can be taken) */
    for (n = (unsigned)nv + 1;; n++) {
        int used = 0;
        snprintf(free_name, sizeof free_name, "VMU %u", n);
        for (i = 0; i < nv && !used; i++)
            used = !vmu_strcasecmp_ascii(vmus[i].name, free_name);
        if (!used)
            break;
    }
    vmu_sb_puts(b, DC_HEAD);
    vmu_sb_puts(b, "<table width='598' cellpadding='4' cellspacing='0'><tr><td><font size='5'><b>Make a new VMU</b></font><br>"
            "<font size='2'>Pick its colour and name, then add your saves to it one at a time.</font></td>"
            "<td align='right' valign='top'><a href='/'>&lt; Cancel</a></td></tr></table>");
    dc_message_box(b, message);
    vmu_sb_puts(b, "<table width='598' bgcolor='#dcdcdc' cellspacing='0' cellpadding='8'>"
            "<tr><td><b>Its colour</b> <font size='2'>(click one):</font>"
            "<table cellspacing='2' cellpadding='3'><tr align='center'>");
    for (c = 0; c < N_COLOURS; c++)
        vmu_sb_printf(b, "<td%s%s%s><a href='/whole?c=%s'><img src='%s%s.gif' width='28' height='41' border='0' alt=''></a>"
                  "<br><font size='1'>%s</font></td>",
                  COLOURS[c] == pick ? " bgcolor='" : "", COLOURS[c] == pick ? accent() : "",
                  COLOURS[c] == pick ? "'" : "", COLOURS[c], pic_dir(), COLOURS[c],
                  colour_label(c));
    vmu_sb_printf(b, "</tr></table><form method='post' action='/whole'><input type='hidden' name='mode' value='new'>"
              "<input type='hidden' name='colour' value='%s'>"
              "Name: <input type='text' name='name' value='%s' size='20' maxlength='24'> "
              "<input type='submit' value='Create VMU'></form></td></tr>", pick, free_name);
    vmu_sb_puts(b, "</table><br>"
            "<table width='598'><tr><td><font size='2'>New VMUs hold 200 blocks, like a real one. You can change that, "
            "the name and colour later in DreamDial on the PC.</font></td></tr></table>");
    vmu_sb_puts(b, DC_TAIL);
    free(vmus);
}

/* A save from the Dreamcast into VMU to ("" = Unsorted). Never overwrites: a name
 * clash, a full VMU or a second mini-game puts it in Unsorted instead (dc_upload).
 * code gets ok/same/name/game/full/gone; id the stored save ("" when skipped). */
static int dc_upload(vmu_store *st, const vmu_save *s, const char *to, char *code, char *id, size_t idcap)
{
    char name[13], stem[VMU_MAX_STEM + 1];
    const char *where = "";
    size_t i;
    snprintf(code, 8, "ok");
    id[0] = 0;
    for (i = 0; i < 12 && s->vmu_name[i]; i++)
        name[i] = (s->vmu_name[i] >= 0x20 && s->vmu_name[i] < 0x7F) ? s->vmu_name[i] : '_';
    name[i] = 0;
    if (!i)
        strcpy(name, "SAVE");
    if (to[0]) {
        vmu_folder meta;
        if (vmu_read_folder(st, to, &meta) < 0) {
            snprintf(code, 8, "gone");
        } else {
            size_t n = 0, k;
            entry_t *e = vmu_folder_entries(st, to, &n, NULL);
            int found = -1, game = 0;
            for (k = 0; k < n; k++) {
                if (found < 0 && !strcmp(e[k].s.vmi.vmu_name, name))
                    found = (int)k;
                if (e[k].s.vmi.game && !vmu_is_icondata(e[k].s.vmi.vmu_name))
                    game = 1;
            }
            if (found >= 0) {
                if (e[found].s.len == s->len && !memcmp(e[found].s.vms, s->vms, s->len)) {
                    vmu_free_entries(e, n);
                    snprintf(code, 8, "same");
                    return 0;
                }
                snprintf(code, 8, "name");
            } else if (s->game && game) {
                snprintf(code, 8, "game");
            } else if (meta.size && vmu_blocks_used(e, n) + vmu_blocks_of(s->len) > meta.size) {
                snprintf(code, 8, "full");
            }
            vmu_free_entries(e, n);
        }
        if (!strcmp(code, "ok"))
            where = to;
    }
    if (vmu_add_to(st, where, s, stem, sizeof stem) < 0)
        return -1;
    if (where[0])
        snprintf(id, idcap, "%s/%s", where, stem);
    else
        snprintf(id, idcap, "%s", stem);
    return 0;
}

/* percent-encode like Python's urllib.parse.quote(s, safe="") */
static void url_quote(const char *s, char *out, size_t cap)
{
    size_t k = 0;
    for (; *s && k + 4 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '_' || c == '.' || c == '-' || c == '~')
            out[k++] = (char)c;
        else
            k += (size_t)snprintf(out + k, cap - k, "%%%02X", c);
    }
    out[k] = 0;
}

static void dc_confirm_page(const vmu_store *st, const char *id, sb_t *b)
{
    loaded_t s;
    vms_info_t in;
    if (vmu_load_id(st, id, &s) < 0) {
        dc_page(st, "That save is gone.", b);
        return;
    }
    vmu_vms_info(s.vms, s.len, s.vmi.game, s.vmi.vmu_name, &in);
    vmu_sb_puts(b, "<html><head><meta http-equiv='Content-Type' content='text/html; charset=Shift_JIS'>"
            "<title>Delete save?</title></head><body bgcolor='#f0ffff'><center>"
            "<table width='598' cellpadding='8'><tr><td bgcolor='#dcdcdc' align='center'>"
            "<p>Delete <b>");
    vmu_sb_esc(b, in.longd[0] ? in.longd : in.shortd[0] ? in.shortd : s.vmi.vmu_name);
    vmu_sb_puts(b, "</b> (");
    vmu_sb_esc(b, s.vmi.vmu_name);
    vmu_sb_puts(b, ") from the PC?</p>"
            "<table><tr><td><form method='post' action='/delete'><input type='hidden' name='f' value='");
    vmu_sb_esc(b, id);
    vmu_sb_puts(b, "'><input type='submit' value='Delete'></form></td>"
            "<td><form method='get' action='/v/");
    {
        char vmu[VMU_MAX_STEM + 1], stem[VMU_MAX_STEM + 1];
        if (vmu_split_id(id, vmu, stem) == 0)
            vmu_sb_puts(b, vmu);
    }
    vmu_sb_puts(b, "'><input type='submit' value='Cancel'></form></td></tr></table>"
            "</td></tr></table></center></body></html>");
    vmu_unload(&s);
}

/* ------------------------------------------------------------- HTTP */

static int respond_ex(int code, const char *ctype, const uint8_t *body, size_t len, int head_only,
                      const char *location, int cache, uint8_t **reply, size_t *reply_len)
{
    const char *text = code == 200 ? "OK" : code == 302 ? "Found" : code == 400 ? "Bad Request" :
                       code == 404 ? "Not Found" : code == 501 ? "Not Implemented" : "Error";
    sb_t b = { 0 };
    vmu_sb_printf(&b, "HTTP/1.0 %d %s\r\nServer: DreamDial-VMU\r\nContent-Type: %s\r\nContent-Length: %u\r\n%s",
              code, text, ctype, (unsigned)len,
              cache ? "Cache-Control: max-age=86400\r\n"     /* the VMU pictures: quicker pages over dial-up */
                    : "Cache-Control: no-cache\r\nPragma: no-cache\r\n");
    if (location)
        vmu_sb_printf(&b, "Location: %s\r\n", location);
    vmu_sb_puts(&b, "\r\n");
    if (!head_only)
        vmu_sb_put(&b, body, len);
    if (b.err) {
        free(b.p);
        return -1;
    }
    *reply = b.p;
    *reply_len = b.len;
    return 1;
}

static int respond(int code, const char *ctype, const uint8_t *body, size_t len, int head_only,
                   const char *location, uint8_t **reply, size_t *reply_len)
{
    return respond_ex(code, ctype, body, len, head_only, location, 0, reply, reply_len);
}

static int respond_page(int code, sb_t *page, int head_only, uint8_t **reply, size_t *reply_len)
{
    int r = page->err ? -1 : respond(code, HTML_MIME, page->p, page->len, head_only, NULL, reply, reply_len);
    free(page->p);
    return r;
}

static int simple_page(const vmu_store *st, int code, const char *msg, int head_only,
                       uint8_t **reply, size_t *reply_len)
{
    sb_t p = { 0 };
    dc_page(st, msg, &p);
    return respond_page(code, &p, head_only, reply, reply_len);
}

static int redirect_to(const char *where, uint8_t **reply, size_t *reply_len)
{
    static const char body[] = "<a href='/'>Continue</a>";
    return respond(302, HTML_MIME, (const uint8_t *)body, sizeof body - 1, 0, where, reply, reply_len);
}

/* "/dl/STEM.VMI" or "/dl/VMUID/STEM.VMI" etc. (prefix compared without case, like the
 * Python regex); stem gets the save id */
static int match_file(const char *path, const char *prefix, const char *ext1, const char *ext2,
                      char *stem, char *ext)
{
    size_t pl = strlen(prefix), n = strlen(path), sl;
    const char *dot;
    if (n <= pl || !(dot = strrchr(path, '.')) || dot < path + pl)
        return 0;
    {
        char pre[16];
        if (pl >= sizeof pre)
            return 0;
        memcpy(pre, path, pl);
        pre[pl] = 0;
        if (!vmu_ieq(pre, prefix))
            return 0;
    }
    sl = (size_t)(dot - path) - pl;
    if (sl < 1 || sl > 2 * VMU_MAX_STEM + 1)
        return 0;
    memcpy(stem, path + pl, sl);
    stem[sl] = 0;
    {
        char v[VMU_MAX_STEM + 1], s2[VMU_MAX_STEM + 1];
        if (vmu_split_id(stem, v, s2) < 0)
            return 0;
    }
    if (vmu_ieq(dot + 1, ext1))
        snprintf(ext, 4, "%s", ext1);
    else if (ext2 && vmu_ieq(dot + 1, ext2))
        snprintf(ext, 4, "%s", ext2);
    else
        return 0;
    return 1;
}

static int header_value(const char *hdrs, const char *name, char *out, size_t cap)
{
    const char *p = hdrs;
    size_t nl = strlen(name);
    out[0] = 0;
    while (p && *p) {
        const char *e = strchr(p, '\n');
        size_t ll = e ? (size_t)(e - p) : strlen(p);
        if (ll > nl && p[nl] == ':') {
            char h[64];
            if (nl < sizeof h) {
                memcpy(h, p, nl);
                h[nl] = 0;
                if (vmu_ieq(h, name)) {
                    size_t s = nl + 1, k = 0;
                    while (s < ll && (p[s] == ' ' || p[s] == '\t'))
                        s++;
                    while (s < ll && p[s] != '\r' && k + 1 < cap)
                        out[k++] = p[s++];
                    out[k] = 0;
                    return 1;
                }
            }
        }
        p = e ? e + 1 : NULL;
    }
    return 0;
}

/* letters, digits, _ and - only (any length; "" too) */
static int id_chars(const char *s)
{
    for (; *s; s++)
        if (!(isalnum((unsigned char)*s) || *s == '_' || *s == '-'))
            return 0;
    return 1;
}

/* one form field, multipart or urlencoded, as text ("" when missing) */
static void post_field(int multipart, const char *ctype, const uint8_t *body, size_t n, const char *key,
                       char *out, size_t cap)
{
    out[0] = 0;
    if (multipart) {
        const uint8_t *v = NULL;
        long vl = vmu_multipart_get(ctype, body, n, key, &v);
        if (vl > 0)
            snprintf(out, cap, "%.*s", (int)((size_t)vl < cap ? vl : (long)cap - 1), (const char *)v);
    } else {
        vmu_form_str(body, n, key, out, cap);
    }
}

int vmu_http(void *ctx, const uint8_t *req, size_t n, int eof, uint8_t **reply, size_t *reply_len)
{
    vmu_store *st = ctx;
    char hdrs[MAX_HEADER + 1], method[16], target[1024], path[1024], query[1024], value[256];
    size_t hend = 0, hlen, i;
    int head_only;

    /* the request header must be complete */
    for (i = 0; i + 1 < n && i < MAX_HEADER; i++) {
        if (req[i] == '\n' && req[i + 1] == '\n') {
            hlen = i + 1;
            hend = i + 2;
            break;
        }
        if (i + 3 < n && !memcmp(req + i, "\r\n\r\n", 4)) {
            hlen = i + 2;
            hend = i + 4;
            break;
        }
    }
    if (!hend)
        return (n >= MAX_HEADER || eof) ? -1 : 0;
    memcpy(hdrs, req, hlen);
    hdrs[hlen] = 0;
    for (i = 0; i < hlen; i++)
        if (!hdrs[i])
            hdrs[i] = ' ';
    if (sscanf(hdrs, "%15s %1023s", method, target) != 2)
        return -1;
    head_only = !strcmp(method, "HEAD");

    /* "http://vmu.local/x?y" or "/x?y" */
    {
        const char *t = target, *q;
        size_t pl;
        if (!strncmp(t, "http://", 7)) {
            t = strchr(t + 7, '/');
            if (!t)
                t = "/";
        }
        q = strchr(t, '?');
        pl = q ? (size_t)(q - t) : strlen(t);
        snprintf(path, sizeof path, "%.*s", (int)pl, t);
        snprintf(query, sizeof query, "%s", q ? q + 1 : "");
        if ((q = strchr(query, '#')) != NULL)
            query[q - query] = 0;
        if (strchr(path, '#'))
            *strchr(path, '#') = 0;
    }
    dpc_log(LOG_DEBUG, "VMU web: %s %s", method, target);

    if (!strcmp(method, "GET") || head_only) {
        char stem[2 * VMU_MAX_STEM + 2], ext[4], code[16], save[64], msg[200];
        vmu_form_str((const uint8_t *)query, strlen(query), "m", code, sizeof code);
        vmu_form_str((const uint8_t *)query, strlen(query), "s", save, sizeof save);
        if (!strcmp(path, "/") || !strcmp(path, "/index.html") || !strcmp(path, "/index.php")) {
            dc_message(code, save, "", msg, sizeof msg);
            return simple_page(st, 200, msg, head_only, reply, reply_len);
        }
        if (!strncmp(path, "/v/", 3) && id_chars(path + 3)) {
            sb_t p = { 0 };
            if (strlen(path + 3) > VMU_MAX_STEM || dc_vmu_page(st, path + 3, code, save, &p) < 0) {
                free(p.p);
                return simple_page(st, 404, "That VMU is gone.", head_only, reply, reply_len);
            }
            return respond_page(200, &p, head_only, reply, reply_len);
        }
        if (!strcmp(path, "/whole")) {
            sb_t p = { 0 };
            char want[16];
            vmu_form_str((const uint8_t *)query, strlen(query), "v", value, sizeof value);
            vmu_form_str((const uint8_t *)query, strlen(query), "c", want, sizeof want);
            if (!value[0])
                dc_whole_start(st, "", want, &p);
            else if (!vmu_valid_stem(value) || dc_vmu_page(st, value, code, save, &p) < 0) {   /* old links */
                free(p.p);
                memset(&p, 0, sizeof p);
                dc_whole_start(st, "That VMU is gone.", NULL, &p);
            }
            return respond_page(200, &p, head_only, reply, reply_len);
        }
        if (!strncmp(path, "/pic/", 5) && strlen(path) < 40 && vmu_iends(path, ".gif") && !strcmp(path + strlen(path) - 4, ".gif")) {
            char name[44];
            int flat = !strncmp(path, "/pic/2d/", 8);
            size_t k, at = flat ? 8 : 5, nl = strlen(path) - at - 4, pre = flat ? 3 : 0;
            int ok = strlen(path) > at + 4;
            if (!ok)
                nl = 0;
            memcpy(name, "2d_", 3);
            memcpy(name + pre, path + at, nl);
            nl += pre;
            name[nl] = 0;
            for (k = pre; k < nl; k++)
                ok = ok && name[k] >= 'a' && name[k] <= 'z';
            for (k = 0; ok && k < sizeof VMU_PICS / sizeof VMU_PICS[0]; k++)
                if (!strcmp(VMU_PICS[k].name, name))
                    return respond_ex(200, "image/gif", VMU_PICS[k].gif, VMU_PICS[k].len, head_only, NULL, 1,
                                      reply, reply_len);
            if (ok)
                return respond(404, "image/gif", NULL, 0, head_only, NULL, reply, reply_len);
        }
        if (!strncmp(path, "/icon/", 6) && match_file(path, "/icon/", "gif", NULL, stem, ext) &&
            !strcmp(strrchr(path, '.'), ".gif")) {
            loaded_t s;
            uint8_t *gif = NULL;
            size_t gl = 0;
            int r;
            if (vmu_load_id(st, stem, &s) == 0) {
                gif = vmu_icon_gif(s.vms, s.len, s.vmi.game, s.vmi.vmu_name, 2, PAGE_BG, &gl);
                vmu_unload(&s);
            }
            if (!gif)
                return respond(404, "image/gif", NULL, 0, head_only, NULL, reply, reply_len);
            r = respond(200, "image/gif", gif, gl, head_only, NULL, reply, reply_len);
            free(gif);
            return r;
        }
        if (match_file(path, "/dl/", "VMI", "VMS", stem, ext) || match_file(path, "/uploads/", "VMI", "VMS", stem, ext)) {
            loaded_t s;
            int r;
            if (vmu_load_id(st, stem, &s) < 0)
                return simple_page(st, 404, "That save is gone.", head_only, reply, reply_len);
            dpc_log(LOG_INFO, "VMU: Dreamcast downloading %s.%s", s.id, ext);
            if (!strcmp(ext, "VMS"))
                r = respond(200, VMS_MIME, s.vms, s.len, head_only, NULL, reply, reply_len);
            else
                r = respond(200, VMI_MIME, s.vmi_raw, s.vmi_len, head_only, NULL, reply, reply_len);
            vmu_unload(&s);
            return r;
        }
        if (!strcmp(path, "/delete")) {
            sb_t p = { 0 };
            vmu_form_str((const uint8_t *)query, strlen(query), "f", value, sizeof value);
            dc_confirm_page(st, value, &p);
            return respond_page(200, &p, head_only, reply, reply_len);
        }
        /* any other page (a game's old home page sent here, a typo) opens the
         * home page; a missing picture or file stays a 404 */
        if (!vmu_iends(path, ".gif") && !vmu_iends(path, ".jpg") && !vmu_iends(path, ".jpeg") && !vmu_iends(path, ".png") &&
            !vmu_iends(path, ".vms") && !vmu_iends(path, ".vmi") && !vmu_iends(path, ".dci") && !vmu_iends(path, ".bin"))
            return simple_page(st, 200, "", head_only, reply, reply_len);
        return simple_page(st, 404, "Page not found.", head_only, reply, reply_len);
    }

    if (!strcmp(method, "POST")) {
        char ctype[256], clen[32];
        long length = 0;
        const uint8_t *body = req + hend;
        if (header_value(hdrs, "Content-Length", clen, sizeof clen))
            length = strtol(clen, NULL, 10);
        if (length <= 0 || length > MAX_BODY)
            return simple_page(st, 400, "Upload was empty or too large.", 0, reply, reply_len);
        if (n - hend < (size_t)length)
            return eof ? -1 : 0;
        header_value(hdrs, "Content-Type", ctype, sizeof ctype);
        {
            int multipart = !strncmp(ctype, "multipart/", 10) || !strncmp(ctype, "Multipart/", 10);
            if (!strcmp(path, "/upload") || !strcmp(path, "/upload.php")) {
                const uint8_t *payload = NULL;
                uint8_t *dec = NULL;
                long pl = -1;
                vmu_save sv;
                char err[160], to[VMU_MAX_STEM + 1], code[8], id[2 * VMU_MAX_STEM + 2], where[160], quoted[64], what[112];
                if (multipart) {
                    pl = vmu_multipart_get(ctype, body, (size_t)length, "vmFile", &payload);
                    if (pl < 0)
                        pl = vmu_multipart_get(ctype, body, (size_t)length, "vmfile", &payload);
                } else if ((dec = malloc((size_t)length + 1)) != NULL) {
                    pl = vmu_form_get(body, (size_t)length, "vmFile", dec, (size_t)length);
                    if (pl < 0)
                        pl = vmu_form_get(body, (size_t)length, "vmfile", dec, (size_t)length);
                    payload = dec;
                }
                if (pl < 0) {
                    pl = 0;
                    payload = (const uint8_t *)"";
                }
                post_field(multipart, ctype, body, (size_t)length, "to", to, sizeof to);
                vmu_by_id_or_name(st, to, sizeof to);
                if (vmu_decode_upload(payload, (size_t)pl, &sv, err, sizeof err) < 0 ||
                    (dc_upload(st, &sv, to, code, id, sizeof id) < 0 && snprintf(err, sizeof err, "could not write the save file") > 0)) {
                    char msg[200];
                    free(dec);
                    free(sv.vms);
                    dpc_log(LOG_WARN, "VMU: upload failed: %s", err);
                    snprintf(msg, sizeof msg, "Upload failed: %s", err);
                    return simple_page(st, 200, msg, 0, reply, reply_len);
                }
                free(dec);
                {
                    char name[13];
                    size_t k;
                    for (k = 0; k < 12 && sv.vmu_name[k]; k++)
                        name[k] = (sv.vmu_name[k] >= 0x20 && sv.vmu_name[k] < 0x7F) ? sv.vmu_name[k] : '_';
                    name[k] = 0;
                    url_quote(k ? name : "SAVE", quoted, sizeof quoted);
                }
                free(sv.vms);
                if (id[0] && st->on_change) {
                    snprintf(what, sizeof what, "uploaded %s", id);
                    st->on_change(st->ctx, what);
                }
                snprintf(where, sizeof where, "/v/%s?m=%s&s=%s", to, code, quoted);
                return redirect_to(where, reply, reply_len);
            }
            if (!strcmp(path, "/whole")) {
                char mode[16], vmu[64], name[256], colour[32], id[VMU_MAX_STEM + 16], where[96], what[96];
                vmu_folder meta;
                post_field(multipart, ctype, body, (size_t)length, "mode", mode, sizeof mode);
                post_field(multipart, ctype, body, (size_t)length, "vmu", vmu, sizeof vmu);
                vmu_by_id_or_name(st, vmu, sizeof vmu);
                if (!strcmp(mode, "old") && vmu[0] && vmu_read_folder(st, vmu, &meta) == 0) {
                    snprintf(where, sizeof where, "/v/%s", vmu);
                    return redirect_to(where, reply, reply_len);
                }
                post_field(multipart, ctype, body, (size_t)length, "name", name, sizeof name);
                post_field(multipart, ctype, body, (size_t)length, "colour", colour, sizeof colour);
                dpc_log(LOG_DEBUG, "VMU web: new VMU, colour '%s' from the form", colour);
                if (vmu_create_vmu(st, name, colour, id, sizeof id) < 0)
                    return simple_page(st, 200, "Couldn't make a VMU on the PC.", 0, reply, reply_len);
                if (st->on_change) {
                    snprintf(what, sizeof what, "new VMU %s", id);
                    st->on_change(st->ctx, what);
                }
                snprintf(where, sizeof where, "/v/%s", id);
                return redirect_to(where, reply, reply_len);
            }
            if (!strcmp(path, "/delete") || !strcmp(path, "/delete.php")) {
                const uint8_t *v = NULL;
                long vl;
                int gone;
                char stem[2 * VMU_MAX_STEM + 2] = "";
                if (multipart) {
                    vl = vmu_multipart_get(ctype, body, (size_t)length, "f", &v);
                    if (vl < 0)
                        vl = vmu_multipart_get(ctype, body, (size_t)length, "file", &v);
                    if (vl > 0 && (size_t)vl < sizeof stem)
                        snprintf(stem, sizeof stem, "%.*s", (int)vl, (const char *)v);
                } else if (vmu_form_str(body, (size_t)length, "f", stem, sizeof stem) < 0) {
                    vmu_form_str(body, (size_t)length, "file", stem, sizeof stem);
                }
                if ((gone = vmu_delete(st, stem)) != 0) {
                    char what[112];
                    dpc_log(LOG_INFO, "VMU: Dreamcast deleted %s", stem);
                    if (st->on_change) {
                        snprintf(what, sizeof what, "deleted %s", stem);
                        st->on_change(st->ctx, what);
                    }
                }
                {
                    char vmu[VMU_MAX_STEM + 1], s2[VMU_MAX_STEM + 1], where[64];
                    if (vmu_split_id(stem, vmu, s2) < 0)
                        vmu[0] = 0;
                    snprintf(where, sizeof where, "/v/%s?m=%s", vmu, gone ? "del" : "nodel");
                    return redirect_to(where, reply, reply_len);
                }
            }
        }
        return simple_page(st, 404, "Page not found.", 0, reply, reply_len);
    }
    {
        static const char msg[] = "Unsupported method";
        return respond(501, "text/plain", (const uint8_t *)msg, sizeof msg - 1, 0, NULL, reply, reply_len);
    }
}
