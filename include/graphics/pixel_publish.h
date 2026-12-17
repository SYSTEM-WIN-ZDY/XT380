#pragma once

#include <graphics/accel2d.h>

namespace gpu {
// Product publication from an immutable packed RGBA canvas. Keep the generic
// blitter for other formats/overlap; the common BGRX scanout conversion processes
// four exact pixels at once without per-pixel format dispatch. All accesses are
// unaligned-safe and remain inside the clipped row, including short tails.
inline G2DStatus publish_rgba_pixels(G2DSurfaceView &target, const G2DSurfaceView &input, const G2DRect &rect)
{
    if (input.desc.format != G2D_RGBA8888 || (target.desc.format != G2D_RGBA8888 && target.desc.format != G2D_BGRA8888))
        return G2D_UNSUPPORTED;
    if (!(input.access & G2D_ACCESS_READ) || !(target.access & G2D_ACCESS_WRITE)) return G2D_INVALID;
    G2DSurfaceView checked{};
    if (g2d_surface_wrap(&checked, &input.desc, input.pixels, input.bytes, input.access) != G2D_OK ||
        g2d_surface_wrap(&checked, &target.desc, target.pixels, target.bytes, target.access) != G2D_OK)
        return G2D_INVALID;
    if (rect.x < 0 || rect.y < 0 || uint64_t(rect.x) + rect.width > input.desc.width ||
        uint64_t(rect.y) + rect.height > input.desc.height || uint64_t(rect.x) + rect.width > target.desc.width ||
        uint64_t(rect.y) + rect.height > target.desc.height)
        return G2D_UNSUPPORTED; // Caller may use the generic signed clipping/alias contract.
    if (!rect.width || !rect.height) return G2D_OK;
    const uintptr_t from = uintptr_t(input.pixels), to = uintptr_t(target.pixels);
    if (input.bytes > ~uintptr_t(0) - from || target.bytes > ~uintptr_t(0) - to) return G2D_INVALID;
    if (from < to + target.bytes && to < from + input.bytes) return G2D_UNSUPPORTED;
    const bool bgr = target.desc.format == G2D_BGRA8888;
    using Pixels   = uint32_t __attribute__((vector_size(16)));
    const Pixels   red{0xffU, 0xffU, 0xffU, 0xffU};
    const Pixels   green{0xff00U, 0xff00U, 0xff00U, 0xff00U};
    const uint32_t width = rect.width, height = rect.height;
    const uint64_t source_pitch = input.desc.stride_bytes, target_pitch = target.desc.stride_bytes;
    const auto    *source_base =
        static_cast<const uint8_t *>(input.pixels) + uint64_t(rect.y) * source_pitch + uint64_t(rect.x) * 4;
    auto *target_base = static_cast<uint8_t *>(target.pixels) + uint64_t(rect.y) * target_pitch + uint64_t(rect.x) * 4;
    for (uint32_t y = 0; y < height; ++y)
    {
        const auto *source      = source_base + uint64_t(y) * source_pitch;
        auto       *destination = target_base + uint64_t(y) * target_pitch;
        uint32_t    x           = 0;
        for (; width - x >= 4; x += 4)
        {
            Pixels color;
            __builtin_memcpy(&color, source + uint64_t(x) * 4, sizeof(color));
            if (bgr) color = ((color & red) << 16) | (color & green) | ((color >> 16) & red);
            __builtin_memcpy(destination + uint64_t(x) * 4, &color, sizeof(color));
        }
        for (; x < width; ++x)
        {
            uint32_t color;
            __builtin_memcpy(&color, source + uint64_t(x) * 4, sizeof(color));
            if (bgr) color = ((color & 0xffU) << 16) | (color & 0xff00U) | ((color >> 16) & 0xffU);
            __builtin_memcpy(destination + uint64_t(x) * 4, &color, sizeof(color));
        }
    }
    return G2D_OK;
}
} // namespace gpu
