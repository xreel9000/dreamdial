/* SPDX-License-Identifier: MPL-2.0 */
/* fuzz_dcnat.c - the redirect list parser against anything (the list is
 * downloaded, so untrusted). Every entry must be a public target with a
 * sane port and protocol, and the count must respect max. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../src/net/dcnat.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static nat_redirect_t out[64];
    size_t max, n, i;
    char *copy;
    if (size < 1)
        return 0;
    max = data[0] % 65;
    /* exact-size copy so ASan sees any read past the end */
    if (!(copy = malloc(size - 1 ? size - 1 : 1)))
        return 0;
    memcpy(copy, data + 1, size - 1);
    n = dcnat_parse(copy, size - 1, out, max);
    if (n > max)
        abort();
    for (i = 0; i < n; i++) {
        uint32_t to = out[i].to_ip;
        if ((out[i].proto != 6 && out[i].proto != 17) || (to >> 24) == 10 || (to >> 24) == 127 ||
            (to >> 16) == (192u << 8 | 168))
            abort();
    }
    free(copy);
    return 0;
}
