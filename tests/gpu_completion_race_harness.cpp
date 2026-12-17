// SPDX-License-Identifier: Apache-2.0
// Schedule the real queue worker immediately after a caller observes PENDING.
#include <graphics/accel2d_device_frame.h>
#include <graphics/managed_compositor.h>
#define main existing_queue_main
#include "accel2d_queue_harness.cpp"
#undef main

namespace {
enum class Interleave { None, AfterPoll, WaitCompleted, WaitPending };
Interleave interleave;
G2DStatus expected_completion;
unsigned interruptions;
} // namespace

extern "C" G2DStatus __real_g2d_fence_poll(const G2DFence *fence);
extern "C" G2DStatus __real_g2d_fence_wait(G2DFence *fence, uint64_t timeout_ns);

namespace {
void complete_between_observations(const G2DFence *fence)
{
    assert(__real_g2d_fence_poll(fence) == G2D_PENDING);
    if (expected_completion == G2D_CANCELLED)
        assert(g2d_fence_cancel(const_cast<G2DFence *>(fence)) == G2D_OK);
    const bool caller_was_worker = worker_context;
    worker_context = true;
    for (unsigned turn = 0; turn < 64 && __real_g2d_fence_poll(fence) == G2D_PENDING; ++turn)
    {
        assert(g2d_service() != G2D_BAD_CONTEXT);
        clock_ns += expected_completion == G2D_TIMED_OUT ? G2D_DEVICE_TIMEOUT_NS + 1 : 1000000ULL;
    }
    worker_context = caller_was_worker;
    assert(__real_g2d_fence_poll(fence) == expected_completion);
    ++interruptions;
}
} // namespace

extern "C" G2DStatus __wrap_g2d_fence_poll(const G2DFence *fence)
{
    const auto observed = __real_g2d_fence_poll(fence);
    if (interleave == Interleave::AfterPoll)
    {
        interleave = Interleave::None;
        assert(observed == G2D_PENDING);
        complete_between_observations(fence);
    }
    return observed;
}

extern "C" G2DStatus __wrap_g2d_fence_wait(G2DFence *fence, uint64_t timeout_ns)
{
    if (interleave != Interleave::WaitCompleted && interleave != Interleave::WaitPending)
        return __real_g2d_fence_wait(fence, timeout_ns);
    const auto schedule = interleave;
    interleave = Interleave::None;
    assert(timeout_ns && __real_g2d_fence_poll(fence) == G2D_PENDING);
    // The waiter expires, then the worker may finish before retirement reads
    // the fence. Do not replace the queue's actual status with a timeout.
    if (schedule == Interleave::WaitCompleted) complete_between_observations(fence);
    return G2D_TIMED_OUT;
}

namespace {
void asynchronous_completion(uint32_t format, G2DStatus terminal)
{
    FakeDevice device;
    device.install_native();
    device.fail_download = true;
    device.fail_poll = terminal == G2D_DEVICE_LOST;
    device.hang = terminal == G2D_TIMED_OUT;
    gpu::ManagedCompositor compositor;
    constexpr uint32_t width = 19, height = 13;
    const G2DRect full{0, 0, width, height};
    const G2DColor color{37, 131, 219, 173};
    worker_context = false; // The compositor is not the boot-lived queue executor.
    assert(compositor.begin_gpu_async(width, height, format) == G2D_OK);
    assert(compositor.fill(full, color) == G2D_OK);
    G2DSurface *output = nullptr;
    assert(compositor.finish_gpu(&output) == G2D_PENDING && !output);
    expected_completion = terminal;
    const unsigned before = interruptions;
    interleave = Interleave::AfterPoll;
    assert(compositor.finish_gpu(&output) == G2D_PENDING && !output);
    assert(interruptions == before + 1 && interleave == Interleave::None);
    const auto result = compositor.finish_gpu(&output);
    if (result != terminal)
        fprintf(stderr, "lost terminal GPU completion: expected=%d actual=%d published=%u\n",
                int(terminal), int(result), unsigned(output != nullptr));
    assert(result == terminal && bool(output) == (terminal == G2D_OK));
    assert(!compositor.stats().cpu_commands && !device.downloads && !device.presents);
    assert(compositor.stats().frames == unsigned(terminal == G2D_OK));
    if (output)
    {
        const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present,
                                    FakeDevice::present_damage};
        worker_context = true;
        assert(g2d_register_display(&device, &display) == G2D_OK);
        assert(g2d_present_surface(output) == G2D_OK);
        std::vector<uint8_t> expected(width * height * 4);
        G2DSurfaceView reference{};
        assert(g2d_view_init_packed(&reference, expected.data(), width, height, format,
                                    G2D_ACCESS_READ_WRITE) == G2D_OK);
        assert(g2d_fill_rect(&reference, &full, color) == G2D_OK && device.scanout == expected);
        g2d_surface_release(output);
    }
    assert(compositor.close() == G2D_OK);
    worker_context = true;
    device.remove();
    assert(live_allocations == 0);
    printf("PASS asynchronous retirement format=%u terminal=%d: exact status, no partial frame\n",
           format, int(terminal));
}

void waiter_timeout(bool completes)
{
    FakeDevice device;
    device.install_native();
    gpu::ManagedCompositor compositor;
    constexpr uint32_t width = 17, height = 11;
    std::vector<uint8_t> actual(width * height * 4, 0x71), expected = actual;
    G2DSurfaceView canvas{}, reference{};
    assert(g2d_view_init_packed(&canvas, actual.data(), width, height, G2D_RGBA8888,
                                G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_view_init_packed(&reference, expected.data(), width, height, G2D_RGBA8888,
                                G2D_ACCESS_READ_WRITE) == G2D_OK);
    const G2DRect full{0, 0, width, height};
    const G2DColor color{103, 59, 211, 255};
    const auto initial = actual;
    worker_context = false;
    assert(compositor.begin(width, height) == G2D_OK);
    assert(compositor.fill(full, color) == G2D_OK);
    expected_completion = G2D_OK;
    interleave = completes ? Interleave::WaitCompleted : Interleave::WaitPending;
    assert(compositor.finish(canvas, full) == (completes ? G2D_OK : G2D_TIMED_OUT));
    if (completes)
    {
        assert(g2d_fill_rect(&reference, &full, color) == G2D_OK && actual == expected);
        assert(compositor.stats().frames == 1);
    }
    else
    {
        assert(actual == initial && !compositor.stats().frames);
        assert(compositor.close() == G2D_BUSY);
    }
    assert(compositor.close() == (completes ? G2D_OK : G2D_BUSY));
    worker_context = true;
    for (unsigned turn = 0; turn < 16; ++turn) assert(g2d_service() != G2D_BAD_CONTEXT);
    assert(compositor.close() == G2D_OK);
    device.remove();
    assert(live_allocations == 0);
    printf("PASS waiter timeout completed=%u: status and lifetime preserved\n", unsigned(completes));
}
} // namespace

int main()
{
    for (uint32_t format : {G2D_RGBA8888, G2D_BGRA8888})
        for (G2DStatus terminal : {G2D_DEVICE_LOST, G2D_CANCELLED, G2D_TIMED_OUT, G2D_OK})
            asynchronous_completion(format, terminal);
    waiter_timeout(true);
    waiter_timeout(false);
}
