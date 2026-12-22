/* SPDX-License-Identifier: MPL-2.0 */
/* dpc_tls_config.h - mbedTLS (TLS/X.509 half) settings for dreamdial-core.
 *
 * The core is only ever an HTTPS *client* (Dreamcast Now, the server redirect
 * list, later GUI data): TLS 1.2 + 1.3, ECDHE key exchange, certificate
 * checks against the system's CA list. No server, no DTLS, no PSK, no
 * renegotiation, no session resumption, no certificate writing.
 * Crypto algorithms are chosen in dpc_crypto_config.h. */
#ifndef DPC_TLS_CONFIG_H
#define DPC_TLS_CONFIG_H

#define MBEDTLS_CONFIG_VERSION 0x04000000

#define MBEDTLS_ERROR_C                 /* readable messages in the log */

#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_TLS1_3
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED
#define MBEDTLS_SSL_TLS1_3_COMPATIBILITY_MODE   /* gets through picky middleboxes */
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_SSL_SERVER_NAME_INDICATION      /* needed by every shared host */
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE       /* required by TLS 1.3 */

#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_X509_RSASSA_PSS_SUPPORT

/* Records the server sends can be 16 KB; what we send is small. */
#define MBEDTLS_SSL_IN_CONTENT_LEN  16384
#define MBEDTLS_SSL_OUT_CONTENT_LEN 4096

#endif
