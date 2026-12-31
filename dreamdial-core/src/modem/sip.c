/* SPDX-License-Identifier: MPL-2.0 */
/* sip.c - see sip.h. */
#include "sip.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "../util/buf.h"
#include "../app/log.h"

#define FS 8000
#define T1_MS 500
#define T2_MS 4000
#define GAP_LOG_MS 40
#define MAX_HDRS 64
#define UA "DreamDial softmodem"

/* ------------------------------------------------------------------ RTP */

static void rx_push(rtp_t *r, uint8_t v)
{
    if (r->rx_len == RTP_RING) {                /* nobody reading: drop the oldest */
        r->rx_head = (r->rx_head + 1) % RTP_RING;
        r->rx_len--;
        r->overflow++;
    }
    r->rx[(r->rx_head + r->rx_len) % RTP_RING] = v;
    r->rx_len++;
}

void rtp_input(rtp_t *r, const uint8_t *pkt, size_t n, uint64_t now_ms)
{
    rd_t rd = rd_init(pkt, n);
    uint8_t b0 = rd_u8(&rd), b1 = rd_u8(&rd);
    uint16_t seq = rd_u16(&rd);
    uint32_t ts = rd_u32(&rd);
    unsigned cc = b0 & 0x0F, pt = b1 & 0x7F;
    size_t plen, fill = 0, i;
    const uint8_t *payload;
    uint32_t ssrc = rd_u32(&rd);
    if (rd.err || (b0 >> 6) != 2) {
        r->bad++;
        return;
    }
    rd_bytes(&rd, 4 * (size_t)cc);              /* CSRCs */
    if (b0 & 0x10) {                            /* header extension */
        (void)rd_u16(&rd);
        rd_bytes(&rd, 4 * (size_t)rd_u16(&rd));
    }
    plen = rd_left(&rd);
    payload = rd.err ? NULL : rd.p + rd.pos;
    if (payload && (b0 & 0x20) && plen) {       /* padding */
        size_t pad = payload[plen - 1];
        plen = pad <= plen ? plen - pad : 0;
    }
    if (!payload) {
        r->bad++;
        return;
    }
    if (!r->first_arrival_ms)
        r->first_arrival_ms = now_ms ? now_ms : 1;
    if (r->last_arrival_ms) {
        unsigned gap = (unsigned)(now_ms - r->last_arrival_ms);
        if (gap > r->gap_max_ms)
            r->gap_max_ms = gap;
        if (gap > GAP_LOG_MS)
            r->gaps++;
    }
    r->last_arrival_ms = now_ms;
    if (pt != SIP_PCMU) {                       /* comfort noise (silence suppression on) or events */
        if (pt == SIP_CN)
            r->cn++;
        else
            r->other_pt++;
        return;
    }
    r->pkts++;
    if (plen != RTP_SPP)
        r->odd_size++;
    if (r->have_last && ssrc != r->last_ssrc) {
        r->restarts++;                          /* the adapter started a new stream: no gap to fill */
        r->have_last = 0;
    }
    if (r->have_last) {
        uint16_t d = (uint16_t)(seq - r->last_seq);
        /* where this packet starts on the timeline, from the timestamps and the size of the
         * packet before it (not this one's: sizes can change) */
        int32_t gap = (int32_t)(ts - (r->last_ts + (uint32_t)r->last_plen));
        if (d == 0 || d > 0x8000) {
            r->late++;                          /* duplicate / out of order: drop */
            r->discarded += plen;
            return;
        }
        if (d > 1)
            r->lost += (unsigned long)(d - 1);
        if (gap > 2 * FS || gap < -2 * FS) {
            r->restarts++;                      /* a new timeline: start from here */
            r->have_last = 0;
        } else if (gap > 0) {
            fill = (size_t)gap < FS / 5 ? (size_t)gap : FS / 5;     /* keep the timeline, at most 200 ms */
            r->concealed += fill;
            r->skipped += (unsigned long)gap - fill;
            if (d == 1)
                r->ts_jumps++;                  /* audio missing but no packet lost */
        } else if (gap < 0) {
            r->ts_jumps++;                      /* overlaps the packet before: nothing to fill */
        }
    }
    {
        double transit = (double)now_ms * (FS / 1000.0) - (double)ts;
        if (r->have_last) {
            double dd = transit - r->transit;
            if (dd < 0)
                dd = -dd;
            if (dd < 2147483648.0) {            /* timestamp wrap: ignore */
                r->jitter += (dd - r->jitter) / 16.0;
                if (r->jitter > r->max_jitter)
                    r->max_jitter = r->jitter;
            }
        }
        r->transit = transit;
    }
    r->have_last = 1;
    r->last_seq = seq;
    r->last_ts = ts;
    r->last_ssrc = ssrc;
    r->last_plen = plen;
    for (i = 0; i < fill; i++)
        rx_push(r, SIP_SILENCE);
    for (i = 0; i < plen; i++)
        rx_push(r, payload[i]);
    r->appended += fill + plen;
}

size_t rtp_backlog(const rtp_t *r)
{
    return r->rx_len;
}

size_t rtp_read(rtp_t *r, uint8_t *out, size_t n)
{
    size_t i;
    if (r->rx_len < n)
        return 0;
    for (i = 0; i < n; i++)
        out[i] = r->rx[(r->rx_head + i) % RTP_RING];
    r->rx_head = (r->rx_head + n) % RTP_RING;
    r->rx_len -= n;
    return n;
}

size_t rtp_flush(rtp_t *r)
{
    size_t n = r->rx_len;
    r->rx_head = r->rx_len = 0;
    r->dropped += n;
    return n;
}

void rtp_write(rtp_t *r, const uint8_t *data, size_t n)
{
    while (n) {
        size_t take = RTP_SPP - r->tx_len;
        if (take > n)
            take = n;
        memcpy(r->tx + r->tx_len, data, take);
        r->tx_len += take;
        data += take;
        n -= take;
        if (r->tx_len == RTP_SPP) {
            uint8_t pkt[12 + RTP_SPP];
            wr_t w = wr_init(pkt, sizeof pkt);
            wr_u8(&w, 0x80);
            wr_u8(&w, (uint8_t)((r->first_tx ? 0x80 : 0) | SIP_PCMU));
            wr_u16(&w, r->seq);
            wr_u32(&w, r->ts);
            wr_u32(&w, r->ssrc);
            memcpy(pkt + 12, r->tx, RTP_SPP);
            if (r->remote_port && r->sock != PLAT_BADSOCK &&
                plat_sendto(r->sock, pkt, sizeof pkt, r->remote_ip, r->remote_port) == (long)sizeof pkt)
                r->tx_pkts++;
            else
                r->tx_err++;
            r->first_tx = 0;
            r->seq++;
            r->ts += RTP_SPP;
            r->tx_len = 0;
        }
    }
}

void rtp_report(const rtp_t *r, char *out, size_t outlen)
{
    double secs = r->first_arrival_ms ? (double)(r->last_arrival_ms - r->first_arrival_ms) / 1000.0 : 0;
    snprintf(out, outlen,
             "RTP rx %lu pkts in %.1f s, lost %lu, late %lu, jitter %.2f ms (max %.2f), longest gap %u ms "
             "(%lu over %d ms), odd sizes %lu, comfort noise %lu, other types %lu, bad %lu, overflow %lu; "
             "samples concealed %lu, skipped %lu, discarded %lu; timestamp jumps %lu, stream restarts %lu; "
             "tx %lu pkts, %lu failed",
             r->pkts, secs, r->lost, r->late, r->jitter / 8.0, r->max_jitter / 8.0, r->gap_max_ms, r->gaps,
             GAP_LOG_MS, r->odd_size, r->cn, r->other_pt, r->bad, r->overflow,
             r->concealed, r->skipped, r->discarded, r->ts_jumps, r->restarts, r->tx_pkts, r->tx_err);
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* RTCP (RFC 3550 6.4): sender and receiver reports, several in one packet */
void rtcp_input(rtp_t *r, const uint8_t *p, size_t n)
{
    while (n >= 8 && (p[0] >> 6) == 2) {
        size_t len = 4 * ((size_t)(p[2] << 8 | p[3]) + 1), at = p[1] == 200 ? 28 : 8;
        int k, count = p[0] & 31;
        if (len > n)
            return;
        for (k = 0; (p[1] == 200 || p[1] == 201) && k < count && at + 24 <= len; k++, at += 24) {
            const uint8_t *b = p + at;
            long lost = (long)(b[5] & 0x7F) << 16 | (long)b[6] << 8 | b[7];
            if (b[5] & 0x80)
                lost -= 0x800000;               /* 24 bits, signed: duplicates count down */
            if (be32(b) != r->ssrc)
                continue;
            if (!r->reports++)
                dpc_log(LOG_DEBUG, "The adapter reports on the audio it gets (RTCP)");
            if (lost != r->peer_lost)
                dpc_log(LOG_TECH, "The adapter missed %ld audio packets (%ld in this call), jitter %.1f ms",
                        lost - r->peer_lost, lost, be32(b + 12) / 8.0);
            r->peer_lost = lost;
        }
        p += len;
        n -= len;
    }
}

static void rtp_reset(rtp_t *r)
{
    memset(r, 0, sizeof *r);
    r->sock = PLAT_BADSOCK;
    r->ctl = PLAT_BADSOCK;
    r->seq = (uint16_t)plat_random32();
    r->ts = plat_random32();
    r->ssrc = plat_random32();
    r->first_tx = 1;
}

/* ------------------------------------------------------------------ SIP messages */

typedef struct {
    char buf[SIP_MAX_MSG + 1];
    int is_request;
    const char *method, *uri;
    int code;
    int nh;
    const char *hn[MAX_HDRS], *hv[MAX_HDRS];
    const char *body;
} msg_t;

static const char *compact_name(const char *n)
{
    static const char *const map[][2] = {{"v", "via"}, {"f", "from"}, {"t", "to"}, {"i", "call-id"},
                                         {"m", "contact"}, {"l", "content-length"}, {"c", "content-type"},
                                         {"k", "supported"}};
    size_t i;
    for (i = 0; i < sizeof map / sizeof map[0]; i++)
        if (!strcmp(n, map[i][0]))
            return map[i][1];
    return n;
}

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r'))
        *--e = 0;
    return s;
}

/* 0 = parsed */
static int msg_parse(msg_t *m, const uint8_t *raw, size_t n)
{
    char *p, *end, *line, *nl, *sp;
    size_t i, len;
    m->is_request = 0;
    m->method = m->uri = NULL;
    m->code = 0;
    m->nh = 0;
    m->body = "";
    if (n == 0 || n > SIP_MAX_MSG)
        return -1;
    memcpy(m->buf, raw, n);
    m->buf[n] = 0;
    /* split head / body (a NUL ends the message) */
    end = strstr(m->buf, "\r\n\r\n");
    if (end) {
        *end = 0;
        m->body = end + 4;
    } else if ((end = strstr(m->buf, "\n\n")) != NULL) {
        *end = 0;
        m->body = end + 2;
    }
    len = strlen(m->buf);
    /* unfold continuation lines */
    for (i = 0; i + 1 < len; i++) {
        if (m->buf[i] == '\n' && (m->buf[i + 1] == ' ' || m->buf[i + 1] == '\t')) {
            m->buf[i] = ' ';
            if (i && m->buf[i - 1] == '\r')
                m->buf[i - 1] = ' ';
        }
    }
    /* first line */
    line = m->buf;
    nl = strchr(line, '\n');
    if (nl)
        *nl = 0;
    line = trim(line);
    sp = strchr(line, ' ');
    if (!sp)
        return -1;
    *sp = 0;
    if (!strncmp(line, "SIP/", 4)) {
        {
            const char *c = sp + 1;
            int v = 0, k = 0;
            while (k < 3 && isdigit((unsigned char)c[k]))
                v = v * 10 + (c[k++] - '0');
            if (k != 3)
                return -1;
            m->code = v;
        }
    } else {
        char *u = sp + 1, *sp2 = strchr(u, ' ');
        if (!sp2)
            return -1;
        *sp2 = 0;
        m->is_request = 1;
        m->method = line;
        m->uri = u;
    }
    /* headers */
    p = nl ? nl + 1 : m->buf + len;
    while (*p && m->nh < MAX_HDRS) {
        char *colon;
        nl = strchr(p, '\n');
        if (nl)
            *nl = 0;
        colon = strchr(p, ':');
        if (colon) {
            char *name, *q;
            *colon = 0;
            name = trim(p);
            for (q = name; *q; q++)
                *q = (char)tolower((unsigned char)*q);
            m->hn[m->nh] = compact_name(name);
            m->hv[m->nh] = trim(colon + 1);
            m->nh++;
        }
        if (!nl)
            break;
        p = nl + 1;
    }
    return 0;
}

static const char *hget(const msg_t *m, const char *name)
{
    int i;
    for (i = 0; i < m->nh; i++)
        if (!strcmp(m->hn[i], name))
            return m->hv[i];
    return "";
}

/* the ;tag= parameter of a From / To value; 0 = none */
static int tag_of(const char *h, char *out, size_t outlen)
{
    const char *p = h;
    while ((p = strchr(p, ';')) != NULL) {
        size_t k = 0;
        p++;
        while (*p == ' ' || *p == '\t')
            p++;
        if (strncmp(p, "tag=", 4))
            continue;
        p += 4;
        while (p[k] && !strchr(";> \t", p[k]))
            k++;
        if (!k || k >= outlen)
            return 0;
        memcpy(out, p, k);
        out[k] = 0;
        return 1;
    }
    return 0;
}

/* <uri> of a header value, else up to the first ';' */
static void uri_of(const char *h, char *out, size_t outlen)
{
    const char *a = strchr(h, '<'), *b;
    size_t k;
    if (a && (b = strchr(a + 1, '>')) != NULL) {
        a++;
        k = (size_t)(b - a);
    } else {
        a = h;
        k = strcspn(h, ";");
    }
    while (k && (*a == ' ' || *a == '\t')) {
        a++;
        k--;
    }
    while (k && (a[k - 1] == ' ' || a[k - 1] == '\t'))
        k--;
    if (k >= outlen)
        k = 0;
    memcpy(out, a, k);
    out[k] = 0;
}

/* the user part of sip:user@host, made safe for logs (anything odd -> '?') */
static void user_of(const char *uri, char *out, size_t outlen)
{
    const char *u = NULL;
    size_t k = 0, i;
    out[0] = 0;
    if (!strncmp(uri, "sip:", 4))
        u = uri + 4;
    else if (!strncmp(uri, "sips:", 5))
        u = uri + 5;
    if (!u)
        return;
    while (u[k] && !strchr("@;>", u[k]))
        k++;
    if (!k || u[k] != '@' || k >= outlen)
        return;
    for (i = 0; i < k; i++)
        out[i] = (isalnum((unsigned char)u[i]) || strchr("*#+.-", u[i])) ? u[i] : '?';
    out[k] = 0;
}

int sip_parse_ipv4(const char *s, size_t n, uint32_t *ip)
{
    uint32_t v = 0;
    int parts = 0;
    size_t i = 0;
    while (parts < 4) {
        unsigned x = 0, digits = 0;
        while (i < n && isdigit((unsigned char)s[i]) && digits < 4) {
            x = x * 10 + (unsigned)(s[i++] - '0');
            digits++;
        }
        if (!digits || digits > 3 || x > 255)
            return -1;
        v = (v << 8) | x;
        parts++;
        if (parts < 4) {
            if (i >= n || s[i] != '.')
                return -1;
            i++;
        }
    }
    if (i != n)
        return -1;
    *ip = v;
    return 0;
}

int sip_parse_sdp(const char *body, uint32_t *ip, uint16_t *port, int *has_pcmu)
{
    const char *p = body;
    int found = 0;
    *ip = 0;
    *port = 0;
    *has_pcmu = 0;
    while (*p) {
        size_t k = strcspn(p, "\r\n");
        if (k > 9 && !strncmp(p, "c=IN IP4 ", 9) && (!found || found == 1)) {
            /* session level, or the first audio stream's own (overrides) */
            size_t a = strcspn(p + 9, " /\r\n");
            uint32_t v;
            if (a <= k - 9 && sip_parse_ipv4(p + 9, a, &v) == 0)
                *ip = v;
        } else if (k > 8 && !strncmp(p, "m=audio ", 8) && !found) {
            const char *q = p + 8, *e = p + k;
            unsigned v = 0, d = 0;
            while (q < e && isdigit((unsigned char)*q) && d < 6) {
                v = v * 10 + (unsigned)(*q++ - '0');
                d++;
            }
            if (d && v > 0 && v < 65536 && q < e && *q == ' ') {
                *port = (uint16_t)v;
                found = 1;
                q++;
                while (q < e && *q != ' ')      /* transport */
                    q++;
                while (q < e) {
                    unsigned f = 0, fd = 0;
                    while (q < e && *q == ' ')
                        q++;
                    while (q < e && isdigit((unsigned char)*q) && fd < 4) {
                        f = f * 10 + (unsigned)(*q++ - '0');
                        fd++;
                    }
                    if (fd && (q == e || *q == ' ') && f == SIP_PCMU)
                        *has_pcmu = 1;
                    while (q < e && *q != ' ')
                        q++;
                }
            }
        } else if (k > 2 && p[0] == 'm' && p[1] == '=' && found == 1) {
            found = 2;                          /* the next stream's lines are not ours */
        }
        p += k;
        while (*p == '\r' || *p == '\n')
            p++;
    }
    return found && *ip ? 0 : -1;
}

/* ------------------------------------------------------------------ SIP server */

static void ip_str(uint32_t ip, char *out, size_t n)
{
    snprintf(out, n, "%u.%u.%u.%u", (unsigned)(ip >> 24), (unsigned)(ip >> 16) & 255, (unsigned)(ip >> 8) & 255,
             (unsigned)ip & 255);
}

static uint32_t my_ip(sip_t *s, uint32_t towards)
{
    uint32_t me = s->me_ip ? s->me_ip : plat_local_ip_towards(towards);
    return me ? me : 0x7F000001u;
}

static void send_text(sip_t *s, const char *text, size_t n, uint32_t ip, uint16_t port)
{
    if (plat_sendto(s->sock, text, n, ip, port) != (long)n)
        dpc_log(LOG_DEBUG, "SIP send failed");
}

/* appends with bounds; *err set on overflow */
#if defined(__GNUC__)
__attribute__((format(printf, 5, 6)))
#endif
static void add(char *out, size_t cap, size_t *len, int *err, const char *fmt, ...)
{
    va_list ap;
    int r;
    if (*err)
        return;
    va_start(ap, fmt);
    r = vsnprintf(out + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= cap - *len) {
        *err = 1;
        return;
    }
    *len += (size_t)r;
}

/* builds a response to req; returns its length, 0 if it does not fit */
static size_t response(sip_t *s, const msg_t *req, int code, const char *reason, uint32_t ip,
                       const char *to_tag, const char *extra, const char *body, char *out, size_t cap)
{
    size_t len = 0;
    int err = 0, i;
    char codes[8], me[16], contact[64], tag[64], blen[16];
    snprintf(codes, sizeof codes, "%d", code);
    ip_str(my_ip(s, ip), me, sizeof me);
    add(out, cap, &len, &err, "SIP/2.0 %s %s\r\n", codes, reason);
    for (i = 0; i < req->nh; i++)
        if (!strcmp(req->hn[i], "via"))
            add(out, cap, &len, &err, "Via: %s%s\r\n", req->hv[i], "");
    add(out, cap, &len, &err, "From: %s%s\r\n", hget(req, "from"), "");
    if (to_tag && !tag_of(hget(req, "to"), tag, sizeof tag))
        add(out, cap, &len, &err, "To: %s;tag=%s\r\n", hget(req, "to"), to_tag);
    else
        add(out, cap, &len, &err, "To: %s%s\r\n", hget(req, "to"), "");
    add(out, cap, &len, &err, "Call-ID: %s%s\r\n", hget(req, "call-id"), "");
    add(out, cap, &len, &err, "CSeq: %s%s\r\n", hget(req, "cseq"), "");
    snprintf(contact, sizeof contact, "<sip:dreampi@%s:%u>", me, (unsigned)s->port);
    add(out, cap, &len, &err, "Contact: %s%s\r\n", contact, "");
    add(out, cap, &len, &err, "User-Agent: %s%s\r\n", UA, "");
    if (extra)
        add(out, cap, &len, &err, "%s%s", extra, "");
    if (body && *body)
        add(out, cap, &len, &err, "Content-Type: %s%s\r\n", "application/sdp", "");
    snprintf(blen, sizeof blen, "%u", (unsigned)(body ? strlen(body) : 0));
    add(out, cap, &len, &err, "Content-Length: %s\r\n\r\n%s", blen, body ? body : "");
    return err ? 0 : len;
}

static void reply(sip_t *s, const msg_t *req, int code, const char *reason, uint32_t ip, uint16_t port,
                  const char *to_tag, const char *extra)
{
    static char out[SIP_MAX_MSG + 1];
    size_t n = response(s, req, code, reason, ip, to_tag, extra, NULL, out, sizeof out);
    if (n)
        send_text(s, out, n, ip, port);
}

static void sdp(sip_t *s, uint32_t towards, char *out, size_t cap)
{
    char me[16];
    ip_str(my_ip(s, towards), me, sizeof me);
    s->sdp_ver++;
    snprintf(out, cap,
             "v=0\r\no=dreampi 1 %u IN IP4 %s\r\ns=DreamDial\r\nc=IN IP4 %s\r\nt=0 0\r\n"
             "m=audio %u RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\na=ptime:20\r\na=sendrecv\r\n",
             s->sdp_ver, me, me, (unsigned)s->rtp_port);
}

/* the adapter's own count for the call, in its BYE or its answer to ours */
static void adapter_stats(const msg_t *m)
{
    const char *v = hget(m, "p-rtp-stat");
    if (*v)
        dpc_log(LOG_TECH, "The adapter's count for this call: %.300s (PL = packets lost)", v);
}

static void end_call(sip_t *s, const char *why)
{
    char rep[512];
    if (s->state == SIP_IDLE)
        return;
    rtp_report(&s->rtp, rep, sizeof rep);
    dpc_log(LOG_INFO, "Call ended: %s", why);
    dpc_log(LOG_DEBUG, "%s", rep);
    if (s->rtp.reports)
        dpc_log(LOG_DEBUG, "RTCP: %lu reports from the adapter, %ld of our packets missed", s->rtp.reports,
                s->rtp.peer_lost);
    if (s->rtp.tx_err)
        dpc_log(LOG_WARN, "%lu audio packets to the adapter could not be sent: the Dreamcast heard gaps. "
                "Check the network cable between this PC and the adapter", s->rtp.tx_err);
    /* settings on the adapter that hurt a modem call (sipline.py's warnings) */
    if (s->rtp.cn)
        dpc_log(LOG_WARN, "The adapter sent comfort-noise packets: turn off silence suppression (VAD) on it");
    if (s->rtp.other_pt)
        dpc_log(LOG_WARN, "The adapter sent %lu packets that aren't G.711 u-law audio (DTMF events or the wrong codec?)",
                s->rtp.other_pt);
    if (s->rtp.odd_size)
        dpc_log(LOG_WARN, "The adapter sent %lu packets of an unexpected size: set its packet time (ptime) to 20 ms",
                s->rtp.odd_size);
    plat_close(s->rtp.sock);
    s->rtp.sock = PLAT_BADSOCK;
    if (s->rtp.ctl != PLAT_BADSOCK)
        plat_close(s->rtp.ctl);
    s->rtp.ctl = PLAT_BADSOCK;
    s->state = SIP_IDLE;
    s->ok_len = 0;
    s->ev_end = 1;
    snprintf(s->ended_why, sizeof s->ended_why, "%s", why);
}

static int same_call(const sip_t *s, const msg_t *m)
{
    return s->state != SIP_IDLE && !strcmp(hget(m, "call-id"), s->call_id);
}

static void invite(sip_t *s, const msg_t *m, const uint8_t *raw, size_t n, uint32_t ip, uint16_t port,
                   uint64_t now)
{
    uint32_t mip;
    uint16_t mport;
    int pcmu;
    char tag[64], body[512];
    int has_sdp = sip_parse_sdp(m->body, &mip, &mport, &pcmu) == 0;
    if (same_call(s, m)) {
        if (!tag_of(hget(m, "to"), tag, sizeof tag)) {
            /* the first INVITE again: our 200 OK got lost */
            if (s->ok_len)
                send_text(s, s->ok, s->ok_len, ip, port);
            return;
        }
        if (!has_sdp || !pcmu) {
            dpc_log(LOG_WARN, "The adapter tried to switch the call from plain audio (fax?): refused");
            reply(s, m, 488, "Not Acceptable Here", ip, port, NULL, NULL);
            return;
        }
        s->rtp.remote_ip = mip;
        s->rtp.remote_port = mport;
        sdp(s, ip, body, sizeof body);
        s->ok_len = response(s, m, 200, "OK", ip, NULL, NULL, body, s->ok, sizeof s->ok - 1);
        s->ok_t0 = now;
        s->ok_iv = T1_MS;
        s->ok_due = now + T1_MS;
        if (s->ok_len)
            send_text(s, s->ok, s->ok_len, ip, port);
        dpc_log(LOG_DEBUG, "re-INVITE accepted");
        return;
    }
    if (s->state != SIP_IDLE) {
        reply(s, m, 486, "Busy Here", ip, port, "busy", NULL);
        dpc_log(LOG_INFO, "A second call came in while busy: refused");
        return;
    }
    if (!has_sdp || !pcmu) {
        reply(s, m, 488, "Not Acceptable Here", ip, port, "nocodec", NULL);
        dpc_log(LOG_WARN, "The adapter offered no G.711 u-law audio: set its codec to G711u");
        return;
    }
    if (strlen(hget(m, "call-id")) >= sizeof s->call_id || !*hget(m, "call-id")) {
        reply(s, m, 400, "Bad Request", ip, port, NULL, NULL);
        return;
    }
    rtp_reset(&s->rtp);
    s->rtp.sock = plat_udp_open(s->rtp_port, NULL);
    if (s->rtp.sock == PLAT_BADSOCK) {
        reply(s, m, 500, "Server Internal Error", ip, port, "err", NULL);
        dpc_log(LOG_ERROR, "Can't open the audio port %u (in use by another program?)", (unsigned)s->rtp_port);
        return;
    }
    if (s->rtp_port && s->rtp_port < 65535)
        s->rtp.ctl = plat_udp_open((uint16_t)(s->rtp_port + 1), NULL);   /* only for the log: fine without */
    reply(s, m, 100, "Trying", ip, port, NULL, NULL);
    s->rtp.remote_ip = mip;
    s->rtp.remote_port = mport;
    snprintf(s->call_id, sizeof s->call_id, "%s", hget(m, "call-id"));
    snprintf(s->tag, sizeof s->tag, "%08x", (unsigned)plat_random32());
    user_of(m->uri, s->number, sizeof s->number);
    if (!s->number[0]) {
        char to[256];
        uri_of(hget(m, "to"), to, sizeof to);
        user_of(to, s->number, sizeof s->number);
    }
    memcpy(s->invite, raw, n);
    s->invite[n] = 0;
    s->invite_len = n;
    s->ata_ip = ip;
    s->ata_port = port;
    s->cseq = 1 + plat_random32() % 999;
    sdp(s, ip, body, sizeof body);
    s->ok_len = response(s, m, 200, "OK", ip, s->tag, NULL, body, s->ok, sizeof s->ok - 1);
    s->ok_t0 = now;
    s->ok_iv = T1_MS;
    s->ok_due = now + T1_MS;
    s->state = SIP_ANSWERED;
    s->ev_call = 1;
    s->ev_end = 0;
    s->ended_why[0] = 0;
    if (s->ok_len)
        send_text(s, s->ok, s->ok_len, ip, port);
    {
        char a[16];
        ip_str(ip, a, sizeof a);
        dpc_log(LOG_INFO, "Call from the adapter %s: number %s, answered", a, s->number[0] ? s->number : "(none)");
    }
}

void sip_input(sip_t *s, const uint8_t *raw, size_t n, uint32_t ip, uint16_t port, uint64_t now)
{
    static msg_t m;
    size_t i;
    for (i = 0; i < n && (raw[i] == '\r' || raw[i] == '\n' || raw[i] == ' '); i++)
        ;
    if (i == n)
        return;                                 /* keep-alive */
    if (msg_parse(&m, raw, n) < 0) {
        dpc_log(LOG_DEBUG, "Unreadable SIP message ignored");
        return;
    }
    if (!m.is_request) {                        /* e.g. the answer to our BYE */
        if (!strcmp(hget(&m, "call-id"), s->call_id))
            adapter_stats(&m);
        return;
    }
    if (!strcmp(m.method, "REGISTER")) {
        char extra[400];
        const char *exp = *hget(&m, "expires") ? hget(&m, "expires") : "3600";
        if (strlen(hget(&m, "contact")) > 300 || strlen(exp) > 10)
            return;
        snprintf(extra, sizeof extra, "Contact: %s\r\nExpires: %s\r\n", hget(&m, "contact"), exp);
        reply(s, &m, 200, "OK", ip, port, "reg", extra);
    } else if (!strcmp(m.method, "OPTIONS")) {
        reply(s, &m, 200, "OK", ip, port, "opt", "Allow: INVITE, ACK, CANCEL, BYE, OPTIONS, REGISTER\r\n");
    } else if (!strcmp(m.method, "INVITE")) {
        invite(s, &m, raw, n, ip, port, now);
    } else if (!strcmp(m.method, "ACK")) {
        if (same_call(s, &m) && s->ok_len) {
            s->ok_len = 0;
            if (s->state == SIP_ANSWERED) {
                s->state = SIP_UP;
                dpc_log(LOG_DEBUG, "Call established (ACK)");
            }
        }
    } else if (!strcmp(m.method, "CANCEL")) {
        reply(s, &m, 200, "OK", ip, port, NULL, NULL);
        if (same_call(s, &m) && s->state == SIP_ANSWERED) {
            static msg_t inv;
            if (msg_parse(&inv, (const uint8_t *)s->invite, s->invite_len) == 0)
                reply(s, &inv, 487, "Request Terminated", ip, port, s->tag, NULL);
            end_call(s, "caller cancelled");
        }
    } else if (!strcmp(m.method, "BYE")) {
        reply(s, &m, 200, "OK", ip, port, NULL, NULL);
        if (same_call(s, &m)) {
            adapter_stats(&m);
            end_call(s, "caller hung up");
        }
    } else {
        reply(s, &m, 501, "Not Implemented", ip, port, NULL, NULL);
    }
}

void sip_tick(sip_t *s, uint64_t now)
{
    if (s->state == SIP_IDLE || !s->ok_len)
        return;
    if (now - s->ok_t0 > 64 * T1_MS) {
        s->ok_len = 0;
        if (s->state == SIP_ANSWERED)
            end_call(s, "no ACK from the ATA");
        return;
    }
    if (now >= s->ok_due) {
        send_text(s, s->ok, s->ok_len, s->ata_ip, s->ata_port);
        s->ok_iv = s->ok_iv * 2 > T2_MS ? T2_MS : s->ok_iv * 2;
        s->ok_due += s->ok_iv;
    }
}

void sip_hang_up(sip_t *s, const char *why)
{
    static msg_t inv;
    static char bye[SIP_MAX_MSG + 1];
    char target[256], to[300], tag[64], me[16], via[128], cseq[32];
    size_t len = 0;
    int err = 0;
    if (s->state == SIP_IDLE)
        return;
    if (msg_parse(&inv, (const uint8_t *)s->invite, s->invite_len) == 0) {
        uri_of(hget(&inv, "contact"), target, sizeof target);
        if (!target[0])
            snprintf(target, sizeof target, "%s", inv.uri);
        if (tag_of(hget(&inv, "to"), tag, sizeof tag))
            snprintf(to, sizeof to, "%s", hget(&inv, "to"));
        else
            snprintf(to, sizeof to, "%s;tag=%s", hget(&inv, "to"), s->tag);
        ip_str(my_ip(s, s->ata_ip), me, sizeof me);
        snprintf(via, sizeof via, "SIP/2.0/UDP %s:%u;branch=z9hG4bK%08x%04x;rport", me, (unsigned)s->port,
                 (unsigned)plat_random32(), (unsigned)(plat_random32() & 0xFFFF));
        s->cseq++;
        snprintf(cseq, sizeof cseq, "%u BYE", s->cseq);
        add(bye, sizeof bye, &len, &err, "BYE %s %s\r\n", target, "SIP/2.0");
        add(bye, sizeof bye, &len, &err, "Via: %s%s\r\nMax-Forwards: 70\r\n", via, "");
        add(bye, sizeof bye, &len, &err, "From: %s\r\nTo: %s\r\n", to, hget(&inv, "from"));
        add(bye, sizeof bye, &len, &err, "Call-ID: %s\r\nCSeq: %s\r\n", s->call_id, cseq);
        add(bye, sizeof bye, &len, &err, "User-Agent: %s\r\nContent-Length: %s\r\n\r\n", UA, "0");
        if (!err)
            send_text(s, bye, len, s->ata_ip, s->ata_port);
    }
    end_call(s, why);
}

/* ------------------------------------------------------------------ sockets */

int sip_open(sip_t *s, uint16_t port, uint16_t rtp_port, uint32_t me_ip)
{
    uint16_t bound = 0;
    memset(s, 0, sizeof *s);
    rtp_reset(&s->rtp);
    s->sock = plat_udp_open(port, &bound);
    if (s->sock == PLAT_BADSOCK)
        return -1;
    s->port = bound;
    s->rtp_port = rtp_port;
    s->me_ip = me_ip;
    s->sdp_ver = 1;
    s->state = SIP_IDLE;
    return 0;
}

void sip_close(sip_t *s)
{
    sip_hang_up(s, "stopping");
    plat_close(s->sock);
    s->sock = PLAT_BADSOCK;
}

size_t sip_poll_fill(sip_t *s, plat_pollent *e, size_t max, int *timeout_ms)
{
    size_t n = 0;
    if (n < max) {
        e[n].s = s->sock;
        e[n].want = PLAT_READ;
        e[n].got = 0;
        n++;
    }
    if (s->state != SIP_IDLE && s->rtp.sock != PLAT_BADSOCK && n < max) {
        e[n].s = s->rtp.sock;
        e[n].want = PLAT_READ;
        e[n].got = 0;
        n++;
    }
    if (s->state != SIP_IDLE && s->rtp.ctl != PLAT_BADSOCK && n < max) {
        e[n].s = s->rtp.ctl;
        e[n].want = PLAT_READ;
        e[n].got = 0;
        n++;
    }
    if (s->ok_len && timeout_ms) {
        uint64_t now = plat_now_ms();
        int left = s->ok_due > now ? (int)(s->ok_due - now) : 0;
        if (left < *timeout_ms)
            *timeout_ms = left;
    }
    return n;
}

void sip_poll_done(sip_t *s, const plat_pollent *e, size_t n, uint64_t now)
{
    static uint8_t buf[SIP_MAX_MSG + 512];
    size_t i;
    for (i = 0; i < n; i++) {
        int rounds = 0;
        if (!(e[i].got & PLAT_READ))
            continue;
        if (e[i].s == s->sock) {
            long r;
            uint32_t ip;
            uint16_t port;
            while (rounds++ < 16 && (r = plat_recvfrom(s->sock, buf, sizeof buf, &ip, &port)) > 0)
                sip_input(s, buf, (size_t)r, ip, port, now);
        } else if (s->state != SIP_IDLE && e[i].s == s->rtp.sock) {
            long r;
            uint32_t ip;
            uint16_t port;
            while (rounds++ < 64 && s->rtp.sock != PLAT_BADSOCK &&
                   (r = plat_recvfrom(s->rtp.sock, buf, sizeof buf, &ip, &port)) > 0) {
                if (ip == s->rtp.remote_ip || ip == s->ata_ip)   /* only the adapter's audio */
                    rtp_input(&s->rtp, buf, (size_t)r, now);
            }
        } else if (s->state != SIP_IDLE && e[i].s == s->rtp.ctl) {
            long r;
            uint32_t ip;
            uint16_t port;
            while (rounds++ < 16 && s->rtp.ctl != PLAT_BADSOCK &&
                   (r = plat_recvfrom(s->rtp.ctl, buf, sizeof buf, &ip, &port)) > 0) {
                if (ip == s->rtp.remote_ip || ip == s->ata_ip)
                    rtcp_input(&s->rtp, buf, (size_t)r);
            }
        }
    }
    sip_tick(s, now);
}
