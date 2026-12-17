#pragma once

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <graphics/accel2d_image.h>
#include <graphics/managed_compositor.h>
#include <graphics/window/paint_batch.h>
#include <vector>
#include "gpu_region_read_cases.h"

// This joins intact product producers and owners. Register/DMA execution is
// still the independent device model.
template <class Device, class Pump>
void verify_gpu_paint_batch_frames(Device &device, const G2DSurfaceDesc &display, const char *name, Pump pump)
{
    const G2DSurfaceDesc desc{193, 97, 800, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const G2DRect        full{0, 0, desc.width, desc.height};
    assert(display.width == desc.width && display.height == desc.height);
    std::vector<uint8_t> host(desc.stride_bytes * desc.height, 0x7b), expected = host;
    G2DSurfaceView       target{desc, host.data(), host.size(), G2D_ACCESS_READ_WRITE};
    std::vector<G2DSurface *> images;
    std::vector<std::vector<uint8_t>> published;
    std::vector<uint8_t> visible = device.visible_scanout();
    gpu::ManagedCompositor compositor;
    uint64_t paint_commands{}, source_uploads{}, source_bytes{}, outside_pixels{};

    auto stats = [] {
        G2DDeviceStats value{};
        assert(g2d_device_stats(&value) == G2D_OK);
        return value;
    };
    const auto initial = stats();
    auto show = [&](G2DSurface *image, const std::vector<uint8_t> &pixels, bool peek = false) {
        const auto before = stats();
        const G2DColor background{11, 29, 71, 255};
        const G2DSurfaceView source{desc, const_cast<uint8_t *>(pixels.data()), pixels.size(), G2D_ACCESS_READ};
        const uint32_t blend = peek ? G2D_BLEND_LEGACY_SHEET_MASK : G2D_BLEND_SOURCE_OVER;
        assert(compositor.begin_gpu_async(display.width, display.height, display.format) == G2D_OK);
        assert(compositor.fill(full, background) == G2D_OK);
        assert(compositor.composite_surface(0, 0, image, full, blend) == G2D_OK);
        if (peek)
        {
            assert(compositor.peek_mask_recorded());
            assert(compositor.composite(0, 0, source, full, G2D_BLEND_LEGACY_PEEK_RESOLVE) == G2D_OK);
        }
        G2DSurface *scene{};
        for (uint32_t attempt = 0;; ++attempt)
        {
            assert(attempt < 1000);
            const auto status = compositor.finish_gpu(&scene);
            if (status == G2D_OK) break;
            assert(status == G2D_PENDING && !scene);
            pump();
        }
        assert(scene);
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(scene, G2D_ACCESS_READ, &map) == G2D_BUSY);
        G2DFence *presentation{};
        assert(g2d_submit_present(scene, nullptr, 0, &presentation) == G2D_OK);
        assert(g2d_fence_wait(presentation, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
        G2DFenceInfo completion{};
        assert(g2d_fence_info(presentation, &completion) == G2D_OK);
        assert(!completion.command_count && !completion.device_commands && !completion.cpu_commands);
        g2d_fence_release(presentation);
        G2DSurfaceView reference{display, visible.data(), visible.size(), G2D_ACCESS_READ_WRITE};
        assert(g2d_fill_rect(&reference, &full, background) == G2D_OK);
        assert(g2d_composite(&reference, 0, 0, &source, &full, blend) == G2D_OK);
        if (peek) assert(g2d_composite(&reference, 0, 0, &source, &full, G2D_BLEND_LEGACY_PEEK_RESOLVE) == G2D_OK);
        // Includes the complete visible image and untouched firmware pitch padding.
        assert(device.visible_scanout() == visible);
        const auto after = stats();
        assert(after.native_batches == before.native_batches + 1);
        assert(after.native_commands == before.native_commands + (peek ? 3U : 2U));
        assert(after.uploads == before.uploads + unsigned(peek));
        if (!peek) assert(after.upload_bytes == before.upload_bytes);
        assert(after.downloads == before.downloads && after.download_bytes == before.download_bytes);
        g2d_surface_release(scene);
    };

    struct ImageOperation
    {
        uint32_t type, mode;
        G2DRect rect;
        int32_t x, y;
    };
    const ImageOperation operations[]{
        {G2D_OP_BLIT, G2D_COPY_RGBA, {-2, 1, 29, 17}, -3, 7},
        {G2D_OP_BLIT, G2D_COPY_RGB_ZERO_ALPHA, {4, 3, 27, 19}, 34, 12},
        {G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, {2, 4, 35, 23}, 17, 11},
        {G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_SHEET, {3, 2, 37, 27}, 28, 16},
        {G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_COVERAGE, {0, 1, 41, 21}, 43, 22},
        {G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_PEEK, {1, 0, 47, 29}, 69, 31}
    };
    const G2DRect patches[]{{20, 12, 32, 17}, {43, 22, 11, 7}, {181, 83, 5, 4}};
    for (uint32_t frame = 0; frame < 6; ++frame)
    {
        PaintBatch *batch{};
        if (frame)
        {
            std::fill(host.begin(), host.end(), 0xee); // The retained GPU seed is authoritative.
            assert(paint_batch_seed(&batch, images.back(), full));
        }
        const auto unchanged_host = host;
        const auto before = stats();
        std::vector<uint8_t> proposed = expected;
        G2DSurfaceView reference{desc, proposed.data(), proposed.size(), G2D_ACCESS_READ_WRITE};
        const G2DRect *publication = frame < 3 ? nullptr : &patches[frame - 3];
        const auto inside_publication = [&](int32_t x, int32_t y) {
            return !publication || (x >= publication->x && y >= publication->y &&
                    uint64_t(x) < uint64_t(publication->x) + publication->width &&
                    uint64_t(y) < uint64_t(publication->y) + publication->height);
        };
        const G2DRect fill = frame == 5 ? G2DRect{5, 5, 2, 2} : full;
        const G2DColor color{uint8_t(23 + frame * 31), 79, 197, uint8_t(37 + frame * 29)};
        assert(paint_batch_fill(&batch, target, fill, color));
        assert(g2d_fill_rect(&reference, &fill, color) == G2D_OK);
        uint64_t commands = frame ? 1 : 0, uploads = 0, upload_bytes = 0;
        if (frame != 5) ++commands;

        const G2DSurfaceDesc source_desc{59, 41, 256,
                                         frame & 1 ? G2D_RGBA8888 : G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
        std::vector<uint8_t> source_pixels(source_desc.stride_bytes * source_desc.height, 0x9d);
        for (uint32_t y = 0; y < source_desc.height; ++y)
            for (uint32_t x = 0; x < source_desc.width; ++x)
            {
                auto *pixel = source_pixels.data() + y * source_desc.stride_bytes + x * 4;
                pixel[0] = uint8_t(x * 13 + frame * 19);
                pixel[1] = uint8_t(y * 17 + x);
                pixel[2] = uint8_t(x * 7 + y * 23);
                constexpr uint8_t alphas[]{0, 1, 127, 254, 255};
                pixel[3] = alphas[(x + y * 3 + frame) % 5];
            }
        const G2DSurfaceView source{source_desc, source_pixels.data(), source_pixels.size(), G2D_ACCESS_READ};
        for (const auto &operation : operations)
        {
            assert(paint_batch_image(&batch, target, operation.x, operation.y, source, operation.rect,
                                      operation.type, operation.mode));
            const G2DOperation oracle{operation.type, operation.mode, &reference, &source, operation.rect,
                                       operation.x, operation.y, {}, 0};
            assert(g2d_execute(&oracle) == G2D_OK);
            // Count eligible pixels independently, rather than copying the
            // recorder's clipping algorithm into its expected-transfer check.
            uint64_t snapshot_pixels = 0, publication_pixels = 0;
            for (uint32_t y = 0; y < operation.rect.height; ++y)
                for (uint32_t x = 0; x < operation.rect.width; ++x)
                {
                    const int64_t sx = int64_t(operation.rect.x) + x, sy = int64_t(operation.rect.y) + y;
                    const int64_t dx = int64_t(operation.x) + x, dy = int64_t(operation.y) + y;
                    if (sx < 0 || sy < 0 || sx >= source_desc.width || sy >= source_desc.height ||
                        dx < 0 || dy < 0 || dx >= desc.width || dy >= desc.height)
                        continue;
                    ++snapshot_pixels;
                    if (inside_publication(int32_t(dx), int32_t(dy))) ++publication_pixels;
                }
            if (publication_pixels)
            {
                ++commands;
                ++uploads;
                upload_bytes += snapshot_pixels * 4;
            }
        }
        // A borrowed bitmap may be changed and freed as soon as recording ends.
        std::fill(source_pixels.begin(), source_pixels.end(), 0xdd);
        std::vector<uint8_t>().swap(source_pixels);
        for (uint32_t y = 0; y < desc.height; ++y)
            for (uint32_t x = 0; x < desc.width; ++x)
                if (inside_publication(int32_t(x), int32_t(y)))
                    std::memcpy(expected.data() + y * desc.stride_bytes + x * 4,
                                proposed.data() + y * desc.stride_bytes + x * 4, 4);
                else
                    ++outside_pixels;

        G2DSurface *image{};
        assert(paint_batch_complete_device(batch, target, &image, publication) == G2D_OK && image);
        paint_batch_destroy(batch);
        assert(host == unchanged_host); // GPU completion does not touch the caller's stale pixels.
        const auto after = stats();
        assert(after.native_batches == before.native_batches + 1);
        assert(after.native_commands == before.native_commands + commands);
        // Fresh immutable bitmap snapshots are uploaded once; no target or
        // retained seed upload is hidden among those exact counts and bytes.
        assert(after.uploads == before.uploads + uploads);
        assert(after.upload_bytes == before.upload_bytes + upload_bytes);
        assert(after.downloads == initial.downloads && after.download_bytes == initial.download_bytes);
        paint_commands += commands;
        source_uploads += uploads;
        source_bytes += upload_bytes;
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(image, G2D_ACCESS_READ, &map) == G2D_BUSY);
        images.push_back(image);
        published.push_back(expected);
        show(image, expected);
    }

    // Recompose every older retained version after all later writes. Comparing
    // actual native scanout proves immutability without downloading the image.
    for (uint32_t frame = 0; frame < images.size(); ++frame)
        show(images[frame], published[frame]);
    const auto composed = compositor.stats();
    assert(composed.frames == 12 && composed.batches == 12 && composed.gpu_commands == 24);
    assert(!composed.cpu_commands && !composed.uploads);

    const G2DSurfaceView current{desc, expected.data(), expected.size(), G2D_ACCESS_READ};
    verify_gpu_region_read(images.back(), current, {18, 13, 11, 5}, name);

    // CPU/text/control access explicitly restores only the client from the
    // latest seed, then applies older deferred work in order. Frame bytes and
    // CPU row padding remain untouched; the published seed remains immutable.
    const auto before_barrier = stats();
    const G2DRect client{3, 5, 185, 86}, tiny{10, 11, 2, 2};
    const G2DColor cpu_color{43, 97, 193, 211};
    std::vector<uint8_t> cpu_expected(host.size(), 0xee);
    std::fill(host.begin(), host.end(), 0xee);
    for (uint32_t y = 0; y < client.height; ++y)
        std::memcpy(cpu_expected.data() + (client.y + y) * desc.stride_bytes + client.x * 4,
                    expected.data() + (client.y + y) * desc.stride_bytes + client.x * 4, client.width * 4);
    G2DSurfaceView cpu_reference{desc, cpu_expected.data(), cpu_expected.size(), G2D_ACCESS_READ_WRITE};
    assert(g2d_fill_rect(&cpu_reference, &tiny, cpu_color) == G2D_OK);
    PaintBatch *barrier{};
    assert(paint_batch_seed(&barrier, images.back(), client));
    assert(paint_batch_fill(&barrier, target, tiny, cpu_color));
    assert(paint_batch_flush(barrier, target) && !paint_batch_failed(barrier));
    paint_batch_destroy(barrier);
    assert(host == cpu_expected);
    const auto after_barrier = stats();
    assert(after_barrier.downloads == before_barrier.downloads + 1);
    assert(after_barrier.download_bytes == before_barrier.download_bytes + uint64_t(desc.width) * desc.height * 4);
    assert(after_barrier.native_batches == before_barrier.native_batches);
    assert(after_barrier.uploads == before_barrier.uploads);
    show(images.back(), expected); // The CPU edit must not mutate an earlier GPU publication.
    const auto complete = compositor.stats();
    assert(complete.frames == 13 && complete.batches == 13 && complete.gpu_commands == 26);
    assert(!complete.cpu_commands && !complete.uploads);

    // Only after every GPU-only presentation, explicitly read back all private
    // Paint images. Native blending can hide RGB under zero alpha; verify those
    // bytes too, together with every older retained frame's original alpha.
    const auto before_raw = stats();
    for (uint32_t frame = 0; frame < images.size(); ++frame)
    {
        assert(g2d_readback_image(images[frame]) == G2D_OK);
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(images[frame], G2D_ACCESS_READ, &map) == G2D_OK);
        assert(map.view.desc.width == desc.width && map.view.desc.height == desc.height);
        assert(map.view.desc.format == desc.format && map.view.desc.alpha_mode == desc.alpha_mode);
        for (uint32_t y = 0; y < desc.height; ++y)
            assert(!std::memcmp(static_cast<const uint8_t *>(map.view.pixels) + y * map.view.desc.stride_bytes,
                                published[frame].data() + y * desc.stride_bytes, desc.width * 4));
        assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    }
    const auto after_raw = stats();
    // The latest image was already materialized by the CPU barrier above.
    assert(after_raw.downloads == before_raw.downloads + images.size() - 1);
    assert(after_raw.download_bytes == before_raw.download_bytes +
               (images.size() - 1) * uint64_t(desc.width) * desc.height * 4);
    assert(after_raw.uploads == before_raw.uploads && after_raw.native_commands == before_raw.native_commands);

    // Reestablish a device-only source. Shift its overlap within a differently
    // sized backing and publish only part of a fill that crosses the overlap.
    PaintBatch *resize{};
    assert(paint_batch_seed(&resize, images.back(), full));
    assert(paint_batch_fill(&resize, target, {0, 0, 1, 1}, {3, 5, 7, 11}));
    G2DSurface *resize_seed{};
    assert(paint_batch_complete_device(resize, target, &resize_seed) == G2D_OK && resize_seed);
    const G2DSurfaceDesc new_desc{217, 119, 896, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const G2DRect overlap{7, 9, 177, 82}, source{11, 8, overlap.width, overlap.height};
    const G2DRect dirty{173, 81, 21, 20}, clipped{183, 90, 11, 11};
    const G2DColor fill_color{157, 93, 37, 191};
    std::vector<uint8_t> backing(new_desc.stride_bytes * new_desc.height, 0xa4), resized = backing;
    G2DSurfaceView new_target{new_desc, backing.data(), backing.size(), G2D_ACCESS_READ_WRITE};
    G2DSurfaceView resized_reference{new_desc, resized.data(), resized.size(), G2D_ACCESS_READ_WRITE};
    G2DSurfaceView old_reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ};
    assert(g2d_blit(&resized_reference, overlap.x, overlap.y, &old_reference, &source, G2D_COPY_RGBA, 0) == G2D_OK);
    assert(g2d_fill_rect(&resized_reference, &clipped, fill_color) == G2D_OK);
    assert(paint_batch_seed_resized(&resize, resize_seed, source, overlap));
    assert(paint_batch_fill(&resize, new_target, dirty, fill_color));
    const auto before_resize = stats();
    G2DSurface *resized_image{};
    assert(paint_batch_complete_device(resize, new_target, &resized_image, &clipped) == G2D_OK && resized_image);
    const auto after_resize = stats();
    assert(after_resize.native_batches == before_resize.native_batches + 1);
    assert(after_resize.native_commands == before_resize.native_commands + 6);
    assert(after_resize.uploads == before_resize.uploads + 4);
    assert(after_resize.upload_bytes == before_resize.upload_bytes +
        4ULL * (new_desc.width * new_desc.height - overlap.width * overlap.height));
    assert(after_resize.downloads == before_resize.downloads);
    assert(g2d_readback_image(resized_image) == G2D_OK);
    G2DSurfaceMap resized_map{};
    assert(g2d_cpu_begin(resized_image, G2D_ACCESS_READ, &resized_map) == G2D_OK);
    for (uint32_t y = 0; y < new_desc.height; ++y)
        assert(!std::memcmp(static_cast<const uint8_t *>(resized_map.view.pixels) + y * resized_map.view.desc.stride_bytes,
                            resized.data() + y * new_desc.stride_bytes, new_desc.width * 4));
    assert(g2d_cpu_end(&resized_map, nullptr) == G2D_OK);
    assert(std::all_of(backing.begin(), backing.end(), [](uint8_t value) { return value == 0xa4; }));
    g2d_surface_release(resized_image);
    g2d_surface_release(resize_seed);
    paint_batch_destroy(resize);
    std::fprintf(stderr, "GPU Paint resize: backend=%s gpu_commands=6 backing_uploads=4 "
                         "seed_downloads=0 compared_pixels=%u pixel_mismatches=0\n", name,
                 new_desc.width * new_desc.height);

    if (g2d_driver_capabilities() & G2D_CAP_PEEK_MASK)
    {
        show(images.front(), published.front(), true);
        std::fprintf(stderr, "PASS native Peek presentation: backend=%s pixels=%u commands=3 downloads=0\n",
                     name, display.width * display.height);
    }
    for (auto *image : images) g2d_surface_release(image);
    assert(compositor.close() == G2D_OK);
    assert(g2d_trim_device_cache() == G2D_OK && device.visible_scanout() == visible);
    const auto final = stats();
    assert(!final.resident_surfaces && !final.resident_bytes);
    std::fprintf(stderr, "GPU Paint integration: backend=%s format=%u frames=6 paint_gpu=%llu scene_gpu=26 cpu=0 "
                         "source_uploads=%llu source_bytes=%llu target_uploads=0 seed_uploads=0 "
                         "intermediate_downloads=0 immutable_replays=6 partial_publications=3 outside_pixels=%llu "
                         "cpu_barrier_downloads=1 explicit_image_downloads=6 raw_paint_pixels=112326 "
                         "pixel_mismatches=0 padding_checked=1\n",
                 name, display.format, static_cast<unsigned long long>(paint_commands),
                 static_cast<unsigned long long>(source_uploads), static_cast<unsigned long long>(source_bytes),
                 static_cast<unsigned long long>(outside_pixels));
}
