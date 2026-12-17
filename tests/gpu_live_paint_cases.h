#pragma once

#include <vector>
#include <graphics/accel2d_device_frame.h>
#include <graphics/accel2d_queue.h>
#include <graphics/window/paint_batch.h>
#include "gpu_alias_blit_cases.h"
#include "gpu_region_read_cases.h"

bool g2d_surface_can_recycle(const G2DSurface *surface);

inline void verify_gpu_aliased_copies(const char *backend)
{
    constexpr uint32_t width = gpu_alias_width, height = gpu_alias_height;
    constexpr uint32_t stride = (width + 9) * 4;
    const G2DRect full{0, 0, width, height};
    constexpr uint32_t copy_count = sizeof(gpu_alias_blit_cases) / sizeof(gpu_alias_blit_cases[0]);
    for (const uint32_t format : {G2D_RGBA8888, G2D_BGRA8888})
    {
        const G2DSurfaceDesc layout{width, height, stride, format, G2D_ALPHA_STRAIGHT};
        std::vector<uint8_t> initial(stride * height), expected(stride * height);
        for (size_t i = 0; i < initial.size(); ++i)
            initial[i] = uint8_t(i * 19 + i / 11 + i / stride);
        G2DSurfaceView reference{layout, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
        const G2DSurfaceView seed_view{layout, initial.data(), initial.size(), G2D_ACCESS_READ};

        G2DSurface *seed = nullptr, *resident = nullptr;
        assert(g2d_surface_create(&layout, &seed) == G2D_OK);
        const G2DSurfaceDesc packed{width, height, width * 4, format, G2D_ALPHA_STRAIGHT};
        assert(g2d_surface_create_device_target(&packed, &resident) == G2D_OK);
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(seed, G2D_ACCESS_WRITE, &map) == G2D_OK);
        std::memcpy(map.view.pixels, initial.data(), initial.size());
        assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
        assert(g2d_blit(&reference, 0, 0, &seed_view, &full, G2D_COPY_RGBA, 0) == G2D_OK);

        G2DCommand commands[1 + copy_count]{};
        commands[0] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, resident, seed, full, 0, 0, {}, 0};
        for (uint32_t i = 0; i < copy_count; ++i)
        {
            const auto &copy = gpu_alias_blit_cases[i];
            commands[i + 1] = {sizeof(G2DCommand), G2D_OP_BLIT, copy.mode, resident, resident,
                               copy.source, copy.x, copy.y, {}, copy.threshold};
            assert(g2d_blit(&reference, copy.x, copy.y, &reference, &copy.source,
                            copy.mode, copy.threshold) == G2D_OK);
        }
        G2DDeviceStats before{}, after{};
        assert(g2d_device_stats(&before) == G2D_OK);
        G2DFence *fence = nullptr;
        assert(g2d_submit_device_frame(commands, 1 + copy_count, nullptr, 0, &fence) == G2D_OK && fence);
        const auto status = g2d_fence_wait(fence, 1000000000ULL);
        if (status != G2D_OK)
            std::fprintf(stderr, "resident same-surface copy rejected by %s, status=%d\n", backend, int(status));
        assert(status == G2D_OK);
        G2DFenceInfo info{};
        assert(g2d_fence_info(fence, &info) == G2D_OK &&
               info.device_commands == 1 + copy_count && !info.cpu_commands);
        g2d_fence_release(fence);
        assert(g2d_device_stats(&after) == G2D_OK &&
               after.native_batches == before.native_batches + 1 && after.downloads == before.downloads);
        verify_gpu_region_read(resident, reference, full, backend);
        g2d_surface_release(resident);
        g2d_surface_release(seed);
    }
    std::printf("PASS native same-surface bitmaps backend=%s modes=4 copies=%u formats=2 mismatches=0\n",
                backend, copy_count);
}

inline void verify_gpu_disjoint_composites(const char *backend)
{
    constexpr uint32_t width = gpu_disjoint_width, height = gpu_disjoint_height;
    constexpr uint32_t pitch = (width + 7) * 4;
    constexpr G2DRect full{0, 0, width, height};
    constexpr G2DRect patch{4, 3, 11, 5};
    constexpr uint8_t alpha[]{0, 1, 83, 127, 254, 255};
    constexpr uint32_t blend_count = sizeof(gpu_disjoint_composites) / sizeof(gpu_disjoint_composites[0]);
    for (const uint32_t format : {G2D_RGBA8888, G2D_BGRA8888})
    {
        const G2DSurfaceDesc layout{width, height, pitch, format, G2D_ALPHA_STRAIGHT};
        const G2DSurfaceDesc packed{width, height, width * 4, format, G2D_ALPHA_STRAIGHT};
        std::vector<uint8_t> expected(pitch * height, 0x59);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                auto *pixel = expected.data() + y * pitch + x * 4;
                pixel[0] = uint8_t(x * 23 + y * 17);
                pixel[1] = uint8_t(x * 13 + y * 19);
                pixel[2] = uint8_t(x * 29 + y * 7);
                pixel[3] = alpha[(x + y) % sizeof(alpha)];
            }
        G2DSurfaceView reference{layout, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
        G2DSurface *seed = nullptr, *resident = nullptr;
        assert(g2d_surface_create(&layout, &seed) == G2D_OK);
        assert(g2d_surface_create_device_target(&packed, &resident) == G2D_OK);
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(seed, G2D_ACCESS_WRITE, &map) == G2D_OK && map.view.bytes == expected.size());
        std::memcpy(map.view.pixels, expected.data(), expected.size());
        assert(g2d_cpu_end(&map, nullptr) == G2D_OK);

        G2DCommand commands[2 + blend_count]{};
        commands[0] = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, resident, seed, full, 0, 0, {}, 0};
        for (uint32_t frame = 0; frame < 2; ++frame)
        {
            const G2DColor color{uint8_t(19 + frame * 119), 137, 73, uint8_t(211 - frame * 57)};
            commands[1] = {sizeof(G2DCommand), G2D_OP_FILL, 0, resident, nullptr, patch, 0, 0, color, 0};
            assert(g2d_fill_rect(&reference, &patch, color) == G2D_OK);
            for (uint32_t i = 0; i < blend_count; ++i)
            {
                const auto &blend = gpu_disjoint_composites[i];
                commands[i + 2] = {sizeof(G2DCommand), G2D_OP_COMPOSITE, blend.mode, resident, resident,
                                   blend.source, blend.x, blend.y, {}, 0};
                assert(g2d_composite(&reference, blend.x, blend.y, &reference, &blend.source, blend.mode) == G2D_OK);
            }
            G2DDeviceStats before{}, after{};
            assert(g2d_device_stats(&before) == G2D_OK);
            const uint32_t count = 2 + blend_count - frame;
            G2DFence *fence = nullptr;
            assert(g2d_submit_device_frame(commands + frame, count, nullptr, 0, &fence) == G2D_OK && fence);
            const auto status = g2d_fence_wait(fence, 1000000000ULL);
            if (status != G2D_OK)
                std::fprintf(stderr, "disjoint same-surface blend rejected by %s, status=%d\n", backend, int(status));
            assert(status == G2D_OK);
            G2DFenceInfo info{};
            assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == count && !info.cpu_commands);
            g2d_fence_release(fence);
            assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
                   after.downloads == before.downloads && (!frame || after.uploads == before.uploads));
        }
        const G2DCommand overlap{sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, resident, resident,
                                 {2, 2, 13, 7}, 3, 3, {}, 0};
        G2DFence *rejected = nullptr;
        assert(g2d_submit_device_frame(&overlap, 1, nullptr, 0, &rejected) == G2D_UNSUPPORTED && !rejected);
        verify_gpu_region_read(resident, reference, full, backend);
        g2d_surface_release(resident);
        g2d_surface_release(seed);
    }
    std::printf("PASS disjoint same-surface blends backend=%s modes=%u formats=2 batches=4 "
                "cpu_commands=0 warm_uploads=0 overlap=rejected mismatches=0\n", backend, blend_count);
}

inline void verify_gpu_first_partial_paint(const char *backend)
{
    const G2DSurfaceDesc desc{256, 192, 256 * 4 + 16, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const G2DRect damage{42, 36, 91, 63}, fill{0, 8, 104, 161};
    const G2DRect bitmap_area{1, 1, 7, 6}, blend_area{3, 2, 9, 7};
    const G2DColor color{51, 189, 23, 131};
    std::vector<uint8_t> pixels(desc.stride_bytes * desc.height);
    for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = uint8_t(i * 27 + i / 13);
    const auto original = pixels;
    std::vector<uint8_t> expected = pixels;
    G2DSurfaceView target{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ_WRITE};
    G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    uint32_t source[16 * 10];
    for (unsigned i = 0; i < std::size(source); ++i) source[i] = 0x80000000U | (i * 73917U);
    G2DSurfaceView bitmap{};
    assert(g2d_view_init_packed(&bitmap, source, 16, 10, G2D_BGRA8888, G2D_ACCESS_READ) == G2D_OK);
    PaintBatch *batch = nullptr;
    assert(paint_batch_fill(&batch, target, fill, color));
    assert(paint_batch_image(&batch, target, 39, 34, bitmap, bitmap_area, G2D_OP_BLIT, G2D_COPY_RGBA));
    assert(paint_batch_image(&batch, target, 103, 50, bitmap, blend_area, G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER));
    assert(g2d_fill_rect(&reference, &fill, color) == G2D_OK);
    assert(g2d_blit(&reference, 39, 34, &bitmap, &bitmap_area, G2D_COPY_RGBA, 0) == G2D_OK);
    assert(g2d_composite(&reference, 103, 50, &bitmap, &blend_area, G2D_BLEND_SOURCE_OVER) == G2D_OK);

    G2DDeviceStats before{}, after{};
    G2DSurface *image = nullptr;
    G2DRect published{};
    PaintBatchCompletion proof{};
    assert(g2d_device_stats(&before) == G2D_OK);
    assert(paint_batch_complete_device(batch, target, &image, &damage, &proof, &published, false, true) == G2D_OK);
    assert(image && published.x == 0 && published.y == 0 && published.width == damage.width &&
           published.height == damage.height && pixels == original);
    assert(proof.fills == 1 && proof.blits == 1 && proof.composites == 1 && proof.submissions == 1 &&
           proof.device_commands == 3 && !proof.seeded);
    const uint64_t uploads = (uint64_t(damage.width) * damage.height + bitmap_area.width * bitmap_area.height +
                              blend_area.width * blend_area.height) * 4;
    assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
           after.native_commands == before.native_commands + 3 && after.upload_bytes == before.upload_bytes + uploads &&
           after.downloads == before.downloads);
    const uint64_t offset = uint64_t(damage.y) * desc.stride_bytes + uint64_t(damage.x) * 4;
    reference.pixels = expected.data() + offset;
    verify_gpu_region_read(image, reference, published, backend);
    g2d_surface_release(image);
    paint_batch_destroy(batch);
    std::printf("PASS native first partial Paint backend=%s pixels=%u commands=3 batches=1 upload_bytes=%llu "
                "precomparison_downloads=0 mismatches=0\n", backend, damage.width * damage.height,
                static_cast<unsigned long long>(uploads));
}

inline void verify_gpu_full_paint_initialization(const char *backend)
{
    constexpr uint32_t width = 217, height = 144;
    const G2DRect full{0, 0, width, height}, client{12, 27, width - 24, height - 47};
    const uint64_t client_pixels = uint64_t(client.width) * client.height;
    const uint64_t border_pixels = uint64_t(width) * height - client_pixels;
    const G2DSurfaceDesc desc{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const G2DColor old_color{153, 98, 24, 211}, paint_color{42, 73, 98, 171};
    const G2DOperation old_fill{G2D_OP_FILL, 0, nullptr, nullptr, full, 0, 0, old_color, 0};
    G2DSurface *seed{};
    assert(paint_batch_complete_live(full, nullptr, {}, &old_fill, 1, &seed) == G2D_OK);
    std::vector<uint8_t> backing(width * height * 4), expected(backing.size());
    for (size_t i = 0; i < backing.size(); ++i) backing[i] = uint8_t(i * 37 + i / 9);
    G2DSurfaceView target{desc, backing.data(), backing.size(), G2D_ACCESS_READ_WRITE};
    G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    for (unsigned seed_mode = 0; seed_mode < 4; ++seed_mode)
    {
        PaintBatch *batch{};
        std::memcpy(expected.data(), backing.data(), backing.size());
        if (seed_mode == 1)
        {
            assert(paint_batch_seed(&batch, seed, client));
            assert(g2d_fill_rect(&reference, &full, old_color) == G2D_OK);
        }
        if (seed_mode == 2)
            assert(paint_batch_seed_resized(&batch, seed, {4, 5, 71, 35}, {24, 38, 71, 35}));
        const auto repaint = seed_mode == 3 ? full : client;
        const uint64_t preserved = seed_mode == 3 ? 0 : border_pixels;
        assert(paint_batch_fill(&batch, target, repaint, paint_color, true));
        assert(g2d_fill_rect(&reference, &repaint, paint_color) == G2D_OK);
        constexpr uint32_t marks = G2D_MAX_COMMANDS + 8;
        for (uint32_t i = 0; i < marks; ++i)
        {
            const G2DRect mark{client.x + int32_t(i), client.y + 4, 1, 1};
            const G2DColor color{uint8_t(i), 15, 170, uint8_t(2 * i)};
            assert(paint_batch_fill(&batch, target, mark, color, true));
            assert(g2d_fill_rect(&reference, &mark, color) == G2D_OK);
        }
        G2DDeviceStats before{}, after{};
        assert(g2d_device_stats(&before) == G2D_OK);
        PaintBatchCompletion proof{};
        G2DSurface *frame{};
        assert(paint_batch_complete_device(batch, target, &frame, nullptr, &proof, nullptr, false, true) == G2D_OK);
        assert(proof.submissions == 2 && proof.device_commands == marks + 1 + (preserved ? 4 : 0) &&
               proof.fills == marks + 1 && proof.initialized_pixels == preserved &&
               proof.overwritten_pixels == uint64_t(repaint.width) * repaint.height &&
               proof.seeded == (seed_mode == 1));
        const uint64_t upload_bytes = seed_mode == 1 ? 0 : preserved * 4;
        assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 2 &&
               after.upload_bytes == before.upload_bytes + upload_bytes &&
               after.download_bytes == before.download_bytes);
        verify_gpu_region_read(frame, reference, full, backend);
        g2d_surface_release(frame);
        paint_batch_destroy(batch);
    }
    g2d_surface_release(seed);
    std::printf("PASS full Paint initialization backend=%s client_pixels=%llu border_pixels=%llu "
                "submissions=2 cold_border_upload_bytes=%llu warm_upload_bytes=0 remapped_seed_replaced=1 "
                "frameless_upload_bytes=0 mismatches=0\n",
                backend, static_cast<unsigned long long>(client_pixels), static_cast<unsigned long long>(border_pixels),
                static_cast<unsigned long long>(border_pixels * 4));
}

inline void verify_gpu_partial_paint_reuse(const char *backend)
{
    constexpr uint32_t width = 217, height = 144;
    const G2DRect full{0, 0, width, height}, client{12, 27, width - 24, height - 47};
    const G2DRect first_patch{33, 53, 31, 19}, second_patch{49, 64, 14, 7};
    const G2DColor background{34, 56, 89, 193}, color{215, 39, 141, 165};
    const G2DSurfaceDesc desc{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> expected(width * height * 4), previous(expected.size());
    G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    assert(g2d_fill_rect(&reference, &full, background) == G2D_OK);
    const G2DOperation fill{G2D_OP_FILL, 0, nullptr, nullptr, full, 0, 0, background, 0};
    G2DSurface *first{}, *front{}, *result{};
    assert(paint_batch_complete_live(full, nullptr, {}, &fill, 1, &first) == G2D_OK);

    PaintBatch *batch{};
    assert(paint_batch_seed(&batch, first, client));
    assert(paint_batch_fill(&batch, reference, first_patch, color));
    PaintBatchCompletion proof{};
    assert(paint_batch_complete_device(batch, reference, &front, &first_patch, &proof) == G2D_OK);
    assert(!proof.reused && proof.seeded && proof.seed_pixels == width * height);
    assert(g2d_fill_rect(&reference, &first_patch, color) == G2D_OK);
    std::memcpy(previous.data(), expected.data(), expected.size());
    const G2DSurfaceView old{desc, previous.data(), previous.size(), G2D_ACCESS_READ};

    assert(g2d_surface_can_recycle(first));
    std::vector<uint8_t> ink(second_patch.width * second_patch.height * 4);
    for (size_t i = 0; i < ink.size(); i += 4)
    {
        ink[i] = 193;
        ink[i + 1] = 152;
        ink[i + 2] = 17;
        ink[i + 3] = uint8_t(i * 37);
    }
    G2DSurfaceView source{};
    const G2DRect ink_rect{0, 0, second_patch.width, second_patch.height};
    assert(g2d_view_init_packed(&source, ink.data(), ink_rect.width, ink_rect.height,
                                 G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    assert(paint_batch_seed(&batch, front, client));
    // The overlap has to be repaired before the blend reads its background.
    assert(paint_batch_image(&batch, reference, second_patch.x, second_patch.y, source, ink_rect,
                             G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER));
    const G2DRect private_only{18, 39, 11, 11};
    assert(paint_batch_fill(&batch, reference, private_only, color));
    const PaintSurfaceReuse spare{first, first_patch};
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    assert(paint_batch_complete_device(batch, reference, &result, &second_patch, &proof, nullptr,
                                        false, false, &spare) == G2D_OK);
    assert(result == first && proof.reused && proof.seed_pixels == 31 * 19 && proof.device_commands == 2 &&
           proof.composites == 1 && !proof.fills);
    assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
           after.native_commands == before.native_commands + 2 && after.download_bytes == before.download_bytes &&
           after.upload_bytes == before.upload_bytes + ink.size() && after.cache_misses == before.cache_misses + 1);
    assert(g2d_composite(&reference, second_patch.x, second_patch.y, &source, &ink_rect,
                         G2D_BLEND_SOURCE_OVER) == G2D_OK);
    verify_gpu_region_read(result, reference, full, backend);
    verify_gpu_region_read(front, old, full, backend);

    g2d_surface_release(result);
    g2d_surface_release(front);
    g2d_surface_release(first);
    paint_batch_destroy(batch);
    std::printf("PASS partial Paint repair backend=%s full_pixels=%u repair_pixels=589 native_commands=2 "
                "foreground_upload_bytes=392 downloads_before_readback=0 mismatches=0\n", backend, width * height);
}

inline void verify_gpu_separated_paint_repair(const char *backend)
{
    constexpr uint32_t width = 217, height = 144;
    const G2DRect full{0, 0, width, height}, left{8, 11, 13, 9}, right{185, 119, 15, 7};
    const auto bounds = g2d_damage_bounds(left, right);
    const G2DColor background{48, 76, 101, 255}, red{201, 55, 73, 255}, green{35, 163, 74, 255};
    const G2DSurfaceDesc desc{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> expected(width * height * 4), previous(expected.size());
    G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    const G2DOperation fill{G2D_OP_FILL, 0, nullptr, nullptr, full, 0, 0, background, 0};
    G2DSurface *initial{}, *front{}, *result{};
    assert(paint_batch_complete_live(full, nullptr, {}, &fill, 1, &initial) == G2D_OK);

    PaintBatch *batch{};
    assert(paint_batch_seed(&batch, initial, full));
    assert(paint_batch_fill(&batch, reference, left, red));
    assert(paint_batch_fill(&batch, reference, right, green));
    PaintBatchCompletion first{};
    assert(paint_batch_complete_device(batch, reference, &front, &bounds, &first) == G2D_OK);
    assert(first.writes.count == 2 && first.seed_pixels == width * height && first.device_commands == 3);
    assert(g2d_fill_rect(&reference, &full, background) == G2D_OK);
    assert(g2d_fill_rect(&reference, &left, red) == G2D_OK);
    assert(g2d_fill_rect(&reference, &right, green) == G2D_OK);
    std::memcpy(previous.data(), expected.data(), expected.size());
    const G2DSurfaceView old{desc, previous.data(), previous.size(), G2D_ACCESS_READ};

    assert(g2d_surface_can_recycle(initial));
    assert(paint_batch_seed(&batch, front, full));
    uint8_t ink[] = {129, 213, 242, 165};
    const G2DRect pixel{0, 0, 1, 1}, changed{left.x + 1, left.y + 2, 1, 1};
    G2DSurfaceView alpha{};
    assert(g2d_view_init_packed(&alpha, ink, 1, 1, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    assert(paint_batch_image(&batch, reference, changed.x, changed.y, alpha, pixel, G2D_OP_COMPOSITE,
                             G2D_BLEND_SOURCE_OVER));
    const PaintSurfaceReuse spare{initial, bounds, &first.writes};
    const uint64_t repair = g2d_damage_pixels(left) + g2d_damage_pixels(right);
    G2DDeviceStats before{}, after{};
    PaintBatchCompletion proof{};
    assert(g2d_device_stats(&before) == G2D_OK);
    assert(paint_batch_complete_device(batch, reference, &result, &changed, &proof, nullptr, true, false, &spare) ==
           G2D_OK);
    assert(result == initial && proof.reused && proof.seed_pixels == repair && proof.device_commands == 3 &&
           proof.submissions == 1 && proof.writes.count == 1 && g2d_damage_pixels(proof.writes.regions[0]) == 1);
    assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
           after.download_bytes == before.download_bytes && after.upload_bytes == before.upload_bytes + sizeof(ink));
    assert(g2d_composite(&reference, changed.x, changed.y, &alpha, &pixel, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    verify_gpu_region_read(result, reference, full, backend);
    verify_gpu_region_read(front, old, full, backend);

    g2d_surface_release(result);
    g2d_surface_release(front);
    g2d_surface_release(initial);
    paint_batch_destroy(batch);
    std::printf("PASS sparse Paint repair backend=%s regions=2 bounds_pixels=%llu repair_pixels=%llu "
                "native_commands=3 submissions=1 precomparison_downloads=0 mismatches=0\n", backend,
                (unsigned long long)g2d_damage_pixels(bounds), (unsigned long long)repair);
}

inline void verify_gpu_paint_checkpoint(const char *backend)
{
    constexpr uint32_t width = 83, height = 61;
    const G2DRect full{0, 0, width, height}, cell{7, 9, 13, 11};
    const G2DColor wallpaper{39, 71, 114, 255}, selection{197, 206, 244, 255};
    const G2DSurfaceDesc desc{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> expected(width * height * 4), static_pixels(expected.size());
    G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    const G2DSurfaceView static_reference{desc, static_pixels.data(), static_pixels.size(), G2D_ACCESS_READ_WRITE};
    assert(g2d_fill_rect(&reference, &full, wallpaper) == G2D_OK);
    std::memcpy(static_pixels.data(), expected.data(), expected.size());

    PaintBatch *batch{};
    G2DSurface *checkpoint{}, *old_front{}, *frame{};
    assert(paint_batch_fill(&batch, reference, full, wallpaper));
    assert(paint_batch_save_checkpoint(&batch, reference, full, &checkpoint, true) == G2D_OK);
    assert(paint_batch_fill(&batch, reference, cell, selection));
    assert(paint_batch_complete_device(batch, reference, &old_front) == G2D_OK);
    assert(checkpoint != old_front);

    assert(paint_batch_seed(&batch, old_front, full));
    assert(paint_batch_restore_checkpoint(&batch, reference, checkpoint, cell));
    const uint8_t ink[][4] = {{159, 210, 255, 96}, {58, 141, 232, 22}, {159, 210, 255, 255}};
    G2DSurfaceView mask{};
    assert(g2d_view_init_packed(&mask, const_cast<uint8_t *>(ink[0]), 3, 1, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    const G2DRect area{0, 0, 3, 1};
    assert(paint_batch_image(&batch, reference, cell.x, cell.y, mask, area, G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER));
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    PaintBatchCompletion proof{};
    assert(paint_batch_complete_device(batch, reference, &frame, &cell, &proof, nullptr, true) == G2D_OK);
    assert(proof.checkpoint_blits == 1 && proof.composites == 1 && proof.device_commands == 3 &&
           proof.submissions == 1);
    assert(g2d_device_stats(&after) == G2D_OK && after.upload_bytes == before.upload_bytes + sizeof(ink) &&
           after.download_bytes == before.download_bytes);
    assert(g2d_composite(&reference, cell.x, cell.y, &mask, &area, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    verify_gpu_region_read(frame, reference, full, backend);
    verify_gpu_region_read(checkpoint, static_reference, full, backend);
    g2d_surface_release(frame);
    g2d_surface_release(old_front);
    g2d_surface_release(checkpoint);
    paint_batch_destroy(batch);
    std::printf("PASS desktop checkpoint backend=%s restore_blits=1 source_over=1 native_commands=3 "
                "upload_bytes=%zu downloads_before_readback=0 mismatches=0\n", backend, sizeof(ink));
}

inline void verify_gpu_wallpaper_checkpoint(const char *backend)
{
    constexpr uint32_t width = 83, height = 61;
    const G2DRect full{0, 0, width, height}, update{6, 7, 58, 22};
    const G2DRect icon{7, 9, 11, 9}, selected{22, 11, 13, 8}, raw{39, 13, 8, 11};
    const G2DColor translucent{39, 71, 114, 93}, foreground{197, 206, 244, 255}, old_overlay{4, 5, 6, 37};
    const G2DSurfaceDesc desc{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> expected(width * height * 4), wallpaper_pixels(expected.size()), scene_pixels(expected.size());
    G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    G2DSurfaceView wallpaper_ref{desc, wallpaper_pixels.data(), wallpaper_pixels.size(), G2D_ACCESS_READ_WRITE};
    G2DSurfaceView scene_ref{desc, scene_pixels.data(), scene_pixels.size(), G2D_ACCESS_READ_WRITE};
    assert(g2d_fill_rect(&wallpaper_ref, &full, translucent) == G2D_OK);
    std::memcpy(scene_pixels.data(), wallpaper_pixels.data(), wallpaper_pixels.size());
    assert(g2d_fill_rect(&scene_ref, &icon, foreground) == G2D_OK);
    assert(g2d_fill_rect(&reference, &full, old_overlay) == G2D_OK);

    PaintBatch *batch{};
    G2DSurface *wallpaper{}, *scene{}, *old_front{}, *frame{};
    assert(paint_batch_fill(&batch, reference, full, translucent));
    assert(paint_batch_save_checkpoint(&batch, reference, full, &wallpaper, true) == G2D_OK);
    assert(paint_batch_fill(&batch, reference, icon, foreground));
    assert(paint_batch_save_checkpoint(&batch, reference, full, &scene, true) == G2D_OK);
    assert(wallpaper != scene);
    assert(paint_batch_fill(&batch, reference, full, old_overlay));
    assert(paint_batch_complete_device(batch, reference, &old_front) == G2D_OK);

    assert(paint_batch_seed(&batch, old_front, full));
    assert(paint_batch_restore_checkpoint(&batch, reference, scene, icon));
    assert(paint_batch_restore_checkpoint(&batch, reference, wallpaper, selected, PAINT_CHECKPOINT_WALLPAPER,
                                          G2D_COPY_RGB_OPAQUE));
    assert(paint_batch_restore_checkpoint(&batch, reference, wallpaper, raw, PAINT_CHECKPOINT_WALLPAPER));
    uint8_t ink[][4] = {{159, 210, 255, 96}, {58, 141, 232, 22}, {159, 210, 255, 255}};
    G2DSurfaceView mask{};
    assert(g2d_view_init_packed(&mask, ink, 3, 1, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    const G2DRect area{0, 0, 3, 1};
    assert(paint_batch_image(&batch, reference, selected.x, selected.y, mask, area,
                             G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER));
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    PaintBatchCompletion proof{};
    assert(paint_batch_complete_device(batch, reference, &frame, &update, &proof, nullptr, true) == G2D_OK);
    assert(proof.checkpoint_blits == 1 && proof.wallpaper_blits == 2 && proof.opaque_wallpaper_blits == 1 &&
           proof.composites == 1 && proof.device_commands == 5 && proof.submissions == 1);
    assert(g2d_device_stats(&after) == G2D_OK && after.upload_bytes == before.upload_bytes + sizeof(ink) &&
           after.download_bytes == before.download_bytes);

    assert(g2d_blit(&reference, icon.x, icon.y, &scene_ref, &icon, G2D_COPY_RGBA, 0) == G2D_OK);
    assert(g2d_blit(&reference, raw.x, raw.y, &wallpaper_ref, &raw, G2D_COPY_RGBA, 0) == G2D_OK);
    assert(g2d_blit(&reference, selected.x, selected.y, &wallpaper_ref, &selected, G2D_COPY_RGB_OPAQUE, 0) == G2D_OK);
    assert(g2d_composite(&reference, selected.x, selected.y, &mask, &area, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    verify_gpu_region_read(frame, reference, full, backend);
    verify_gpu_region_read(wallpaper, wallpaper_ref, full, backend);
    verify_gpu_region_read(scene, scene_ref, full, backend);
    g2d_surface_release(frame);
    g2d_surface_release(old_front);
    g2d_surface_release(scene);
    g2d_surface_release(wallpaper);
    paint_batch_destroy(batch);
    std::printf("PASS resident wallpaper backend=%s scene_blits=1 wallpaper_blits=2 opaque=1 source_over=1 "
                "native_commands=5 submissions=1 upload_bytes=%zu downloads_before_readback=0 mismatches=0\n",
                backend, sizeof(ink));
}

inline void verify_gpu_bitmap_reuse(const char *backend)
{
    constexpr uint32_t width = 83, height = 61;
    const G2DRect full{0, 0, width, height}, damage{7, 10, 9, 4}, crop{1, 1, 2, 2};
    const G2DColor background{49, 71, 106, 255};
    const G2DSurfaceDesc desc{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> expected(width * height * 4);
    G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    G2DSurfaceDesc padded{5, 3, 28, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    uint8_t icon_pixels[84], tint_pixels[84];
    for (unsigned i = 0; i < sizeof(icon_pixels); ++i)
    {
        icon_pixels[i] = uint8_t(i * 7 + 2);
        tint_pixels[i] = uint8_t(i * 11 + 1);
    }
    G2DSurfaceView icon{padded, icon_pixels, sizeof(icon_pixels), G2D_ACCESS_READ};
    G2DSurfaceView tint{padded, tint_pixels, sizeof(tint_pixels), G2D_ACCESS_READ};

    PaintBatch *batch{};
    G2DSurface *seed{}, *front{};
    assert(paint_batch_fill(&batch, reference, full, background));
    assert(paint_batch_save_checkpoint(&batch, reference, full, &seed, true) == G2D_OK);
    assert(paint_batch_complete_device(batch, reference, &front) == G2D_OK);
    g2d_surface_release(front);

    constexpr size_t crop_bytes = 2 * 2 * 4;
    for (unsigned i = 0; i < 5; ++i)
    {
        icon_pixels[27] ^= 0xffU; // Padding is outside the uploaded pixels.
        if (i == 2 || i == 3) tint_pixels[32] ^= 0xffU;
        if (i == 4) icon.desc.format = G2D_BGRA8888;
        assert(paint_batch_seed(&batch, seed, full));
        assert(paint_batch_image(&batch, reference, 7, 10, tint, crop,
                                 G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, true, true));
        assert(paint_batch_image(&batch, reference, 11, 10, icon, crop,
                                 G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_COVERAGE, true, true));
        G2DDeviceStats before{}, after{};
        assert(g2d_device_stats(&before) == G2D_OK);
        PaintBatchCompletion proof{};
        G2DSurface *frame{};
        assert(paint_batch_complete_device(batch, reference, &frame, &damage, &proof, nullptr, true) == G2D_OK);
        assert(proof.submissions == 1 && proof.composites == 2 && proof.device_commands == 3);
        const size_t uploaded = i == 0 ? crop_bytes * 2 : i == 2 || i == 4 ? crop_bytes : 0;
        assert(g2d_device_stats(&after) == G2D_OK && after.upload_bytes == before.upload_bytes + uploaded &&
               after.download_bytes == before.download_bytes);
        assert(g2d_fill_rect(&reference, &full, background) == G2D_OK);
        assert(g2d_composite(&reference, 7, 10, &tint, &crop, G2D_BLEND_SOURCE_OVER) == G2D_OK);
        assert(g2d_composite(&reference, 11, 10, &icon, &crop, G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);
        verify_gpu_region_read(frame, reference, full, backend);
        g2d_surface_release(frame);
    }
    g2d_surface_release(seed);
    paint_batch_destroy(batch);
    std::printf("PASS retained desktop bitmaps backend=%s draws=2 cold_bytes=32 warm_bytes=0 changed_bytes=16 "
                "format_change_bytes=16 precomparison_downloads=0 pixel_mismatches=0\n", backend);
}

inline void verify_gpu_overlapping_expansion(const char *backend, G2DSurface *seed, const G2DRect &crop,
                                             G2DColor seed_color)
{
    const G2DRect full{0, 0, 215, 112}, canvas{12, 27, full.width, full.height};
    const G2DRect resident{65, 32, crop.width, crop.height}, draw{0, 0, 148, 84};
    const G2DRect overlay_rect{0, 0, 2, 2};
    std::vector<uint32_t> bitmap_pixels(draw.width * draw.height, 0x53af2158U);
    uint32_t overlay_pixels[] = {0xac107d26U, 0x344921c0U, 0x80990da5U, 0x190b2909U};
    G2DSurfaceView bitmap{}, overlay{};
    assert(g2d_view_init_packed(&bitmap, bitmap_pixels.data(), draw.width, draw.height,
                               G2D_BGRA8888, G2D_ACCESS_READ) == G2D_OK);
    assert(g2d_view_init_packed(&overlay, overlay_pixels, overlay_rect.width, overlay_rect.height,
                               G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    for (bool opaque_bitmap : {false, true})
    {
        std::vector<uint8_t> pixels(full.width * full.height * 4);
        for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = uint8_t(i * 43 + i / 7);
        G2DSurfaceView reference{};
        assert(g2d_view_init_packed(&reference, pixels.data(), full.width, full.height,
                                   G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
        G2DRect regions[4]{};
        LivePaintBacking backing{};
        live_paint_backing_regions(full, resident, draw, regions);
        uint64_t backing_pixels = 0;
        for (uint32_t i = 0; i < 4; ++i)
        {
            const auto &region = regions[i];
            if (!region.width) continue;
            backing.strips[i] = paint_batch_snapshot_pixels(reference, region);
            assert(backing.strips[i]);
            backing_pixels += uint64_t(region.width) * region.height;
        }
        const G2DColor fill_color{51, 127, 85, 171};
        const G2DOperation replace = opaque_bitmap
            ? G2DOperation{G2D_OP_BLIT, G2D_COPY_RGB_OPAQUE, nullptr, &bitmap, draw, canvas.x, canvas.y, {}, 0}
            : G2DOperation{G2D_OP_FILL, 0, nullptr, nullptr, {canvas.x, canvas.y, draw.width, draw.height},
                           0, 0, fill_color, 0};
        const G2DOperation commands[] = {
            replace,
            {G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, nullptr, &overlay, overlay_rect,
             canvas.x + 147, canvas.y + 83, {}, 0},
        };
        G2DSurface *result = nullptr;
        G2DDeviceStats before{}, after{};
        LivePaintCompletion proof{};
        assert(g2d_device_stats(&before) == G2D_OK);
        const auto status = paint_batch_complete_live(canvas, seed, crop, commands, 2, &result, &proof, nullptr,
                                                      &resident, &backing);
        if (status != G2D_OK)
            std::fprintf(stderr, "overlapping initialization backend=%s opaque=%d status=%d\n",
                         backend, opaque_bitmap, int(status));
        assert(status == G2D_OK && result);
        const uint64_t uploaded = backing_pixels * 4 + sizeof(overlay_pixels) + (opaque_bitmap ? bitmap.bytes : 0);
        assert(proof.seed_copies == 4 && proof.commands == 6 && proof.seed_pixels == backing_pixels + 7684);
        assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
               after.native_commands == before.native_commands + 6 && after.download_bytes == before.download_bytes &&
               after.upload_bytes == before.upload_bytes + uploaded);
        assert(g2d_fill_rect(&reference, &resident, seed_color) == G2D_OK);
        if (opaque_bitmap)
            assert(g2d_blit(&reference, 0, 0, &bitmap, &draw, G2D_COPY_RGB_OPAQUE, 0) == G2D_OK);
        else
            assert(g2d_fill_rect(&reference, &draw, fill_color) == G2D_OK);
        assert(g2d_composite(&reference, 147, 83, &overlay, &overlay_rect, G2D_BLEND_SOURCE_OVER) == G2D_OK);
        verify_gpu_region_read(result, reference, full, backend);
        g2d_surface_release(result);
        for (auto *strip : backing.strips) g2d_surface_release(strip);
        std::printf("PASS overlapping initialization backend=%s opaque=%d pixels=%u native_batches=1 "
                    "native_commands=6 precomparison_downloads=0 pixel_mismatches=0\n",
                    backend, opaque_bitmap, full.width * full.height);
    }
}

inline void verify_gpu_live_expansion(const char *backend)
{
    const G2DRect before_canvas{12, 27, 193, 97};
    const G2DRect crop{17, 5, 150, 80};
    const G2DColor seed_color{182, 54, 159, 173}, new_color{57, 137, 62, 214};
    const G2DOperation original[] = {
        {G2D_OP_FILL, 0, nullptr, nullptr, before_canvas, 0, 0, {240, 16, 189, 13}, 0},
        {G2D_OP_FILL, 0, nullptr, nullptr, {29, 32, 150, 80}, 0, 0, seed_color, 0},
    };
    G2DSurface *seed = nullptr;
    assert(paint_batch_complete_live(before_canvas, nullptr, {}, original, 2, &seed) == G2D_OK);
    const G2DRect joined{12, 27, 215, 80}, placement{65, 0, 150, 80}, local{0, 0, 215, 80};
    G2DOperation fill{G2D_OP_FILL, 0, nullptr, nullptr, {joined.x, joined.y, 63, 80}, 0, 0, new_color, 0};
    G2DSurface *result = nullptr;
    assert(paint_batch_complete_live(joined, seed, crop, &fill, 1, &result, nullptr, nullptr, &placement) ==
           G2D_INVALID && !result);
    fill.rect.width = 79;
    G2DDeviceStats before{}, after{};
    LivePaintCompletion proof{};
    assert(g2d_device_stats(&before) == G2D_OK);
    assert(paint_batch_complete_live(joined, seed, crop, &fill, 1, &result, &proof, nullptr, &placement) == G2D_OK);
    assert(proof.commands == 2 && proof.seed_copies == 1 && proof.seed_pixels == 136 * 80 && !proof.reused);
    assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
           after.native_commands == before.native_commands + 2 && after.download_bytes == before.download_bytes &&
           after.upload_bytes == before.upload_bytes);
    std::vector<uint8_t> pixels(size_t(local.width) * local.height * 4);
    G2DSurfaceView reference{};
    assert(g2d_view_init_packed(&reference, pixels.data(), local.width, local.height,
                               G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    const G2DRect left{0, 0, 79, 80};
    assert(g2d_fill_rect(&reference, &local, seed_color) == G2D_OK);
    assert(g2d_fill_rect(&reference, &left, new_color) == G2D_OK);
    verify_gpu_region_read(result, reference, local, backend);
    g2d_surface_release(result);

    // Join a cropped resident source and a CPU-backed strip. The overlay
    // crosses the seam, so both destination backgrounds are required.
    const G2DRect cpu_strip{0, 0, 65, 80}, image{0, 0, 32, 23};
    assert(g2d_fill_rect(&reference, &cpu_strip, {37, 199, 81, 119}) == G2D_OK);
    assert(g2d_fill_rect(&reference, &placement, seed_color) == G2D_OK);
    LivePaintBacking backing;
    backing.strips[2] = paint_batch_snapshot_pixels(reference, cpu_strip);
    assert(backing.strips[2]);
    std::vector<uint32_t> overlay(size_t(image.width) * image.height, 0x9acd314eU);
    G2DSurfaceView bitmap{};
    assert(g2d_view_init_packed(&bitmap, overlay.data(), image.width, image.height, G2D_RGBA8888, G2D_ACCESS_READ) ==
           G2D_OK);
    const G2DOperation blend{G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_COVERAGE, nullptr, &bitmap, image,
                             joined.x + 50, joined.y + 12, {}, 0};
    assert(g2d_device_stats(&before) == G2D_OK);
    assert(paint_batch_complete_live(joined, seed, crop, &blend, 1, &result, &proof, nullptr, &placement) ==
           G2D_INVALID && !result);
    assert(paint_batch_complete_live(joined, seed, crop, &blend, 1, &result, &proof, nullptr, &placement, &backing) ==
           G2D_OK);
    assert(proof.commands == 3 && proof.seed_copies == 2 && proof.seed_pixels == local.width * local.height);
    const uint64_t uploaded = uint64_t(cpu_strip.width * cpu_strip.height + image.width * image.height) * 4;
    assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
           after.native_commands == before.native_commands + 3 && after.download_bytes == before.download_bytes &&
           after.upload_bytes == before.upload_bytes + uploaded);
    assert(g2d_composite(&reference, 50, 12, &bitmap, &image, G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);
    verify_gpu_region_read(result, reference, local, backend);
    g2d_surface_release(result);
    g2d_surface_release(backing.strips[2]);

    const G2DRect separated{12, 27, 367, 155}, full{0, 0, 367, 155};
    const G2DRect resident{217, 75, 150, 80}, updated{0, 0, 171, 100};
    const uint64_t kept_pixels = uint64_t(full.width) * full.height - updated.width * updated.height;
    const uint64_t backing_pixels = kept_pixels - resident.width * resident.height;
    pixels.resize(size_t(full.width) * full.height * 4);
    for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = uint8_t(i * 29 + i / 7);
    assert(g2d_view_init_packed(&reference, pixels.data(), full.width, full.height,
                               G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    G2DRect regions[4];
    LivePaintBacking gap;
    live_paint_backing_regions(full, resident, updated, regions);
    for (uint32_t i = 0; i < 4; ++i)
    {
        if (!regions[i].width) continue;
        gap.strips[i] = paint_batch_snapshot_pixels(reference, regions[i]);
        assert(gap.strips[i]);
    }
    fill.rect = {separated.x, separated.y, updated.width, updated.height};
    assert(g2d_device_stats(&before) == G2D_OK);
    assert(paint_batch_complete_live(separated, seed, crop, &fill, 1, &result, &proof, nullptr, &resident, &gap) ==
           G2D_OK);
    assert(proof.commands == 5 && proof.seed_copies == 4 && proof.seed_pixels == kept_pixels);
    assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
           after.native_commands == before.native_commands + 5 && after.download_bytes == before.download_bytes &&
           after.upload_bytes == before.upload_bytes + backing_pixels * 4);
    assert(g2d_fill_rect(&reference, &resident, seed_color) == G2D_OK);
    assert(g2d_fill_rect(&reference, &updated, new_color) == G2D_OK);
    verify_gpu_region_read(result, reference, full, backend);
    g2d_surface_release(result);
    for (auto *strip : gap.strips) g2d_surface_release(strip);

    verify_gpu_overlapping_expansion(backend, seed, crop, seed_color);
    g2d_surface_release(seed);
    std::printf("PASS resident expansion backend=%s pixels=17200 seed_pixels=10880 no_transfers_before_readback=1\n",
                backend);
    std::printf("PASS cross-boundary blend backend=%s pixels=17200 cpu_seed_pixels=5200 native_batches=1 "
                "native_commands=3 downloads_before_readback=0\n", backend);
    std::printf("PASS separated fill backend=%s native_batches=1 native_commands=5 "
                "downloads_before_readback=0 pixel_mismatches=0\n", backend);
}

inline void verify_gpu_first_blend(const char *backend)
{
    constexpr uint32_t width = 193, height = 97;
    const G2DRect canvas{12, 27, width, height}, full{0, 0, width, height};
    const G2DSurfaceDesc desc{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> expected(desc.stride_bytes * height), pixels(expected.size());
    for (size_t i = 0; i < expected.size(); ++i)
    {
        expected[i] = uint8_t(i * 29 + i / 7);
        pixels[i] = uint8_t(i * 47 + i / 5);
    }
    const auto original = expected;
    G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    G2DSurfaceView bitmap{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
    auto *background = paint_batch_snapshot_pixels(reference, full);
    assert(background);
    const G2DOperation op{G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_COVERAGE, nullptr, &bitmap, full,
                          canvas.x, canvas.y, {}, 0};
    assert(g2d_composite(&reference, 0, 0, &bitmap, &full, op.mode) == G2D_OK);
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    G2DSurface *result = nullptr;
    LivePaintCompletion proof{};
    assert(paint_batch_complete_live(canvas, background, full, &op, 1, &result, &proof) == G2D_OK &&
           proof.commands == 2 && proof.seed_pixels == width * height && proof.seed_copies == 1 && !proof.reused);
    assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
           after.native_commands == before.native_commands + 2 && after.download_bytes == before.download_bytes &&
           after.upload_bytes == before.upload_bytes + 2 * expected.size());
    G2DSurfaceMap snapshot{};
    assert(g2d_cpu_begin(background, G2D_ACCESS_READ, &snapshot) == G2D_OK);
    assert(std::memcmp(snapshot.view.pixels, original.data(), original.size()) == 0);
    assert(g2d_cpu_end(&snapshot, nullptr) == G2D_OK);
    verify_gpu_region_read(result, reference, full, backend);
    g2d_surface_release(result);
    g2d_surface_release(background);
    std::printf("PASS first translucent draw backend=%s pixels=%u native_commands=2 pre_readback_downloads=0\n",
                backend, width * height);
}

inline void verify_gpu_repair_overwrites(const char *backend)
{
    constexpr uint32_t w = 193, h = 97;
    const G2DRect canvas{12, 27, w, h}, full{0, 0, w, h};
    const G2DSurfaceDesc desc{w, h, w * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> pixels(desc.stride_bytes * h);
    G2DSurfaceView reference{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ_WRITE};
    const auto fill = [&](const G2DRect &rect, G2DColor color) {
        assert(g2d_fill_rect(&reference, &rect, color) == G2D_OK);
        return G2DOperation{G2D_OP_FILL, 0, nullptr, nullptr,
                            {canvas.x + rect.x, canvas.y + rect.y, rect.width, rect.height}, 0, 0, color, 0};
    };
    G2DSurface *first{}, *second{};
    const auto background = fill(full, {68, 72, 181, 177});
    assert(paint_batch_complete_live(canvas, nullptr, {}, &background, 1, &first) == G2D_OK);
    const G2DRect damage{2, 2, 100, 60};
    const auto changed = fill(damage, {90, 144, 17, 160});
    assert(paint_batch_complete_live(canvas, first, full, &changed, 1, &second) == G2D_OK);

    const auto reuse = [&](G2DSurface *target, G2DSurface *seed, const G2DRect &difference,
                           const G2DOperation *ops, uint32_t count, uint64_t seed_pixels, uint32_t copies) {
        assert(g2d_surface_can_recycle(target));
        const PaintSurfaceReuse reuse_state{target, difference};
        LivePaintCompletion proof{};
        G2DSurface *image{};
        G2DDeviceStats before{}, after{};
        assert(g2d_device_stats(&before) == G2D_OK);
        assert(paint_batch_complete_live(canvas, seed, seed ? full : G2DRect{}, ops, count,
                                         &image, &proof, &reuse_state) == G2D_OK);
        assert(image == target && proof.reused && proof.seed_pixels == seed_pixels && proof.seed_copies == copies &&
               proof.commands == count + copies);
        assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
               after.native_commands == before.native_commands + count + copies &&
               after.download_bytes == before.download_bytes);
        if (count == 1 && ops[0].type == G2D_OP_FILL)
            assert(after.upload_bytes == before.upload_bytes && after.cache_misses == before.cache_misses);
        verify_gpu_region_read(image, reference, full, backend);
        g2d_surface_release(image);
    };

    uint8_t alpha[] = {151, 34, 99, 107, 50, 9, 6, 129, 99, 21, 66, 0, 197, 63, 92, 255};
    G2DSurfaceView bitmap{};
    assert(g2d_view_init_packed(&bitmap, alpha, 2, 2, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    const G2DRect area{0, 0, 2, 2}, blend_damage{3, 4, 2, 2};
    const G2DOperation blend{G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_COVERAGE, nullptr, &bitmap, area,
                             canvas.x + blend_damage.x, canvas.y + blend_damage.y, {}, 0};
    const G2DRect covering{0, 0, 110, 64};
    const G2DOperation covered[] = {fill(covering, {26, 172, 201, 215}), blend};
    assert(g2d_composite(&reference, blend_damage.x, blend_damage.y, &bitmap, &area, blend.mode) == G2D_OK);
    reuse(first, second, damage, covered, 2, 0, 0);

    // Source-over on the same pixels still depends on the old destination.
    assert(g2d_composite(&reference, blend_damage.x, blend_damage.y, &bitmap, &area, blend.mode) == G2D_OK);
    reuse(second, first, covering, &blend, 1, covering.width * covering.height, 1);
    const G2DRect half{3, 4, 1, 2};
    const auto overwrite_half = fill(half, {48, 133, 203, 39});
    reuse(first, second, blend_damage, &overwrite_half, 1, 2, 1);

    const auto full_overwrite = fill(full, {174, 89, 31, 127});
    reuse(second, nullptr, half, &full_overwrite, 1, 0, 0);

    // When the overlap is too small to split the old repair efficiently,
    // the full-canvas copy plan may cover fewer pixels on the same allocation.
    const G2DRect left{0, 0, 145, h}, right{110, 1, 83, 80};
    const auto left_fill = fill(left, {26, 152, 219, 183});
    reuse(first, second, full, &left_fill, 1, uint64_t(w - left.width) * h, 1);
    const auto right_fill = fill(right, {11, 83, 177, 147});
    reuse(second, first, left, &right_fill, 1, uint64_t(w) * h - right.width * right.height, 3);
    g2d_surface_release(first);
    g2d_surface_release(second);
    std::printf("PASS overlapping live paints backend=%s full_repair=0 partial_repair=2 dependent_repair=7040 "
                "fresh_plan_pixels=12081 reused_full_fill=1\n", backend);
}

inline void verify_gpu_live_draws(const char *backend)
{
    constexpr uint32_t width = 193, height = 97;
    const G2DRect canvas{12, 27, width, height}, local{0, 0, width, height};
    const G2DSurfaceDesc desc{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const G2DColor background{67, 49, 137, 171};
    std::vector<uint8_t> expected(desc.stride_bytes * height);
    G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    assert(g2d_fill_rect(&reference, &local, background) == G2D_OK);

    G2DDeviceStats before{}, cold{}, warm{};
    assert(g2d_device_stats(&before) == G2D_OK);
    G2DSurface *first{}, *next{};
    const G2DOperation fill{G2D_OP_FILL, 0, nullptr, nullptr, canvas, 0, 0, background, 0};
    assert(paint_batch_complete_live(canvas, nullptr, {}, &fill, 1, &first) == G2D_OK && first);
    assert(g2d_device_stats(&cold) == G2D_OK && cold.native_commands == before.native_commands + 1 &&
           cold.upload_bytes == before.upload_bytes && cold.download_bytes == before.download_bytes);

    uint8_t pixels[] = {99, 200, 131, 0, 84, 92, 39, 61, 211, 71, 58, 143, 36, 195, 16, 255};
    G2DSurfaceView bitmap{};
    assert(g2d_view_init_packed(&bitmap, pixels, 2, 2, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    const G2DRect image{0, 0, 2, 2}, patch{4, 6, 9, 5};
    const G2DColor color{17, 173, 219, 222};
    const G2DOperation draw[] = {
        {G2D_OP_FILL, 0, nullptr, nullptr, {canvas.x + 4, canvas.y + 6, 9, 5}, 0, 0, color, 0},
        {G2D_OP_BLIT, G2D_COPY_RGBA, nullptr, &bitmap, image, canvas.x + 5, canvas.y + 7, {}, 0},
        {G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_COVERAGE, nullptr, &bitmap, image, canvas.x + 6, canvas.y + 8, {}, 0},
    };
    assert(g2d_fill_rect(&reference, &patch, color) == G2D_OK &&
           g2d_blit(&reference, 5, 7, &bitmap, &image, G2D_COPY_RGBA, 0) == G2D_OK &&
           g2d_composite(&reference, 6, 8, &bitmap, &image, G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);
    assert(paint_batch_complete_live(canvas, first, local, draw, 3, &next) == G2D_OK && next);
    assert(g2d_device_stats(&warm) == G2D_OK && warm.native_batches == cold.native_batches + 1 &&
           warm.native_commands == cold.native_commands + 4 && warm.upload_bytes == cold.upload_bytes + 32 &&
           warm.download_bytes == cold.download_bytes);

    // Keep the published frame untouched and update the private predecessor.
    g2d_surface_retain(first);
    assert(!g2d_surface_can_recycle(first));
    g2d_surface_release(first);
    assert(g2d_surface_can_recycle(first));
    auto updated_pixels = expected;
    G2DSurfaceView updated_reference{desc, updated_pixels.data(), updated_pixels.size(), G2D_ACCESS_READ_WRITE};
    const G2DRect small{7, 8, 3, 2};
    const G2DOperation update{G2D_OP_FILL, 0, nullptr, nullptr,
                              {canvas.x + small.x, canvas.y + small.y, small.width, small.height},
                              0, 0, {121, 72, 19, 215}, 0};
    assert(g2d_fill_rect(&updated_reference, &small, update.color) == G2D_OK);
    const PaintSurfaceReuse reuse{first, patch};
    LivePaintCompletion reused{};
    G2DSurface *updated{};
    assert(paint_batch_complete_live(canvas, next, local, &update, 1, &updated, &reused, &reuse) == G2D_OK);
    assert(updated == first && reused.reused && reused.seed_copies == 1 &&
           reused.seed_pixels == patch.width * patch.height && reused.commands == 2);
    G2DDeviceStats after_reuse{};
    assert(g2d_device_stats(&after_reuse) == G2D_OK && after_reuse.native_batches == warm.native_batches + 1 &&
           after_reuse.native_commands == warm.native_commands + 2 && after_reuse.cache_misses == warm.cache_misses &&
           after_reuse.upload_bytes == warm.upload_bytes && after_reuse.download_bytes == warm.download_bytes);
    verify_gpu_region_read(updated, updated_reference, local, backend);
    g2d_surface_release(updated);
    std::printf("PASS retired live surface backend=%s seed_pixels=%llu canvas_pixels=%u "
                "native_commands=2 uploads=0 downloads=0\n", backend,
                static_cast<unsigned long long>(reused.seed_pixels), width * height);
    verify_gpu_region_read(next, reference, local, backend);

    // The older image owns a nonzero source crop, as it may after a resize.
    // Pixels in the crop's exterior strips must keep their shifted positions.
    const G2DRect crop{2, 3, width - 8, height - 7}, target{canvas.x, canvas.y, crop.width, crop.height};
    const G2DRect target_local{0, 0, target.width, target.height};
    const G2DRect replaced{19, 12, target.width - 36, target.height - 27};
    const G2DSurfaceDesc cropped{target.width, target.height, uint64_t(target.width) * 4,
                                 G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> clipped(cropped.stride_bytes * cropped.height);
    G2DSurfaceView oracle{cropped, clipped.data(), clipped.size(), G2D_ACCESS_READ_WRITE};
    assert(g2d_blit(&oracle, 0, 0, &reference, &crop, G2D_COPY_RGBA, 0) == G2D_OK);
    const auto first_overwrite = G2DOperation{
        G2D_OP_FILL, 0, nullptr, nullptr, {target.x + replaced.x, target.y + replaced.y, replaced.width,
                                          replaced.height}, 0, 0, {183, 41, 129, 91}, 0};
    const G2DOperation sparse[] = {
        first_overwrite,
        {G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_COVERAGE, nullptr, &bitmap, image,
         target.x + replaced.x + 2, target.y + replaced.y, {}, 0},
    };
    assert(g2d_fill_rect(&oracle, &replaced, first_overwrite.color) == G2D_OK);
    assert(g2d_composite(&oracle, replaced.x + 2, replaced.y, &bitmap, &image,
                         G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);
    G2DSurface *clipped_image{};
    G2DDeviceStats before_sparse{}, after_sparse{};
    LivePaintCompletion proof{};
    assert(g2d_device_stats(&before_sparse) == G2D_OK);
    assert(paint_batch_complete_live(target, next, crop, sparse, 2, &clipped_image, &proof) == G2D_OK);
    const uint64_t all_pixels = uint64_t(target.width) * target.height;
    const uint64_t copy_pixels = all_pixels - uint64_t(replaced.width) * replaced.height;
    assert(proof.seed_copies == 4 && proof.commands == 6 && proof.seed_pixels == copy_pixels);
    assert(g2d_device_stats(&after_sparse) == G2D_OK && after_sparse.native_batches == before_sparse.native_batches + 1 &&
           after_sparse.native_commands == before_sparse.native_commands + 6 &&
           after_sparse.download_bytes == before_sparse.download_bytes &&
           after_sparse.upload_bytes == before_sparse.upload_bytes + sizeof(pixels));
    verify_gpu_region_read(clipped_image, oracle, target_local, backend);
    verify_gpu_region_read(next, reference, local, backend);
    g2d_surface_release(clipped_image);

    G2DOperation image_write{G2D_OP_BLIT, G2D_COPY_RGBA, nullptr, &oracle, replaced,
                             target.x + replaced.x, target.y + replaced.y, {}, 0};
    assert(paint_batch_complete_live(target, next, crop, &image_write, 1, &clipped_image, &proof) == G2D_OK);
    assert(proof.seed_copies == 4 && proof.commands == 5 && proof.seed_pixels == copy_pixels);
    verify_gpu_region_read(clipped_image, oracle, target_local, backend);
    g2d_surface_release(clipped_image);

    // The same rectangular coverage through an alpha blend cannot remove
    // seed pixels. Compare against a non-opaque base and a non-opaque source.
    std::vector<uint8_t> blended(clipped.size());
    G2DSurfaceView mixed{cropped, blended.data(), blended.size(), G2D_ACCESS_READ_WRITE};
    assert(g2d_blit(&mixed, 0, 0, &reference, &crop, G2D_COPY_RGBA, 0) == G2D_OK);
    assert(g2d_composite(&mixed, replaced.x, replaced.y, &oracle, &replaced, G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);
    image_write.type = G2D_OP_COMPOSITE;
    image_write.mode = G2D_BLEND_LEGACY_COVERAGE;
    assert(paint_batch_complete_live(target, next, crop, &image_write, 1, &clipped_image, &proof) == G2D_OK);
    assert(proof.seed_copies == 1 && proof.commands == 2 && proof.seed_pixels == all_pixels);
    verify_gpu_region_read(clipped_image, mixed, target_local, backend);
    g2d_surface_release(clipped_image);
    std::printf("PASS sparse live paint backend=%s seed_pixels=%llu canvas_pixels=%llu seed_copies=4 "
                "native_commands=6 uploads=16 downloads=0 verified_blit=1 verified_dependent_blend=1\n", backend,
                static_cast<unsigned long long>(copy_pixels), static_cast<unsigned long long>(all_pixels));

    // Two clipped glyphs overlap with different coverages and compound
    // rounding over a partially transparent destination.
    uint8_t ink[][16] = {
        {170, 231, 255, 0, 170, 231, 255, 1, 170, 231, 255, 122, 170, 231, 255, 183},
        {170, 231, 255, 0, 170, 231, 255, 3, 170, 231, 255, 107, 170, 231, 255, 46},
    };
    G2DSurfaceView glyphs[2]{};
    G2DOperation text[2]{};
    for (unsigned i = 0; i < 2; ++i)
    {
        assert(g2d_view_init_packed(&glyphs[i], ink[i], 2, 2, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
        text[i] = {G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, nullptr, &glyphs[i], image,
                   canvas.x + 10, canvas.y + 7, {}, 0};
    }
    G2DSurface *with_text{};
    G2DDeviceStats before_text{}, after_text{};
    assert(g2d_device_stats(&before_text) == G2D_OK);
    assert(paint_batch_complete_live(canvas, next, local, text, 2, &with_text, &proof) == G2D_OK);
    assert(proof.commands == 3 && proof.seed_copies == 1 && proof.seed_pixels == width * height);
    assert(g2d_device_stats(&after_text) == G2D_OK && after_text.native_batches == before_text.native_batches + 1 &&
           after_text.native_commands == before_text.native_commands + 3 &&
           after_text.upload_bytes == before_text.upload_bytes + sizeof(ink) &&
           after_text.download_bytes == before_text.download_bytes);
    for (const auto &glyph : glyphs)
        assert(g2d_composite(&reference, 10, 7, &glyph, &image, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    verify_gpu_region_read(with_text, reference, local, backend);
    g2d_surface_release(with_text);

    PaintBatch *deferred = nullptr;
    assert(paint_batch_seed(&deferred, next, local));
    assert(paint_batch_composite_layers(&deferred, reference, 10, 7, glyphs, 2));
    PaintBatchCompletion painted{};
    assert(g2d_device_stats(&before_text) == G2D_OK);
    assert(paint_batch_complete_device(deferred, reference, &with_text, nullptr, &painted, nullptr, true) == G2D_OK);
    assert(painted.composites == 2 && painted.submissions == 1 && painted.device_commands == 3);
    assert(g2d_device_stats(&after_text) == G2D_OK && after_text.native_batches == before_text.native_batches + 1 &&
           after_text.native_commands == before_text.native_commands + 3 &&
           after_text.download_bytes == before_text.download_bytes);
    verify_gpu_region_read(with_text, reference, local, backend);
    g2d_surface_release(with_text);
    paint_batch_destroy(deferred);
    std::printf("PASS overlapping resident text backend=%s pixels=%u live_batches=1 paint_batches=1 "
                "commands_per_batch=3 pre_readback_downloads=0 mismatches=0\n", backend, width * height);

    g2d_surface_release(next);
    g2d_surface_release(first);
    std::printf("PASS live paint backend=%s first_fill_commands=1 seed_batch_commands=4 uploads=32 downloads=0 "
                "compared_pixels=%u pixel_mismatches=0\n", backend, width * height * 2);
    verify_gpu_repair_overwrites(backend);
    verify_gpu_first_blend(backend);
    verify_gpu_live_expansion(backend);
    verify_gpu_first_partial_paint(backend);
    verify_gpu_full_paint_initialization(backend);
    verify_gpu_partial_paint_reuse(backend);
    verify_gpu_separated_paint_repair(backend);
    verify_gpu_paint_checkpoint(backend);
    verify_gpu_wallpaper_checkpoint(backend);
    verify_gpu_bitmap_reuse(backend);
}
