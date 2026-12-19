#pragma once

#include "aarch64.h"
#include "printf.h"

#define BYTE_ORDER LITTLE_ENDIAN
#define LWIP_NO_CTYPE_H 1

#define LWIP_PLATFORM_DIAG(x) do { kprintf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { \
    kprintf("lwIP assert: %s\n", (x)); \
    for (;;) { } \
} while (0)

#define LWIP_RAND() ((u32_t)get_timestamp())
