/* SPDX-License-Identifier: MPL-2.0 */
/* fuzz_upnp.c - router answers (SSDP, URLs, description XML) into upnp.c's parsers. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../src/net/upnp.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char buf[256], url[1024], path[256];
    uint32_t ip;
    uint16_t port;
    upnp_t u;
    char *s = malloc(size + 1);
    if (!s)
        return 0;
    memcpy(s, data, size);
    s[size] = 0;
    upnp_parse_ssdp(s, size, buf, sizeof buf);
    if (size < sizeof url) {
        memcpy(url, s, size + 1);
        upnp_parse_url(url, &ip, &port, path, sizeof path);
    }
    memset(&u, 0, sizeof u);
    upnp_parse_desc(&u, s, size, "http://192.168.1.1:5000/igd/rootDesc.xml");
    memset(&u, 0, sizeof u);
    upnp_parse_desc(&u, s, size, size > 7 ? s : "x");
    free(s);
    return 0;
}
