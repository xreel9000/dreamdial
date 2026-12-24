/* SPDX-License-Identifier: MPL-2.0 */
/* test_upnp.c - upnp.c against a fake router on loopback (SSDP + HTTP),
 * and its parsers against odd router answers. */
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../src/platform/plat.h"
#include "../src/net/upnp.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define LO 0x7F000001u

static int ssdp_fd, http_fd, http_port;
static int adds, deletes, bad_paths;
static char last_add[8192];
static volatile int forever_only;       /* a router that refuses mappings with an end */
static volatile int refuse_delete;      /* port it won't remove */

static const char DESC[] =
    "<?xml version=\"1.0\"?><root xmlns=\"urn:schemas-upnp-org:device-1-0\"><device><serviceList>"
    "<service><serviceType>urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1</serviceType>"
    "<controlURL>/ctl/CmnIfCfg</controlURL></service></serviceList><deviceList><device><serviceList>"
    "<service>\n  <serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>\n"
    "  <controlURL>ctl/IPConn</controlURL>\n</service>"
    "</serviceList></device></deviceList></device></root>";

static void *ssdp_srv(void *arg)
{
    char buf[1024];
    (void)arg;
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(ssdp_fd, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &fl);
        char rep[256];
        int k;
        if (n <= 0)
            return NULL;
        buf[n] = 0;
        if (!strstr(buf, "M-SEARCH") || !strstr(buf, "InternetGatewayDevice"))
            continue;
        k = snprintf(rep, sizeof rep, "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\n"
                     "Location:   http://127.0.0.1:%d/igd/rootDesc.xml \r\nST: x\r\n\r\n", http_port);
        sendto(ssdp_fd, rep, (size_t)k, 0, (struct sockaddr *)&from, fl);
    }
}

static void *http_srv(void *arg)
{
    (void)arg;
    for (;;) {
        char req[8192], rep[8192];
        size_t n = 0;
        int c = accept(http_fd, NULL, NULL), k;
        char *hdr;
        if (c < 0)
            return NULL;
        for (;;) {      /* headers, then Content-Length bytes */
            ssize_t r = recv(c, req + n, sizeof req - 1 - n, 0);
            if (r <= 0)
                break;
            n += (size_t)r;
            req[n] = 0;
            hdr = strstr(req, "\r\n\r\n");
            if (hdr) {
                char *cl = strstr(req, "Content-Length: ");
                size_t want = cl ? (size_t)atoi(cl + 16) : 0;
                if (n >= (size_t)(hdr + 4 - req) + want)
                    break;
            }
        }
        if (!strncmp(req, "GET /igd/rootDesc.xml ", 22)) {
            k = snprintf(rep, sizeof rep, "HTTP/1.1 200 OK\r\nContent-Type: text/xml\r\n\r\n%s", DESC);
        } else if (!strncmp(req, "POST /igd/ctl/IPConn ", 21) && strstr(req, "#AddPortMapping\"")) {
            int conflict = strstr(req, "<NewExternalPort>9999<") != NULL ||
                           (forever_only && !strstr(req, "<NewLeaseDuration>0<"));
            snprintf(last_add, sizeof last_add, "%s", req);
            if (!conflict)
                adds++;
            k = snprintf(rep, sizeof rep, conflict ? "HTTP/1.1 500 Internal Server Error\r\n\r\n<x/>"
                                                   : "HTTP/1.1 200 OK\r\n\r\n<ok/>");
        } else if (!strncmp(req, "POST /igd/ctl/IPConn ", 21) && strstr(req, "#DeletePortMapping\"")) {
            char no[64];
            int kept;
            snprintf(no, sizeof no, "<NewExternalPort>%d<", refuse_delete);
            kept = refuse_delete && strstr(req, no);
            if (!kept)
                deletes++;
            k = snprintf(rep, sizeof rep, kept ? "HTTP/1.1 500 Internal Server Error\r\n\r\n<x/>"
                                               : "HTTP/1.1 200 OK\r\n\r\n<ok/>");
        } else {
            bad_paths++;
            k = snprintf(rep, sizeof rep, "HTTP/1.1 404 Not Found\r\n\r\n");
        }
        send(c, rep, (size_t)k, 0);
        close(c);
    }
}

static int bound_port(int fd)
{
    struct sockaddr_in sa;
    socklen_t l = sizeof sa;
    getsockname(fd, (struct sockaddr *)&sa, &l);
    return ntohs(sa.sin_port);
}

static void test_parsers(void)
{
    char buf[256], big[600];
    uint32_t ip;
    uint16_t port;
    upnp_t u;

    CHECK(upnp_parse_ssdp("HTTP/1.1 200 OK\r\nlocation:http://1.2.3.4/a\r\n\r\n", 45, buf, sizeof buf) == 0 &&
          !strcmp(buf, "http://1.2.3.4/a"));
    CHECK(upnp_parse_ssdp("HTTP/1.1 200 OK\r\nST: x\r\n\r\n", 26, buf, sizeof buf) != 0);
    CHECK(upnp_parse_ssdp("LOCATION: ", 10, buf, sizeof buf) != 0);      /* empty */
    CHECK(upnp_parse_ssdp("LOCATION: http://1.2.3.4/abcdef", 31, buf, 8) != 0);   /* too long */

    CHECK(upnp_parse_url("http://192.168.1.1:5000/rootDesc.xml", &ip, &port, buf, sizeof buf) == 0 &&
          ip == 0xC0A80101u && port == 5000 && !strcmp(buf, "/rootDesc.xml"));
    CHECK(upnp_parse_url("HTTP://10.0.0.1", &ip, &port, buf, sizeof buf) == 0 && port == 80 && !strcmp(buf, "/"));
    CHECK(upnp_parse_url("http://router.lan/x", &ip, &port, buf, sizeof buf) != 0);      /* hostname */
    CHECK(upnp_parse_url("http://1.2.3.256/x", &ip, &port, buf, sizeof buf) != 0);
    CHECK(upnp_parse_url("http://1.2.3/x", &ip, &port, buf, sizeof buf) != 0);
    CHECK(upnp_parse_url("http://1.2.3.4:0/x", &ip, &port, buf, sizeof buf) != 0);
    CHECK(upnp_parse_url("http://1.2.3.4:65536/x", &ip, &port, buf, sizeof buf) != 0);
    CHECK(upnp_parse_url("http://1.2.3.4/a b", &ip, &port, buf, sizeof buf) != 0);       /* space */
    CHECK(upnp_parse_url("http://1.2.3.4/a\r\nX: y", &ip, &port, buf, sizeof buf) != 0); /* header injection */
    CHECK(upnp_parse_url("https://1.2.3.4/", &ip, &port, buf, sizeof buf) != 0);
    memset(big, 'a', sizeof big - 1);
    big[sizeof big - 1] = 0;
    memcpy(big, "http://1.2.3.4/", 15);
    CHECK(upnp_parse_url(big, &ip, &port, buf, sizeof buf) != 0);                      /* path too long */

    memset(&u, 0, sizeof u);
    CHECK(upnp_parse_desc(&u, DESC, sizeof DESC - 1, "http://10.0.0.1:49152/igd/rootDesc.xml") == 0);
    CHECK(u.ip == 0x0A000001u && u.port == 49152 && !strcmp(u.path, "/igd/ctl/IPConn"));
    CHECK(!strcmp(u.service, "urn:schemas-upnp-org:service:WANIPConnection:1"));
    {
        static const char d2[] = "<URLBase>http://10.0.0.9:80/</URLBase><service><serviceType>"
                                 "urn:schemas-upnp-org:service:WANPPPConnection:1</serviceType>"
                                 "<controlURL>/upnp/control/WANPPPConn1</controlURL></service>";
        CHECK(upnp_parse_desc(&u, d2, sizeof d2 - 1, "http://10.0.0.1/x.xml") == 0);
        CHECK(u.ip == 0x0A000009u && u.port == 80 && !strcmp(u.path, "/upnp/control/WANPPPConn1"));
    }
    {   /* a serviceType with a quote (would break our SOAPAction header): skipped */
        static const char d3[] = "<service><serviceType>urn:x:WANIPConnection:1\"evil</serviceType>"
                                 "<controlURL>/c</controlURL></service>";
        CHECK(upnp_parse_desc(&u, d3, sizeof d3 - 1, "http://10.0.0.1/x.xml") != 0);
    }
    {   /* unterminated tags */
        static const char d4[] = "<service><serviceType>urn:x:WANIPConnection:1</serviceType><controlURL>/c";
        CHECK(upnp_parse_desc(&u, d4, sizeof d4 - 1, "http://10.0.0.1/x.xml") != 0);
    }
}

int main(void)
{
    struct sockaddr_in sa;
    pthread_t th;
    upnp_t u;
    size_t removed;

    plat_init();
    test_parsers();

    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(LO);
    ssdp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    bind(ssdp_fd, (struct sockaddr *)&sa, sizeof sa);
    http_fd = socket(AF_INET, SOCK_STREAM, 0);
    bind(http_fd, (struct sockaddr *)&sa, sizeof sa);
    listen(http_fd, 16);
    http_port = bound_port(http_fd);
    pthread_create(&th, NULL, ssdp_srv, NULL);
    pthread_create(&th, NULL, http_srv, NULL);

    memset(&u, 0, sizeof u);
    u.timeout_ms = 2000;
    CHECK(upnp_discover(&u, LO, (uint16_t)bound_port(ssdp_fd), 500) == 0);
    CHECK(u.ip == LO && u.port == http_port && !strcmp(u.path, "/igd/ctl/IPConn"));
    CHECK(u.lan_ip == LO);
    CHECK(upnp_add(&u, 17219, 6, "DreamDial: Worms World Party") == 0);
    CHECK(strstr(last_add, "<NewExternalPort>17219</NewExternalPort>") != NULL);
    CHECK(strstr(last_add, "<NewProtocol>TCP</NewProtocol>") != NULL);
    CHECK(strstr(last_add, "<NewInternalClient>127.0.0.1</NewInternalClient>") != NULL);
    CHECK(strstr(last_add, "SOAPAction: \"urn:schemas-upnp-org:service:WANIPConnection:1#AddPortMapping\"") != NULL);
    CHECK(upnp_add(&u, 2300, 17, "DreamDial: A & B <c>") == 0);
    CHECK(strstr(last_add, "DreamDial: A &amp; B &lt;c&gt;") != NULL);
    CHECK(upnp_add(&u, 9999, 17, "taken") == 500);
    CHECK(adds == 2 && u.nadded == 2);
    CHECK(strstr(last_add, "<NewLeaseDuration>86400<") && u.lease == 86400);
    removed = upnp_remove_all(&u);
    CHECK(removed == 2 && deletes == 2 && u.nadded == 0);
    CHECK(bad_paths == 0);

    /* many at once; the one the router won't remove is still known afterwards */
    {
        int i;
        for (i = 0; i < 40; i++)
            CHECK(upnp_add(&u, (uint16_t)(3000 + i), 17, "x") == 0);
        upnp_keep_start(&u);
        upnp_keep_stop(&u);
        deletes = 0;
        refuse_delete = 3007;
        CHECK(upnp_remove_all(&u) == 39 && deletes == 39 && u.nadded == 1 && u.added[0].port == 3007);
        refuse_delete = 0;
        CHECK(upnp_remove_all(&u) == 1 && u.nadded == 0);
        CHECK(upnp_remove_all(&u) == 0);
    }
    /* a router that only takes mappings without an end */
    {
        upnp_t f = u;
        f.lease_known = 0;
        forever_only = 1;
        CHECK(upnp_add(&f, 4000, 17, "x") == 0 && f.lease == 0);
        CHECK(strstr(last_add, "<NewLeaseDuration>0<") != NULL);
        upnp_keep_start(&f);            /* nothing to renew */
        CHECK(!f.keeper);
        upnp_keep_stop(&f);
        CHECK(upnp_remove_all(&f) == 1);
        forever_only = 0;
    }

    /* nobody answers: gives up after the wait */
    {
        int quiet = socket(AF_INET, SOCK_DGRAM, 0);
        uint64_t t0;
        bind(quiet, (struct sockaddr *)&sa, sizeof sa);
        t0 = plat_now_ms();
        CHECK(upnp_discover(&u, LO, (uint16_t)bound_port(quiet), 300) != 0);
        CHECK(plat_now_ms() - t0 < 1500);
        CHECK(upnp_add(&u, 1, 6, "x") == -1);       /* no router: refused locally */
        close(quiet);
    }

    printf("test_upnp: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
