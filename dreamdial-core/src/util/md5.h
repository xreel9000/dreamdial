/* SPDX-License-Identifier: MPL-2.0 */
/* md5.h - MD5 (RFC 1321), only for Gravatar / Dreamcast Now: they name a
 * profile picture by the MD5 of the email address. Not for anything secret
 * (MD5 is broken as a security hash; our mbedTLS build leaves it out). */
#ifndef DPC_MD5_H
#define DPC_MD5_H

#include <stddef.h>
#include <stdint.h>

void md5(const void *data, size_t len, uint8_t out[16]);
/* 32 lowercase hex digits + NUL */
void md5_hex(const void *data, size_t len, char out[33]);

#endif
