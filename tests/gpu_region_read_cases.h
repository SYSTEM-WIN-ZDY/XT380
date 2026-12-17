#pragma once

#include <cassert>
#include <cstdio>
#include <cstring>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_image.h>

inline void verify_gpu_region_read(G2DSurface *image, const G2DSurfaceView &reference,
                                   const G2DRect &rect, const char *backend)
{
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(image, G2D_ACCESS_READ, &map) == G2D_BUSY);
    G2DSurface *crop = nullptr;
    assert(g2d_readback_image_region(image, &rect, &crop) == G2D_OK);
    assert(g2d_cpu_begin(crop, G2D_ACCESS_READ, &map) == G2D_OK);
    const uint64_t row_bytes = uint64_t(rect.width) * 4;
    assert(map.view.desc.width == rect.width && map.view.desc.height == rect.height &&
           map.view.desc.format == reference.desc.format && map.view.desc.stride_bytes == row_bytes);
    for (uint32_t y = 0; y < rect.height; ++y)
    {
        const auto *want = static_cast<const uint8_t *>(reference.pixels) +
                           (uint64_t(rect.y) + y) * reference.desc.stride_bytes + uint64_t(rect.x) * 4;
        const auto *got = static_cast<const uint8_t *>(map.view.pixels) + y * row_bytes;
        assert(std::memcmp(got, want, row_bytes) == 0);
    }
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    g2d_surface_release(crop);
    assert(g2d_cpu_begin(image, G2D_ACCESS_READ, &map) == G2D_BUSY);
    assert(g2d_device_stats(&after) == G2D_OK && after.downloads == before.downloads + 1 &&
           after.download_bytes == before.download_bytes + row_bytes * rect.height &&
           after.native_commands == before.native_commands);
    std::printf("PASS device region read backend=%s bytes=%llu preserved_gpu_authority=1\n",
                backend, static_cast<unsigned long long>(row_bytes * rect.height));
}
