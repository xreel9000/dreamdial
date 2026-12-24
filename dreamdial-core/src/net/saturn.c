/* SPDX-License-Identifier: MPL-2.0 */
/* saturn.c - see saturn.h.
 *
 * How two players meet. Directly: the caller connects to TCP 65432 of the one
 * waiting, says "readyip" and gets "g2gip". Or through the match service, which
 * tells each the other's address and UDP port (ours is found with STUN, from the
 * same socket the game will use, so the router lets the other player in). Then
 * all goes over UDP: the waiting side's port 20001, the calling side's 20002,
 * with a PING_SHIRO every second. */
#include "saturn.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../app/log.h"
#include "../util/json.h"
#include "https.h"

#define MATCH_URL "https://saturn.dreampipe.net/match_service.php"
#define MATCH_KEY "mySuperSecretSaturnKey1234"      /* the same for everyone; not a secret */
#define STUN_HOST "stun.l.google.com"
#define STUN_PORT 19302
#define TCP_PORT 65432
#define UDP_WAIT 20001
#define UDP_CALL 20002
#define WAIT_MS 120000
#define SILENT_MS 30000
#define CONNECT_MS 10000
#define BUF 2048

static const sat_server *servers;
static int nservers;
static saturn_test T;

void saturn_set_servers(const sat_server *list, int n)
{
    servers = list;
    nservers = n;
}

void saturn_set_test(const saturn_test *t)
{
    memset(&T, 0, sizeof T);
    if (t)
        T = *t;
}

/* ---- the server list ---- */

static void copy_text(char *out, size_t cap, const char *p, size_t n)
{
    size_t i;
    if (n >= cap)
        n = cap - 1;
    for (i = 0; i < n; i++)
        out[i] = (unsigned char)p[i] < 0x20 || (unsigned char)p[i] > 0x7E ? '?' : p[i];
    out[n] = 0;
}

static int is_key(const char *p, size_t n, const char *key)
{
    return strlen(key) == n && !memcmp(p, key, n);
}

int saturn_parse_servers(const char *text, size_t n, sat_server *out, int max)
{
    size_t at = 0;
    int k = 0, in = 0;          /* in: out[k] is being filled */
    while (at < n) {
        const char *p = text + at, *eq;
        size_t len = 0, kl, vl;
        while (at + len < n && p[len] != '\n')
            len++;
        at += len + 1;
        while (len && isspace((unsigned char)*p))
            p++, len--;
        while (len && isspace((unsigned char)p[len - 1]))
            len--;
        if (!len || *p == ';' || *p == '#')
            continue;
        if (*p == '[') {
            if (in && out[k].host[0] && out[k].port)
                k++;
            in = 0;
            if (k < max && len > 9 && !memcmp(p, "[server:", 8) && p[len - 1] == ']') {
                in = 1;
                memset(&out[k], 0, sizeof out[k]);
                copy_text(out[k].code, sizeof out[k].code, p + 8, len - 9);
                snprintf(out[k].magic, sizeof out[k].magic, "AUTH");
            }
            continue;
        }
        if (!in || !(eq = memchr(p, '=', len)))
            continue;
        kl = (size_t)(eq - p);
        vl = len - kl - 1;
        eq++;
        while (kl && isspace((unsigned char)p[kl - 1]))
            kl--;
        while (vl && isspace((unsigned char)*eq))
            eq++, vl--;
        if (is_key(p, kl, "name"))
            copy_text(out[k].name, sizeof out[k].name, eq, vl);
        else if (is_key(p, kl, "host") && vl < sizeof out[k].host)
            copy_text(out[k].host, sizeof out[k].host, eq, vl);
        else if (is_key(p, kl, "port")) {
            char num[8];
            long v;
            copy_text(num, sizeof num, eq, vl);
            v = strtol(num, NULL, 10);
            out[k].port = v > 0 && v < 65536 ? (uint16_t)v : 0;
        } else if (is_key(p, kl, "shared_secret") && vl < sizeof out[k].secret)
            copy_text(out[k].secret, sizeof out[k].secret, eq, vl);
        else if (is_key(p, kl, "auth_magic") && vl && vl < sizeof out[k].magic)
            copy_text(out[k].magic, sizeof out[k].magic, eq, vl);
        else if (is_key(p, kl, "handler") && is_key(eq, vl, "transparent"))
            out[k].magic[0] = 0;        /* no login, whatever else it says */
        else if (is_key(p, kl, "ppp_fix_delimiters"))
            out[k].ppp_flags = vl && strchr("tTyY1", *eq) != NULL;
    }
    if (in && k < max && out[k].host[0] && out[k].port)
        k++;
    return k;
}

/* ---- the number ---- */

/* not in the list: the scripts have it built in too */
static const sat_server SEGA_RALLY_2 = { "0352002700", "Sega Rally 2", "shumania.ddns.net", 21330, "", "", 0, 1 };

int saturn_is_dreamcast(const saturn_call *c)
{
    return c->server && c->server->dreamcast;
}

static int all_digits(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return 0;
    return n > 0;
}

/* four numbers of 1 to 3 digits; step = 1 when a '*' stands between them */
static int number_ip(const char *s, size_t n, int star, uint32_t *ip)
{
    uint32_t v = 0;
    size_t i = 0;
    int k;
    for (k = 0; k < 4; k++) {
        unsigned part = 0, nd = 0;
        while (i < n && nd < 3 && s[i] >= '0' && s[i] <= '9')
            part = part * 10 + (unsigned)(s[i++] - '0'), nd++;
        if (!nd || part > 255 || (!star && nd != 3))
            return -1;
        v = v << 8 | part;
        if (star && k < 3 && (i >= n || s[i++] != '*'))
            return -1;
    }
    *ip = v;
    return i == n && v ? 0 : -1;
}

sat_kind saturn_parse_number(const char *d, saturn_call *out)
{
    static const char *const XBAND[] = { "18002071194", "19209492263", "0120717360", "0355703001" };
    size_t n = d ? strlen(d) : 0, i;
    int k;
    memset(out, 0, sizeof *out);
    if (!n)
        return SAT_NONE;
    if (!strcmp(d, "0") || !strcmp(d, "00"))
        return out->kind = SAT_WAIT;
    for (k = 0; k < nservers; k++)
        if (!strcmp(d, servers[k].code)) {
            out->server = &servers[k];
            return out->kind = SAT_SERVER;
        }
    if (!strcmp(d, SEGA_RALLY_2.code)) {
        out->server = &SEGA_RALLY_2;
        return out->kind = SAT_SERVER;
    }
    for (i = 0; i < sizeof XBAND / sizeof XBAND[0]; i++)
        if (!strcmp(d, XBAND[i]))
            return out->kind = SAT_XBAND;
    if (n < 5 || d[0] != '#' || d[n - 1] != '#')
        return SAT_NONE;
    d++;
    n -= 2;
    if (n == 3 && all_digits(d, 3)) {
        snprintf(out->game, sizeof out->game, "%.2s", d + 1);
        return out->kind = d[0] == '0' ? SAT_WAIT : SAT_CALL;
    }
    if (n > 2 && !memcmp(d + n - 2, "*1", 2) && number_ip(d, n - 2, 1, &out->ip) == 0)
        return out->kind = SAT_XBAND;
    if (number_ip(d, n, 1, &out->ip) == 0 || (n == 12 && number_ip(d, n, 0, &out->ip) == 0))
        return out->kind = SAT_CALL_IP;
    return SAT_NONE;
}

/* ---- the tunnel's packets ---- */

static const char DATA_SPLIT[] = "<dataSplit>", PACKET_SPLIT[] = "<packetSplit>";
#define DSN (sizeof DATA_SPLIT - 1)
#define PSN (sizeof PACKET_SPLIT - 1)

size_t sat_tx_add(sat_tx *t, const uint8_t *p, size_t n, uint8_t out[SAT_PACKET])
{
    size_t at = 0;
    int i;
    if (n > SAT_PIECE)
        n = SAT_PIECE;
    if (t->n < SAT_KEEP)
        t->n++;
    for (i = t->n - 1; i > 0; i--) {
        memcpy(t->data[i], t->data[i - 1], t->len[i - 1]);
        t->len[i] = t->len[i - 1];
    }
    memcpy(t->data[0], p, n);
    t->len[0] = n;
    for (i = 0; i < t->n; i++) {
        if (i) {
            memcpy(out + at, PACKET_SPLIT, PSN);
            at += PSN;
        }
        memcpy(out + at, t->data[i], t->len[i]);
        at += t->len[i];
        at += (size_t)snprintf((char *)out + at, SAT_PACKET - at, "%s%lu", DATA_SPLIT, t->seq - (unsigned long)i);
    }
    t->seq++;
    return at;
}

static size_t find(const uint8_t *p, size_t n, const char *what, size_t wn)
{
    size_t i;
    for (i = 0; i + wn <= n; i++)
        if (p[i] == (uint8_t)what[0] && !memcmp(p + i, what, wn))
            return i;
    return n;
}

size_t sat_rx_packet(sat_rx *r, const uint8_t *p, size_t n, uint8_t *out, size_t cap)
{
    struct { const uint8_t *d; size_t len; unsigned long seq; } v[16];
    int k = 0, i;
    size_t at = 0, put = 0;
    while (at < n && k < 16) {
        size_t len = find(p + at, n - at, PACKET_SPLIT, PSN), ds = find(p + at, len, DATA_SPLIT, DSN), j;
        unsigned long seq = 0;
        if (ds == len || len - ds - DSN < 1 || len - ds - DSN > 9)
            break;
        for (j = ds + DSN; j < len; j++) {
            if (p[at + j] < '0' || p[at + j] > '9')
                return 0;
            seq = seq * 10 + (unsigned long)(p[at + j] - '0');
        }
        v[k].d = p + at;
        v[k].len = ds;
        v[k++].seq = seq;
        at += len + PSN;
    }
    if (!k || v[0].seq < r->want)
        return 0;                       /* the second copy, or late */
    for (i = k - 1; i >= 0; i--) {      /* oldest first */
        if (v[i].seq < r->want)
            continue;
        if (v[i].len > cap - put)
            break;
        r->lost += v[i].seq - r->want;
        r->made_up += i > 0;
        memcpy(out + put, v[i].d, v[i].len);
        put += v[i].len;
        r->want = v[i].seq + 1;
    }
    return put;
}

/* ---- the call ---- */

typedef struct { uint8_t b[BUF]; size_t n; } buf_t;

typedef struct {
    plat_serial *ser;
    const link_config_t *cfg;
    buf_t up, down;             /* from the Saturn, to the Saturn */
    int use_dcd;
    uint64_t lost_at;
    char tail[16];              /* "NO CARRIER" from a modem without carrier detect */
    link_end_t why;
} sat_t;
static sat_t S;

static void took(buf_t *b, size_t n)
{
    b->n -= n;
    memmove(b->b, b->b + n, b->n);
}

static void to_saturn(const char *text)
{
    size_t n = strlen(text);
    if (S.down.n + n <= BUF) {
        memcpy(S.down.b + S.down.n, text, n);
        S.down.n += n;
    }
}

/* One round: the serial port, the caller's sockets (e[0..n-1]) and the call's
 * other work. 0 = the call is over (S.why). */
static int turn(plat_pollent *e, size_t n, int timeout)
{
    plat_pollent all[80];
    size_t nt = 0;
    int got = 0;
    long r;
    uint64_t now;
    memcpy(all, e, n * sizeof *e);
    if (S.cfg->task_fill)
        nt = S.cfg->task_fill(S.cfg->ctx, all + n, sizeof all / sizeof all[0] - 1 - n, &timeout);
    plat_poll_serial(all, n + nt, S.ser, (S.up.n < BUF ? PLAT_READ : 0) | (S.down.n ? PLAT_WRITE : 0), &got, timeout);
    if (S.cfg->task_done)
        S.cfg->task_done(S.cfg->ctx, all + n, nt);
    memcpy(e, all, n * sizeof *e);
    now = plat_now_ms();
    if (plat_stop_requested()) {
        S.why = LINK_END_STOP;
        return 0;
    }
    if (S.up.n < BUF && (got & PLAT_READ)) {
        r = plat_serial_read(S.ser, S.up.b + S.up.n, BUF - S.up.n);
        if (r == PLAT_ERR) {
            S.why = LINK_END_HANGUP;
            return 0;
        }
        if (r > 0) {
            if (!S.use_dcd) {           /* as the scripts do: look for the modem's own words */
                char w[sizeof S.tail + BUF + 1];
                size_t tn = strlen(S.tail), i;
                memcpy(w, S.tail, tn);
                for (i = 0; i < (size_t)r; i++)
                    w[tn + i] = S.up.b[S.up.n + i] ? (char)S.up.b[S.up.n + i] : 1;
                w[tn + i] = 0;
                if (strstr(w, "NO CARRIER")) {
                    S.why = LINK_END_HANGUP;
                    return 0;
                }
                tn += i;
                snprintf(S.tail, sizeof S.tail, "%s", w + (tn > 9 ? tn - 9 : 0));
            }
            S.up.n += (size_t)r;
        }
    }
    if (S.down.n) {
        r = plat_serial_write(S.ser, S.down.b, S.down.n);
        if (r > 0)
            took(&S.down, (size_t)r);
    }
    if (S.use_dcd && plat_serial_carrier(S.ser) == 0) {
        if (!S.lost_at)
            S.lost_at = now;
        if (now - S.lost_at >= 1000) {
            S.why = LINK_END_HANGUP;    /* a Saturn just hangs up: there is no goodbye to see */
            return 0;
        }
    } else {
        S.lost_at = 0;
    }
    return 1;
}

static int parse_ip(const char *s, uint32_t *ip)
{
    unsigned a, b, c, d;
    if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
        return -1;
    *ip = a << 24 | b << 16 | c << 8 | d;
    return 0;
}

static int resolve(const char *host, uint32_t *ip)
{
    char text[64];
    return plat_resolve_ipv4(host, text, sizeof text) == 0 ? parse_ip(text, ip) : -1;
}

/* a connected socket; PLAT_BADSOCK = no (S.why is set if the call ended) */
static plat_sock connect_to(uint32_t ip, uint16_t port)
{
    uint64_t until = plat_now_ms() + CONNECT_MS;
    plat_sock s = plat_tcp_connect(ip, port);
    while (s != PLAT_BADSOCK && plat_now_ms() < until) {
        plat_pollent e = { s, PLAT_WRITE, 0 };
        if (!turn(&e, 1, 100))
            break;
        if (e.got) {
            if (plat_connect_error(s) == 0)
                return s;
            break;
        }
    }
    if (s != PLAT_BADSOCK)
        plat_close(s);
    return PLAT_BADSOCK;
}

static void went_up(const char *what, uint64_t *up_at)
{
    *up_at = plat_now_ms();
    dpc_log(LOG_INFO, "%s", what);
    if (S.cfg->on_up)
        S.cfg->on_up(S.cfg->ctx);
}

/* ---- a game's server: TCP, byte for byte ---- */

/* every PPP frame mark twice, never more (a server that wants both a start and an end mark) */
static size_t double_flags(const uint8_t *p, size_t n, uint8_t *out, int *was_flag)
{
    size_t i, k = 0;
    for (i = 0; i < n; i++) {
        if (p[i] == 0x7E) {
            if (!*was_flag) {
                out[k++] = 0x7E;
                out[k++] = 0x7E;
            }
            *was_flag = 1;
        } else {
            out[k++] = p[i];
            *was_flag = 0;
        }
    }
    return k;
}

static link_end_t run_server(const sat_server *sv, uint64_t *up_at)
{
    const char *name = sv->name[0] ? sv->name : sv->host;
    uint32_t ip;
    plat_sock s;
    static buf_t out;
    int up_flag = 0, down_flag = 0;
    if (resolve(sv->host, &ip) != 0) {
        dpc_log(LOG_WARN, "Can't find the %s server. Check this PC's internet connection.", name);
        return LINK_END_NO_SERVER;
    }
    s = connect_to(ip, sv->port);
    if (s == PLAT_BADSOCK) {
        if (S.why != LINK_END_ERROR)
            return S.why;
        dpc_log(LOG_WARN, "The %s server doesn't answer. It may be down: try again later.", name);
        return LINK_END_NO_SERVER;
    }
    S.why = LINK_END_NO_SERVER;
    if (sv->magic[0] && sv->secret[0]) {
        uint8_t m[128], ok = 0;
        size_t mn = strlen(sv->magic), sn = strlen(sv->secret);
        uint64_t until = plat_now_ms() + 5000;
        long r = PLAT_AGAIN;
        memcpy(m, sv->magic, mn);
        m[mn] = (uint8_t)sn;
        memcpy(m + mn + 1, sv->secret, sn);
        plat_send(s, m, mn + 1 + sn);       /* a new connection: it fits */
        while (plat_now_ms() < until && r == PLAT_AGAIN) {
            plat_pollent e = { s, PLAT_READ, 0 };
            if (!turn(&e, 1, 100)) {
                plat_close(s);
                return S.why;
            }
            if (e.got)
                r = plat_recv(s, &ok, 1);
        }
        if (r != 1 || ok != 1) {
            dpc_log(LOG_WARN, "The %s server refused the login.", name);
            plat_close(s);
            return LINK_END_NO_SERVER;
        }
    }
    {
        char text[80];
        snprintf(text, sizeof text, "Connected to the %s server", name);
        went_up(text, up_at);
    }
    out.n = 0;
    for (;;) {
        plat_pollent e;
        long r;
        e.s = s;
        e.want = (S.down.n < BUF / 2 ? PLAT_READ : 0) | (out.n ? PLAT_WRITE : 0);
        e.got = 0;
        if (!turn(&e, 1, 50))
            break;
        if (S.up.n && out.n + 2 * S.up.n <= BUF) {
            if (sv->ppp_flags)
                out.n += double_flags(S.up.b, S.up.n, out.b + out.n, &up_flag);
            else {
                memcpy(out.b + out.n, S.up.b, S.up.n);
                out.n += S.up.n;
            }
            S.up.n = 0;
        } else if (S.up.n && !out.n) {
            memcpy(out.b, S.up.b, BUF / 2);
            if (sv->ppp_flags)
                out.n = double_flags(S.up.b, BUF / 2, out.b, &up_flag);
            else
                out.n = BUF / 2;
            took(&S.up, BUF / 2);
        }
        if (out.n && (r = plat_send(s, out.b, out.n)) > 0)
            took(&out, (size_t)r);
        if (S.down.n < BUF / 2 && (e.got & PLAT_READ)) {
            uint8_t in[BUF / 4];
            r = plat_recv(s, in, sizeof in);
            if (r > 0) {
                if (sv->ppp_flags)
                    S.down.n += double_flags(in, (size_t)r, S.down.b + S.down.n, &down_flag);
                else {
                    memcpy(S.down.b + S.down.n, in, (size_t)r);
                    S.down.n += (size_t)r;
                }
            } else if (r != PLAT_AGAIN) {
                S.why = LINK_END_SERVER;
                break;
            }
        }
    }
    plat_close(s);
    return S.why;
}

/* ---- finding the other player ---- */

typedef struct {
    plat_sock udp;
    uint32_t stun_ip;
    uint16_t stun_port;
    uint8_t id[12];
    uint32_t my_ip;             /* as the internet sees us; 0 = not known yet */
    uint16_t my_port;
    https_req *req;
    char action[12];            /* what req asks for */
} meet_t;

static void stun_ask(meet_t *m)
{
    uint8_t q[20] = { 0, 1, 0, 0, 0x21, 0x12, 0xA4, 0x42 };
    int i;
    for (i = 0; i < 12; i++)
        m->id[i] = (uint8_t)plat_random32();
    memcpy(q + 8, m->id, 12);
    plat_sendto(m->udp, q, sizeof q, m->stun_ip, m->stun_port);
}

/* MAPPED-ADDRESS or XOR-MAPPED-ADDRESS (RFC 8489) */
static void stun_answer(meet_t *m, const uint8_t *p, size_t n)
{
    size_t at = 20;
    if (n < 20 || p[0] != 1 || p[1] != 1 || memcmp(p + 8, m->id, 12))
        return;
    while (n - at >= 4) {
        unsigned type = (unsigned)p[at] << 8 | p[at + 1], len = (unsigned)p[at + 2] << 8 | p[at + 3];
        at += 4;
        if (len > n - at)
            return;
        if ((type == 1 || type == 0x20) && len >= 8 && p[at + 1] == 1) {
            uint32_t ip = (uint32_t)p[at + 4] << 24 | (uint32_t)p[at + 5] << 16 | (uint32_t)p[at + 6] << 8 | p[at + 7];
            unsigned port = (unsigned)p[at + 2] << 8 | p[at + 3];
            if (type == 0x20) {
                ip ^= 0x2112A442u;
                port ^= 0x2112;
            }
            m->my_ip = ip;
            m->my_port = (uint16_t)port;
            if (type == 0x20)
                return;
        }
        at += (len + 3) & ~3u;
        if (at > n)
            return;
    }
}

static void match_ask(meet_t *m, const char *action, const char *game)
{
    char url[400];
    https_opts o;
    size_t n;
    snprintf(m->action, sizeof m->action, "%s", action);
    n = (size_t)snprintf(url, sizeof url, "%s?action=%s&gameID=%s&client_ip=%03u%03u%03u%03u&key=%s",
                         T.match_url ? T.match_url : MATCH_URL, action, game, (unsigned)(m->my_ip >> 24),
                         (unsigned)(m->my_ip >> 16 & 255), (unsigned)(m->my_ip >> 8 & 255), (unsigned)(m->my_ip & 255),
                         MATCH_KEY);
    if (!strcmp(action, "wait") || !strcmp(action, "match"))
        snprintf(url + n, sizeof url - n, "&port=%u", m->my_port);
    memset(&o, 0, sizeof o);
    o.url = url;
    o.max_body = 4096;
    o.timeout_ms = 8000;
    m->req = https_start(&o);
}

/* 1 = the other player's address, 0 = nobody (yet), -1 = no usable answer */
static int match_answer(const char *body, size_t n, uint32_t *ip, uint16_t *port)
{
    json *j = json_parse(body, n, NULL, 0), *a;
    const char *st = json_get_str(j, "status", "");
    int r = j ? 0 : -1;
    if (!strcmp(st, "matched") || !strcmp(st, "found opponent")) {
        r = -1;
        a = json_get(j, "opponent ip_address");
        if (a && a->type == JSON_ARR && a->len == 2 && a->items[0].type == JSON_STR &&
            a->items[0].len == 12 && number_ip(a->items[0].str, 12, 0, ip) == 0) {
            const json *pj = &a->items[1];
            long v = pj->type == JSON_STR ? strtol(pj->str, NULL, 10) : pj->is_int ? (long)pj->i : 0;
            if (v > 0 && v < 65536) {
                *port = (uint16_t)v;
                r = 1;
            }
        }
    }
    json_free(j);
    return r;
}

/* The match service: 1 = found, 0 = not (S.why is set if the call ended).
 * ls: also take direct calls while waiting. */
static int meet(plat_sock udp, plat_sock ls, const saturn_call *c, uint32_t *ip, uint16_t *port)
{
    uint64_t start = plat_now_ms(), stun_at = 0, ask_at = 0, asked = 0;
    unsigned wait = T.wait_ms ? T.wait_ms : WAIT_MS;
    int waiting = c->kind == SAT_WAIT, registered = 0, found = 0, told = 0, tries = 0;
    plat_sock conn = PLAT_BADSOCK;
    uint32_t conn_ip = 0;
    meet_t m;
    memset(&m, 0, sizeof m);
    m.udp = udp;
    if (!waiting && wait > 20000)
        wait = 20000;
    if (c->game[0]) {
        m.stun_port = T.stun_port ? T.stun_port : STUN_PORT;
        if (resolve(T.stun_host ? T.stun_host : STUN_HOST, &m.stun_ip) != 0) {
            dpc_log(LOG_WARN, "Can't look for players. Check this PC's internet connection.");
            if (!waiting)
                return 0;
        }
    }
    while (!found && plat_now_ms() - start < wait) {
        plat_pollent e[4];
        size_t n = 0, nh = 0;
        int timeout = 100, i_ls = -1, i_conn = -1;
        uint64_t now = plat_now_ms();
        uint8_t in[1024];
        uint32_t from;
        uint16_t fp;
        long r;
        /* our address: again every 5 s, which also keeps the router's door open */
        if (m.stun_ip && now >= stun_at) {
            stun_at = now + (m.my_ip ? 5000 : 1000);
            stun_ask(&m);
        }
        if (!m.my_ip && m.stun_ip && !told && now - start > 6000) {
            told = 1;
            dpc_log(LOG_WARN, "Can't find this PC's internet address: the network may block it.");
        }
        if (m.my_ip && !m.req && now >= ask_at) {
            asked = now;
            match_ask(&m, !waiting ? "match" : registered ? "status" : "wait", c->game);
            if (!m.req)
                break;
        }
        e[n].s = udp;
        e[n].want = PLAT_READ;
        e[n++].got = 0;
        if (conn != PLAT_BADSOCK) {
            i_conn = (int)n;
            e[n].s = conn;
        } else if (ls != PLAT_BADSOCK) {
            i_ls = (int)n;
            e[n].s = ls;
        }
        if (i_conn >= 0 || i_ls >= 0) {
            e[n].want = PLAT_READ;
            e[n++].got = 0;
        }
        if (m.req)
            nh = https_poll_fill(m.req, e + n, 1, &timeout);
        if (!turn(e, n + nh, timeout))
            break;
        while ((r = plat_recvfrom(udp, in, sizeof in, &from, &fp)) >= 0)
            if (from == m.stun_ip)
                stun_answer(&m, in, (size_t)r);
        if (i_ls >= 0 && e[i_ls].got)
            conn = plat_tcp_accept(ls, &conn_ip, &fp);
        if (i_conn >= 0 && e[i_conn].got) {
            r = plat_recv(conn, in, sizeof in);
            if (r == 7 && !memcmp(in, "readyip", 7)) {
                plat_send(conn, "g2gip", 5);
                *ip = conn_ip;
                *port = T.call_udp ? T.call_udp : UDP_CALL;
                found = 1;
            } else if (r != PLAT_AGAIN) {
                plat_close(conn);
                conn = PLAT_BADSOCK;
            }
        }
        if (m.req && https_poll_done(m.req, e + n, nh) != HTTPS_BUSY) {
            int ok = https_state(m.req) == HTTPS_DONE && https_status(m.req) == 200, a = -1;
            size_t bn = 0;
            const char *body = ok ? https_body(m.req, &bn) : NULL;
            if (!strcmp(m.action, "wait")) {
                registered = ok;
                if (ok)
                    dpc_log(LOG_INFO, "Waiting for another player to call...");
            } else if (body && (a = match_answer(body, bn, ip, port)) == 1) {
                found = 1;
            }
            if (!ok || (a < 0 && strcmp(m.action, "wait"))) {
                dpc_log(LOG_DEBUG, "Match service: %s", ok ? "an answer we can't read" : https_error(m.req)[0] ?
                        https_error(m.req) : "error page");
                if (++tries == 3)
                    dpc_log(LOG_WARN, "The match service doesn't answer. It may be down: try again later.");
            }
            https_free(m.req);
            m.req = NULL;
            ask_at = asked + 1500;
            if (!waiting && (a == 0 || tries >= 3)) {
                if (a == 0)
                    dpc_log(LOG_INFO, "Nobody is waiting in this game right now.");
                break;
            }
        }
    }
    if (m.req)
        https_free(m.req);
    m.req = NULL;
    if (conn != PLAT_BADSOCK) {
        plat_sleep_ms(50);
        plat_close(conn);
    }
    /* off the list, unless the match itself took us off; short, the Saturn is waiting */
    if (registered && !(found && !conn_ip)) {
        uint64_t until = plat_now_ms() + 3000;
        match_ask(&m, "timeout", c->game);
        while (m.req && plat_now_ms() < until && https_state(m.req) == HTTPS_BUSY) {
            plat_pollent e;
            int timeout = 100;
            size_t n = https_poll_fill(m.req, &e, 1, &timeout);
            plat_poll(&e, n, timeout);
            https_poll_done(m.req, &e, n);
        }
        if (m.req)
            https_free(m.req);
    }
    if (!found && waiting && S.why == LINK_END_ERROR)
        dpc_log(LOG_INFO, "Nobody called.");
    return found;
}

/* a direct call: "readyip" / "g2gip" */
static int call_direct(uint32_t ip)
{
    uint64_t until;
    int ok = 0;
    plat_sock s = connect_to(ip, T.tcp_port ? T.tcp_port : TCP_PORT);
    if (s == PLAT_BADSOCK) {
        if (S.why == LINK_END_ERROR)
            dpc_log(LOG_WARN, "The other player doesn't answer. They must be waiting for a call, with TCP port %d open.", TCP_PORT);
        return 0;
    }
    plat_send(s, "readyip", 7);
    until = plat_now_ms() + CONNECT_MS;
    while (plat_now_ms() < until) {
        plat_pollent e = { s, PLAT_READ, 0 };
        char in[16];
        long r;
        if (!turn(&e, 1, 100))
            break;
        if (!e.got)
            continue;
        r = plat_recv(s, in, sizeof in);
        if (r != PLAT_AGAIN) {
            ok = r == 5 && !memcmp(in, "g2gip", 5);
            break;
        }
    }
    plat_close(s);
    if (!ok && S.why == LINK_END_ERROR)
        dpc_log(LOG_WARN, "The other player's side didn't answer as expected.");
    return ok;
}

/* ---- the game: UDP between the two players ---- */

static int is_text(const uint8_t *p, long n, const char *t)
{
    return n == (long)strlen(t) && !memcmp(p, t, (size_t)n);
}

static void exchange(plat_sock udp, uint32_t ip, uint16_t port, uint64_t *up_at)
{
    static sat_tx tx;
    sat_rx rx;
    unsigned silent = T.silent_ms ? T.silent_ms : SILENT_MS;
    uint64_t start = plat_now_ms(), heard = start, ping_at = start, pinged = 0;
    unsigned long sum = 0, pongs = 0, worst = 0;
    int heard_any = 0;
    memset(&tx, 0, sizeof tx);
    memset(&rx, 0, sizeof rx);
    plat_sendto(udp, "OPEN_SHIRO", 10, ip, port);
    for (;;) {
        plat_pollent e = { udp, 0, 0 };
        uint8_t p[2048];
        uint32_t from;
        uint16_t fp;
        uint64_t now = plat_now_ms();
        int timeout = ping_at > now ? (int)(ping_at - now) : 0;
        long r;
        e.want = S.down.n < BUF / 2 ? PLAT_READ : 0;
        if (!turn(&e, 1, timeout < 50 ? timeout : 50))
            break;
        now = plat_now_ms();
        if (now >= ping_at) {
            ping_at = now + 1000;
            pinged = now;
            plat_sendto(udp, "PING_SHIRO", 10, ip, port);
        }
        while (S.up.n) {                /* the scripts send all twice: a lost packet costs nothing */
            size_t n = S.up.n < SAT_PIECE ? S.up.n : SAT_PIECE, len = sat_tx_add(&tx, S.up.b, n, p);
            took(&S.up, n);
            plat_sendto(udp, p, len, ip, port);
            plat_sendto(udp, p, len, ip, port);
        }
        while (S.down.n <= BUF - SAT_PACKET && (r = plat_recvfrom(udp, p, sizeof p, &from, &fp)) >= 0) {
            if (from != ip)
                continue;
            port = fp;                  /* a router may have changed it */
            heard = now;
            if (!heard_any) {
                heard_any = 1;
                went_up("Connected to the other player - have fun!", up_at);
            }
            if (is_text(p, r, "PING_SHIRO"))
                plat_sendto(udp, "PONG_SHIRO", 10, ip, port);
            else if (is_text(p, r, "PONG_SHIRO")) {
                unsigned long ms = (unsigned long)(now - pinged);
                if (pinged && ms < 500) {
                    sum += ms;
                    pongs++;
                    if (ms > worst)
                        worst = ms;
                }
            } else if (!is_text(p, r, "OPEN_SHIRO"))
                S.down.n += sat_rx_packet(&rx, p, (size_t)r, S.down.b + S.down.n, BUF - S.down.n);
        }
        if (now - heard > silent) {
            S.why = heard_any ? LINK_END_PLAYER : LINK_END_NO_PLAYER;
            if (!heard_any)
                dpc_log(LOG_WARN, "Found the other player, but nothing arrives from them. A router may block it: UDP port %d or %d.",
                        UDP_WAIT, UDP_CALL);
            break;
        }
    }
    if (pongs)
        dpc_log(LOG_INFO, "Ping to the other player: average %lu ms, at most %lu", sum / pongs, worst);
    if (rx.want)
        dpc_log(LOG_TECH, "From the other player: %lu packets, %lu made up for, %lu lost", rx.want, rx.made_up, rx.lost);
}

link_end_t saturn_run(plat_serial *ser, const link_config_t *cfg)
{
    const saturn_call *c = cfg->saturn;
    uint64_t up_at = 0;
    memset(&S, 0, sizeof S);
    S.ser = ser;
    S.cfg = cfg;
    S.why = LINK_END_ERROR;             /* = still going */
    S.use_dcd = plat_serial_carrier(ser) == 1;
    if (c->kind == SAT_SERVER) {
        S.why = run_server(c->server, &up_at);
    } else if (c->kind == SAT_XBAND) {
        dpc_log(LOG_WARN, "XBAND games aren't supported yet.");
        S.why = LINK_END_NO_PLAYER;
    } else {
        int waiting = c->kind == SAT_WAIT, found;
        uint32_t ip = c->ip;
        uint16_t w = T.wait_udp ? T.wait_udp : UDP_WAIT, k = T.call_udp ? T.call_udp : UDP_CALL, port = w;
        plat_sock udp = plat_udp_open(waiting ? w : k, NULL), ls = PLAT_BADSOCK;
        if (udp == PLAT_BADSOCK) {
            dpc_log(LOG_WARN, "Another program is using UDP port %u.", waiting ? w : k);
            S.why = LINK_END_NO_PLAYER;
        } else {
            if (waiting && (ls = plat_tcp_listen(T.tcp_port ? T.tcp_port : TCP_PORT)) == PLAT_BADSOCK)
                dpc_log(LOG_DEBUG, "TCP port %d is taken: no direct calls", TCP_PORT);
            if (c->kind == SAT_CALL_IP) {
                dpc_log(LOG_INFO, "Calling the other player...");
                found = call_direct(ip);
            } else {
                dpc_log(LOG_INFO, waiting ? "Ready for another player" : "Looking for another player...");
                found = meet(udp, ls, c, &ip, &port);
            }
            if (ls != PLAT_BADSOCK)
                plat_close(ls);
            if (found) {
                if (waiting)            /* the game expects its modem to say so */
                    to_saturn("RING\r\nCONNECT\r\n");
                exchange(udp, ip, port, &up_at);
            } else if (S.why == LINK_END_ERROR) {
                S.why = LINK_END_NO_PLAYER;
            }
            plat_close(udp);
        }
    }
    if (up_at && cfg->on_down)
        cfg->on_down(cfg->ctx);
    link_log_end(S.why, up_at);
    return S.why;
}
