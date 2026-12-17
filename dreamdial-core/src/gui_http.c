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
#include "ata.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_HEAD (16 * 1024)
#define MAX_BODY (32u * 1024 * 1024)     /* VMU imports come as base64 JSON */
#define MAX_SSE_BACKLOG (4u * 1024 * 1024)
#define MAX_CONNS 64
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
    unsigned changing_ata;      /* the setup/undo job running, 0 = none */
    struct job_thread { unsigned id; plat_thread *t; } jobs[8];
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
    case 413: return "Payload Too Large";
    case 501: return "Not Implemented";
    default: return "Error";
    }
}

static void respond(conn *c, int code, const char *ctype, const char *body, size_t len, const char *download)
{
    jb_printf(&c->out, "HTTP/1.0 %d %s\r\nServer: dreamdial\r\nContent-Type: %s\r\nContent-Length: %lu\r\n"
                       "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n",
              code, status_text(code), ctype, (unsigned long)len);
    if (download)
        jb_printf(&c->out, "Content-Disposition: attachment; filename=\"%s\"\r\n", download);
    jb_puts(&c->out, "\r\n");
    jb_add(&c->out, body, len);
    c->done = 1;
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
    char token[64];
    char host[128];
    const char *body;
    size_t body_len;
} request;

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
        if ((data = gui_read_file(path, 8 << 20, &n)) != NULL) {
            respond(c, 200, names[i][1], data, n, NULL);
            free(data);
            return;
        }
    }
    respond_error(c, 404, "no logo");
}

static int starts_with(const char *s, const char *p)
{
    return strncmp(s, p, strlen(p)) == 0;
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
    } else if (!strcmp(r->path, "/api/about")) {
        respond_json(c, 200, ctl_about(ctl));
    } else if (!strcmp(r->path, "/api/sylverant") || !strcmp(r->path, "/api/games") ||
               !strcmp(r->path, "/api/events") || !strcmp(r->path, "/api/playtime") ||
               !strcmp(r->path, "/api/players") || !strcmp(r->path, "/api/vmu") ||
               starts_with(r->path, "/vmu/") || starts_with(r->path, "/vmu-art/")) {
        /* later steps; the page shows its "couldn't load" text */
        static const char msg[] = "not in the C version yet";
        respond(c, 501, "text/plain; charset=utf-8", msg, sizeof msg - 1, NULL);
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
                                       "ata_gain", "ata_impedance", "ata_down_max", "modem"};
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

static void ata_route(gui_server *s, conn *c, const char *cmd, const json *body)
{
    gui_ctl *ctl = s->cfg.ctl;
    const json *set = ctl_settings(ctl);
    const char *bh = json_get_str(body, "host", "");
    ata_job *j;
    size_t slot;
    int changing;
    if (!strcmp(cmd, "save")) {
        ata_save(ctl, c, body);
        return;
    }
    if (strcmp(cmd, "find") && strcmp(cmd, "steps") && strcmp(cmd, "report") && strcmp(cmd, "uptime") &&
        strcmp(cmd, "setup") && strcmp(cmd, "undo")) {
        respond_error(c, 200, "unknown request");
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
    snprintf(j->args.user, sizeof j->args.user, "%s", json_get_str(set, "ata_user", "admin"));
    snprintf(j->args.pass, sizeof j->args.pass, "%s", json_get_str(set, "ata_pass", ""));
    snprintf(j->args.profile, sizeof j->args.profile, "%s", json_get_str(set, "ata_profile", ""));
    snprintf(j->args.impedance, sizeof j->args.impedance, "%s", json_get_str(set, "ata_impedance", "600"));
    j->args.port = (int)json_get_int(set, "ata_port", 1);
    j->args.gain = (int)json_get_int(set, "ata_gain", -6);
    snprintf(j->args.backup_dir, sizeof j->args.backup_dir, "%s%cata", ctl_paths(ctl)->config_dir, PLAT_DIRSEP);

    changing = j->args.host[0] && (!strcmp(cmd, "setup") || !strcmp(cmd, "undo"));
    if (changing && ctl_running(ctl)) {
        free(j);
        respond_error(c, 200, "Press Stop first: changing the adapter would cut a call.");
        return;
    }
    if (changing && s->changing_ata) {
        free(j);
        respond_error(c, 200, "Already changing the adapter, wait for it to finish.");
        return;
    }
    for (slot = 0; slot < sizeof s->jobs / sizeof s->jobs[0]; slot++)
        if (!s->jobs[slot].t)
            break;
    if (slot == sizeof s->jobs / sizeof s->jobs[0]) {
        free(j);
        respond_error(c, 200, "Still busy with the adapter, try again in a moment.");
        return;
    }
    if (++s->next_job == 0)
        ++s->next_job;
    j->id = s->next_job;
    s->jobs[slot].id = j->id;
    c->job = j->id;
    if (!(s->jobs[slot].t = plat_thread_start(ata_job_run, j))) {
        c->job = 0;
        free(j);
        respond_error(c, 200, "out of memory");
        return;
    }
    if (changing)
        s->changing_ata = s->jobs[slot].id;
}

/* A slow request finished: answer the page that asked (if it's still there). */
static void job_done(gui_server *s, unsigned id, const char *reply)
{
    conn *c;
    size_t k;
    for (k = 0; k < sizeof s->jobs / sizeof s->jobs[0]; k++)
        if (s->jobs[k].t && s->jobs[k].id == id) {
            plat_thread_join(s->jobs[k].t);     /* it has posted: it's ending */
            s->jobs[k].t = NULL;
        }
    if (s->changing_ata == id)
        s->changing_ata = 0;
    for (c = s->conns; c; c = c->next)
        if (c->job == id) {
            c->job = 0;
            respond(c, 200, "application/json", reply, strlen(reply), NULL);
        }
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
        ctl_start(ctl);
        v = json_new(JSON_OBJ);
        json_set_bool(v, "need_password", 0);       /* the C engine needs no password */
        respond_json(c, 200, v);
    } else if (!strcmp(r->path, "/api/stop")) {
        ctl_stop(ctl);
        v = json_new(JSON_OBJ);
        json_set_bool(v, "ok", 1);
        respond_json(c, 200, v);
    } else if (!strcmp(r->path, "/api/settings")) {
        ctl_update_settings(ctl, body);
        v = json_new(JSON_OBJ);
        json_set(v, "settings", ctl_public_settings(ctl));
        respond_json(c, 200, v);
    } else if (!strcmp(r->path, "/api/relaunch")) {
        const char *iface = json_get_str(body, "interface", "");
        if (strcmp(iface, "modern") && strcmp(iface, "legacy")) {
            respond_error(c, 200, "unknown interface");
        } else if (!strcmp(iface, "legacy") && !ctl_legacy_available(ctl)) {
            respond_error(c, 200, "The legacy app isn't built yet (run: make -C dreamdial/native).");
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
            open_folder_reply(c, p->state_dir);
        else if (!strcmp(which, "config"))
            open_folder_reply(c, p->config_dir);
        else
            respond_error(c, 400, "unknown folder");
    } else if (!strcmp(r->path, "/api/vmu/folder")) {
        open_folder_reply(c, ctl_paths(ctl)->vmu_dir);
    } else if (starts_with(r->path, "/api/ata/")) {
        ata_route(s, c, r->path + 9, body);
    } else if (!strcmp(r->path, "/api/vmu/import") || !strcmp(r->path, "/api/vmu/delete") ||
               !strcmp(r->path, "/api/vmu/new") || !strcmp(r->path, "/api/vmu/edit") ||
               !strcmp(r->path, "/api/vmu/remove") || !strcmp(r->path, "/api/vmu/transfer") ||
               !strcmp(r->path, "/api/gravatar") ||
               !strcmp(r->path, "/api/dcnow/id") || !strcmp(r->path, "/api/dcnow/profile") ||
               !strcmp(r->path, "/api/profile")) {
        respond_error(c, 200, "This isn't in the C version of DreamDial yet: use the Python app (dreamdial_gui.py) for it.");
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
    char *end = NULL, *p, *line, *sp1, *sp2, *q;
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
    if (!g_mail_lock) {
        g_mail_lock = plat_mutex_new();
        if (!g_mail_lock || plat_sockpair(g_wake) != 0) {
            free(s);
            return NULL;
        }
    }
    s->ls = plat_tcp_listen_local(port, bound);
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
        else if (m->kind != MAIL_WAKE && s->mail_fn)
            s->mail_fn(s->mail_ctx, m->kind, m->gen, m->code);
        free(m->text);
        free(m);
    }
}

void gui_server_run(gui_server *s, void (*tick)(void *ctx), void *ctx)
{
    uint64_t next_tick = plat_now_ms() + 1000;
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
            if (tick)
                tick(ctx);
        }
    }
}
