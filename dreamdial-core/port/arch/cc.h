/* SPDX-License-Identifier: MPL-2.0 */
/* arch/cc.h - compiler/platform glue for lwIP (Linux, MinGW, MSVC). */
#ifndef DPC_ARCH_CC_H
#define DPC_ARCH_CC_H

#include <stdio.h>
#include <stdlib.h>

void dpc_lwip_assert(const char *msg, const char *file, int line);

#define LWIP_PLATFORM_DIAG(x)   do { printf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) dpc_lwip_assert((x), __FILE__, __LINE__)

/* lwIP doesn't need errno from us (no socket API) */
#define LWIP_NO_UNISTD_H 1

#endif
