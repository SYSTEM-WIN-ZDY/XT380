#pragma once

#include <stdint.h>

namespace gpu {
// Compare CPU snapshots for equality, not lexicographic order. The old USB
// kernel exports a byte-at-a-time memcmp; importing it here makes unchanged
// multi-megabyte sources expensive on the input worker. Fixed-size memcpy
// loads preserve unaligned access and aliasing rules without reading padding.
inline bool equal_pixel_bytes(const void *left, const void *right, uint64_t bytes)
{
    const auto *a = static_cast<const uint8_t *>(left);
    const auto *b = static_cast<const uint8_t *>(right);
    while (bytes >= 32)
    {
        uint64_t a0, a1, a2, a3, b0, b1, b2, b3;
        __builtin_memcpy(&a0, a, 8);
        __builtin_memcpy(&a1, a + 8, 8);
        __builtin_memcpy(&a2, a + 16, 8);
        __builtin_memcpy(&a3, a + 24, 8);
        __builtin_memcpy(&b0, b, 8);
        __builtin_memcpy(&b1, b + 8, 8);
        __builtin_memcpy(&b2, b + 16, 8);
        __builtin_memcpy(&b3, b + 24, 8);
        if ((a0 ^ b0) | (a1 ^ b1) | (a2 ^ b2) | (a3 ^ b3)) return false;
        a += 32;
        b += 32;
        bytes -= 32;
    }
    while (bytes >= 8)
    {
        uint64_t av, bv;
        __builtin_memcpy(&av, a, 8);
        __builtin_memcpy(&bv, b, 8);
        if (av != bv) return false;
        a += 8;
        b += 8;
        bytes -= 8;
    }
    while (bytes--)
        if (*a++ != *b++) return false;
    return true;
}
} // namespace gpu
