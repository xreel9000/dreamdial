/* SPDX-License-Identifier: MPL-2.0 */
/* test_daemon.c - the whole hardware-modem program against a fake modem.
 *
 * A pseudo-terminal stands in for the modem's serial port. The test plays
 * the modem (AT commands, voice mode, DLE digits, CONNECT, NO CARRIER) and,
 * once "connected", the Dreamcast (LCP, PAP, IPCP, a DNS lookup, hang-up).
 * daemon_run() runs in a thread with shortened timings.
 *
 * Also unit checks for modem.c helpers and dnsq.c. */
#define _GNU_SOURCE 1

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "lwip/init.h"

#include "../src/util/buf.h"
#include "../src/app/daemon.h"
#include "../src/net/dnsq.h"
#include "../src/net/hdlc.h"
#include "../src/app/log.h"
#include "../src/modem/modem.h"
#include "../src/platform/plat.h"

void test_dns_cb(void *ctx, const char *name);

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define LOCAL 0x0AFAFA01u
#define DCIP 0x0AFAFA02u

/* ---------------- what the program reported ---------------- */

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static char statuses[4096], logtext[65536];
static int verbose;

static void on_status(void *ctx, const char *key, const char *value)
{
    (void)ctx;
    pthread_mutex_lock(&mu);
    if (strlen(statuses) + strlen(key) + strlen(value) + 4 < sizeof statuses) {
        strcat(statuses, key);
        strcat(statuses, "=");
        strcat(statuses, value);
        strcat(statuses, "\n");
    }
    pthread_mutex_unlock(&mu);
}

static void on_log(void *ctx, int level, const char *msg)
{
    (void)ctx;
    pthread_mutex_lock(&mu);
    if (strlen(logtext) + strlen(msg) + 2 < sizeof logtext) {
        strcat(logtext, msg);
        strcat(logtext, "\n");
    }
    pthread_mutex_unlock(&mu);
    if (verbose || level >= LOG_ERROR)
        fprintf(stderr, "  [%d] %s\n", level, msg);
}

static int has_status(const char *kv)
{
    int r;
    pthread_mutex_lock(&mu);
    r = strstr(statuses, kv) != NULL;
    pthread_mutex_unlock(&mu);
    return r;
}

static int has_log(const char *s)
{
    int r;
    pthread_mutex_lock(&mu);
    r = strstr(logtext, s) != NULL;
    pthread_mutex_unlock(&mu);
    return r;
}

/* statuses appear in this order (each "key=value\n") */
static int status_order(const char *const *kv, size_t n)
{
    const char *p;
    size_t i;
    int ok = 1;
    pthread_mutex_lock(&mu);
    p = statuses;
    for (i = 0; i < n && ok; i++) {
        p = strstr(p, kv[i]);
        if (!p)
            ok = 0;
        else
            p += strlen(kv[i]);
    }
    pthread_mutex_unlock(&mu);
    return ok;
}

/* ---------------- fake modem ---------------- */

enum { M_CMD, M_VOICE, M_DATA };

typedef struct {
    int fd;                 /* pty master */
    int mode;
    int voice_modem;        /* AT+FCLASS=? lists 8 */
    const struct family *fam;   /* NULL = the simple Conexant-like modem */
    size_t pcm_n;
    uint8_t pcm[8192];      /* the start of the dial tone, as sent */
    int flap;               /* reports loop current changes; counts them */
    int blind_fail_first;   /* first ATA: NO CARRIER */
    int pap_expected;
    char line[256];
    size_t ln;
    char cmds[4096];        /* every command, ';' separated */
    int ata_count;
    unsigned long voice_bytes;
    int voice_bad;          /* DLE inside the audio */
    int tone_min, tone_max;
    int dle;
    uint64_t voice_at, prefix_at;
    int dial_step;
    int plus;
    /* Dreamcast PPP */
    hdlc_rx_t rx;
    uint8_t id;
    int lcp_acked, lcp_acked_srv, started, need_pap, pap_ok, ipcp_acked, ipcp_acked_srv;
    int dns_sent, dns_reply, term_sent, saw_term_req, carrier;
    uint64_t up_at, lcp_sent_at;
    int stop_in_call;
    const char *saturn;     /* a Saturn dials this instead */
    char heard[64];         /* what a Saturn gets from us */
} fake_t;

static fake_t F;

/* Softmodem families: what they answer, from their command manuals (the
 * Motorola list is in Apple's modem driver). "takes" = AT+VSM= values they OK. */
typedef struct family {
    const char *name, *classes, *vsm, *takes[4];
    int plain;              /* 1 = no AT&F0 / ATZ0 / ATE0W2, only the short forms */
    int no_vtx;
    const char *used;       /* what we should end up sending; NULL = blind */
    int enc;
    unsigned rate;
} family;

static const family FAMILIES[] = {
    { "Conexant CX930xx", "0,1,1.0,2,8",
      "1,\"UNSIGNED PCM\",8,0,8000,0,0\r\n129,\"IMA ADPCM\",4,0,8000,0,0\r\n130,\"UNSIGNED PCM\",8,0,8000,0,00\r\n"
      "140,\"2 Bit ADPCM\",2,0,8000,0,0", { "1,8000", "130,8000" }, 0, 0, "1,8000", MODEM_SND_U8, 8000 },
    { "USRobotics 5670", "0,1,2,8",
      "+VSM: 128,\"8-BIT LINEAR\",8,0,(7200,8000),(0),(0)\r\n+VSM: 129,\"ADPCM\",4,0,(7200,8000),(0),(0)\r\n"
      "+VSM: 130,\"UNSIGNED PCM\",8,0,(7200,8000),(0),(0)\r\n+VSM: 131,\"ULAW\",8,0,(7200,8000),(0),(0)",
      { "130,8000", "131,8000" }, 0, 0, "130,8000", MODEM_SND_U8, 8000 },
    { "Agere/Lucent", "0,1,8",
      "128,\"8-BIT LINEAR\",8,0,(7200,8000,11025),(0),(0)\r\n129,\"16-BIT LINEAR\",16,0,(7200,8000,11025),(0),(0)\r\n"
      "130,\"8-BIT ALAW\",8,0,(8000),(0),(0)\r\n131,\"8-BIT ULAW\",8,0,(8000),(0),(0)\r\n132,\"IMA ADPCM\",4,0,(8000),(0),(0)",
      { "128,8000", "129,8000", "130,8000", "131,8000" }, 1, 0, "131,8000", MODEM_SND_ULAW, 8000 },
    { "Motorola SM56 (Apple)", "0,1.0,8.0",
      "0,\"SIGNED PCM\",8,0,(8000),(0),(0)^2,\"IMA ADPCM\",4,0,(8000),(0),(0)^128,\"SIGNED PCM\",8,0,(8000),(0),(0)^"
      "129,\"IMA ADPCM\",4,0,(8000),(0),(0)", { "128,8000" }, 0, 0, "128,8000", MODEM_SND_S8, 8000 },
    { "16-bit only, four parameters, voice not listed", "(0,1)", "129,\"SIGNED PCM\",16,0,(7200-11025),(0),(0)", { "129,8000,0,0" },
      0, 0, "129,8000,0,0", MODEM_SND_S16, 8000 },
    { "A-law at 11025 Hz only", "0,1,8", "4,\"PCM/A-LAW\",8,0,(11025),(0),(0)", { "4,11025" }, 0, 0, "4,11025",
      MODEM_SND_ALAW, 11025 },
    { "Rockwell, 7200 Hz", "0,1,8", "128,ADPCM,2,0,7200,(127-129),(0)\r\n130,UNSIGNED PCM,8,0,(7200,11025),(127-129),(0)",
      { "130,7200" }, 0, 0, "130,7200", MODEM_SND_U8, 7200 },
    { "gives no list", "0,1,8", NULL, { "1,8000" }, 0, 0, "1,8000", MODEM_SND_U8, 8000 },
    { "only compressed sound", "0,1,8", "129,\"IMA ADPCM\",4,0,(8000),(0),(0)", { NULL }, 0, 0, NULL, 0, 0 },
    { "voice that won't start", "0,1,8", "1,\"UNSIGNED PCM\",8,0,8000,0,0", { "1,8000" }, 0, 1, NULL, 0, 0 },
};

static void put(const char *s)
{
    size_t n = strlen(s);
    if (write(F.fd, s, n) != (ssize_t)n) {
        /* the pty buffer is big enough for these short replies */
    }
}

static void dc_frame(uint16_t proto, const uint8_t *info, size_t n)
{
    uint8_t frame[1600], out[HDLC_ENCODED_MAX(1600)];
    wr_t w = wr_init(frame, sizeof frame);
    size_t len;
    wr_u8(&w, 0xFF);
    wr_u8(&w, 0x03);
    wr_u16(&w, proto);
    wr_bytes(&w, info, n);
    len = hdlc_encode(frame, w.len, 0xFFFFFFFFu, out, sizeof out);
    if (write(F.fd, out, len) != (ssize_t)len) {
    }
}

static void dc_ctl(uint16_t proto, uint8_t code, uint8_t id, const uint8_t *data, size_t n)
{
    uint8_t pkt[300];
    wr_t w = wr_init(pkt, sizeof pkt);
    wr_u8(&w, code);
    wr_u8(&w, id);
    wr_u16(&w, (uint16_t)(n + 4));
    wr_bytes(&w, data, n);
    dc_frame(proto, pkt, w.len);
}

static uint32_t csum_add(const uint8_t *p, size_t n, uint32_t s)
{
    size_t i;
    for (i = 0; i + 1 < n; i += 2)
        s += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (n & 1)
        s += (uint32_t)(p[n - 1] << 8);
    return s;
}

static uint16_t csum_fold(uint32_t s)
{
    while (s >> 16)
        s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;
}

static void dc_udp(uint32_t dst, uint16_t sport, uint16_t dport, const uint8_t *data, size_t n)
{
    uint8_t pkt[600];
    wr_t w = wr_init(pkt, sizeof pkt);
    uint8_t ph[12];
    uint32_t s;
    wr_u8(&w, 0x45); wr_u8(&w, 0); wr_u16(&w, (uint16_t)(28 + n));
    wr_u16(&w, 0x1234); wr_u16(&w, 0); wr_u8(&w, 64); wr_u8(&w, 17); wr_u16(&w, 0);
    wr_u32(&w, DCIP); wr_u32(&w, dst);
    wr_put_u16_at(&w, 10, csum_fold(csum_add(pkt, 20, 0)));
    wr_u16(&w, sport); wr_u16(&w, dport); wr_u16(&w, (uint16_t)(8 + n)); wr_u16(&w, 0);
    wr_bytes(&w, data, n);
    memcpy(ph, pkt + 12, 8);
    ph[8] = 0; ph[9] = 17; ph[10] = (uint8_t)((8 + n) >> 8); ph[11] = (uint8_t)(8 + n);
    s = csum_add(ph, 12, 0);
    s = csum_add(pkt + 20, 8 + n, s);
    wr_put_u16_at(&w, 26, csum_fold(s));
    dc_frame(0x0021, pkt, w.len);
}

static void dc_lcp_request(void)
{
    static const uint8_t opts[] = { 1, 4, 0x05, 0xDC, 2, 6, 0, 0, 0, 0, 5, 6, 0x12, 0x34, 0x56, 0x78 };
    dc_ctl(0xC021, 1, ++F.id, opts, sizeof opts);
}

static void dc_ipcp_request(const uint8_t *opts, size_t n)
{
    dc_ctl(0x8021, 1, ++F.id, opts, n);
}

static void start_network(void)
{
    if (F.need_pap) {
        static const uint8_t pap[] = { 5, 'd', 'r', 'e', 'a', 'm', 4, 'c', 'a', 's', 't' };
        dc_ctl(0xC023, 1, ++F.id, pap, sizeof pap);
    } else {
        static const uint8_t ipcp[] = { 3, 6, 0, 0, 0, 0, 129, 6, 0, 0, 0, 0 };
        dc_ipcp_request(ipcp, sizeof ipcp);
    }
}

static void drop_carrier(void)
{
    F.carrier = 0;
    F.mode = M_CMD;
    F.ln = 0;
    put("\r\nNO CARRIER\r\n");
}

static void on_frame(void *ctx, const uint8_t *f, size_t n)
{
    rd_t r = rd_init(f, n);
    uint16_t proto;
    uint8_t code, id;
    uint16_t len;
    const uint8_t *data;
    (void)ctx;
    if (n >= 2 && f[0] == 0xFF)
        (void)rd_bytes(&r, 2);
    proto = rd_u8(&r);
    if (!(proto & 1))
        proto = (uint16_t)(proto << 8 | rd_u8(&r));
    if (proto == 0x0021) {
        /* IP: the DNS reply? */
        const uint8_t *ip = r.p + r.pos;
        size_t left = rd_left(&r);
        if (left >= 28 && ip[9] == 17 && ((uint32_t)ip[12] << 24 | (uint32_t)ip[13] << 16 | (uint32_t)ip[14] << 8 | ip[15]) == LOCAL &&
            (ip[20] << 8 | ip[21]) == 53 && (ip[22] << 8 | ip[23]) == 40000)
            F.dns_reply = 1;
        return;
    }
    code = rd_u8(&r);
    id = rd_u8(&r);
    len = rd_u16(&r);
    if (r.err || len < 4 || len - 4u > rd_left(&r))
        return;
    data = r.p + r.pos;
    len = (uint16_t)(len - 4);
    if (proto == 0xC021) {
        if (code == 1) {
            size_t i = 0;
            while (i + 2 <= len && data[i + 1] >= 2) {
                if (data[i] == 3)
                    F.need_pap = 1;
                i += data[i + 1];
            }
            dc_ctl(0xC021, 2, id, data, len);
            F.lcp_acked_srv = 1;
        } else if (code == 2) {
            F.lcp_acked = 1;
        } else if (code == 9 && len >= 4) {
            uint8_t rep[64];
            size_t k = len > sizeof rep ? sizeof rep : len;
            memcpy(rep, data, k);
            rep[0] = 0x12; rep[1] = 0x34; rep[2] = 0x56; rep[3] = 0x78;
            dc_ctl(0xC021, 10, id, rep, k);
        } else if (code == 5) {
            F.saw_term_req = 1;
            dc_ctl(0xC021, 6, id, NULL, 0);
            drop_carrier();
            return;
        } else if (code == 6) {
            drop_carrier();
            return;
        }
        if (F.lcp_acked && F.lcp_acked_srv && !F.started) {
            F.started = 1;
            start_network();
        }
    } else if (proto == 0xC023) {
        if (code == 2) {
            static const uint8_t ipcp[] = { 3, 6, 0, 0, 0, 0, 129, 6, 0, 0, 0, 0 };
            F.pap_ok = 1;
            dc_ipcp_request(ipcp, sizeof ipcp);
        }
    } else if (proto == 0x8021) {
        if (code == 1) {
            dc_ctl(0x8021, 2, id, data, len);
            F.ipcp_acked_srv = 1;
        } else if (code == 3) {
            dc_ipcp_request(data, len);   /* take the addresses we were given */
        } else if (code == 2) {
            F.ipcp_acked = 1;
        }
    }
}

static void fake_command(const char *raw)
{
    const char *c = strstr(raw, "AT");
    if (!c)
        return;
    if (strlen(F.cmds) + strlen(c) + 2 < sizeof F.cmds) {
        strcat(F.cmds, c);
        strcat(F.cmds, ";");
    }
    if (F.fam) {
        const family *f = F.fam;
        char msg[900];
        if (!strcmp(c, "AT+FCLASS=?") || (!strcmp(c, "AT+VSM=?") && f->vsm)) {
            snprintf(msg, sizeof msg, "\r\n%s\r\n\r\nOK\r\n", c[3] == 'F' ? f->classes : f->vsm);
            put(msg);
            return;
        }
        if (!strncmp(c, "AT+VSM=", 7)) {
            int i, ok = 0;
            for (i = 0; i < 4 && f->takes[i]; i++)
                ok |= !strcmp(c + 7, f->takes[i]);
            put(ok ? "\r\nOK\r\n" : "\r\nERROR\r\n");
            return;
        }
        if ((f->plain && (!strcmp(c, "ATZ0") || !strcmp(c, "AT&F0") || !strcmp(c, "ATE0W2"))) ||
            (f->no_vtx && !strcmp(c, "AT+VTX"))) {
            put("\r\nERROR\r\n");
            return;
        }
    }
    if (!strcmp(c, "AT+FCLASS=?")) {
        put(F.voice_modem ? "\r\n0,1,8\r\n\r\nOK\r\n" : "\r\n0,1\r\n\r\nOK\r\n");
    } else if (!strcmp(c, "AT+VTX")) {
        put("\r\nCONNECT\r\n");
        F.mode = M_VOICE;
        F.voice_at = plat_now_ms();
        F.dial_step = 0;
    } else if (!strcmp(c, "ATA")) {
        F.ata_count++;
        if (F.blind_fail_first && F.ata_count == 1) {
            put("\r\nNO CARRIER\r\n");
            return;
        }
        put(F.voice_modem ? "\r\nCONNECT 33600/ARQ/V34/LAPM\r\n" : "\r\nCONNECT 115200\r\n");
        if (F.saturn) {
            F.mode = M_DATA;
            F.carrier = 1;
            return;
        }
        F.mode = M_DATA;
        F.carrier = 1;
        hdlc_rx_init(&F.rx);
        F.lcp_acked = F.lcp_acked_srv = F.started = F.need_pap = F.pap_ok = 0;
        F.ipcp_acked = F.ipcp_acked_srv = F.dns_sent = F.dns_reply = F.term_sent = 0;
        F.up_at = 0;
        dc_lcp_request();
        F.lcp_sent_at = plat_now_ms();
    } else if (!strcmp(c, "AT#UD")) {
        put("\r\nDIAG <2A4D3263 0=8 10=1A 34=7080 60=4>\r\n\r\nOK\r\n");
    } else {
        put("\r\nOK\r\n");
    }
}

static void fake_bytes(const uint8_t *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        uint8_t b = p[i];
        if (F.mode == M_CMD) {
            if (b == '\r') {
                F.line[F.ln] = 0;
                fake_command(F.line);
                F.ln = 0;
            } else if (b != '\n' && F.ln + 1 < sizeof F.line) {
                F.line[F.ln++] = (char)b;
            }
        } else if (F.mode == M_VOICE) {
            if (F.dle) {
                F.dle = 0;
                if (b == 0x03) {
                    F.mode = M_CMD;
                    F.ln = 0;
                    put("\r\nOK\r\n");
                    continue;
                }
                F.voice_bad = 1;
            } else if (b == 0x10) {
                F.dle = 1;
            } else {
                F.voice_bytes++;
                if (F.pcm_n < sizeof F.pcm)
                    F.pcm[F.pcm_n++] = b;
                if (b < F.tone_min) F.tone_min = b;
                if (b > F.tone_max) F.tone_max = b;
            }
        } else {
            /* data mode: "+++" switches to command mode */
            if (b == '+') {
                if (++F.plus == 3) {
                    F.mode = M_CMD;
                    F.ln = 0;
                    F.plus = 0;
                    put("\r\nOK\r\n");
                    continue;
                }
            } else {
                F.plus = 0;
            }
            hdlc_rx_feed(&F.rx, &b, 1, on_frame, NULL);
        }
    }
}

/* timed actions: the Dreamcast dials, browses, hangs up */
static void fake_timers(void)
{
    uint64_t now = plat_now_ms();
    if (F.mode == M_VOICE) {
        if (F.flap && F.dial_step == 0 && now - F.voice_at < 2700) {
            /* loop current gone and back, over and over */
            if (now - F.voice_at >= 200 && now - F.prefix_at >= 100) {
                static const uint8_t lp[] = { 0x10, 'l', 0x10, 'L' };
                if (write(F.fd, lp, sizeof lp) == (ssize_t)sizeof lp)
                    F.flap++;
                F.prefix_at = now;
            }
        } else if (F.saturn) {
            if (F.dial_step == 0 && now - F.voice_at > 400) {
                const char *p;
                for (p = F.saturn; *p; p++) {
                    uint8_t ev[2] = { 0x10, (uint8_t)*p };
                    if (write(F.fd, ev, 2) != 2) {
                    }
                }
                F.dial_step = 1;
            }
        } else if (F.dial_step == 0 && now - F.voice_at > 400) {
            static const uint8_t ev[] = { 0x10, 'd', 0x10, '*', 0x10, '7', 0x10, '0' };
            if (write(F.fd, ev, sizeof ev) != (ssize_t)sizeof ev) {
            }
            F.dial_step = 1;
            F.prefix_at = now;
        } else if (F.dial_step == 1 && now - F.prefix_at > 700) {
            static const uint8_t num[] = { 0x10, '5', 0x10, '5', 0x10, '5', '1', '2', '3', '4' };
            if (write(F.fd, num, sizeof num) != (ssize_t)sizeof num) {
            }
            F.dial_step = 2;
        }
    }
    /* like a real Dreamcast: repeat the LCP request until it is answered */
    if (F.mode == M_DATA && !F.saturn && !F.lcp_acked && now - F.lcp_sent_at > 1000) {
        dc_lcp_request();
        F.lcp_sent_at = now;
    }
    if (F.mode == M_DATA && F.ipcp_acked && F.ipcp_acked_srv) {
        if (!F.up_at)
            F.up_at = now;
        if (!F.dns_sent && now - F.up_at > 200) {
            uint8_t q[300];
            size_t qn = dnsq_build(q, sizeof q, 0x4242, "test.dreamcast.com");
            dc_udp(LOCAL, 40000, 53, q, qn);
            F.dns_sent = 1;
        }
        if (F.stop_in_call && F.dns_reply && !F.term_sent) {
            F.term_sent = 1;
            plat_request_stop();
        } else if (!F.stop_in_call && F.dns_sent && (F.dns_reply || now - F.up_at > 3000) && !F.term_sent) {
            dc_ctl(0xC021, 5, ++F.id, NULL, 0);
            F.term_sent = 1;
        }
    }
}

/* ---------------- fake DNS server (the "upstream") ---------------- */

static int dns_fd;
static uint16_t dns_port;

static void dns_serve(void)
{
    uint8_t m[512];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(dns_fd, m, sizeof m, 0, (struct sockaddr *)&from, &fl);
    if (n < 12)
        return;
    {
        uint8_t out[600];
        size_t k = (size_t)n;
        memcpy(out, m, k);
        out[2] = 0x81; out[3] = 0x80;
        out[6] = 0; out[7] = 1;
        {
            static const uint8_t ans[] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 93, 184, 216, 34 };
            memcpy(out + k, ans, sizeof ans);
            k += sizeof ans;
        }
        sendto(dns_fd, out, k, 0, (struct sockaddr *)&from, fl);
    }
}

/* ---------------- running a scenario ---------------- */

static daemon_config_t DC;
static volatile int daemon_done;
static int daemon_ret;

static void tune(modem_t *m)
{
    m->digit_timeout = 300;
    m->blind_window_s = 1;
    m->guard = 100;
    m->atz_settle = 20;
}

static void *daemon_thread(void *arg)
{
    (void)arg;
    daemon_ret = daemon_run(&DC);
    daemon_done = 1;
    return NULL;
}

static char slave_path[128];

static int open_pty(void)
{
    int fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (fd < 0 || grantpt(fd) < 0 || unlockpt(fd) < 0 || ptsname_r(fd, slave_path, sizeof slave_path) != 0)
        return -1;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}

typedef void (*hook_fn)(void);

/* Runs until the daemon returns or timeout_ms. hook runs every loop. */
static void reset_fake(int voice, int blind_fail);

/* --external: the program runs as a child process (e.g. the Windows build
 * under Wine) and talks to us through its @@ status lines, like the GUI */
static pid_t child;
static int child_out = -1, child_in = -1, child_status = -1;
static char child_buf[8192];
static size_t child_len;

static void child_read(void)
{
    ssize_t n = read(child_out, child_buf + child_len, sizeof child_buf - 1 - child_len);
    char *line, *nl;
    if (n <= 0)
        return;
    child_len += (size_t)n;
    child_buf[child_len] = 0;
    line = child_buf;
    while ((nl = strchr(line, '\n')) != NULL) {
        *nl = 0;
        if (nl > line && nl[-1] == '\r')
            nl[-1] = 0;
        if (!strncmp(line, "@@", 2)) {
            char *sp = strchr(line, ' ');
            if (sp)
                *sp = 0;
            on_status(NULL, line + 2, sp ? sp + 1 : "");
        } else {
            /* "HH:MM:SS LEVEL   message" */
            char *msg = line;
            if (strlen(msg) > 17 && msg[2] == ':' && msg[5] == ':')
                msg += 17;
            on_log(NULL, LOG_INFO, msg);
        }
        line = nl + 1;
    }
    child_len = strlen(line);
    memmove(child_buf, line, child_len + 1);
    if (child_len == sizeof child_buf - 1)
        child_len = 0;
}

static void spawn(char **argv)
{
    int out[2], in[2];
    if (pipe(out) < 0 || pipe(in) < 0)
        return;
    child = fork();
    if (child == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(out[1], 2);
        close(in[1]);
        close(out[0]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    child_in = in[1];
    child_out = out[0];
    fcntl(child_out, F_SETFL, fcntl(child_out, F_GETFL) | O_NONBLOCK);
}

static void child_stop(void)
{
    if (child_in >= 0) {
        if (write(child_in, "stop\n", 5) != 5) {
        }
        close(child_in);
        child_in = -1;
    }
}

/* Runs until the daemon returns or timeout_ms. hook runs every loop. */
static void run_scenario(unsigned timeout_ms, hook_fn hook)
{
    pthread_t th;
    uint64_t end = plat_now_ms() + timeout_ms;
    daemon_done = 0;
    if (!child)
        pthread_create(&th, NULL, daemon_thread, NULL);
    while (!daemon_done && plat_now_ms() < end) {
        struct pollfd pf[3] = { { F.fd, POLLIN, 0 }, { dns_fd, POLLIN, 0 }, { child_out, POLLIN, 0 } };
        poll(pf, child ? 3 : 2, 10);
        if (pf[0].revents & POLLIN) {
            uint8_t buf[4096];
            ssize_t n = read(F.fd, buf, sizeof buf);
            if (n > 0)
                fake_bytes(buf, (size_t)n);
        }
        if (pf[1].revents & POLLIN)
            dns_serve();
        if (child) {
            int st;
            if (pf[2].revents & (POLLIN | POLLHUP))
                child_read();
            if (waitpid(child, &st, WNOHANG) == child) {
                child_read();
                child_status = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
                daemon_done = 1;
            }
        }
        fake_timers();
        if (hook)
            hook();
    }
    if (child) {
        if (!daemon_done) {
            fprintf(stderr, "program did not finish; killing it\n");
            kill(child, SIGKILL);
            waitpid(child, NULL, 0);
        }
        return;
    }
    if (!daemon_done) {
        fprintf(stderr, "daemon did not finish; stopping it\n");
        plat_request_stop();
    }
    pthread_join(th, NULL);
}

/* after the first call ends and the program listens again: stop it */
static void stop_after_call(void)
{
    const char *ended;
    pthread_mutex_lock(&mu);
    ended = strstr(statuses, "state=ended\n");
    if (ended && strstr(ended, "state=listening\n"))
        child_stop();
    pthread_mutex_unlock(&mu);
}

/* test_daemon --external LINK -- program args...  ("{dev}" in the args
 * becomes the pty path; LINK, unless "-", is made a symlink to it, e.g. a
 * Wine dosdevices/com42 entry) */
static int run_external(char **argv, int argc)
{
    static const char *const order[] = {
        "modem=", "state=listening\n", "state=answering\n", "speed=33600 bit/s\n",
        "state=connected\n", "dns=test.dreamcast.com\n", "state=ended\n", "state=stopped\n",
    };
    const char *link_path = argv[0];
    char *args[64], devarg[160];
    int i, n = 0, hold;
    for (i = 2; i < argc && n < 62; i++) {
        if (!strcmp(argv[i], "{dev}")) {
            snprintf(devarg, sizeof devarg, "%s", slave_path);
            args[n++] = devarg;
        } else {
            args[n++] = argv[i];
        }
    }
    args[n] = NULL;
    if (strcmp(link_path, "-")) {
        unlink(link_path);
        if (symlink(slave_path, link_path) < 0) {
            perror("symlink");
            return 1;
        }
    }
    hold = open(slave_path, O_RDWR | O_NOCTTY);   /* keep the pty alive until the program opens it */
    reset_fake(1, 0);
    spawn(args);
    run_scenario(120000, stop_after_call);
    if (hold >= 0)
        close(hold);
    CHECK(daemon_done && child_status == 0);
    CHECK(status_order(order, sizeof order / sizeof order[0]));
    CHECK(F.voice_bytes >= 4000 && !F.voice_bad);
    if (has_log("Dial tone: Japan (400 Hz) at -10.0 dBm0"))   /* one tone, 3 dB up */
        CHECK(F.tone_min >= 102 && F.tone_min <= 105 && F.tone_max >= 151 && F.tone_max <= 154);
    else if (has_log("Dial tone: United Kingdom (350 + 450 Hz) at -13.0 dBm0 per tone"))
        CHECK(F.tone_min >= 90 && F.tone_max <= 166 && F.tone_max > 150);
    else
        CHECK(F.tone_min >= 90 && F.tone_max <= 166 && F.tone_max > 150);
    CHECK(has_log("Dreamcast dialled"));
    CHECK(F.need_pap && F.pap_ok);
    CHECK(has_log("logged in as \"dream\""));
    CHECK(F.dns_reply);
    CHECK(has_log("Receive level: -26 dBm"));
    {
        size_t k = strlen(F.cmds);
        CHECK(k >= 5 && !strcmp(F.cmds + k - 5, "ATH0;"));
    }
    if (failures || verbose) {
        fprintf(stderr, "--- statuses:\n%s--- log:\n%s--- modem commands: %s\n", statuses, logtext, F.cmds);
    }
    printf("test_daemon --external: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}

static void reset_fake(int voice, int blind_fail)
{
    int fd = F.fd;
    memset(&F, 0, sizeof F);
    F.fd = fd;
    F.voice_modem = voice;
    F.blind_fail_first = blind_fail;
    F.tone_min = 255;
    F.tone_max = 0;
    pthread_mutex_lock(&mu);
    statuses[0] = 0;
    logtext[0] = 0;
    pthread_mutex_unlock(&mu);
    plat_stop_clear();
}

/* link_config_t's extra hooks (Dreamcast Now uses them in the real program) */
static int hook_up, hook_down, hook_fills, hook_dones;

static void hk_up(void *ctx) { (void)ctx; hook_up++; }
static void hk_down(void *ctx) { (void)ctx; hook_down++; }

static size_t hk_fill(void *ctx, plat_pollent *e, size_t max, int *timeout_ms)
{
    (void)ctx;
    (void)e;
    (void)max;
    if (*timeout_ms > 20)
        *timeout_ms = 20;
    hook_fills++;
    return 0;
}

static void hk_done(void *ctx, const plat_pollent *e, size_t n)
{
    (void)ctx;
    (void)e;
    if (n == 0)
        hook_dones++;
}

static void setup_config(int pap)
{
    hook_up = hook_down = hook_fills = hook_dones = 0;
    memset(&DC, 0, sizeof DC);
    DC.device = slave_path;
    DC.dial_tone = 1;
    DC.tone_dbm0 = MODEM_DIAL_TONE_DBM0;
    DC.answer_delay_ms = 100;
    DC.post_connect_ms = 100;
    DC.max_calls = 1;
    DC.status = on_status;
    DC.tune_modem = tune;
    DC.link.require_pap = pap;
    DC.link.up_timeout_ms = 5000;
    DC.link.nat.local_ip = LOCAL;
    DC.link.nat.dc_ip = DCIP;
    DC.link.nat.dns[0] = 0x7F000001;
    DC.link.nat.dns_port = dns_port;
    DC.link.nat.log = on_log;
}

/* The sent sound as -1..1, decoded on its own terms (G.711 written out from the
 * standard's formula, not our encoder). */
static double sample(const uint8_t *p, size_t i, int enc)
{
    int b = p[i], seg, man;
    double v;
    switch (enc) {
    case MODEM_SND_U8: return (b - 128) / 128.0;
    case MODEM_SND_S8: return (b > 127 ? b - 256 : b) / 128.0;
    case MODEM_SND_S16: return (int16_t)(p[2 * i] | p[2 * i + 1] << 8) / 32768.0;
    case MODEM_SND_ULAW:
        b = ~b & 0xFF;
        seg = b >> 4 & 7;
        man = b & 15;
        v = (((man << 3) + 132) << seg) - 132;
        return (b & 0x80 ? -v : v) / 32768.0;
    default:
        b ^= 0x55;
        seg = b >> 4 & 7;
        man = b & 15;
        v = seg ? ((man << 4) + 264) << (seg - 1) : (man << 4) + 8;
        return (b & 0x80 ? v : -v) / 32768.0;
    }
}

/* amplitude of one frequency, and how much of the power the two tones hold */
static double tone_amp(const uint8_t *p, size_t n, int enc, unsigned rate, double f)
{
    double re = 0, im = 0;
    size_t i;
    for (i = 0; i < n; i++) {
        double x = sample(p, i, enc), a = 2 * 3.14159265358979 * f * (double)i / rate;
        re += x * cos(a);
        im += x * sin(a);
    }
    return 2 * sqrt(re * re + im * im) / (double)n;
}

static void check_tone(const char *who, const uint8_t *p, size_t bytes, int enc, unsigned rate)
{
    size_t n = enc == MODEM_SND_S16 ? bytes / 2 : bytes, i;
    double a, b, power = 0;
    n -= n % (rate / 10 > n ? 1 : rate / 10);       /* whole cycles of both tones */
    a = tone_amp(p, n, enc, rate, 350);
    b = tone_amp(p, n, enc, rate, 440);
    for (i = 0; i < n; i++)
        power += sample(p, i, enc) * sample(p, i, enc) / (double)n;
    if (verbose)
        fprintf(stderr, "%s: 350 Hz %.4f, 440 Hz %.4f, other power %.5f\n", who, a, b, power - (a * a + b * b) / 2);
    /* -13 dBm0 per tone = 0.6134 * 0.2239 = 0.137 of full scale */
    CHECK(fabs(a - 0.1373) < 0.006 && fabs(b - 0.1373) < 0.006);
    CHECK(power - (a * a + b * b) / 2 < 0.0002);
}

/* ---------------- unit checks ---------------- */

static void unit_checks(void)
{
    uint8_t tone[MODEM_TONE_LEN];
    size_t i;
    int lo = 255, hi = 0, dle = 0;

    CHECK(modem_connect_rate("CONNECT 31200/ARQ/V34/LAPM") == 31200);
    CHECK(modem_connect_rate("  CONNECT 26400") == 26400);
    CHECK(modem_connect_rate("CONNECT 115200") == 0);
    CHECK(modem_connect_rate("CONNECT") == 0);
    CHECK(modem_connect_rate("NO CARRIER") == 0);

    CHECK(modem_classes_have_voice("0,1,8"));
    CHECK(modem_classes_have_voice("(0,1,2,8)"));
    CHECK(modem_classes_have_voice("0,1.0,8.0") && modem_classes_have_voice("(0,8.0)"));
    CHECK(!modem_classes_have_voice("0,8.01") && !modem_classes_have_voice("0,8.1") && !modem_classes_have_voice("8."));
    CHECK(!modem_classes_have_voice("0,1,2.0"));
    CHECK(!modem_classes_have_voice("0,1,80"));
    CHECK(!modem_classes_have_voice("1.8"));
    CHECK(!modem_classes_have_voice(""));

    modem_make_dial_tone(tone, sizeof tone, MODEM_DIAL_TONE_DBM0);
    for (i = 0; i < sizeof tone; i++) {
        if (tone[i] < lo) lo = tone[i];
        if (tone[i] > hi) hi = tone[i];
        if (tone[i] == 0x10) dle = 1;
    }
    /* -13 dBm0 per tone: peak ~ 2 * 127.5 * 0.6134 * 0.224 = 35 */
    CHECK(!dle);
    CHECK(hi >= 160 && hi <= 166);
    CHECK(lo >= 90 && lo <= 96);
    CHECK(tone[0] == 128);

    /* every sound format: the right tone, no DLE byte, silence is silent */
    {
        static const unsigned RATES[] = { 7200, 8000, 11025 };
        static uint8_t big[MODEM_TONE_MAX];
        int enc;
        size_t k;
        for (enc = MODEM_SND_U8; enc <= MODEM_SND_S16; enc++)
            for (k = 0; k < 3; k++) {
                modem_sound snd = { 1, 0, 0, 0 };
                size_t n;
                double loudest = 0;
                snd.enc = enc;
                snd.rate = RATES[k];
                n = modem_render_tone(big, sizeof big, &snd, 350, 440, MODEM_DIAL_TONE_DBM0, 1);
                CHECK(n == RATES[k] * (enc == MODEM_SND_S16 ? 2u : 1u));
                CHECK(memchr(big, 0x10, n) == NULL);
                check_tone("render", big, n, enc, RATES[k]);
                n = modem_render_tone(big, sizeof big, &snd, 350, 440, MODEM_DIAL_TONE_DBM0, 0);
                CHECK(memchr(big, 0x10, n) == NULL);
                for (i = 0; i < RATES[k]; i++)
                    if (fabs(sample(big, i, enc)) > loudest)
                        loudest = fabs(sample(big, i, enc));
                CHECK(loudest < 0.001);
                CHECK(modem_render_tone(big, 100, &snd, 350, 440, 0, 1) == 0);
            }
    }

    /* odd AT+VSM=? lines */
    {
        modem_sound snd;
        CHECK(!modem_parse_sound("", &snd) && !modem_parse_sound("OK", &snd) && !modem_parse_sound("128", &snd));
        CHECK(!modem_parse_sound("128,", &snd) && !modem_parse_sound("128,\"SIGNED PCM", &snd));
        CHECK(!modem_parse_sound("132,\"ADPCM/AQ\",2,40,(7200),(128),(0-50)", &snd));
        CHECK(!modem_parse_sound("128,\"SIGNED PCM\",12,0,(7200-8000,11025),(127-129),(0-50)", &snd));
        CHECK(!modem_parse_sound("99999999999999999999,\"X\",8,0,(8000)", &snd));
        CHECK(modem_parse_sound("129,\"16-BIT LINEAR\",(7200,8000,11025)", &snd) && snd.enc == MODEM_SND_S16 && snd.rate == 8000);
        CHECK(modem_parse_sound(" +VSM: 5 , Unsigned PCM , 8, 0, ( 7200 - 11025 ), 0, 0", &snd) && snd.id == 5 &&
              snd.enc == MODEM_SND_U8 && snd.rate == 8000);
    }

    /* regions: each tone's level and loop; unknown names refused */
    {
        const modem_tone_region *r;
        CHECK(modem_find_tone_region("standard") == &MODEM_TONE_REGIONS[0]);
        CHECK(modem_find_tone_region("mars") == NULL);
        r = modem_find_tone_region("europe");
        CHECK(r && r->f1 == 425.0 && r->f2 == 0.0);
        modem_make_tone(tone, sizeof tone, r->f1, r->f2, -10.0);
        lo = 255; hi = 0; dle = 0;
        for (i = 0; i < sizeof tone; i++) {
            if (tone[i] < lo) lo = tone[i];
            if (tone[i] > hi) hi = tone[i];
            if (tone[i] == 0x10) dle = 1;
        }
        /* one tone at -10 dBm0: peak ~ 127.5 * 0.6134 * 0.316 = 24.7 */
        CHECK(!dle && hi >= 151 && hi <= 154 && lo >= 102 && lo <= 105);
        /* 425 Hz: 425 whole cycles in a second, so the loop joins cleanly */
        CHECK(abs((int)tone[sizeof tone - 1] - 128) <= 25 && tone[0] == 128);
    }

    /* DNS: build a query, answer it, parse the answer */
    {
        uint8_t q[300], a[600];
        size_t qn = dnsq_build(q, sizeof q, 0xBEEF, "myip.opendns.com");
        uint32_t ip = 0;
        static const uint8_t ans[] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4, 203, 0, 113, 7 };
        CHECK(qn == 12 + 18 + 4);
        CHECK(q[12] == 4 && !memcmp(q + 13, "myip", 4) && q[17] == 7);
        memcpy(a, q, qn);
        a[2] = 0x81; a[3] = 0x80; a[7] = 1;
        memcpy(a + qn, ans, sizeof ans);
        CHECK(dnsq_parse_a(a, qn + sizeof ans, 0xBEEF, &ip) == 0 && ip == 0xCB007107);
        CHECK(dnsq_parse_a(a, qn + sizeof ans, 0xBEEE, &ip) < 0);           /* wrong id */
        CHECK(dnsq_parse_a(a, qn + sizeof ans - 1, 0xBEEF, &ip) < 0);       /* cut short */
        a[3] = 0x83;                                                        /* NXDOMAIN */
        CHECK(dnsq_parse_a(a, qn + sizeof ans, 0xBEEF, &ip) < 0);
        CHECK(dnsq_build(q, sizeof q, 1, "bad..name") == 0);
        CHECK(dnsq_build(q, 20, 1, "myip.opendns.com") == 0);
    }
}

static void stop_when_listening(void)
{
    static uint64_t at;
    if (F.mode == M_VOICE && !at)
        at = plat_now_ms();
    if (at && plat_now_ms() - at > 300 && !plat_stop_requested()) {
        plat_request_stop();
        at = 0;
    }
}

int main(int argc, char **argv)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    uint64_t t0;

    int only = -1;          /* --part N of 4: 0 = everything but the families, 1-3 = a third of them */

    verbose = argc > 1 && !strcmp(argv[1], "-v");
    if (verbose) {
        argc--;
        argv++;
    }
    dpc_log_set_sink(on_log, NULL);
    plat_init();
    if (argc > 3 && !strcmp(argv[1], "--external") && !strcmp(argv[3], "--")) {
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        char dnsarg[32];
        int i;
        F.fd = open_pty();
        dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(0x7F000001);
        bind(dns_fd, (struct sockaddr *)&a, sizeof a);
        getsockname(dns_fd, (struct sockaddr *)&a, &al);
        snprintf(dnsarg, sizeof dnsarg, "127.0.0.1:%u", ntohs(a.sin_port));
        for (i = 4; i < argc; i++)
            if (!strcmp(argv[i], "{dns}"))
                argv[i] = dnsarg;
        return run_external(argv + 2, argc - 2);
    }
    if (argc > 2 && !strcmp(argv[1], "--part"))
        only = atoi(argv[2]);
    unit_checks();

    F.fd = open_pty();
    if (F.fd < 0) {
        fprintf(stderr, "no pseudo-terminal available: skipping the daemon checks\n");
        printf("test_daemon: %d checks, %d failed\n", checks, failures);
        return failures != 0;
    }
    dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(0x7F000001);
    bind(dns_fd, (struct sockaddr *)&sa, sizeof sa);
    getsockname(dns_fd, (struct sockaddr *)&sa, &sl);
    dns_port = ntohs(sa.sin_port);
    lwip_init();
    if (only > 0)
        goto families;

    /* --- 1: voice modem, dial tone, digits, PAP, DNS, the Dreamcast hangs up */
    {
        static const char *const order[] = {
            "modem=", "state=listening\n", "state=answering\n", "speed=33600 bit/s\n",
            "state=connected\n", "dns=test.dreamcast.com\n", "state=ended\n",
        };
        reset_fake(1, 0);
        setup_config(1);
        DC.link.nat.dns_query = test_dns_cb;   /* names go to the status list too */
        DC.link.on_up = hk_up;
        DC.link.on_down = hk_down;
        DC.link.task_fill = hk_fill;
        DC.link.task_done = hk_done;
        run_scenario(20000, NULL);
        CHECK(daemon_done && daemon_ret == 0);
        CHECK(hook_up == 1 && hook_down == 1);
        CHECK(hook_fills > 10 && hook_dones == hook_fills);
        CHECK(status_order(order, sizeof order / sizeof order[0]));
        CHECK(strstr(F.cmds, "AT+FCLASS=8;AT+VLS=1;AT+VSM=1,8000;AT+VTX;") != NULL);
        CHECK(F.voice_bytes >= 4000);          /* dial tone was playing */
        CHECK(!F.voice_bad);
        CHECK(F.tone_min >= 90 && F.tone_max <= 166 && F.tone_max > 150);
        CHECK(has_log("Heard prefix *70"));
        CHECK(has_log("Dreamcast dialled 5551234"));
        CHECK(F.need_pap && F.pap_ok);
        CHECK(F.dns_reply);
        CHECK(has_log("Disconnected after 0:0") && has_log(": the Dreamcast hung up"));
        CHECK(has_log("Receive level: -26 dBm"));
        CHECK(has_log("Final TX rate: 28800 bps"));
        CHECK(strstr(F.cmds, "AT+MR=2;ATM1L2;") != NULL);    /* default: on until connected */
        CHECK(has_log("Termination cause: 0x4"));
        CHECK(strstr(F.cmds, "ATA;") != NULL && strstr(F.cmds, "AT#UD;ATH0;") != NULL);
    }

    /* --- 2: data-only modem: answers blind, first try finds nobody */
    {
        static const char *const order[] = { "state=listening\n", "state=connected\n", "state=ended\n" };
        reset_fake(0, 1);
        setup_config(0);
        DC.speaker = MODEM_SPK_ALWAYS;
        DC.speaker_volume = 3;
        run_scenario(20000, NULL);
        CHECK(daemon_done && daemon_ret == 0);
        CHECK(has_log("no voice mode"));
        CHECK(F.ata_count == 2);
        CHECK(strstr(F.cmds, "AT+MR=2;ATM2L3;") != NULL);    /* the speaker, after the reset */
        CHECK(strstr(F.cmds, "ATS7=1;ATA;") != NULL);
        CHECK(strstr(F.cmds, "AT+VTX") == NULL);
        CHECK(!F.need_pap);
        CHECK(F.dns_reply);
        CHECK(status_order(order, 3));
        CHECK(!has_status("speed="));            /* CONNECT 115200 is the port speed */
    }

    /* --- a Saturn calls another player's address, where nobody is */
    {
        static const char *const order[] = { "state=listening\n", "state=answering\n", "speed=33600 bit/s",
                                             "dropped=Call ended: no other player found.\n" };
        reset_fake(1, 0);
        setup_config(0);
        DC.answer_delay_ms = DC.post_connect_ms = 30000;    /* the Dreamcast's delays: not for a Saturn */
        DC.link.on_up = hk_up;
        F.saturn = "#127*0*0*1#";
        t0 = plat_now_ms();
        run_scenario(15000, NULL);
        CHECK(daemon_done && daemon_ret == 0 && plat_now_ms() - t0 < 12000);
        CHECK(status_order(order, 4) && !hook_up);
        CHECK(has_log("Saturn dialled #127*0*0*1#") && has_log("The other player doesn't answer"));
        CHECK(strstr(F.cmds, "AT%E0\\V1;AT%C0\\N3;AT&C1&D2;ATA;") != NULL);
        CHECK(!has_log("PPP"));
    }

    /* --- 3: stop while the dial tone plays (Japan's tone at -10 dBm0) */
    reset_fake(1, 0);
    setup_config(0);
    DC.max_calls = 0;
    DC.tone_region = modem_find_tone_region("japan");
    DC.tone_dbm0 = -10.0;
    t0 = plat_now_ms();
    run_scenario(10000, stop_when_listening);
    CHECK(daemon_done && daemon_ret == 0);
    CHECK(plat_now_ms() - t0 < 6000);
    CHECK(F.mode == M_CMD);                      /* voice mode ended with DLE ETX */
    CHECK(F.voice_bytes >= 400 && F.tone_min >= 102 && F.tone_min <= 105 && F.tone_max >= 151 && F.tone_max <= 154);
    {
        size_t n = strlen(F.cmds);
        CHECK(n >= 5 && !strcmp(F.cmds + n - 5, "ATH0;"));
    }

    /* --- 4: stop during a call: PPP closes politely, then ATH0 */
    reset_fake(1, 0);
    setup_config(0);
    DC.max_calls = 0;
    F.stop_in_call = 1;
    run_scenario(20000, NULL);
    CHECK(daemon_done && daemon_ret == 0);
    CHECK(F.dns_reply);
    CHECK(F.saw_term_req);                       /* the Dreamcast was told */
    {
        size_t n = strlen(F.cmds);
        CHECK(n >= 5 && !strcmp(F.cmds + n - 5, "ATH0;"));
    }

    /* --- the modem repeats itself: one line, then a count */
    {
        char want[80];
        const char *p;
        int lines = 0;
        reset_fake(1, 0);
        setup_config(0);
        F.flap = 1;
        run_scenario(20000, NULL);
        CHECK(daemon_done && daemon_ret == 0 && F.dns_reply);
        CHECK(F.flap > 15);
        snprintf(want, sizeof want, "Modem reports: loop current interrupted (x%d)\n", F.flap - 1);
        CHECK(has_log("Modem reports: loop current interrupted\n"));
        CHECK(has_log(want));                   /* the last count is the whole count */
        for (p = logtext; (p = strstr(p, "loop current interrupted")) != NULL; p++)
            lines++;
        CHECK(lines == 3);                      /* at once, after 2 s, before the number */
    }

families:
    /* --- 5: softmodem families: each gets the dial tone in its own format */
    {
        size_t k;
        for (k = 0; k < sizeof FAMILIES / sizeof FAMILIES[0]; k++) {
            const family *f = &FAMILIES[k];
            char want[64];
            int before = failures;
            if (only == 0 || (only > 0 && (int)(k % 3) != only - 1))
                continue;
            reset_fake(1, 0);
            setup_config(0);
            F.fam = f;
            run_scenario(20000, NULL);
            CHECK(daemon_done && daemon_ret == 0);
            CHECK(F.dns_reply);                 /* a whole call went through */
            if (f->used) {
                snprintf(want, sizeof want, "AT+VLS=1;AT+VSM=%s;AT+VTX;", f->used);
                CHECK(strstr(F.cmds, want) != NULL);
                CHECK(has_log("Dreamcast dialled 5551234"));
                CHECK(!F.voice_bad);
                check_tone(f->name, F.pcm, F.pcm_n, f->enc, f->rate);
            } else {
                CHECK(has_log("Using data-only mode"));
                CHECK(strstr(F.cmds, "ATS7=1;ATA;") != NULL);
            }
            if (failures != before)
                fprintf(stderr, "--- %s: %s\n%s\n", f->name, F.cmds, logtext);
        }
    }

    close(F.fd);
    printf("test_daemon: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}

void test_dns_cb(void *ctx, const char *name)
{
    (void)ctx;
    on_status(NULL, "dns", name);
}
