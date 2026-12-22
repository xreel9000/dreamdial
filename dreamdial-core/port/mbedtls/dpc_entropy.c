/* SPDX-License-Identifier: MPL-2.0 */
/* dpc_entropy.c - the OS random source for mbedTLS
 * (MBEDTLS_PSA_DRIVER_GET_ENTROPY in port/mbedtls/dpc_crypto_config.h).
 *
 * Linux: getrandom(). Windows: RtlGenRandom (advapi32 SystemFunction036,
 * there since XP), loaded at run time like plat_random32(), because
 * mbedTLS's own Windows source is BCryptGenRandom and bcrypt.dll needs
 * Vista. There is deliberately no weak fallback: if the OS gives nothing,
 * TLS fails instead of running on guessable keys. */
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <mbedtls/platform.h>
#include <psa/crypto.h>

#ifdef _WIN32
#include <windows.h>

typedef BOOLEAN (WINAPI *rtlgenrandom_fn)(PVOID, ULONG);

static int os_random(unsigned char *p, size_t n)
{
    static rtlgenrandom_fn gen;
    static int tried;
    if (!tried) {
        HMODULE h = LoadLibraryA("advapi32.dll");
        tried = 1;
        if (h)
            gen = (rtlgenrandom_fn)(void (*)(void))GetProcAddress(h, "SystemFunction036");
    }
    if (!gen)
        return -1;
    while (n) {
        ULONG k = n > 0x10000 ? 0x10000 : (ULONG)n;
        if (!gen(p, k))
            return -1;
        p += k;
        n -= k;
    }
    return 0;
}
#else
#include <errno.h>
#include <unistd.h>
#include <sys/syscall.h>

static int os_random(unsigned char *p, size_t n)
{
    while (n) {
        long k = syscall(SYS_getrandom, p, n > 256 ? 256 : n, 0);
        if (k < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += k;
        n -= (size_t)k;
    }
    return 0;
}
#endif

int mbedtls_platform_get_entropy(psa_driver_get_entropy_flags_t flags,
                                 size_t *estimate_bits,
                                 unsigned char *output, size_t output_size)
{
    if (flags != 0)
        return PSA_ERROR_NOT_SUPPORTED;
    if (os_random(output, output_size) < 0) {
        *estimate_bits = 0;
        return PSA_ERROR_INSUFFICIENT_ENTROPY;
    }
    *estimate_bits = 8 * output_size;
    return 0;
}
