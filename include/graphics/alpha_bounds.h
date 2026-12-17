#pragma once

#include <graphics/accel2d.h>

namespace gpu {
// Input is a validated, immutable RGBA/BGRA snapshot with straight alpha.
// Alpha-zero sheet pixels preserve the destination exactly. Search only the
// margins; an opaque/glass rectangle usually requires just four short probes.
// Do not use this for legacy Peek, whose alpha-zero rounding is not identity.
inline G2DRect sheet_alpha_bounds(const G2DSurfaceView &view)
{
    const auto *pixels = static_cast<const uint8_t *>(view.pixels);
    const auto row_nonzero = [&](uint32_t y) {
        const auto *row = pixels + uint64_t(y) * view.desc.stride_bytes;
        uint32_t x = 0;
        for (; x + 8 <= view.desc.width; x += 8)
        {
            uint64_t a, b, c, d;
            __builtin_memcpy(&a, row + uint64_t(x) * 4, 8);
            __builtin_memcpy(&b, row + uint64_t(x) * 4 + 8, 8);
            __builtin_memcpy(&c, row + uint64_t(x) * 4 + 16, 8);
            __builtin_memcpy(&d, row + uint64_t(x) * 4 + 24, 8);
            if ((a | b | c | d) & 0xff000000ff000000ULL) return true;
        }
        for (; x < view.desc.width; ++x)
            if (row[uint64_t(x) * 4 + 3]) return true;
        return false;
    };
    uint32_t top = 0, bottom = view.desc.height;
    while (top < bottom && !row_nonzero(top)) ++top;
    if (top == bottom) return {};
    while (bottom > top + 1 && !row_nonzero(bottom - 1)) --bottom;
    const auto column_nonzero = [&](uint32_t x) {
        for (uint32_t y = top; y < bottom; ++y)
            if (pixels[uint64_t(y) * view.desc.stride_bytes + uint64_t(x) * 4 + 3]) return true;
        return false;
    };
    uint32_t left = 0, right = view.desc.width;
    while (left < right && !column_nonzero(left)) ++left;
    while (right > left + 1 && !column_nonzero(right - 1)) --right;
    return {int32_t(left), int32_t(top), right - left, bottom - top};
}
} // namespace gpu
