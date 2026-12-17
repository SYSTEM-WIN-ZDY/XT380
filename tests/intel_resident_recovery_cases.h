#pragma once

// Queue/owner integration with independent Intel command consumers, not silicon.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <graphics/accel2d_device_frame.h>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_driver3.h>
#include <vector>

template <class Device, class Backend, class Transport>
void intel_resident_presentation_loss(Device &device, Backend &backend, const Transport &transport,
                                     uint64_t aperture, const G2DSurfaceDesc &display, const char *name)
{
    const G2DSurfaceDesc desc{83, 37, 352, display.format, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> expected(desc.stride_bytes * desc.height, 0x35);
    auto visible = device.visible_scanout();
    G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    G2DSurface *target{};
    assert(g2d_surface_create(&desc, &target) == G2D_OK);
    auto seed = [&](G2DSurface *surface) {
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &map) == G2D_OK);
        assert(map.view.bytes == expected.size());
        std::memcpy(map.view.pixels, expected.data(), expected.size());
        assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    };
    seed(target);
    auto fill = [&](G2DSurface *surface, const G2DRect &area, G2DColor color) {
        const G2DCommand command{sizeof(G2DCommand), G2D_OP_FILL, 0, surface, nullptr, area, 0, 0, color, 0};
        const G2DOperation operation{G2D_OP_FILL, 0, &reference, nullptr, area, 0, 0, color, 0};
        assert(g2d_execute(&operation) == G2D_OK);
        G2DFence *fence{};
        assert(g2d_submit_device_frame(&command, 1, nullptr, 0, &fence) == G2D_OK);
        assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
        G2DFenceInfo info{};
        assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == 1 && !info.cpu_commands);
        g2d_fence_release(fence);
    };
    auto check_display = [&] {
        for (uint32_t y = 0; y < display.height; ++y)
            std::memcpy(visible.data() + uint64_t(y) * display.stride_bytes,
                        expected.data() + uint64_t(y) * desc.stride_bytes, display.width * 4);
        assert(device.visible_scanout() == visible);
    };
    fill(target, {0, 0, desc.width, desc.height}, {83, 149, 211, 255});
    G2DFence *presentation{};
    assert(g2d_submit_present(target, nullptr, 0, &presentation) == G2D_OK);
    assert(g2d_fence_wait(presentation, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
    g2d_fence_release(presentation);
    check_display();
    const auto old_visible = device.visible_scanout();
    fill(target, {3, 5, 17, 11}, {229, 37, 107, 181});
    assert(device.visible_scanout() == old_visible);
    G2DDeviceStats before{}, after{};
    G2DQueueStats queue_before{}, queue_after{};
    assert(g2d_device_stats(&before) == G2D_OK && g2d_queue_stats(&queue_before) == G2D_OK);

    // Rendering has completed, but the newer GPU-only version is not visible.
    // An unacknowledged flip also prevents quiesce from freeing display pages.
    device.refuse_flip = true;
    assert(g2d_submit_present(target, nullptr, 0, &presentation) == G2D_OK);
    const G2DCommand skipped{sizeof(G2DCommand), G2D_OP_FILL, 0, target, nullptr,
                              {47, 19, 7, 5}, 0, 0, {11, 17, 29, 255}, 0};
    G2DFence *dependent{};
    assert(g2d_submit_device_frame(&skipped, 1, &presentation, 1, &dependent) == G2D_OK);
    g2d_service();
    g2d_service();
    G2DFenceInfo info{};
    assert(g2d_fence_info(presentation, &info) == G2D_OK);
    assert(info.state == G2D_FENCE_QUIESCING && info.status == G2D_PENDING);
    assert(!g2d_driver_capabilities() && device.visible_scanout() == old_visible);
    const auto pinned = device.memory.size();
    const auto mappings = device.table;
    const auto releases = device.releases;
    assert(pinned);
    for (uint32_t retry = 0; retry < 3; ++retry)
    {
        device.clock += 10000000;
        g2d_service();
        assert(g2d_fence_poll(presentation) == G2D_PENDING && g2d_fence_poll(dependent) == G2D_PENDING);
        assert(device.memory.size() == pinned && device.table == mappings && device.releases == releases);
        assert(device.visible_scanout() == old_visible);
    }
    assert(g2d_device_stats(&after) == G2D_OK && after.downloads == before.downloads);
    assert(after.uploads == before.uploads);

    // Once the display acknowledges restoration, retirement can complete.
    // No CPU checkpoint can supply the newer GPU-only contents after this loss.
    device.refuse_flip = false;
    assert(g2d_fence_wait(presentation, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_TIMED_OUT);
    assert(g2d_fence_poll(presentation) == G2D_TIMED_OUT);
    assert(g2d_fence_info(presentation, &info) == G2D_OK && info.state == G2D_FENCE_COMPLETE);
    assert(g2d_fence_wait(dependent, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_DEPENDENCY_FAILED);
    assert(g2d_fence_info(dependent, &info) == G2D_OK && !info.completed_commands);
    assert(!info.device_commands && !info.cpu_commands);
    g2d_fence_release(presentation);
    g2d_fence_release(dependent);
    assert(device.memory.empty() && device.table == device.original);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_BUSY);
    G2DFence *legacy{};
    assert(g2d_submit_frame(&skipped, 1, nullptr, 0, &legacy) == G2D_OK);
    assert(g2d_fence_wait(legacy, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_DEVICE_LOST);
    assert(g2d_fence_info(legacy, &info) == G2D_OK && !info.cpu_commands && !info.completed_commands);
    g2d_fence_release(legacy);
    assert(g2d_device_stats(&after) == G2D_OK && after.downloads == before.downloads);
    assert(g2d_queue_stats(&queue_after) == G2D_OK && queue_after.cpu_commands == queue_before.cpu_commands);
    assert(queue_after.dependency_failures == queue_before.dependency_failures + 1);
    g2d_surface_release(target);

    // The scene owner must independently republish current pixels. Restarting
    // the GPU alone is not permission to relabel the stale CPU seed as current.
    assert(g2d_unregister_driver(&backend) == G2D_OK);
    assert(backend.initialize(device.descriptor(), &transport) == G2D_OK && backend.install() == G2D_OK);
    assert(backend.configure_display(display, aperture) == G2D_OK && backend.install_display() == G2D_OK);
    G2DSurface *rebuilt{};
    assert(g2d_surface_create(&desc, &rebuilt) == G2D_OK);
    seed(rebuilt);
    assert(g2d_device_stats(&before) == G2D_OK);
    fill(rebuilt, {71, 29, 3, 2}, {41, 193, 67, 239});
    assert(g2d_submit_present(rebuilt, nullptr, 0, &presentation) == G2D_OK);
    assert(g2d_fence_wait(presentation, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
    g2d_fence_release(presentation);
    check_display();
    assert(g2d_device_stats(&after) == G2D_OK && after.downloads == before.downloads);
    assert(after.uploads == before.uploads + 1 && after.native_commands == before.native_commands + 1);
    g2d_surface_release(rebuilt);
    assert(g2d_trim_device_cache() == G2D_OK);
    std::fprintf(stderr, "Intel resident presentation-loss: backend=%s format=%u pinned_retries=3 "
                         "stale_cpu_replays=0 lost_surface_cpu_maps_busy=1 failed_dependencies=1 "
                         "restart_gpu_commands=1 restart_downloads=0 pixel_mismatches=0 padding_checked=1\n",
                         name, display.format);
}
