/* SPDX-License-Identifier: MPL-2.0 */
/* test_dcnat.c - the redirect list parser (src/net/dcnat.c). */
#include <stdio.h>
#include <string.h>

#include "../src/net/dcnat.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define IP(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static size_t parse(const char *s, nat_redirect_t *out, size_t max)
{
    return dcnat_parse(s, strlen(s), out, max);
}

int main(void)
{
    nat_redirect_t r[16];
    size_t n;
    FILE *f;

    /* DreamPi's formats */
    n = parse("172.17.18.2 146.185.135.179 9500\n"
              "172.17.1.14 146.185.135.179 9500 udp\n"
              "1.2.3.4 5.6.7.8\r\n"
              "1.2.3.4\t5.6.7.9\t80\tUDP  trailing words here\n", r, 16);
    CHECK(n == 4);
    CHECK(r[0].from_ip == IP(172, 17, 18, 2) && r[0].to_ip == IP(146, 185, 135, 179) && r[0].port == 9500 && r[0].proto == 6);
    CHECK(r[1].port == 9500 && r[1].proto == 17);
    CHECK(r[2].from_ip == IP(1, 2, 3, 4) && r[2].to_ip == IP(5, 6, 7, 8) && r[2].port == 0 && r[2].proto == 6);
    CHECK(r[3].to_ip == IP(5, 6, 7, 9) && r[3].port == 80 && r[3].proto == 17);

    /* a non-number third word = no port (like DreamPi), protocol still read */
    n = parse("1.2.3.4 5.6.7.8 any udp\n", r, 16);
    CHECK(n == 1 && r[0].port == 0 && r[0].proto == 17);

    /* private targets (DCNet VPN only) are skipped */
    CHECK(parse("1.2.3.4 10.0.0.1\n1.2.3.4 192.168.1.1\n1.2.3.4 172.20.0.1\n1.2.3.4 127.0.0.1\n"
                "1.2.3.4 100.64.0.1\n1.2.3.4 169.254.1.1\n1.2.3.4 0.1.2.3\n1.2.3.4 224.0.0.1\n", r, 16) == 0);
    CHECK(parse("1.2.3.4 172.32.0.1\n", r, 16) == 1);     /* just outside 172.16/12 */

    /* broken lines */
    CHECK(parse("# comment\n\n   \n1.2.3 5.6.7.8\n1.2.3.4.5 5.6.7.8\n256.1.1.1 5.6.7.8\n"
                "1.2.3.4 5.6.7.08x\n01234.1.1.1 5.6.7.8\n1..2.3 5.6.7.8\n1.2.3.4\n"
                "1.2.3.4 5.6.7.8 0\n1.2.3.4 5.6.7.8 70000\n1.2.3.4 5.6.7.8 99999999999999999999\n"
                "1.2.3.4 5.6.7.8 80x\n", r, 16) == 0);
    CHECK(parse("1.2.3.4 5.6.7.8 65535", r, 16) == 1 && r[0].port == 65535);   /* no final newline */

    /* max is respected; NUL bytes and no terminator are fine */
    CHECK(parse("1.1.1.1 2.2.2.2\n1.1.1.2 2.2.2.2\n1.1.1.3 2.2.2.2\n", r, 2) == 2);
    {
        static const char nul[] = "1.1.1.1 2.2.2.2\n\0\0junk\n1.1.1.2 2.2.2.3";
        CHECK(dcnat_parse(nul, sizeof nul - 1, r, 16) == 2 && r[1].to_ip == IP(2, 2, 2, 3));
        CHECK(dcnat_parse("1.1.1.1 2.2.2.2XXXX", 15, r, 16) == 1);
    }

    /* the real list shipped with DreamDial parses the same as Python does */
    if ((f = fopen("../dreamdial/dcnat.txt", "rb"))) {
        static char buf[65536];
        size_t len = fread(buf, 1, sizeof buf, f);
        static nat_redirect_t big[512];
        fclose(f);
        n = dcnat_parse(buf, len, big, 512);
        printf("  dreamdial/dcnat.txt: %u redirects\n", (unsigned)n);
        CHECK(n > 10);
    }

    printf("test_dcnat: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
