/* SPDX-License-Identifier: MPL-2.0 */
/* test_callsound.c - the Conexant sound stream: escapes, byte order, 16 -> 8 kHz. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../src/modem/callsound.h"

static int checks, failed;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static double level(double f)       /* of a tone after halving, 1 = unchanged */
{
    static int16_t in[16000], out[8001];
    callsound_half h;
    double s = 0, c = 0;
    size_t i, n = 0;
    memset(&h, 0, sizeof h);
    for (i = 0; i < 16000; i++)
        in[i] = (int16_t)lrint(10000 * sin(6.283185307179586 * f * (double)i / 16000));
    for (i = 0; i < 16000; i += 77)     /* odd pieces, as they come */
        n += callsound_halve(&h, in + i, 16000 - i < 77 ? 16000 - i : 77, out + n);
    CHECK(n == 8000);
    if (f > 4000)
        f = 8000 - f;
    for (i = 1000; i < 7000; i++) {
        s += out[i] * sin(6.283185307179586 * f * (double)i / 8000);
        c += out[i] * cos(6.283185307179586 * f * (double)i / 8000);
    }
    return sqrt(s * s + c * c) * 2 / 6000 / 10000;
}

int main(int argc, char **argv)
{
    if (argc == 3) {                            /* a recording in, what is played out (8 kHz raw) */
        static int16_t v[256], o[129];
        static callsound_half h;
        static callsound_level l;
        FILE *a = fopen(argv[1], "rb"), *b = fopen(argv[2], "wb");
        size_t n;
        if (!a || !b || fseek(a, 44, SEEK_SET))
            return 1;
        while ((n = fread(v, 2, 256, a)) > 0) {
            n = callsound_halve(&h, v, n, o);
            callsound_even(&l, 2, o, n);
            fwrite(o, 2, n, b);
        }
        fclose(a);
        fclose(b);
        return 0;
    }
    /* 0x1234, a message in the middle of a sample, 0x1919 escaped, -2, a level message */
    static const uint8_t in[] = { 0x12, 0x19, 0x42, 0x34, 0x19, 0x19, 0x19, 0x19, 0xFF, 0xFE, 0x19, 0x51, 0x00, 0x01 };
    static const int16_t want[] = { 0x1234, 0x1919, -2, 1 };
    size_t cut;
    for (cut = 0; cut <= sizeof in; cut++) {        /* split anywhere */
        callsound_rx r;
        int16_t v[16];
        size_t n;
        memset(&r, 0, sizeof r);
        r.level = -1;
        n = callsound_decode(&r, in, cut, v);
        n += callsound_decode(&r, in + cut, sizeof in - cut, v + n);
        CHECK(n == 4 && !memcmp(v, want, sizeof want) && r.level == 5 && r.messages == 2);
    }
    CHECK(fabs(level(440) - 1) < 0.02 && fabs(level(2100) - 1) < 0.02 && level(3000) > 0.9);
    CHECK(level(5000) < 0.02 && level(6500) < 0.02);
    printf("test_callsound: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
