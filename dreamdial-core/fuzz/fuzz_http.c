/* SPDX-License-Identifier: MPL-2.0 */
/* fuzz_http.c - the HTTP response reader and URL parser against anything.
 * First byte picks the body limit and how the input is split into reads
 * (whole, byte by byte, or odd sizes); the reply must never crash, leak or
 * break its own limits, and feeding whole vs in pieces must agree. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../src/net/http.h"

static int run(const uint8_t *p, size_t n, size_t max, size_t step, int eof, http_resp *r)
{
    size_t i = 0;
    int ret = HTTP_MORE;
    http_resp_init(r, max, 0);
    while (i < n && ret == HTTP_MORE) {
        size_t k = step && step < n - i ? step : n - i, used;
        ret = http_resp_feed(r, p + i, k, &used);
        if (used > k)
            abort();
        i += used;
    }
    if (ret == HTTP_MORE && eof)
        ret = http_resp_eof(r);
    if (r->len > max || (ret == HTTP_DONE && (!r->body || r->body[r->len] != 0)))
        abort();
    return ret;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static const size_t maxes[] = { 0, 1, 16, 4096, 65536 };
    http_resp a, b;
    size_t max;
    int ra, rb, eof;
    if (size < 1)
        return 0;
    max = maxes[data[0] % 5];
    eof = data[0] & 0x80;
    ra = run(data + 1, size - 1, max, 0, eof, &a);
    rb = run(data + 1, size - 1, max, 1 + (data[0] >> 3 & 7) * 3, eof, &b);
    if (ra != rb || (ra == HTTP_DONE && (a.len != b.len || a.status != b.status ||
                                         memcmp(a.body, b.body, a.len))))
        abort();
    http_resp_free(&a);
    http_resp_free(&b);

    /* the same bytes as a URL */
    if (size < 2048) {
        char url[2048];
        http_url u;
        char req[4096];
        memcpy(url, data + 1, size - 1);
        url[size - 1] = 0;
        if (http_parse_url(url, &u) == 0)
            http_build_request(req, sizeof req, "GET", &u, NULL, NULL, 0);
    }
    return 0;
}
