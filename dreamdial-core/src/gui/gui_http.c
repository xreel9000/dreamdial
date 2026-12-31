/* SPDX-License-Identifier: MPL-2.0 */
/* gui_http.c - dreamdial-gui's local web server and event loop. See gui.h.
 *
 * HTTP/1.0 like Python's BaseHTTPRequestHandler: one request per connection,
 * except /events (server-sent events), which stays open. Only 127.0.0.1, and
 * every request needs the token (X-Token header or ?t=) and a Host header
 * naming this PC (so another web site can't reach us through DNS rebinding). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "gui.h"
#include "../util/file.h"
#include "../modem/ata.h"
#include "../modem/modem.h"
#include "../services/vmu.h"
#include "../services/feeds.h"
#include "../services/feeds_util.h"
#include "../services/dcnow.h"
#include "../services/dcnow_site.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __linux__
#include <dirent.h>
#include <unistd.h>
#endif

#define MAX_HEAD (16 * 1024)
#define MAX_BODY (32u * 1024 * 1024)     /* VMU imports come as base64 JSON */
#define MAX_SSE_BACKLOG (4u * 1024 * 1024)
#define MAX_CONNS 64
#define USUAL_PORT 45656
#define KEEPALIVE_MS 10000
#define REQUEST_TIMEOUT_MS 30000

/* ------------------------------------------------------------------ */
/* mailbox: helper threads -> the event loop                           */
/* ------------------------------------------------------------------ */

typedef struct mail {
    int kind, code;
    unsigned gen;
    char *text;
    struct mail *next;
} mail;

static plat_mutex *g_mail_lock;
static mail *g_mail_head, *g_mail_tail;
static plat_sock g_wake[2] = {PLAT_BADSOCK, PLAT_BADSOCK};

void gui_mail_post(int kind, unsigned gen, int code, const char *text)
{
    mail *m;
    if (!g_mail_lock)
        return;
    m = calloc(1, sizeof *m);
    if (!m)
        return;
    m->kind = kind;
    m->gen = gen;
    m->code = code;
    if (text) {
        m->text = malloc(strlen(text) + 1);
        if (!m->text) {
            free(m);
            return;
        }
        strcpy(m->text, text);
    }
    plat_mutex_lock(g_mail_lock);
    if (g_mail_tail)
        g_mail_tail->next = m;
    else
        g_mail_head = m;
    g_mail_tail = m;
    plat_mutex_unlock(g_mail_lock);
    plat_send(g_wake[1], "x", 1);       /* full = a wake-up is already pending: fine */
}

static mail *take_mail(void)
{
    mail *m;
    plat_mutex_lock(g_mail_lock);
    m = g_mail_head;
    g_mail_head = g_mail_tail = NULL;
    plat_mutex_unlock(g_mail_lock);
    return m;
}

/* ------------------------------------------------------------------ */
/* connections                                                         */
/* ------------------------------------------------------------------ */

typedef struct conn {
    plat_sock s;
    char *in;
    size_t in_len, in_cap;
    jbuf out;
    size_t out_off;
    int sse;            /* an /events stream */
    int done;           /* close once out is sent */
    uint64_t since, last_out;
    uint64_t linger_until;  /* reply sent: reading what the client still sends, then close */
    unsigned job;           /* waiting for this slow request's reply (0 = none) */
    struct conn *next;
} conn;

struct gui_server {
    gui_server_config cfg;
    plat_sock ls;
    conn *conns;
    size_t nconns;
    int quit;
    void (*mail_fn)(void *ctx, int kind, unsigned gen, int code);
    void *mail_ctx;
    /* slow requests (the phone adapter) run on helper threads */
    unsigned next_job;
    uint64_t find_logged;       /* when a search for adapters was last logged */
    unsigned check_job;         /* the check after Start, 0 = none */
    uint64_t update_at;         /* when to look for a new version by ourselves, 0 = done */
    unsigned update_job;        /* the look that is out, 0 = none */
    int update_asked;           /* by the user, not at start */
    unsigned changing_ata;      /* the setup/undo job running, 0 = none */
    unsigned modem_job;         /* the setup's modem check running (it has the port open), 0 = none */
    int start_after;            /* Start was pressed during it: start once it's done */
    struct job_thread { unsigned id; plat_thread *t; int kind; } jobs[8];
};

int gui_authorized(const char *token, const char *got, const char *host)
{
    size_t i, n = strlen(token);
    unsigned diff = 0;
    char h[64];
    const char *colon;
    if (!got || strlen(got) != n)
        return 0;
    for (i = 0; i < n; i++)             /* constant time */
        diff |= (unsigned)(token[i] ^ got[i]);
    if (diff)
        return 0;
    if (!host)
        return 0;
    colon = strchr(host, ':');
    snprintf(h, sizeof h, "%.*s", (int)(colon ? (size_t)(colon - host) : strlen(host)), host);
    return !strcmp(h, "127.0.0.1") || !strcmp(h, "localhost");
}

static void conn_free(conn *c)
{
    plat_close(c->s);
    free(c->in);
    jb_free(&c->out);
    free(c);
}

static const char *status_text(int code)
{
    switch (code) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 501: return "Not Implemented";
    default: return "Error";
    }
}

static void respond_full(conn *c, int code, const char *ctype, const char *body, size_t len, const char *download,
                         int cache)
{
    jb_printf(&c->out, "HTTP/1.0 %d %s\r\nServer: dreamdial\r\nContent-Type: %s\r\nContent-Length: %lu\r\n"
                       "Cache-Control: %s\r\nX-Content-Type-Options: nosniff\r\n",
              code, status_text(code), ctype, (unsigned long)len, cache ? "private, max-age=3600" : "no-store");
    if (download)
        jb_printf(&c->out, "Content-Disposition: attachment; filename=\"%s\"\r\n", download);
    jb_puts(&c->out, "\r\n");
    jb_add(&c->out, body, len);
    c->done = 1;
}

static void respond(conn *c, int code, const char *ctype, const char *body, size_t len, const char *download)
{
    respond_full(c, code, ctype, body, len, download, 0);
}

static void respond_json(conn *c, int code, json *v)
{
    char *t = json_dump(v, 0);
    json_free(v);
    if (!t) {
        respond(c, 500, "application/json", "{\"error\":\"out of memory\"}", 25, NULL);
        return;
    }
    respond(c, code, "application/json", t, strlen(t), NULL);
    free(t);
}

static void respond_error(conn *c, int code, const char *msg)
{
    json *v = json_new(JSON_OBJ);
    json_set_str(v, "error", msg);
    respond_json(c, code, v);
}

/* ------------------------------------------------------------------ */
/* events                                                              */
/* ------------------------------------------------------------------ */

static void sse_send(gui_server *s, conn *c, const char *ev)
{
    if (c->out.len - c->out_off > MAX_SSE_BACKLOG) {
        c->done = 1;            /* the window stopped reading: drop it, it reconnects */
        c->out_off = c->out.len;
        return;
    }
    jb_puts(&c->out, "data: ");
    jb_puts(&c->out, ev);
    jb_puts(&c->out, "\n\n");
    c->last_out = plat_now_ms();
    (void)s;
}

void gui_emit(void *server, const char *ev)
{
    gui_server *s = server;
    conn *c;
    for (c = s->conns; c; c = c->next)
        if (c->sse && !c->done)
            sse_send(s, c, ev);
}

size_t gui_server_clients(const gui_server *s)
{
    size_t n = 0;
    const conn *c;
    for (c = s->conns; c; c = c->next)
        if (c->sse && !c->done)
            n++;
    return n;
}

static void start_events(gui_server *s, conn *c)
{
    json *snap = ctl_snapshot(s->cfg.ctl);
    char *t = json_dump(snap, 0);
    json_free(snap);
    jb_puts(&c->out, "HTTP/1.0 200 OK\r\nServer: dreamdial\r\nContent-Type: text/event-stream\r\n"
                     "Cache-Control: no-store\r\n\r\n");
    c->sse = 1;
    if (t)
        sse_send(s, c, t);
    free(t);
}

/* ------------------------------------------------------------------ */
/* routes                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    char method[8];
    char path[512];
    char query_t[64];
    char query_from[64], query_to[64];     /* /api/events?from=&to= */
    char token[64];
    char host[128];
    const char *body;
    size_t body_len;
} request;

enum { FEED_SYLVERANT, FEED_GAMES, FEED_EVENTS, FEED_PLAYERS, FEED_NEWS };
static void feed_route(gui_server *s, conn *c, int which, const request *r);

static void serve_logo(gui_server *s, conn *c)
{
    static const char *const names[][2] = {
        {"logo.svg", "image/svg+xml"}, {"logo.png", "image/png"}, {"logo.webp", "image/webp"}};
    size_t i;
    for (i = 0; i < 3; i++) {
        char path[GUI_PATH];
        size_t n;
        char *data;
        int k = snprintf(path, sizeof path, "%s%c%s", ctl_paths(s->cfg.ctl)->here, PLAT_DIRSEP, names[i][0]);
        if (k < 0 || (size_t)k >= sizeof path)
            continue;
        if ((data = file_read(path, 8 << 20, &n)) != NULL) {
            respond(c, 200, names[i][1], data, n, NULL);
            free(data);
            return;
        }
    }
    respond_error(c, 404, "no logo");
}

/* the XP package's emoji font (browser/NotoEmoji.ttf); 404 elsewhere */
static void serve_emoji_font(gui_server *s, conn *c)
{
    char path[GUI_PATH];
    size_t n;
    char *data;
    int k = snprintf(path, sizeof path, "%s%cbrowser%cNotoEmoji.ttf", ctl_paths(s->cfg.ctl)->here, PLAT_DIRSEP,
                     PLAT_DIRSEP);
    if (k > 0 && (size_t)k < sizeof path && (data = file_read(path, 16 << 20, &n)) != NULL) {
        respond(c, 200, "font/ttf", data, n, NULL);
        free(data);
        return;
    }
    respond_error(c, 404, "no emoji font");
}

static int starts_with(const char *s, const char *p)
{
    return strncmp(s, p, strlen(p)) == 0;
}

/* ------------------------------------------------------------------ */
/* the VMU tab (vmu.c does the work)                                   */
/* ------------------------------------------------------------------ */

static void vmu_store_of(gui_server *s, vmu_store *st)
{
    vmu_init(st, ctl_paths(s->cfg.ctl)->vmu_dir);
}

/* path = prefix + name + one of the extensions: name into out (ext index), -1 if not */
static int path_name(const char *path, const char *prefix, const char *const *exts, size_t nexts,
                     char *out, size_t cap)
{
    size_t pl = strlen(prefix), n = strlen(path), i;
    if (strncmp(path, prefix, pl))
        return -1;
    for (i = 0; i < nexts; i++) {
        size_t el = strlen(exts[i]);
        if (n > pl + el && !strcmp(path + n - el, exts[i]) && n - pl - el < cap) {
            memcpy(out, path + pl, n - pl - el);
            out[n - pl - el] = 0;
            return (int)i;
        }
    }
    return -1;
}

static void vmu_get(gui_server *s, conn *c, const char *path)
{
    static const char *const gif[] = {".gif"}, *const files[] = {".vms", ".vmi", ".dci"}, *const bin[] = {".bin"},
                      *const png[] = {".png"};
    /* the real set, then the flat (2D) set, which has orange and purple but no clear ones */
    static const char *const colours[] = {"white", "black", "crystal", "smoke", "blue", "aqua", "green", "yellow",
                                          "red", "rose", "flat-white", "flat-black", "flat-blue", "flat-aqua",
                                          "flat-green", "flat-yellow", "flat-red", "flat-rose", "flat-orange",
                                          "flat-purple"};
    char id[128], fname[64], err[160];
    const char *mime;
    vmu_store st;
    uint8_t *data;
    size_t len = 0, i;
    int k;
    vmu_store_of(s, &st);
    if (!strcmp(path, "/api/vmu")) {
        respond_json(c, 200, vmu_overview(&st));
    } else if (path_name(path, "/vmu-art/vmu-", png, 1, id, sizeof id) == 0) {
        for (i = 0; i < sizeof colours / sizeof colours[0]; i++)
            if (!strcmp(id, colours[i])) {
                char file[GUI_PATH];
                char *pic;
                int n = snprintf(file, sizeof file, "%s%cweb%cvmu%cvmu-%s.png", ctl_paths(s->cfg.ctl)->here,
                                 PLAT_DIRSEP, PLAT_DIRSEP, PLAT_DIRSEP, id);
                if (n > 0 && (size_t)n < sizeof file && (pic = file_read(file, 8 << 20, &len)) != NULL) {
                    respond_full(c, 200, "image/png", pic, len, NULL, 1);
                    free(pic);
                    return;
                }
            }
        respond_error(c, 404, "not found");
    } else if (path_name(path, "/vmu/icon/", gif, 1, id, sizeof id) == 0) {
        if ((data = vmu_icon(&st, id, &len)) != NULL) {
            respond(c, 200, "image/gif", (const char *)data, len, NULL);
            free(data);
        } else {
            respond_error(c, 404, "no icon");
        }
    } else if ((k = path_name(path, "/vmu/file/", files, 3, id, sizeof id)) >= 0) {
        if ((data = vmu_export(&st, id, files[k] + 1, fname, sizeof fname, &mime, &len)) != NULL) {
            respond(c, 200, mime, (const char *)data, len, fname);
            free(data);
        } else {
            respond_error(c, 404, "Couldn't read that save.");
        }
    } else if (path_name(path, "/vmu/image/", bin, 1, id, sizeof id) == 0) {
        if (!vmu_exists(&st, id)) {
            respond_error(c, 404, "no such VMU");
        } else if ((data = vmu_export_image(&st, id, fname, sizeof fname, err, sizeof err)) != NULL) {
            respond(c, 200, "application/octet-stream", (const char *)data, VMU_IMAGE_SIZE, fname);
            free(data);
        } else {
            char msg[200];
            snprintf(msg, sizeof msg, "The VMU file wasn't made: %s.", err);
            respond_error(c, 409, msg);
        }
    } else {
        respond_error(c, 404, "not found");
    }
}

/* base64 as Python's b64decode: characters outside the alphabet are skipped,
 * the padding has to be right. malloc'd, NULL if it isn't base64. */
static uint8_t *b64_decode(const char *in, size_t n, size_t *len)
{
    uint8_t *out = malloc(n / 4 * 3 + 3);
    size_t i, k = 0, got = 0, pads = 0;
    unsigned acc = 0;
    if (!out)
        return NULL;
    for (i = 0; i < n; i++) {
        int ch = (unsigned char)in[i], v;
        if (ch == '=') {
            pads++;
            continue;
        }
        v = ch >= 'A' && ch <= 'Z' ? ch - 'A' : ch >= 'a' && ch <= 'z' ? ch - 'a' + 26 :
            ch >= '0' && ch <= '9' ? ch - '0' + 52 : ch == '+' ? 62 : ch == '/' ? 63 : -1;
        if (v < 0)
            continue;
        if (pads)
            break;              /* data after the padding: Python stops there too */
        acc = (acc << 6) | (unsigned)v;
        if (++got % 4 == 0) {
            out[k++] = (uint8_t)(acc >> 16);
            out[k++] = (uint8_t)(acc >> 8);
            out[k++] = (uint8_t)acc;
            acc = 0;
        }
    }
    switch (got % 4) {
    case 0:
        break;
    case 2:
        if (pads < 2)
            goto bad;
        out[k++] = (uint8_t)(acc >> 4);
        break;
    case 3:
        if (pads < 1)
            goto bad;
        out[k++] = (uint8_t)(acc >> 10);
        out[k++] = (uint8_t)(acc >> 2);
        break;
    default:
        goto bad;
    }
    *len = k;
    return out;
bad:
    free(out);
    return NULL;
}

static void vmu_import_route(vmu_store *st, conn *c, const json *body)
{
    const json *list = json_get(body, "files");
    vmu_file *files = NULL;
    size_t n = 0, i;
    json *r;
    if (list && list->type == JSON_ARR && list->len)
        files = calloc(list->len, sizeof *files);
    for (i = 0; files && i < list->len; i++) {
        const json *f = &list->items[i], *name = json_get(f, "name"), *data = json_get(f, "data");
        size_t len;
        uint8_t *bytes;
        if (f->type != JSON_OBJ || !name || name->type != JSON_STR || !data || data->type != JSON_STR)
            continue;
        if (!(bytes = b64_decode(data->str, data->len, &len)))
            continue;
        files[n].name = name->str;
        files[n].data = bytes;
        files[n].len = len;
        n++;
    }
    r = vmu_import(st, files, n, json_get_str(body, "vmu", ""));
    for (i = 0; i < n; i++)
        free((void *)files[i].data);
    free(files);
    if (r)
        respond_json(c, 200, r);
    else
        respond_error(c, 500, "out of memory");
}

/* POST /api/vmu/... except folder; 0 if it isn't one of them */
static int vmu_post(gui_server *s, conn *c, const char *path, const json *body)
{
    vmu_store st;
    json *v;
    char id[128], err[160];
    vmu_store_of(s, &st);
    if (!strcmp(path, "/api/vmu/import")) {
        vmu_import_route(&st, c, body);
        return 1;
    }
    v = json_new(JSON_OBJ);
    if (!strcmp(path, "/api/vmu/delete")) {
        json_set_bool(v, "ok", vmu_delete(&st, json_get_str(body, "id", "")));
        if (!json_get_bool(v, "ok", 0))
            json_set_str(v, "error", "The save couldn't be deleted. It may be open in another program, or already gone.");
    } else if (!strcmp(path, "/api/vmu/new")) {
        if (vmu_create(&st, json_get_str(body, "name", ""), json_get_str(body, "colour", ""), id, sizeof id) == 0)
            json_set_str(v, "id", id);
        else
            json_set_str(v, "error", "Couldn't make the VMU's folder.");
    } else if (!strcmp(path, "/api/vmu/edit")) {
        const json *name = json_get(body, "name"), *colour = json_get(body, "colour"), *size = json_get(body, "size");
        long sz = VMU_SIZE_KEEP;
        if (size && size->type != JSON_NULL)
            sz = size->type == JSON_NUM && size->is_int && size->i >= 0 && size->i <= 1000 ? (long)size->i
                                                                                       : VMU_SIZE_BAD;
        if (vmu_edit(&st, json_get_str(body, "vmu", ""), name && name->type == JSON_STR ? name->str : NULL,
                     colour && colour->type != JSON_NULL ? (colour->type == JSON_STR ? colour->str : "") : NULL,
                     sz, id, sizeof id, err, sizeof err) == 0) {
            json_set_bool(v, "ok", 1);
            json_set_str(v, "id", id);
        } else
            json_set_str(v, "error", err);
    } else if (!strcmp(path, "/api/vmu/remove")) {
        json_set_bool(v, "ok", vmu_remove(&st, json_get_str(body, "vmu", ""), err, sizeof err) == 0);
        if (!json_get_bool(v, "ok", 0))
            json_set_str(v, "error", err);
    } else if (!strcmp(path, "/api/vmu/transfer")) {
        const json *mode = json_get(body, "mode");
        json_free(v);
        v = vmu_transfer(&st, json_get_str(body, "id", ""), json_get_str(body, "to", ""),
                         mode && mode->type == JSON_STR ? mode->str : NULL, json_get_bool(body, "replace", 0));
    } else {
        json_free(v);
        return 0;
    }
    if (v)
        respond_json(c, 200, v);
    else
        respond_error(c, 500, "out of memory");
    return 1;
}

/* 0 = this user may not open the modem (its port; the Apple USB Modem's USB node) */
static int modem_access(const plat_usb_modem *m)
{
#ifdef __linux__
    DIR *d;
    struct dirent *e;
    int ok = 1;
    if (m->port[0])
        return access(m->port, R_OK | W_OK) == 0;
    if (m->vid != 0x05ac || m->pid != 0x1401 || !(d = opendir("/sys/bus/usb/devices")))
        return 1;
    while ((e = readdir(d)) != NULL) {
        static const char *const KEYS[] = {"idVendor", "idProduct", "busnum", "devnum"};
        char p[512], *v[4];
        int i;
        for (i = 0; i < 4; i++) {
            snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/%s", e->d_name, KEYS[i]);
            v[i] = e->d_name[0] == '.' ? NULL : file_read(p, 64, NULL);
        }
        if (v[0] && v[1] && v[2] && v[3] && !strncmp(v[0], "05ac", 4) && !strncmp(v[1], "1401", 4)) {
            snprintf(p, sizeof p, "/dev/bus/usb/%03d/%03d", atoi(v[2]), atoi(v[3]));
            ok = access(p, R_OK | W_OK) == 0;
        }
        for (i = 0; i < 4; i++)
            free(v[i]);
    }
    closedir(d);
    return ok;
#else
    (void)m;
    return 1;
#endif
}

/* Settings > Modem: the modems the system sees (name, USB/PCI ID, port, bus) */
static json *modems_json(void)
{
    plat_usb_modem m[16];
    int n = plat_usb_modems(m, 16), i;
    json *v = json_new(JSON_OBJ), *list = json_new(JSON_ARR);
    for (i = 0; v && list && i < n; i++) {
        json *o;
        char id[16];
#ifdef _WIN32
        /* no SoftV90 on the Apple modem here: only listed when a driver makes it a hardware modem */
        if (m[i].vid == 0x05ac && m[i].pid == 0x1401 && !m[i].port[0])
            continue;
#endif
        if (!(o = json_new(JSON_OBJ)))
            break;
        snprintf(id, sizeof id, "%04X:%04X", m[i].vid, m[i].pid);
        json_set_str(o, "name", m[i].name);
        json_set_str(o, "id", id);
        json_set_str(o, "port", m[i].port);
        json_set_str(o, "bus", m[i].bus);
        json_set_bool(o, "driver", m[i].has_driver);
        json_set_bool(o, "access", modem_access(&m[i]));
        json_push(list, o);
    }
    if (v)
        json_set(v, "modems", list);
    else
        json_free(list);
    return v;
}

/* ---- the setup's modem check: does it answer, does it have voice mode ---- */

typedef struct {
    unsigned id;
    char port[256];
} modem_job;

static void modem_job_run(void *ctx)
{
    modem_job *j = ctx;
    modem_t *m = malloc(sizeof *m);
    json *r = json_new(JSON_OBJ);
    char *t;
    int voice = MODEM_FAIL;
    if (m && r) {
        modem_init(m, j->port, 1, MODEM_DIAL_TONE_DBM0);
        if (modem_open(m) != MODEM_OK) {
            json_set_bool(r, "opened", 0);
            json_set_str(r, "why", m->open_err);
        } else {
            json_set_bool(r, "opened", 1);
            voice = modem_supports_voice(m);
        }
        modem_close(m);
        json_set_bool(r, "answers", voice == 0 || voice == 1);
        json_set_bool(r, "voice", voice == 1);
    }
    t = m && r ? json_dump(r, 0) : NULL;
    json_free(r);
    free(m);
    gui_mail_post(MAIL_JOB_DONE, j->id, 0, t ? t : "{\"error\":\"out of memory\"}");
    free(t);
    free(j);
}

static int start_job(gui_server *s, conn *c, void (*fn)(void *), void *ctx, unsigned *id);

static void modem_check(gui_server *s, conn *c, const json *body)
{
    const char *port = json_get_str(body, "port", "");
    modem_job *j;
    if (ctl_running(s->cfg.ctl)) {
        respond_error(c, 200, "DreamDial is using the modem.");
        return;
    }
    if (s->modem_job) {
        respond_error(c, 200, "Still checking the modem, try again in a moment.");
        return;
    }
    if (!port[0] || strlen(port) >= sizeof j->port || !(j = calloc(1, sizeof *j))) {
        respond_error(c, 200, "No modem port.");
        return;
    }
    strcpy(j->port, port);
    if (start_job(s, c, modem_job_run, j, &j->id) < 0) {
        free(j);
        respond_error(c, 200, "Busy, try again in a moment.");
        return;
    }
    s->modem_job = s->next_job;     /* not j->id: the job may have ended and freed j */
}

/* the setup's photos (web/setup); one that isn't there is a 404 and the page shows none */
static void setup_photo(gui_server *s, conn *c, const char *path)
{
    static const char *const jpg[] = {".jpg"}, *const names[] = {"dreamcast", "ata", "usb", "apple", "inducer"};
    char id[32], file[GUI_PATH];
    size_t i, len;
    if (path_name(path, "/setup/", jpg, 1, id, sizeof id) == 0)
        for (i = 0; i < sizeof names / sizeof names[0]; i++)
            if (!strcmp(id, names[i])) {
                int n = snprintf(file, sizeof file, "%s%cweb%csetup%c%s.jpg", ctl_paths(s->cfg.ctl)->here,
                                 PLAT_DIRSEP, PLAT_DIRSEP, PLAT_DIRSEP, names[i]);
                char *pic = n > 0 && (size_t)n < sizeof file ? file_read(file, 8 << 20, &len) : NULL;
                if (pic) {
                    respond(c, 200, "image/jpeg", pic, len, NULL);
                    free(pic);
                    return;
                }
            }
    respond_error(c, 404, "not found");
}

/* the display's font (web/font), so it looks the same on every system */
static void mono_font(gui_server *s, conn *c, const char *path)
{
    char file[GUI_PATH];
    size_t len;
    int n = snprintf(file, sizeof file, "%s%cweb%cfont%c%s", ctl_paths(s->cfg.ctl)->here, PLAT_DIRSEP, PLAT_DIRSEP,
                     PLAT_DIRSEP, !strcmp(path, "/font/mono.woff2") ? "mono.woff2" : "mono-bold.woff2");
    char *data = n > 0 && (size_t)n < sizeof file ? file_read(file, 8 << 20, &len) : NULL;
    if (data)
        respond(c, 200, "font/woff2", data, len, NULL);
    else
        respond_error(c, 404, "no font");
    free(data);
}

/* ---- game covers: kept in data_dir/covers so they show offline and don't
 * reload from the web every start. A cover not saved yet is sent to its web
 * address and saved in the background for next time. ---- */

#define COVER_QUEUE 256
#define COVER_TRIED 1024
#define COVER_NONE_DAYS 7       /* a cover the site lacked is asked for again after a week */
static plat_mutex *g_cover_lock;
#define COVER_ID 128             /* "PSO", or "dcl/YYYY/MM/name.jpg" */
static char g_cover_q[COVER_QUEUE][COVER_ID], g_cover_tried[COVER_TRIED][COVER_ID], g_cover_dir[GUI_PATH];
static size_t g_cover_n, g_cover_ntried;
static int g_cover_busy;
static plat_thread *g_cover_thr;

/* players' pictures: the same queue ("avatar/HASH"), kept in memory until we quit */
#define AVATARS 512
static struct { char hash[33]; char *pic; size_t len; } g_avatars[AVATARS];     /* no pic: has none */
static size_t g_navatars;

static void avatar_load(const char *hash)
{
    char *pic;
    size_t len;
    int r = feeds_avatar(hash, &pic, &len);
    if (r < 0)
        return;
    plat_mutex_lock(g_cover_lock);
    if (g_navatars < AVATARS) {
        snprintf(g_avatars[g_navatars].hash, sizeof g_avatars[0].hash, "%.32s", hash);
        g_avatars[g_navatars].pic = pic;
        g_avatars[g_navatars++].len = len;
        pic = NULL;
    }
    plat_mutex_unlock(g_cover_lock);
    free(pic);
}

static void cover_main(void *ctx)
{
    char id[COVER_ID], dir[GUI_PATH];
    (void)ctx;
    for (;;) {
        plat_mutex_lock(g_cover_lock);
        if (!g_cover_n) {
            g_cover_busy = 0;
            plat_mutex_unlock(g_cover_lock);
            return;
        }
        memcpy(id, g_cover_q[--g_cover_n], sizeof id);
        memcpy(dir, g_cover_dir, sizeof dir);
        plat_mutex_unlock(g_cover_lock);
        if (starts_with(id, "avatar/"))
            avatar_load(id + 7);
        else
            feeds_save_cover(dir, id);
    }
}

/* once per id per run: one that failed isn't retried on every redraw */
static void cover_queue(const char *dir, const char id[COVER_ID])
{
    size_t i;
    int start = 0;
    if (!g_cover_lock)
        return;
    plat_mutex_lock(g_cover_lock);
    for (i = 0; i < g_cover_ntried; i++)
        if (!strcmp(g_cover_tried[i], id))
            break;
    if (i == g_cover_ntried && g_cover_ntried < COVER_TRIED && g_cover_n < COVER_QUEUE) {
        snprintf(g_cover_tried[g_cover_ntried++], sizeof g_cover_tried[0], "%s", id);
        snprintf(g_cover_q[g_cover_n++], sizeof g_cover_q[0], "%s", id);
        if (dir[0])         /* a player's picture has none: keep the folder of the covers still waiting */
            snprintf(g_cover_dir, sizeof g_cover_dir, "%s", dir);
        if (!g_cover_busy)
            start = g_cover_busy = 1;
    }
    plat_mutex_unlock(g_cover_lock);
    if (start) {
        if (g_cover_thr)
            plat_thread_join(g_cover_thr);      /* the last one has emptied the queue: it's ending */
        if (!(g_cover_thr = plat_thread_start(cover_main, NULL))) {
            plat_mutex_lock(g_cover_lock);
            g_cover_busy = 0;
            plat_mutex_unlock(g_cover_lock);
        }
    }
}

static void cover_get(gui_server *s, conn *c, const char *path)
{
    static const char *const jpg[] = {".jpg"};
    char id[COVER_ID], dir[GUI_PATH], file[GUI_PATH + 160], url[256];
    char *pic;
    size_t len = 0;
    int64_t t;
    int n;
    if (starts_with(path, "/cover/dcl/"))       /* Dreamcast Live's: the id keeps its .jpg / .png */
        n = snprintf(id, sizeof id, "%s", path + 7) < (int)sizeof id ? 0 : -1;
    else
        n = path_name(path, "/cover/", jpg, 1, id, sizeof id);
    if (n != 0 || !feeds_cover_id_ok(id) ||
        (n = snprintf(dir, sizeof dir, "%s%ccovers", ctl_paths(s->cfg.ctl)->data_dir, PLAT_DIRSEP)) < 0 ||
        (size_t)n >= sizeof dir || feeds_cover_file(dir, id, 0, file, sizeof file) != 0 ||
        feeds_cover_url(id, url, sizeof url) != 0) {
        respond_error(c, 404, "not found");
        return;
    }
    if ((pic = file_read(file, 4 << 20, &len)) != NULL) {
        respond_full(c, 200, feeds_cover_is_png(id) ? "image/png" : "image/jpeg", pic, len, NULL, 1);
        free(pic);
        return;
    }
    feeds_cover_file(dir, id, 1, file, sizeof file);
    if ((t = plat_file_mtime(file)) >= 0 && (int64_t)time(NULL) - t < COVER_NONE_DAYS * 86400) {
        respond_error(c, 404, "no cover");
        return;
    }
    cover_queue(dir, id);
    jb_printf(&c->out, "HTTP/1.0 302 Found\r\nServer: dreamdial\r\nLocation: %s\r\nContent-Length: 0\r\n"
                       "Cache-Control: no-store\r\n\r\n", url);
    c->done = 1;
}

/* for the legacy window, which has no web access of its own; 302 = being fetched, ask again */
static void avatar_get(conn *c, const char *hash)
{
    char id[COVER_ID];
    size_t i;
    int found = 0;
    if (!feeds_avatar_ok(hash) || !g_cover_lock) {
        respond_error(c, 404, "not found");
        return;
    }
    plat_mutex_lock(g_cover_lock);
    for (i = 0; i < g_navatars && !found; i++)
        if (!strcmp(g_avatars[i].hash, hash)) {
            found = 1;
            if (g_avatars[i].pic)
                respond_full(c, 200, (unsigned char)g_avatars[i].pic[0] == 0xFF ? "image/jpeg" : "image/png",
                             g_avatars[i].pic, g_avatars[i].len, NULL, 1);
            else
                respond_error(c, 404, "no picture");
        }
    plat_mutex_unlock(g_cover_lock);
    if (found)
        return;
    snprintf(id, sizeof id, "avatar/%s", hash);
    cover_queue("", id);
    jb_printf(&c->out, "HTTP/1.0 302 Found\r\nServer: dreamdial\r\nLocation: https://www.gravatar.com/avatar/%s?s=80\r\n"
                       "Content-Length: 0\r\nCache-Control: no-store\r\n\r\n", hash);
    c->done = 1;
}

static void get_route(gui_server *s, conn *c, const request *r)
{
    gui_ctl *ctl = s->cfg.ctl;
    if (!strcmp(r->path, "/")) {
        respond(c, 200, "text/html; charset=utf-8", s->cfg.page, s->cfg.page_len, NULL);
    } else if (!strcmp(r->path, "/events")) {
        start_events(s, c);
    } else if (!strcmp(r->path, "/logo")) {
        serve_logo(s, c);
    } else if (!strcmp(r->path, "/font/mono.woff2") || !strcmp(r->path, "/font/mono-bold.woff2")) {
        mono_font(s, c, r->path);
    } else if (!strcmp(r->path, "/font/emoji.ttf")) {
        serve_emoji_font(s, c);
    } else if (!strcmp(r->path, "/api/about")) {
        respond_json(c, 200, ctl_about(ctl));
    } else if (!strcmp(r->path, "/api/vmu") || starts_with(r->path, "/vmu/") || starts_with(r->path, "/vmu-art/")) {
        vmu_get(s, c, r->path);
    } else if (starts_with(r->path, "/setup/")) {
        setup_photo(s, c, r->path);
    } else if (starts_with(r->path, "/cover/")) {
        cover_get(s, c, r->path);
    } else if (starts_with(r->path, "/avatar/")) {
        avatar_get(c, r->path + 8);
    } else if (!strcmp(r->path, "/api/sylverant")) {
        feed_route(s, c, FEED_SYLVERANT, r);
    } else if (!strcmp(r->path, "/api/games")) {
        feed_route(s, c, FEED_GAMES, r);
    } else if (!strcmp(r->path, "/api/events")) {
        feed_route(s, c, FEED_EVENTS, r);
    } else if (!strcmp(r->path, "/api/news")) {
        feed_route(s, c, FEED_NEWS, r);
    } else if (!strcmp(r->path, "/api/players")) {
        feed_route(s, c, FEED_PLAYERS, r);
    } else if (!strcmp(r->path, "/api/modems")) {
        respond_json(c, 200, modems_json());
    } else if (!strcmp(r->path, "/api/playtime")) {
        json *v = ctl_playtime(ctl);
        if (v)
            respond_json(c, 200, v);
        else
            respond_error(c, 200, "out of memory");
    } else {
        respond_error(c, 404, "not found");
    }
}

static void open_folder_reply(conn *c, const char *dir)
{
    json *v = json_new(JSON_OBJ);
    plat_mkdir(dir);
    json_set_bool(v, "ok", plat_open_folder(dir) == 0);
    json_set_str(v, "dir", dir);
    respond_json(c, 200, v);
}

/* Run fn(ctx) on a helper thread; it answers with gui_mail_post(MAIL_JOB_DONE, id, ...).
 * 0 = started (*id set, c waits for it; NULL = nobody does), -1 = no free slot / no thread (ctx not freed). */
static int start_job(gui_server *s, conn *c, void (*fn)(void *), void *ctx, unsigned *id)
{
    size_t slot;
    for (slot = 0; slot < sizeof s->jobs / sizeof s->jobs[0]; slot++)
        if (!s->jobs[slot].t)
            break;
    if (slot == sizeof s->jobs / sizeof s->jobs[0])
        return -1;
    if (++s->next_job == 0)
        ++s->next_job;
    *id = s->next_job;
    s->jobs[slot].id = *id;
    s->jobs[slot].kind = 0;
    if (c)
        c->job = *id;
    if (!(s->jobs[slot].t = plat_thread_start(fn, ctx))) {
        if (c)
            c->job = 0;
        return -1;
    }
    return 0;
}

/* ---- web feeds (Games, Events, Players, the Sylverant ships) ---- */

typedef struct {
    unsigned id;
    int which;
    char from[64], to[64];
    char config_dir[GUI_PATH], here[GUI_PATH];
} feed_job;

static void feed_job_run(void *ctx)
{
    feed_job *j = ctx;
    feeds_paths p;
    json *r;
    char *t;
    p.config_dir = j->config_dir;
    p.here = j->here;
    r = j->which == FEED_SYLVERANT ? feeds_api_sylverant() : j->which == FEED_GAMES ? feeds_api_games(&p) :
        j->which == FEED_EVENTS ? feeds_api_events(&p, j->from[0] ? j->from : NULL, j->to[0] ? j->to : NULL) :
        j->which == FEED_NEWS ? feeds_api_news() : feeds_api_players(&p);
    t = r ? json_dump(r, 0) : NULL;
    json_free(r);
    /* the page reads these like the Python app's: 200 with {"error"} when a site is down */
    gui_mail_post(MAIL_JOB_DONE, j->id, 0, t ? t : "{\"error\":\"out of memory\"}");
    free(t);
    free(j);
}

static void feed_route(gui_server *s, conn *c, int which, const request *r)
{
    const gui_paths *p = ctl_paths(s->cfg.ctl);
    feed_job *j = calloc(1, sizeof *j);
    if (!j) {
        respond_error(c, 200, "out of memory");
        return;
    }
    j->which = which;
    snprintf(j->from, sizeof j->from, "%s", r->query_from);
    snprintf(j->to, sizeof j->to, "%s", r->query_to);
    snprintf(j->config_dir, sizeof j->config_dir, "%s", p->config_dir);
    snprintf(j->here, sizeof j->here, "%s", p->here);
    if (start_job(s, c, feed_job_run, j, &j->id) < 0) {
        free(j);
        respond_error(c, 200, "Busy, try again in a moment.");
    }
}

/* ---- a newer DreamDial? ---- */

#define UPDATE_DELAY_MS 5000        /* after start: the page's own requests go first */

static void update_job_run(void *ctx)
{
    unsigned *id = ctx;
    json *r = feeds_api_update(GUI_APP_VERSION);
    char *t = r ? json_dump(r, 0) : NULL;
    json_free(r);
    gui_mail_post(MAIL_JOB_DONE, *id, 0, t ? t : "{\"error\":\"out of memory\"}");
    free(t);
    free(id);
}

/* c = the page that asked, NULL = the look at start */
static void check_update(gui_server *s, conn *c)
{
    unsigned *id;
    if (s->update_job) {                    /* one is out already: its answer does */
        if (c) {
            c->job = s->update_job;
            s->update_asked = 1;
        }
        return;
    }
    id = malloc(sizeof *id);
    if (!id || start_job(s, c, update_job_run, id, id) < 0) {
        free(id);
        if (c)
            respond_error(c, 200, "Busy, try again in a moment.");
        return;
    }
    s->update_job = s->next_job;
    s->update_asked = c != NULL;
}

/* ---- Dreamcast Now: name, picture, which ID (Settings > Dreamcast Now) ---- */

enum { SJ_GRAVATAR = 1, SJ_PROFILE_GET, SJ_PROFILE_SAVE, SJ_DCNOW_ID };
#define JOB_DCNOW_ID 1          /* job kinds: the reply changes settings when it comes back */
#define JOB_DCNOW_NAME 2

typedef struct {
    unsigned id;
    int what, reset;
    char dc_id[DCNOW_ID_LEN + 1], own[DCNOW_ID_LEN + 1];
    char *a, *b;                /* email / name, email / what was typed */
} site_job;

static void site_job_free(site_job *j)
{
    free(j->a);
    free(j->b);
    free(j);
}

static char *dup_or_empty(const char *v)
{
    char *d = malloc(strlen(v) + 1);
    if (d)
        strcpy(d, v);
    return d;
}

/* "couldn't reach SITE (why)" */
static void error_text(json *r, const char *site, const char *why)
{
    char msg[900];
    snprintf(msg, sizeof msg, "couldn't reach %s (%s)", site, why);
    json_set_str(r, "error", msg);
}

static void site_job_run(void *ctx)
{
    site_job *j = ctx;
    char err[700] = "", *t;
    json *r = NULL, *v;
    if (j->what == SJ_GRAVATAR) {
        if (!(r = site_gravatar(j->a, err, sizeof err)))
            error_text(r = json_new(JSON_OBJ), "gravatar.com", err);
    } else if (j->what == SJ_PROFILE_GET) {
        if (!(r = site_get_profile(j->dc_id, err, sizeof err)))
            error_text(r = json_new(JSON_OBJ), "Dreamcast Now", err);
    } else if (j->what == SJ_PROFILE_SAVE) {
        r = json_new(JSON_OBJ);
        if (site_save_profile(j->dc_id, j->a, j->b, 0, err, sizeof err) == 0)
            json_set_bool(r, "ok", 1);
        else
            json_set_str(r, "error", err);
    } else {
        /* which ID: worked out here; the settings change when the reply is back on the loop */
        char nid[DCNOW_ID_LEN + 1], src[400];
        r = json_new(JSON_OBJ);
        if (j->reset) {
            nid[0] = 0;
            snprintf(src, sizeof src, "this PC");
        } else if (site_resolve_id(j->a, nid, src, sizeof src, err, sizeof err) != 0) {
            json_set_str(r, "error", err);
            goto done;
        } else if (!strcmp(nid, j->own)) {
            nid[0] = 0;
        }
        json_set_str(r, "new", nid);
        json_set_str(r, "source", src);
        /* take over the name that ID already has, so "Save profile" doesn't overwrite it */
        v = site_get_profile(nid[0] ? nid : j->own, err, sizeof err);
        json_set(r, "profile", v ? v : json_new(JSON_NULL));
    }
done:
    t = r ? json_dump(r, 0) : NULL;
    json_free(r);
    gui_mail_post(MAIL_JOB_DONE, j->id, 0, t ? t : "{\"error\":\"out of memory\"}");
    free(t);
    site_job_free(j);
}

static int truthy(const json *v)
{
    if (!v)
        return 0;
    switch (v->type) {
    case JSON_BOOL: return v->b;
    case JSON_NUM: return v->num != 0 || (v->is_int && v->i != 0);
    case JSON_STR: return v->len > 0;
    case JSON_ARR:
    case JSON_OBJ: return v->len > 0;
    default: return 0;
    }
}

/* str(body.get(key, "")).strip() for text fields */
static char *body_text(const json *body, const char *key)
{
    const char *v = json_get_str(body, key, "");
    size_t a = 0, b = strlen(v);
    char *out;
    while (a < b && (v[a] == ' ' || (v[a] >= '\t' && v[a] <= '\r')))
        a++;
    while (b > a && (v[b - 1] == ' ' || (v[b - 1] >= '\t' && v[b - 1] <= '\r')))
        b--;
    if ((out = malloc(b - a + 1)) != NULL) {
        memcpy(out, v + a, b - a);
        out[b - a] = 0;
    }
    return out;
}

static void site_route(gui_server *s, conn *c, const char *path, const json *body)
{
    gui_ctl *ctl = s->cfg.ctl;
    site_job *j = calloc(1, sizeof *j);
    size_t k;
    if (!j) {
        respond_error(c, 200, "out of memory");
        return;
    }
    memcpy(j->dc_id, ctl_dcnow_id(ctl), sizeof j->dc_id);
    memcpy(j->own, ctl_own_dcnow_id(ctl), sizeof j->own);
    if (!strcmp(path, "/api/gravatar")) {
        j->what = SJ_GRAVATAR;
        if (!(j->a = body_text(body, "email")) || !j->a[0]) {
            site_job_free(j);
            respond_error(c, 200, "Enter an email first.");
            return;
        }
    } else if (!strcmp(path, "/api/dcnow/profile")) {
        j->what = SJ_PROFILE_GET;
    } else if (!strcmp(path, "/api/profile")) {
        json *ch = json_new(JSON_OBJ);
        j->what = SJ_PROFILE_SAVE;
        j->a = body_text(body, "username");
        j->b = body_text(body, "email");
        if (!ch || !j->a || !j->b) {
            json_free(ch);
            site_job_free(j);
            respond_error(c, 200, "out of memory");
            return;
        }
        /* an empty box never wipes the saved name (or, with it, the email) */
        if (j->a[0])
            json_set_str(ch, "username", j->a);
        if (j->a[0] || j->b[0])
            json_set_str(ch, "email", j->b);
        ctl_update_settings(ctl, ch);
        json_free(ch);
        if (!j->a[0]) {
            site_job_free(j);
            respond_error(c, 200, "Enter a username first.");
            return;
        }
    } else {
        j->what = SJ_DCNOW_ID;
        j->reset = truthy(json_get(body, "reset"));
        if (!(j->a = j->reset ? dup_or_empty("") : dup_or_empty(json_get_str(body, "from", "")))) {
            site_job_free(j);
            respond_error(c, 200, "out of memory");
            return;
        }
    }
    if (start_job(s, c, site_job_run, j, &j->id) < 0) {
        site_job_free(j);
        respond_error(c, 200, "Busy, try again in a moment.");
        return;
    }
    if (!strcmp(path, "/api/dcnow/id") || !strcmp(path, "/api/dcnow/profile"))
        for (k = 0; k < sizeof s->jobs / sizeof s->jobs[0]; k++)
            if (s->jobs[k].t && s->jobs[k].id == c->job)
                s->jobs[k].kind = strcmp(path, "/api/dcnow/id") ? JOB_DCNOW_NAME : JOB_DCNOW_ID;
}

/* back on the loop: switch to the new ID (and its name), then the page's reply */
static char *finish_dcnow_id(gui_server *s, const char *reply)
{
    gui_ctl *ctl = s->cfg.ctl;
    json *r = json_parse(reply, strlen(reply), NULL, 0), *out, *ch;
    const json *prof;
    const char *nid;
    char *t;
    if (!r || r->type != JSON_OBJ || json_get(r, "error")) {
        json_free(r);
        return NULL;            /* answer as it is */
    }
    nid = json_get_str(r, "new", "");
    ch = json_new(JSON_OBJ);
    json_set_str(ch, "dcnow_id", nid);
    ctl_update_settings(ctl, ch);
    json_free(ch);
    prof = json_get(r, "profile");
    if (prof && prof->type == JSON_OBJ && strncmp(json_get_str(prof, "username", ""), "Unnamed_", 8)) {
        ch = json_new(JSON_OBJ);
        json_set_str(ch, "username", json_get_str(prof, "username", ""));
        ctl_update_settings(ctl, ch);
        json_free(ch);
    }
    out = json_new(JSON_OBJ);
    json_set_str(out, "id", ctl_dcnow_id(ctl));
    json_set_bool(out, "own_id", !nid[0]);
    json_set_str(out, "source", json_get_str(r, "source", ""));
    json_set_bool(out, "running", ctl_running(ctl));
    json_set(out, "profile", prof ? json_copy(prof) : json_new(JSON_NULL));
    json_set(out, "settings", ctl_public_settings(ctl));
    t = json_dump(out, 0);
    json_free(out);
    json_free(r);
    return t;
}

/* back on the loop: Dreamcast Now has a name for this ID and none is saved here (settings from
 * another folder or PC): take it over, or the app calls a named player "unnamed" */
static char *finish_dcnow_name(gui_server *s, const char *reply)
{
    gui_ctl *ctl = s->cfg.ctl;
    json *r = json_parse(reply, strlen(reply), NULL, 0), *mine = ctl_public_settings(ctl), *ch;
    const char *name = json_get_str(r, "username", "");
    char *t = NULL;
    if (r && r->type == JSON_OBJ && !json_get(r, "error") && name[0] && strncmp(name, "Unnamed_", 8) &&
        !json_get_str(mine, "username", "")[0]) {
        ch = json_new(JSON_OBJ);
        json_set_str(ch, "username", name);
        ctl_update_settings(ctl, ch);
        json_free(ch);
        json_set(r, "settings", ctl_public_settings(ctl));
        t = json_dump(r, 0);
    }
    json_free(mine);
    json_free(r);
    return t;                   /* NULL: answer as it is */
}

/* ---- the phone adapter (Settings > Phone adapter) ---- */

typedef struct {
    unsigned id;
    char cmd[16];
    ata_args args;
} ata_job;

static void ata_job_run(void *ctx)
{
    ata_job *j = ctx;
    json *r = ata_command(j->cmd, &j->args);
    char *t = r ? json_dump(r, 0) : NULL;
    json_free(r);
    gui_mail_post(MAIL_JOB_DONE, j->id, 0, t ? t : "{\"error\":\"out of memory\"}");
    free(t);
    free(j);
}

static void copy_trim(char *out, size_t cap, const char *v)
{
    size_t a = 0, b = strlen(v);
    while (a < b && (v[a] == ' ' || v[a] == '\t' || v[a] == '\r' || v[a] == '\n'))
        a++;
    while (b > a && (v[b - 1] == ' ' || v[b - 1] == '\t' || v[b - 1] == '\r' || v[b - 1] == '\n'))
        b--;
    snprintf(out, cap, "%.*s", (int)(b - a), v + a);
}

static int is_whole(const json *v, int64_t lo, int64_t hi)
{
    return v && v->type == JSON_NUM && v->is_int && v->i >= lo && v->i <= hi;
}

/* "save": what the page picked (adapter, login, port, sound, speed). */
static void ata_save(gui_ctl *ctl, conn *c, const json *body)
{
    static const char *const keys[] = {"ata_host", "ata_model", "ata_profile", "ata_user", "ata_port", "ata_ports",
                                       "ata_gain", "ata_impedance", "ata_down_max", "ata_up_max",
                                       "ata_level", "ata_step_retrain", "modem"};
    json *ch = json_new(JSON_OBJ), *v;
    const json *x;
    size_t k;
    for (k = 0; ch && k < sizeof keys / sizeof keys[0]; k++)
        if ((x = json_get(body, keys[k])) != NULL)
            json_set(ch, keys[k], json_copy(x));
    if (ch && (x = json_get(body, "ata_pass")) != NULL && x->type == JSON_STR)
        json_set_str(ch, "ata_pass", x->str);
    if (!ch) {
        respond_error(c, 200, "out of memory");
        return;
    }
    if ((x = json_get(ch, "ata_gain")) != NULL) {
        int ok = 0;
        for (k = 0; k < ATA_NUM_GAINS; k++)
            ok |= is_whole(x, ata_gains[k], ata_gains[k]);
        if (!ok) {
            json_free(ch);
            respond_error(c, 200, "unknown volume");
            return;
        }
    }
    if ((x = json_get(ch, "ata_impedance")) != NULL) {
        int ok = 0;
        for (k = 0; x->type == JSON_STR && k < ATA_NUM_IMPEDANCES; k++)
            ok |= !strcmp(x->str, ata_impedances[k]);
        if (!ok) {
            json_free(ch);
            respond_error(c, 200, "unknown line type");
            return;
        }
    }
    if ((x = json_get(ch, "ata_level")) != NULL) {
        int ok = 0;
        for (k = 0; k < ATA_NUM_LEVELS; k++)
            ok |= is_whole(x, ata_levels[k], ata_levels[k]);
        if (!ok) {
            json_free(ch);
            respond_error(c, 200, "unknown signal level");
            return;
        }
    }
    if ((x = json_get(ch, "ata_step_retrain")) != NULL && x->type != JSON_BOOL) {
        json_free(ch);
        respond_error(c, 200, "ata_step_retrain: true or false");
        return;
    }
    if ((x = json_get(ch, "ata_up_max")) != NULL && !(is_whole(x, 0, 0) || (is_whole(x, 4800, 33600) && x->i % 2400 == 0))) {
        json_free(ch);
        respond_error(c, 200, "unknown upload speed");
        return;
    }
    if ((x = json_get(ch, "ata_port")) != NULL && !is_whole(x, 1, ATA_MAX_PORTS)) {
        json_free(ch);
        respond_error(c, 200, "unknown phone port");
        return;
    }
    if ((x = json_get(ch, "ata_ports")) != NULL && x->type != JSON_NULL && !is_whole(x, 1, ATA_MAX_PORTS)) {
        json_free(ch);
        respond_error(c, 200, "unknown number of phone ports");
        return;
    }
    ctl_update_settings(ctl, ch);
    json_free(ch);
    v = json_new(JSON_OBJ);
    json_set(v, "settings", ctl_public_settings(ctl));
    respond_json(c, 200, v);
}

/* the saved login, port and sound (after args.host) */
static void ata_job_settings(ata_job *j, const gui_ctl *ctl)
{
    const json *set = ctl_settings(ctl);
    const char *pass = ctl_ata_pass(ctl, j->args.host);     /* "" for any other adapter than the one it's for */
    snprintf(j->args.user, sizeof j->args.user, "%s", pass[0] ? json_get_str(set, "ata_user", "admin") : "admin");
    snprintf(j->args.pass, sizeof j->args.pass, "%s", pass);
    snprintf(j->args.profile, sizeof j->args.profile, "%s", json_get_str(set, "ata_profile", ""));
    snprintf(j->args.model, sizeof j->args.model, "%s", json_get_str(set, "ata_model", ""));
    snprintf(j->args.impedance, sizeof j->args.impedance, "%s", json_get_str(set, "ata_impedance", "600"));
    j->args.port = (int)json_get_int(set, "ata_port", 1);
    j->args.gain = (int)json_get_int(set, "ata_gain", -6);
    snprintf(j->args.backup_dir, sizeof j->args.backup_dir, "%s%cata", ctl_paths(ctl)->config_dir, PLAT_DIRSEP);
}

/* Start with a phone adapter: do its calls come to this PC? Checked on the side; see ctl_ata_checked. */
static void check_ata(gui_server *s)
{
    const json *set = ctl_settings(s->cfg.ctl);
    ata_job *j;
    if (!ctl_running(s->cfg.ctl) || strcmp(json_get_str(set, "modem", ""), "ata") || !(j = calloc(1, sizeof *j)))
        return;
    snprintf(j->cmd, sizeof j->cmd, "report");
    copy_trim(j->args.host, sizeof j->args.host, json_get_str(set, "ata_host", ""));
    ata_job_settings(j, s->cfg.ctl);
    if (start_job(s, NULL, ata_job_run, j, &j->id) < 0) {
        free(j);
        return;
    }
    s->check_job = s->next_job;
}

static void ata_route(gui_server *s, conn *c, const char *cmd, const json *body)
{
    gui_ctl *ctl = s->cfg.ctl;
    const json *set = ctl_settings(ctl);
    const char *bh = json_get_str(body, "host", "");
    ata_job *j;
    int changing;
    if (!strcmp(cmd, "save")) {
        ata_save(ctl, c, body);
        return;
    }
    if (strcmp(cmd, "find") && strcmp(cmd, "steps") && strcmp(cmd, "report") && strcmp(cmd, "uptime") &&
        strcmp(cmd, "setup") && strcmp(cmd, "undo") && strcmp(cmd, "lanside") && strcmp(cmd, "unlock")) {
        respond_error(c, 200, "unknown request");
        return;
    }
    /* a small adapter stops its sound for up to 150 ms while it serves its web pages:
     * enough for the Dreamcast to slow down or hang up (seen on an SPA112) */
    if (ctl_in_call(ctl) && !strcmp(json_get_str(set, "modem", ""), "ata") &&
        (!strcmp(cmd, "find") || !strcmp(cmd, "report") || !strcmp(cmd, "uptime") || !strcmp(cmd, "lanside"))) {
        respond_error(c, 200, "A call is on. Check again after it: reading the adapter now would disturb the call.");
        return;
    }
    if (!(j = calloc(1, sizeof *j))) {
        respond_error(c, 200, "out of memory");
        return;
    }
    snprintf(j->cmd, sizeof j->cmd, "%s", cmd);
    copy_trim(j->args.host, sizeof j->args.host, bh[0] ? bh : json_get_str(set, "ata_host", ""));
    if (!strcmp(cmd, "find"))
        copy_trim(j->args.find_host, sizeof j->args.find_host, bh);
    ata_job_settings(j, ctl);
    if (!strcmp(cmd, "unlock")) {       /* before it's picked: the login comes along, saved with the setup */
        copy_trim(j->args.user, sizeof j->args.user, json_get_str(body, "user", ""));
        if (json_get_str(body, "pass", "")[0])      /* empty = the saved one, as for the setup */
            snprintf(j->args.pass, sizeof j->args.pass, "%s", json_get_str(body, "pass", ""));
    }
    if (!strcmp(cmd, "steps")) {        /* the guide can be read for any model */
        if (json_get(body, "model"))
            snprintf(j->args.model, sizeof j->args.model, "%s", json_get_str(body, "model", ""));
        j->args.port = (int)json_get_int(body, "port", j->args.port);
    }

    changing = (j->args.host[0] && (!strcmp(cmd, "setup") || !strcmp(cmd, "undo"))) || !strcmp(cmd, "unlock");
    if (changing && ctl_running(ctl)) {
        free(j);
        respond_error(c, 200, "Press Disconnect first: changing the adapter would cut a call.");
        return;
    }
    if (changing && s->changing_ata) {
        free(j);
        respond_error(c, 200, "Already changing the adapter, wait for it to finish.");
        return;
    }
    if (start_job(s, c, ata_job_run, j, &j->id) < 0) {
        free(j);
        respond_error(c, 200, "Still busy with the adapter, try again in a moment.");
        return;
    }
    if (changing)
        s->changing_ata = s->next_job;      /* not j->id: the job may have ended and freed j */
}

/* ---- Windows' firewall: {"state": 0-3 (PLAT_FW_*)}; {"allow": true} first
 * asks Windows to let us in (its admin question can stay open a while) ---- */

static void firewall_job(void *ctx)
{
    unsigned *id = ctx;
    gui_mail_post(MAIL_JOB_DONE, *id, 0, plat_firewall_allow() == 0 ? "{\"allowed\":true}" : "{\"allowed\":false}");
    free(id);
}

static void firewall_route(gui_server *s, conn *c, const json *body)
{
    const json *allow = json_get(body, "allow");
    unsigned *id;
    json *v;
    if (allow && allow->type == JSON_BOOL && allow->b) {
        if (!(id = malloc(sizeof *id)) || start_job(s, c, firewall_job, id, id) < 0) {
            free(id);
            respond_error(c, 200, "Still busy, try again in a moment.");
        }
        return;
    }
    v = json_new(JSON_OBJ);
    json_set_int(v, "state", ctl_firewall(s->cfg.ctl));
    respond_json(c, 200, v);
}

/* Leaves what a search for adapters saw in the log, to tell why it found
 * nothing. The page searches again for 2 minutes: once is enough. */
static void log_find(gui_server *s, const char *reply)
{
    char err[100];
    json *r = strstr(reply, "\"how\"") ? json_parse(reply, strlen(reply), err, sizeof err) : NULL;
    const json *found = json_get(r, "found"), *nets = json_get(r, "nets");
    uint64_t now = plat_now_ms();
    char t[600];
    size_t k, o;
    if (r && json_get_str(r, "how", "")[0] && ((found && found->len) || !s->find_logged || now - s->find_logged > 110000)) {
        o = (size_t)snprintf(t, sizeof t, "phone adapter search: found %u, %s; this PC %s, networks",
                             found ? (unsigned)found->len : 0u, json_get_str(r, "how", ""), json_get_str(r, "me", "?"));
        for (k = 0; nets && k < nets->len && o + 20 < sizeof t; k++)
            o += (size_t)snprintf(t + o, sizeof t - o, " %.15s", nets->items[k].str ? nets->items[k].str : "?");
        ctl_log_details(s->cfg.ctl, t);
        s->find_logged = now;
    }
    json_free(r);
}

/* A slow request finished: answer the page that asked (if it's still there). */
static void job_done(gui_server *s, unsigned id, const char *reply)
{
    conn *c;
    size_t k;
    int kind = 0;
    char *changed = NULL;
    for (k = 0; k < sizeof s->jobs / sizeof s->jobs[0]; k++)
        if (s->jobs[k].t && s->jobs[k].id == id) {
            plat_thread_join(s->jobs[k].t);     /* it has posted: it's ending */
            s->jobs[k].t = NULL;
            kind = s->jobs[k].kind;
        }
    if (kind == JOB_DCNOW_ID && (changed = finish_dcnow_id(s, reply)) != NULL)
        reply = changed;
    if (kind == JOB_DCNOW_NAME && (changed = finish_dcnow_name(s, reply)) != NULL)
        reply = changed;
    if (s->changing_ata == id)
        s->changing_ata = 0;
    if (s->modem_job == id) {
        s->modem_job = 0;
        if (s->start_after) {
            s->start_after = 0;
            ctl_start(s->cfg.ctl);
        }
    }
    if (s->check_job == id) {
        json *rep = json_parse(reply, strlen(reply), NULL, 0);
        s->check_job = 0;
        if (rep)
            ctl_ata_checked(s->cfg.ctl, rep);
        json_free(rep);
    }
    if (s->update_job == id) {
        json *found = json_parse(reply, strlen(reply), NULL, 0);
        s->update_job = 0;
        if (found)
            ctl_update_checked(s->cfg.ctl, found, s->update_asked);
        json_free(found);
    }
    log_find(s, reply);
    for (c = s->conns; c; c = c->next)
        if (c->job == id) {
            c->job = 0;
            respond(c, 200, "application/json", reply, strlen(reply), NULL);
        }
    free(changed);
}

static void post_route(gui_server *s, conn *c, const request *r)
{
    gui_ctl *ctl = s->cfg.ctl;
    json *body = NULL, *v;
    if (r->body_len)
        body = json_parse(r->body, r->body_len, NULL, 0);
    if (!body || body->type != JSON_OBJ) {
        json_free(body);
        body = json_new(JSON_OBJ);
    }
    if (!strcmp(r->path, "/api/start")) {
        if (s->modem_job && strcmp(json_get_str(ctl_settings(ctl), "modem", ""), "ata")) {
            if (!s->start_after)
                ctl_log_info(ctl, "Checking the modem first. DreamDial starts right after.");
            s->start_after = 1;
        } else {
            ctl_start(ctl);
            check_ata(s);
        }
        v = json_new(JSON_OBJ);
        json_set_bool(v, "need_password", 0);       /* the C engine needs no password */
        respond_json(c, 200, v);
    } else if (!strcmp(r->path, "/api/show")) {
        int r2 = s->cfg.show ? s->cfg.show(s->cfg.ctx, json_get_bool(body, "window", 1)) : -1;
        v = json_new(JSON_OBJ);
        json_set_bool(v, "ok", r2 == 0);
        respond_json(c, 200, v);
    } else if (!strcmp(r->path, "/api/bye")) {
        if (s->cfg.bye)
            s->cfg.bye(s->cfg.ctx);
        v = json_new(JSON_OBJ);
        json_set_bool(v, "ok", 1);
        respond_json(c, 200, v);
    } else if (!strcmp(r->path, "/api/stop")) {
        s->start_after = 0;
        ctl_stop(ctl);
        v = json_new(JSON_OBJ);
        json_set_bool(v, "ok", 1);
        respond_json(c, 200, v);
    } else if (!strcmp(r->path, "/api/settings")) {
        json *set;
        ctl_update_settings(ctl, body);
        v = json_new(JSON_OBJ);
        set = ctl_public_settings(ctl);
        if (json_get_bool(set, "unsaved", 0))       /* in use, but gone when DreamDial closes */
            json_set_str(v, "error", "Your settings can't be saved: DreamDial can't write to its settings folder.");
        json_set(v, "settings", set);
        respond_json(c, 200, v);
    } else if (!strcmp(r->path, "/api/relaunch")) {
        const char *iface = json_get_str(body, "interface", "");
        if (strcmp(iface, "modern") && strcmp(iface, "legacy")) {
            respond_error(c, 200, "unknown interface");
        } else if (!strcmp(iface, "legacy") && !ctl_legacy_available(ctl)) {
            respond_error(c, 200, "The Lite app isn't built yet (run: make -C dreamdial/native).");
        } else {
            json *ch = json_new(JSON_OBJ);
            json_set_str(ch, "interface", iface);
            ctl_update_settings(ctl, ch);
            json_free(ch);
            if (s->cfg.relaunch)
                s->cfg.relaunch(s->cfg.ctx);
            v = json_new(JSON_OBJ);
            json_set_bool(v, "ok", 1);
            respond_json(c, 200, v);
        }
    } else if (!strcmp(r->path, "/api/about/folder")) {
        const char *which = json_get_str(body, "which", "");
        const gui_paths *p = ctl_paths(ctl);
        if (!strcmp(which, "logs"))
            open_folder_reply(c, p->logs_dir);
        else if (!strcmp(which, "config"))
            open_folder_reply(c, p->config_dir);
        else
            respond_error(c, 400, "unknown folder");
    } else if (!strcmp(r->path, "/api/update/check")) {
        check_update(s, c);
    } else if (!strcmp(r->path, "/api/update/open")) {
        v = json_new(JSON_OBJ);
        json_set_bool(v, "ok", plat_open_url(GUI_RELEASES_PAGE) == 0);
        json_set_str(v, "url", GUI_RELEASES_PAGE);
        respond_json(c, 200, v);
    } else if (!strcmp(r->path, "/api/vmu/folder")) {
        open_folder_reply(c, ctl_paths(ctl)->vmu_dir);
    } else if (!strcmp(r->path, "/api/modem/check")) {
        modem_check(s, c, body);
    } else if (!strcmp(r->path, "/api/firewall")) {
        firewall_route(s, c, body);
    } else if (starts_with(r->path, "/api/ata/")) {
        ata_route(s, c, r->path + 9, body);
    } else if (starts_with(r->path, "/api/vmu/") && vmu_post(s, c, r->path, body)) {
        /* answered */
    } else if (!strcmp(r->path, "/api/gravatar") ||
               !strcmp(r->path, "/api/dcnow/id") || !strcmp(r->path, "/api/dcnow/profile") ||
               !strcmp(r->path, "/api/profile")) {
        site_route(s, c, r->path, body);
    } else {
        respond_error(c, 404, "not found");
    }
    json_free(body);
}

/* ------------------------------------------------------------------ */
/* request parsing                                                     */
/* ------------------------------------------------------------------ */

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* %xx and + decoding into out (cut at cap). */
static void url_decode(const char *s, size_t n, char *out, size_t cap)
{
    size_t i, o = 0;
    for (i = 0; i < n && o + 1 < cap; i++) {
        if (s[i] == '%' && i + 2 < n && hexval(s[i + 1]) >= 0 && hexval(s[i + 2]) >= 0) {
            out[o++] = (char)(hexval(s[i + 1]) * 16 + hexval(s[i + 2]));
            i += 2;
        } else {
            out[o++] = s[i] == '+' ? ' ' : s[i];
        }
    }
    out[o] = 0;
}

static int header_is(const char *line, size_t n, const char *name)
{
    size_t k = strlen(name), i;
    if (n <= k || line[k] != ':')
        return 0;
    for (i = 0; i < k; i++) {
        char a = line[i], b = name[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b)
            return 0;
    }
    return 1;
}

static void header_value(const char *line, size_t n, size_t name_len, char *out, size_t cap)
{
    size_t a = name_len + 1, b = n;
    while (a < b && (line[a] == ' ' || line[a] == '\t'))
        a++;
    while (b > a && (line[b - 1] == ' ' || line[b - 1] == '\t'))
        b--;
    snprintf(out, cap, "%.*s", (int)(b - a), line + a);
}

/* 0 = need more bytes, 1 = handled (a reply is queued), -1 = drop the connection. */
static int try_request(gui_server *s, conn *c)
{
    request r;
    char *end = NULL, *p, *line, *sp1, *sp2;
    const char *q;
    size_t head_len, i;
    unsigned long clen = 0;
    int have_clen = 0;

    for (i = 3; i < c->in_len; i++)
        if (c->in[i - 3] == '\r' && c->in[i - 2] == '\n' && c->in[i - 1] == '\r' && c->in[i] == '\n') {
            end = c->in + i + 1;
            break;
        }
    if (!end) {
        if (c->in_len > MAX_HEAD) {
            respond_error(c, 400, "request too large");
            return 1;
        }
        return 0;
    }
    head_len = (size_t)(end - c->in);
    if (head_len > MAX_HEAD) {
        respond_error(c, 400, "request too large");
        return 1;
    }
    memset(&r, 0, sizeof r);

    /* request line */
    line = c->in;
    p = memchr(line, '\r', head_len);
    if (!p)
        return -1;
    sp1 = memchr(line, ' ', (size_t)(p - line));
    sp2 = sp1 ? memchr(sp1 + 1, ' ', (size_t)(p - sp1 - 1)) : NULL;
    if (!sp1 || !sp2 || (size_t)(sp1 - line) >= sizeof r.method || (size_t)(sp2 - sp1 - 1) >= sizeof r.path * 3) {
        respond_error(c, 400, "bad request");
        return 1;
    }
    memcpy(r.method, line, (size_t)(sp1 - line));
    {
        const char *target = sp1 + 1;
        size_t tl = (size_t)(sp2 - target);
        q = memchr(target, '?', tl);
        url_decode(target, q ? (size_t)(q - target) : tl, r.path, sizeof r.path);
        if (q) {            /* the token can come as ?t= (EventSource, <img>) */
            const char *qs = q + 1, *qe = target + tl;
            while (qs < qe) {
                const char *amp = memchr(qs, '&', (size_t)(qe - qs));
                const char *pe = amp ? amp : qe;
                if (pe - qs >= 2 && qs[0] == 't' && qs[1] == '=')
                    url_decode(qs + 2, (size_t)(pe - qs - 2), r.query_t, sizeof r.query_t);
                else if (pe - qs > 5 && !strncmp(qs, "from=", 5) && !r.query_from[0])   /* parse_qs: the first one */
                    url_decode(qs + 5, (size_t)(pe - qs - 5), r.query_from, sizeof r.query_from);
                else if (pe - qs > 3 && !strncmp(qs, "to=", 3) && !r.query_to[0])
                    url_decode(qs + 3, (size_t)(pe - qs - 3), r.query_to, sizeof r.query_to);
                qs = amp ? amp + 1 : qe;
            }
        }
    }

    /* headers */
    line = p + 2;
    while (line < end - 2) {
        size_t n;
        p = memchr(line, '\r', (size_t)(end - line));
        if (!p)
            break;
        n = (size_t)(p - line);
        if (header_is(line, n, "Host"))
            header_value(line, n, 4, r.host, sizeof r.host);
        else if (header_is(line, n, "X-Token"))
            header_value(line, n, 7, r.token, sizeof r.token);
        else if (header_is(line, n, "Content-Length")) {
            char v[32], *e;
            header_value(line, n, 14, v, sizeof v);
            clen = strtoul(v, &e, 10);
            if (e == v || *e) {
                respond_error(c, 400, "bad Content-Length");
                return 1;
            }
            have_clen = 1;
        }
        line = p + 2;
    }

    if (!gui_authorized(s->cfg.token, r.token[0] ? r.token : r.query_t, r.host[0] ? r.host : NULL)) {
        respond_error(c, 403, "forbidden");
        return 1;
    }
    if (!strcmp(r.method, "GET")) {
        get_route(s, c, &r);
        return 1;
    }
    if (strcmp(r.method, "POST")) {
        respond_error(c, 405, "method not allowed");
        return 1;
    }
    if (have_clen && clen > MAX_BODY) {
        respond_error(c, 413, "too large");
        return 1;
    }
    if (c->in_len - head_len < clen)
        return 0;               /* the body is still coming */
    r.body = end;
    r.body_len = clen;
    post_route(s, c, &r);
    return 1;
}

/* ------------------------------------------------------------------ */
/* the loop                                                            */
/* ------------------------------------------------------------------ */

gui_server *gui_server_new(const gui_server_config *cfg, uint16_t port, uint16_t *bound)
{
    gui_server *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->cfg = *cfg;
    if (!g_cover_lock)
        g_cover_lock = plat_mutex_new();
    if (!g_mail_lock) {
        g_mail_lock = plat_mutex_new();
        if (!g_mail_lock || plat_sockpair(g_wake) != 0) {
            free(s);
            return NULL;
        }
    }
    /* the same port each time if it's free: to the window a new port is a new site, which forgets
     * its choices and leaves another set of files behind */
    s->ls = plat_tcp_listen_local(port ? port : USUAL_PORT, bound);
    if (s->ls == PLAT_BADSOCK && !port)
        s->ls = plat_tcp_listen_local(0, bound);
    if (s->ls == PLAT_BADSOCK) {
        free(s);
        return NULL;
    }
    return s;
}

void gui_server_free(gui_server *s)
{
    conn *c, *n;
    if (!s)
        return;
    for (c = s->conns; c; c = n) {
        n = c->next;
        conn_free(c);
    }
    plat_close(s->ls);
    free(s);
}

void gui_server_quit(gui_server *s)
{
    s->quit = 1;
    gui_mail_post(MAIL_WAKE, 0, 0, NULL);
}

void gui_server_set_ctl(gui_server *s, gui_ctl *ctl)
{
    s->cfg.ctl = ctl;
}

void gui_server_on_mail(gui_server *s, void (*fn)(void *ctx, int kind, unsigned gen, int code), void *ctx)
{
    s->mail_fn = fn;
    s->mail_ctx = ctx;
}

static void accept_all(gui_server *s)
{
    for (;;) {
        uint32_t ip;
        conn *c;
        plat_sock ns = plat_tcp_accept(s->ls, &ip, NULL);
        if (ns == PLAT_BADSOCK)
            return;
        if (s->nconns >= MAX_CONNS || ip != 0x7f000001u || !(c = calloc(1, sizeof *c))) {
            plat_close(ns);
            continue;
        }
        c->s = ns;
        jb_init(&c->out);
        c->since = c->last_out = plat_now_ms();
        c->next = s->conns;
        s->conns = c;
        s->nconns++;
    }
}

/* 0 = keep, -1 = close. */
static int conn_read(gui_server *s, conn *c)
{
    for (;;) {
        long r;
        if (c->sse || c->done || c->job) {  /* nothing more is read: only notice the close */
            char tmp[256];
            r = plat_recv(c->s, tmp, sizeof tmp);
            if (r == PLAT_AGAIN)
                return 0;
            if (r <= 0)
                return -1;
            continue;
        }
        if (c->in_cap - c->in_len < 4096) {
            size_t ncap = c->in_cap ? c->in_cap * 2 : 8192;
            char *ni;
            if (ncap > MAX_HEAD + MAX_BODY + 8192)
                ncap = MAX_HEAD + MAX_BODY + 8192;
            if (ncap <= c->in_cap)
                return -1;
            ni = realloc(c->in, ncap);
            if (!ni)
                return -1;
            c->in = ni;
            c->in_cap = ncap;
        }
        r = plat_recv(c->s, c->in + c->in_len, c->in_cap - c->in_len);
        if (r == PLAT_AGAIN)
            return 0;
        if (r <= 0)
            return -1;
        c->in_len += (size_t)r;
        {
            int t = try_request(s, c);
            if (t < 0)
                return -1;
        }
    }
}

/* 0 = keep, -1 = close. */
static int conn_write(conn *c)
{
    while (c->out_off < c->out.len) {
        long r = plat_send(c->s, c->out.p + c->out_off, c->out.len - c->out_off);
        if (r == PLAT_AGAIN)
            return 0;
        if (r <= 0)
            return -1;
        c->out_off += (size_t)r;
    }
    if (c->out.err)
        return -1;
    c->out.len = c->out_off = 0;        /* all sent: reuse the buffer */
    if (c->done && !c->linger_until) {
        /* Don't close yet: closing with unread request bytes makes the OS reset the
         * connection, which can destroy the reply before the client reads it. */
        plat_shutdown_wr(c->s);
        c->linger_until = plat_now_ms() + 2000;
    }
    return 0;
}

static void drop(gui_server *s, conn *dead)
{
    conn **pp;
    for (pp = &s->conns; *pp; pp = &(*pp)->next) {
        if (*pp == dead) {
            *pp = dead->next;
            s->nconns--;
            conn_free(dead);
            return;
        }
    }
}

static void handle_mail(gui_server *s)
{
    char tmp[256];
    mail *m, *n;
    while (plat_recv(g_wake[0], tmp, sizeof tmp) > 0) {
    }
    for (m = take_mail(); m; m = n) {
        n = m->next;
        if (m->kind == MAIL_ENGINE_LINE)
            ctl_engine_line(s->cfg.ctl, m->gen, m->text ? m->text : "");
        else if (m->kind == MAIL_ENGINE_EXIT)
            ctl_engine_exit(s->cfg.ctl, m->gen, m->code);
        else if (m->kind == MAIL_JOB_DONE)
            job_done(s, m->gen, m->text ? m->text : "{}");
        else if (m->kind == MAIL_DCNOW_WATCH || m->kind == MAIL_DCNOW_PUSH)
            ctl_mail(s->cfg.ctl, m->kind, m->code, m->text);
        else if (m->kind != MAIL_WAKE && s->mail_fn)
            s->mail_fn(s->mail_ctx, m->kind, m->gen, m->code);
        free(m->text);
        free(m);
    }
}

void gui_server_run(gui_server *s, void (*tick)(void *ctx), void *ctx)
{
    uint64_t next_tick = plat_now_ms() + 1000;
    s->update_at = plat_now_ms() + UPDATE_DELAY_MS;
    while (!s->quit) {
        plat_pollent pe[MAX_CONNS + 2];
        conn *cs[MAX_CONNS + 2];
        size_t n = 0, i;
        uint64_t now = plat_now_ms();
        int timeout = next_tick > now ? (int)(next_tick - now) : 0;
        conn *c;

        pe[n].s = s->ls;
        pe[n].want = PLAT_READ;
        cs[n++] = NULL;
        pe[n].s = g_wake[0];
        pe[n].want = PLAT_READ;
        cs[n++] = NULL;
        for (c = s->conns; c && n < MAX_CONNS + 2; c = c->next) {
            if (c->linger_until && timeout > 250)
                timeout = 250;
            pe[n].s = c->s;
            pe[n].want = PLAT_READ | (c->out_off < c->out.len ? PLAT_WRITE : 0);
            cs[n++] = c;
        }
        plat_poll(pe, n, timeout);

        if (pe[1].got)
            handle_mail(s);
        if (pe[0].got)
            accept_all(s);
        for (i = 2; i < n; i++) {
            int dead = 0;
            c = cs[i];
            if (pe[i].got & PLAT_READ)
                dead = conn_read(s, c) < 0;
            if (!dead && c->out_off < c->out.len)
                dead = conn_write(c) < 0;
            if (!dead && !c->sse && !c->done && !c->job && plat_now_ms() - c->since > REQUEST_TIMEOUT_MS)
                dead = 1;
            if (!dead && c->linger_until && plat_now_ms() >= c->linger_until)
                dead = 1;
            if (dead)
                drop(s, c);
        }
        now = plat_now_ms();
        for (c = s->conns; c; c = c->next)
            if (c->sse && !c->done && now - c->last_out >= KEEPALIVE_MS) {
                jb_puts(&c->out, ": keepalive\n\n");
                c->last_out = now;
            }
        if (now >= next_tick) {
            next_tick = now + 1000;
            ctl_tick(s->cfg.ctl);
            if (s->update_at && now >= s->update_at) {
                s->update_at = 0;
                if (json_get_bool(ctl_settings(s->cfg.ctl), "update_check", 1))
                    check_update(s, NULL);
            }
            if (tick)
                tick(ctx);
        }
    }
}
