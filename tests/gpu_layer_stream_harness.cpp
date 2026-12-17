// SPDX-License-Identifier: Apache-2.0
// More retained GPU images than the compositor's bounded frame-input pool.
#include <graphics/accel2d_device_frame.h>
#include <graphics/managed_compositor.h>
#define main existing_queue_main
#include "accel2d_queue_harness.cpp"
#undef main

namespace {
void service_turn()
{
    assert(g2d_service() != G2D_BAD_CONTEXT);
    clock_ns += 1000000;
}

void retained_layer_stream(uint32_t format, uint32_t count, bool reject_second_batch = false)
{
    FakeDevice device;
    device.install_native();
    const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present,
                                FakeDevice::present_damage};
    assert(g2d_register_display(&device, &display) == G2D_OK);
    constexpr uint32_t width = 37, height = 29, source_width = 13, source_height = 11;
    std::vector<G2DSurface *> sources;
    std::vector<std::vector<uint8_t>> reference_sources;
    std::vector<G2DSurfaceView> views;
    reference_sources.reserve(count);
    views.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
    {
        auto *image = surface(i & 1 ? G2D_BGRA8888 : G2D_RGBA8888, source_width, source_height);
        const auto command = fill(image, {uint8_t(17 + i * 31), uint8_t(73 + i * 11),
                                          uint8_t(191 - i * 7), uint8_t(41 + i % 5 * 37)});
        G2DFence *fence = nullptr;
        assert(g2d_submit_device_frame(&command, 1, nullptr, 0, &fence) == G2D_OK);
        pump(fence);
        g2d_fence_release(fence);
        assert(!image->cpu_valid);
        G2DSurfaceDesc desc{};
        assert(g2d_surface_describe(image, &desc) == G2D_OK);
        reference_sources.emplace_back(size_t(desc.stride_bytes) * desc.height);
        views.push_back({desc, reference_sources.back().data(), reference_sources.back().size(),
                         G2D_ACCESS_READ_WRITE});
        assert(g2d_fill_rect(&views.back(), &command.rect, command.color) == G2D_OK);
        sources.push_back(image);
    }
    device.fail_download = true;
    std::vector<uint8_t> expected(width * height * 4);
    G2DSurfaceView reference{};
    assert(g2d_view_init_packed(&reference, expected.data(), width, height, format,
                                G2D_ACCESS_READ_WRITE) == G2D_OK);
    const G2DRect full{0, 0, width, height}, area{0, 0, source_width, source_height};
    const G2DColor background{13, 37, 83, 255};
    assert(g2d_fill_rect(&reference, &full, background) == G2D_OK);
    gpu::ManagedCompositor compositor;
    assert(compositor.begin_gpu_async(width, height, format) == G2D_OK);
    assert(compositor.fill(full, background) == G2D_OK);
    uint32_t pending = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        // The first batch has completed before input 32 can be recorded. Fail
        // the next acceptance after another 32 inputs, leaving a real executed
        // prefix that must neither be replayed nor published as a whole frame.
        if (reject_second_batch && i == 64) device.reject = true;
        const int32_t x = int32_t(i % 7), y = int32_t(i % 5);
        const bool copy_rgb = i % 4 == 0;
        G2DStatus status;
        uint32_t turns = 0;
        do
        {
            status = copy_rgb ? compositor.copy_surface(x, y, sources[i], area)
                              : compositor.composite_surface(x, y, sources[i], area, G2D_BLEND_SOURCE_OVER);
            if (status == G2D_PENDING)
            {
                ++pending;
                service_turn();
            }
            assert(++turns < 1000);
        } while (status == G2D_PENDING);
        if (reject_second_batch && i == 64)
        {
            assert(status == G2D_BUSY);
            G2DSurface *output = nullptr;
            assert(compositor.finish_gpu(&output) == G2D_BUSY && !output);
            assert(!compositor.stats().frames && compositor.stats().gpu_commands == 33);
            assert(!compositor.stats().cpu_commands && !device.downloads && !device.presents);
            for (uint32_t j = i; j < count; ++j) g2d_surface_release(sources[j]);
            assert(compositor.close() == G2D_OK);
            device.remove();
            assert(live_allocations == 0);
            printf("PASS rejected retained-image batch format=%u: accepted prefix not replayed or published\n", format);
            return;
        }
        if (status != G2D_OK)
            fprintf(stderr, "retained layer %u/%u rejected: status=%d format=%u\n", i, count, status, format);
        assert(status == G2D_OK);
        assert((copy_rgb ? g2d_blit(&reference, x, y, &views[i], &area, G2D_COPY_RGBA, 0)
                         : g2d_composite(&reference, x, y, &views[i], &area, G2D_BLEND_SOURCE_OVER)) == G2D_OK);
        // The producer is gone before the compositor flushes this input.
        g2d_surface_release(sources[i]);
        sources[i] = nullptr;
    }
    G2DSurface *output = nullptr;
    G2DStatus status;
    uint32_t turns = 0;
    do
    {
        status = compositor.finish_gpu(&output);
        if (status == G2D_PENDING)
        {
            assert(!output);
            ++pending;
            service_turn();
        }
        assert(++turns < 1000);
    } while (status == G2D_PENDING);
    assert(status == G2D_OK && output && !output->cpu_valid);
    assert(pending && compositor.stats().frames == 1 && compositor.stats().gpu_commands == count + 1);
    assert(!compositor.stats().cpu_commands && !compositor.stats().uploads);
    assert(compositor.stats().batches == (count + 31) / 32);
    assert(g2d_present_surface(output) == G2D_OK && device.scanout == expected && !device.downloads);
    g2d_surface_release(output);
    assert(compositor.close() == G2D_OK);
    device.remove();
    assert(live_allocations == 0);
    printf("PASS %u retained GPU layers format=%u: exact pixels, bounded batches, zero downloads\n", count, format);
}
} // namespace

int main()
{
    for (uint32_t format : {G2D_RGBA8888, G2D_BGRA8888})
    {
        for (uint32_t count : {33U, 65U, 97U}) retained_layer_stream(format, count);
        retained_layer_stream(format, 65, true);
    }
}
