/* SPDX-License-Identifier: MPL-2.0 */
/* fuzz_shaper.c - libFuzzer: random push / pump / clear sequences into the
 * download shaper; every packet must come back exactly once (sent or dropped)
 * and the queue limits must hold. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../src/net/shaper.h"

#define MAXP 4096
static uint8_t state[MAXP];     /* 0 free, 1 queued, 2 returned */
static int outstanding;

static void back(void *ctx, void *p)
{
    size_t i = (size_t)((uint8_t *)p - state);
    (void)ctx;
    if (i >= MAXP || state[i] != 1)
        abort();
    state[i] = 2;
    outstanding--;
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    static shaper_t s;
    size_t pos = 0, np = 0;
    uint64_t now = 0;
    unsigned rate;
    if (n < 2)
        return 0;
    memset(state, 0, sizeof state);
    outstanding = 0;
    rate = d[0] == 0 ? 0 : 1200u + (unsigned)d[0] * 130u;
    shaper_init(&s, rate, NULL, back, back);
    pos = 1;
    while (pos < n && np < MAXP) {
        uint8_t op = d[pos++];
        if (op < 0xC0 && pos + 25 <= n) {
            size_t len = (size_t)d[pos] * 8 + 20;
            size_t hl = d[pos + 1] % 25;
            state[np] = 1;
            outstanding++;
            shaper_push(&s, &state[np++], len, d + pos + 1, hl);
            pos += 25;
        } else if (op < 0xF8) {
            now += (uint64_t)(op & 0x3F) * 7;
            shaper_pump(&s, now, op & 1);
        } else {
            shaper_clear(&s);
        }
        if (s.npkts > SHAPER_PKTS || s.bytes > SHAPER_MAX_BYTES + 0xFFFF || (size_t)outstanding != s.npkts)
            abort();
    }
    shaper_clear(&s);
    if (outstanding)
        abort();
    return 0;
}
