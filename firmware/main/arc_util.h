#pragma once

/* Small header-only helpers shared by C and C++ firmware modules. Every helper is
 * static inline (internal linkage), so no extern "C" block is needed. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"

#define ARC_PSRAM_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

static inline int64_t arc_now_ms(void)
{
    return esp_timer_get_time() / 1000LL;
}

/* Zeroed allocation preferring PSRAM, falling back to the default heap. Release with free(). */
static inline void *arc_calloc_psram_or_ram(size_t bytes)
{
    void *ptr = heap_caps_calloc(1, bytes, ARC_PSRAM_CAPS);
    return ptr ? ptr : calloc(1, bytes);
}

/* Uninitialized allocation preferring PSRAM, falling back to the default heap. Release with free(). */
static inline void *arc_malloc_psram_or_ram(size_t bytes)
{
    void *ptr = heap_caps_malloc(bytes, ARC_PSRAM_CAPS);
    return ptr ? ptr : malloc(bytes);
}

/* Writes len * 2 lowercase hex characters plus a NUL terminator; out must hold len * 2 + 1 bytes. */
static inline void arc_bytes_to_lower_hex(const uint8_t *src, size_t len, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
        out[i * 2U] = hex[(src[i] >> 4) & 0x0FU];
        out[i * 2U + 1U] = hex[src[i] & 0x0FU];
    }
    out[len * 2U] = '\0';
}

/* Constant-time comparison of exactly len bytes; both buffers must hold at least len bytes. */
static inline bool arc_ct_equals(const char *a, const char *b, size_t len)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) {
        diff |= (uint8_t)((uint8_t)a[i] ^ (uint8_t)b[i]);
    }
    return diff == 0;
}
