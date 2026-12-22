/* SPDX-License-Identifier: MPL-2.0 */
/* dpc_crypto_config.h - mbedTLS (TF-PSA-Crypto half) settings for
 * dreamdial-core: just what a TLS 1.2/1.3 client needs to talk to today's web
 * servers and check their certificates.
 *
 * Ciphers: AES-GCM and ChaCha20-Poly1305 (no CBC, no CCM).
 * Key exchange: X25519, P-256, P-384 (P-521 too).
 * Certificates: RSA (PKCS#1 v1.5 + PSS) and ECDSA, SHA-256/384/512.
 * Randomness: our own callback (port/mbedtls/dpc_entropy.c) so the Windows build
 * doesn't need bcrypt.dll, which XP lacks. */
#ifndef DPC_CRYPTO_CONFIG_H
#define DPC_CRYPTO_CONFIG_H

#define TF_PSA_CRYPTO_CONFIG_VERSION 0x01000000

/* ---- algorithms ---- */
#define PSA_WANT_ALG_GCM                    1
#define PSA_WANT_ALG_CHACHA20_POLY1305      1
#define PSA_WANT_ALG_ECDH                   1
#define PSA_WANT_ALG_ECDSA                  1
#define PSA_WANT_ALG_HKDF                   1
#define PSA_WANT_ALG_HKDF_EXTRACT           1
#define PSA_WANT_ALG_HKDF_EXPAND            1
#define PSA_WANT_ALG_HMAC                   1
#define PSA_WANT_ALG_RSA_PKCS1V15_SIGN      1
#define PSA_WANT_ALG_RSA_PSS                1
/* SHA-1 only so old roots that sign themselves with it load (a root's
 * self-signature is never checked; mbedTLS's default certificate profile
 * still refuses SHA-1 signatures in the chain) */
#define PSA_WANT_ALG_SHA_1                  1
#define PSA_WANT_ALG_SHA_256                1
#define PSA_WANT_ALG_SHA_384                1
#define PSA_WANT_ALG_SHA_512                1
#define PSA_WANT_ALG_TLS12_PRF              1

#define PSA_WANT_ECC_MONTGOMERY_255         1
#define PSA_WANT_ECC_SECP_R1_256            1
#define PSA_WANT_ECC_SECP_R1_384            1
#define PSA_WANT_ECC_SECP_R1_521            1   /* a few roots use it */

#define PSA_WANT_KEY_TYPE_DERIVE            1
#define PSA_WANT_KEY_TYPE_HMAC              1
#define PSA_WANT_KEY_TYPE_AES               1
#define PSA_WANT_KEY_TYPE_CHACHA20          1
#define PSA_WANT_KEY_TYPE_RAW_DATA          1
#define PSA_WANT_KEY_TYPE_ECC_PUBLIC_KEY    1
#define PSA_WANT_KEY_TYPE_RSA_PUBLIC_KEY    1
#define PSA_WANT_KEY_TYPE_RSA_KEY_PAIR_BASIC    1   /* mbedTLS requires it for ECDHE-RSA */
#define PSA_WANT_KEY_TYPE_ECC_KEY_PAIR_BASIC    1
#define PSA_WANT_KEY_TYPE_ECC_KEY_PAIR_IMPORT   1
#define PSA_WANT_KEY_TYPE_ECC_KEY_PAIR_EXPORT   1
#define PSA_WANT_KEY_TYPE_ECC_KEY_PAIR_GENERATE 1

/* ---- platform ---- */
#define MBEDTLS_HAVE_TIME
#define MBEDTLS_HAVE_TIME_DATE              /* certificate validity dates */
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_AESNI_C                     /* checked at run time */

/* ---- building blocks ---- */
#define MBEDTLS_MD_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_PEM_PARSE_C                 /* Linux CA bundles are PEM */
#define MBEDTLS_CTR_DRBG_C
#define MBEDTLS_ECP_NIST_OPTIM

/* ---- PSA core ---- */
#define MBEDTLS_PSA_CRYPTO_C
#define MBEDTLS_PSA_DRIVER_GET_ENTROPY      /* mbedtls_platform_get_entropy() in dpc_entropy.c */
#define MBEDTLS_PSA_KEY_STORE_DYNAMIC

#endif
