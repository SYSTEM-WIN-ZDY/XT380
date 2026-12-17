#pragma once

// Shared integration checks for the production Intel backends and G2D queue.
// The caller supplies an independent register/command consumer, not real silicon.

#include <cassert>
#include <cstdio>
#include <cstring>
#include <graphics/accel2d_device_frame.h>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_driver3.h>
#include <vector>

template <class Device>
void intel_overwrite_device_frames(Device &device, const G2DSurfaceDesc &display, const char *name)
{
    const G2DSurfaceDesc desc{display.width, display.height, uint64_t(display.width) * 4,
                              display.format, G2D_ALPHA_STRAIGHT};
    auto source_desc = desc;
    source_desc.format = desc.format == G2D_RGBA8888 ? G2D_BGRA8888 : G2D_RGBA8888;
    std::vector<uint8_t> expected(desc.stride_bytes * desc.height, 0x5e);
    std::vector<uint8_t> source_bytes(expected.size()), visible = device.visible_scanout();
    for (size_t i = 0; i < source_bytes.size(); ++i)
        source_bytes[i] = uint8_t(i * 31 + i / 17);
    G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    const G2DSurfaceView source_view{source_desc, source_bytes.data(), source_bytes.size(), G2D_ACCESS_READ};
    G2DSurface *target{}, *source{};
    assert(g2d_surface_create(&desc, &target) == G2D_OK);
    assert(g2d_surface_create(&source_desc, &source) == G2D_OK);
    for (auto *surface : {target, source})
    {
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &map) == G2D_OK);
        const auto &bytes = surface == target ? expected : source_bytes;
        std::memcpy(map.view.pixels, bytes.data(), bytes.size());
        assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    }
    G2DCommand commands[]{
        {sizeof(G2DCommand), G2D_OP_FILL, 0, target, nullptr, {0, 0, desc.width, desc.height},
         0, 0, {29, 73, 191, 137}, 0},
        {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, target, source,
         {2, 3, 31, 17}, 7, 5, {}, 0},
        {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, target, source,
         {0, 0, desc.width, desc.height}, 0, 0, {}, 0},
        {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGB_ZERO_ALPHA, target, source,
         {0, 0, desc.width, desc.height}, 0, 0, {}, 0}
    };
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto &command = commands[i];
        const G2DOperation operation{command.type, command.mode, &reference,
                                     command.src ? &source_view : nullptr, command.rect,
                                     command.dst_x, command.dst_y, command.color, command.alpha_threshold};
        assert(g2d_execute(&operation) == G2D_OK);
        G2DFence *fence{};
        assert(g2d_submit_device_frame(&command, 1, nullptr, 0, &fence) == G2D_OK);
        assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
        G2DFenceInfo info{};
        assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == 1 && !info.cpu_commands);
        g2d_fence_release(fence);
        assert(g2d_present_surface(target) == G2D_OK);
        for (uint32_t y = 0; y < desc.height; ++y)
            std::memcpy(visible.data() + y * display.stride_bytes,
                        expected.data() + y * desc.stride_bytes, desc.stride_bytes);
        assert(device.visible_scanout() == visible);
        assert(g2d_device_stats(&after) == G2D_OK);
        // The initial clear uploads nothing. Only the immutable source is
        // uploaded for later blending/copying; the GPU canvas never returns.
        assert(after.uploads == before.uploads + (i ? 1 : 0));
        assert(after.downloads == before.downloads && after.download_bytes == before.download_bytes);
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_BUSY);
    }
    assert(after.native_batches == before.native_batches + 4 &&
           after.native_commands == before.native_commands + 4);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(source, G2D_ACCESS_READ, &map) == G2D_OK);
    assert(!std::memcmp(map.view.pixels, source_bytes.data(), source_bytes.size()));
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    g2d_surface_release(target);
    g2d_surface_release(source);
    assert(g2d_trim_device_cache() == G2D_OK && device.visible_scanout() == visible);
    std::fprintf(stderr, "Intel overwrite device-frame: backend=%s format=%u batches=4 gpu=4 cpu=0 "
                         "clear_uploads=0 source_uploads=1 downloads=0 pixel_mismatches=0 padding_checked=1\n",
                 name, display.format);
}

template <class Device>
void intel_resident_device_frames(Device &device, const G2DSurfaceDesc &display, const char *name)
{
    const G2DSurfaceDesc target_desc{83, 37, 352, display.format, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc source_desc{83, 37, 368,
                                    display.format == G2D_RGBA8888 ? G2D_BGRA8888 : G2D_RGBA8888,
                                    G2D_ALPHA_STRAIGHT};
    assert(display.width == target_desc.width && display.height == target_desc.height);
    std::vector<uint8_t> source_bytes(source_desc.stride_bytes * source_desc.height);
    std::vector<uint8_t> expected(target_desc.stride_bytes * target_desc.height);
    for (size_t i = 0; i < source_bytes.size(); ++i)
        source_bytes[i] = uint8_t(i * 37 + i / 29);
    for (size_t i = 0; i < expected.size(); ++i)
        expected[i] = uint8_t(i * 19 + i / 43);
    std::vector<uint8_t> alias = expected, visible = device.firmware;
    G2DSurfaceView source_view{source_desc, source_bytes.data(), source_bytes.size(), G2D_ACCESS_READ};
    G2DSurfaceView reference{target_desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    G2DSurface *source{}, *target{};
    assert(g2d_surface_create(&source_desc, &source) == G2D_OK);
    assert(g2d_surface_create(&target_desc, &target) == G2D_OK);
    auto seed = [](G2DSurface *surface, const std::vector<uint8_t> &bytes) {
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &map) == G2D_OK);
        assert(map.view.bytes == bytes.size());
        std::memcpy(map.view.pixels, bytes.data(), bytes.size());
        assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    };
    seed(source, source_bytes);
    seed(target, expected);
    auto apply = [&](const G2DCommand &command) {
        // Snapshot before each operation, so alias semantics include preceding
        // writes in the same batch without sharing the GPU encoder's scratch.
        std::memcpy(alias.data(), expected.data(), expected.size());
        const G2DSurfaceView snapshot{target_desc, alias.data(), alias.size(), G2D_ACCESS_READ};
        const G2DOperation operation{command.type, command.mode, &reference,
                                     command.type == G2D_OP_FILL ? nullptr :
                                     command.src == target ? &snapshot : &source_view,
                                     command.rect, command.dst_x, command.dst_y, command.color,
                                     command.alpha_threshold};
        assert(g2d_execute(&operation) == G2D_OK);
    };
    auto check_display = [&] {
        for (uint32_t y = 0; y < display.height; ++y)
            std::memcpy(visible.data() + uint64_t(y) * display.stride_bytes,
                        expected.data() + uint64_t(y) * target_desc.stride_bytes, display.width * 4);
        // Compare the complete visible image and untouched firmware row padding.
        assert(device.visible_scanout() == visible);
    };
    auto wait = [](G2DFence *fence) {
        assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
        G2DFenceInfo info{};
        assert(g2d_fence_info(fence, &info) == G2D_OK && info.status == G2D_OK);
        return info;
    };
    G2DDeviceStats before{}, warm{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    uint64_t warm_allocations{}, gpu_commands{};
    uint32_t partial_presents{};
    for (uint32_t frame = 0; frame < 8; ++frame)
    {
        G2DCommand commands[]{
            {sizeof(G2DCommand), G2D_OP_FILL, 0, target, nullptr, {2, 3, 7, 5}, 0, 0,
             {uint8_t(13 + frame * 29), 73, 211, 137}, 0},
            {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, target, target, {1, 2, 29, 13}, 3, 4, {}, 0},
            {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, target, source,
             {1, 2, 23, 11}, 5, 4, {}, 0},
            {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_COVERAGE, target, source,
             {4, 2, 19, 13}, 32, 3, {}, 0},
            {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_SHEET, target, source,
             {8, 5, 17, 15}, 9, 17, {}, 0},
            {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_PEEK, target, source,
             {3, 1, 21, 9}, 47, 22, {}, 0},
            {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGB_ZERO_ALPHA, target, source,
             {2, 4, 27, 11}, 45, 4, {}, 0},
            // Overlapping self-composite is outside the queued API contract;
            // the preceding self-BLIT already exercises supported alias snapshots.
            {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, target, source,
             {1, 3, 17, 13}, 7, 5, {}, 0}
        };
        for (const auto &command : commands)
            apply(command);
        G2DFence *render{}, *present{};
        assert(g2d_submit_device_frame(commands, 8, nullptr, 0, &render) == G2D_OK);
        assert(g2d_submit_present(target, &render, 1, &present) == G2D_OK);
        const auto info = wait(render);
        assert(info.command_count == 8 && info.completed_commands == 8);
        assert(info.device_commands == 8 && info.cpu_commands == 0);
        gpu_commands += info.device_commands;
        g2d_fence_release(render); // The queued presentation retains its dependency.
        const auto shown = wait(present);
        assert(!shown.device_commands && !shown.cpu_commands);
        g2d_fence_release(present);
        check_display();
        // Both slots need initialization. Afterward the scanout BLTs must
        // preserve the whole image while ending with a copy inside the damage.
        assert(!device.copy_rects.empty());
        const auto copied = device.copy_rects.back();
        if (frame < 2)
            assert(copied.x == 0 && copied.y == 0 && copied.width == display.width && copied.height == display.height);
        else
        {
            assert(copied.x >= 2 && copied.y >= 3 && copied.x + int32_t(copied.width) <= 72 &&
                   copied.y + int32_t(copied.height) <= 32 && copied.width * copied.height < 70 * 29);
            ++partial_presents;
        }
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_BUSY);
        assert(g2d_trim_device_cache() == G2D_BUSY); // GPU-only versions cannot be silently evicted.
        assert(g2d_device_stats(&after) == G2D_OK);
        assert(after.downloads == before.downloads && after.download_bytes == before.download_bytes);
        if (!frame)
        {
            warm             = after;
            warm_allocations = device.allocations;
            assert(warm.uploads == before.uploads + 2 && warm.resident_surfaces == 2);
        }
        else
        {
            assert(after.uploads == warm.uploads && after.upload_bytes == warm.upload_bytes);
            assert(after.resident_surfaces == warm.resident_surfaces && after.resident_bytes == warm.resident_bytes);
            assert(device.allocations == warm_allocations);
        }
    }
    assert(gpu_commands == 64 && partial_presents == 6 && after.native_batches == before.native_batches + 8);
    assert(after.native_commands == before.native_commands + 64);

    // Returning to the legacy checkpoint path must first materialize the full
    // GPU-only image, not upload the stale CPU seed over all previous frames.
    const G2DCommand legacy{sizeof(G2DCommand), G2D_OP_FILL, 0, target, nullptr,
                             {79, 34, 2, 2}, 0, 0, {23, 59, 107, 223}, 0};
    apply(legacy);
    G2DFence *fence{};
    assert(g2d_submit_frame(&legacy, 1, nullptr, 0, &fence) == G2D_OK);
    const auto info = wait(fence);
    assert(info.device_commands == 1 && !info.cpu_commands);
    g2d_fence_release(fence);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_OK);
    assert(map.view.bytes == expected.size() && !std::memcmp(map.view.pixels, expected.data(), expected.size()));
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    assert(g2d_device_stats(&after) == G2D_OK);
    assert(after.downloads == before.downloads + 2);
    assert(g2d_submit_present(target, nullptr, 0, &fence) == G2D_OK);
    wait(fence);
    g2d_fence_release(fence);
    check_display();

    // The back buffer misses one complete sparse frame. Every BLT in the
    // next frame must still be local, including when both lists are full.
    for (int y : {1, 35})
    {
        G2DCommand edits[G2D_DISPLAY_MAX_REGIONS]{};
        for (uint32_t i = 0; i < G2D_DISPLAY_MAX_REGIONS; ++i)
        {
            edits[i] = {sizeof(G2DCommand), G2D_OP_FILL, 0, target, nullptr, {int32_t(1 + 11 * i), y, 1, 1},
                        0, 0, {uint8_t(31 + i), uint8_t(y), 159, 255}, 0};
            apply(edits[i]);
        }
        assert(g2d_submit_device_frame(edits, G2D_DISPLAY_MAX_REGIONS, nullptr, 0, &fence) == G2D_OK);
        const auto rendered = wait(fence);
        assert(rendered.device_commands == G2D_DISPLAY_MAX_REGIONS && !rendered.cpu_commands);
        g2d_fence_release(fence);
        const auto first_copy = device.copy_rects.size();
        assert(g2d_submit_present(target, nullptr, 0, &fence) == G2D_OK);
        wait(fence);
        g2d_fence_release(fence);
        check_display();
        if (y != 35) continue;
        assert(device.copy_rects.size() - first_copy == 2 * G2D_DISPLAY_MAX_REGIONS);
        uint32_t row_mask[2]{};
        for (auto i = first_copy; i < device.copy_rects.size(); ++i)
        {
            const auto &rect = device.copy_rects[i];
            assert(rect.width == 1 && rect.height == 1 && (rect.y == 1 || rect.y == 35));
            assert(rect.x >= 1 && rect.x <= 78 && (rect.x - 1) % 11 == 0);
            row_mask[rect.y == 35] |= 1U << ((rect.x - 1) / 11);
        }
        assert(row_mask[0] == 0xff && row_mask[1] == 0xff);
    }
    assert(g2d_device_stats(&after) == G2D_OK && after.downloads == before.downloads + 2);
    std::fprintf(stderr, "Intel sparse scanout: backend=%s format=%u regions=16 copy_bytes=64 "
                         "pixel_mismatches=0 padding_checked=1\n", name, display.format);
    g2d_surface_release(target);
    g2d_surface_release(source);
    assert(g2d_trim_device_cache() == G2D_OK && device.visible_scanout() == visible);
    std::fprintf(stderr, "Intel resident device-frame: backend=%s format=%u batches=8 gpu=64 cpu=0 "
                         "warm_reuploads=0 intermediate_downloads=0 cpu_maps_busy=8 partial_presents=6 "
                         "legacy_downloads=2 pixel_mismatches=0 padding_checked=1\n", name, display.format);
    intel_overwrite_device_frames(device, display, name);
}
