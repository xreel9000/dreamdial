/* SPDX-License-Identifier: MPL-2.0 */
/* fuzz_json.c - libFuzzer: anything into the JSON reader; what it accepts
 * must write back out and read again to the same text. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../src/util/json.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    json *v = json_parse((const char *)data, size, NULL, 0), *again, *copy;
    char *a, *b;
    if (!v)
        return 0;
    a = json_dump(v, 0);
    if (!a)
        abort();
    again = json_parse(a, strlen(a), NULL, 0);
    if (!again)
        abort();                /* we wrote something we can't read */
    b = json_dump(again, 2);
    copy = json_copy(again);
    if (!b || !copy)
        abort();
    json_free(copy);
    free(b);
    b = json_dump(again, 0);
    if (!b || strcmp(a, b) != 0)
        abort();                /* not stable */
    free(a);
    free(b);
    json_free(again);
    json_free(v);
    return 0;
}
