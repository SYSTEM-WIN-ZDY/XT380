// The historical harness supplies a native wire interpreter and CPU pixel
// oracle. This entry point uses the same workloads for each factorial cell.
#define main historical_native_main
#include "intel_skylake_device_harness.cpp"
#undef main
#include "ablation_hooks.h"
#include <algorithm>
#include <chrono>

namespace {
bool measuring;
uint64_t alpha_pixels, alpha_ns, alpha_calls;
struct PollInterval { uint64_t first, last; };
std::vector<PollInterval> polls;
}

uint64_t ablation_wall_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint64_t ablation_device_ns() { return active ? active->clock : 0; }

void ablation_poll_record(uint64_t first, uint64_t last)
{
    if (measuring) polls.push_back({first, last});
}

void ablation_alpha_record(uint64_t pixels, uint64_t ns)
{
    if (!measuring) return;
    alpha_pixels += pixels;
    alpha_ns += ns;
    ++alpha_calls;
}

static void polling(uint64_t latency, uint64_t posting)
{
    polls.clear();
    measuring = true;
    poll_model(latency, 32, posting);
    measuring = false;
    uint64_t maximum = 0, total = 0, busy_max = 0, busy_first = 0, busy_last = 0;
    for (const auto &interval : polls)
    {
        maximum = std::max(maximum, interval.last - interval.first);
        total += interval.last - interval.first;
        if (interval.first != busy_last) busy_first = interval.first;
        busy_last = interval.last;
        busy_max = std::max(busy_max, busy_last - busy_first);
    }
    printf("ABLATION_POLL latency_ns=%llu posting_ns=%llu callbacks=%zu callback_max_ns=%llu "
           "callback_total_ns=%llu consecutive_poll_max_ns=%llu\n",
           (unsigned long long)latency, (unsigned long long)posting, polls.size(),
           (unsigned long long)maximum, (unsigned long long)total, (unsigned long long)busy_max);
}

static void alpha_case(const char *name, uint8_t alpha, bool offscreen, bool cached, bool mixed)
{
    Device device;
    gpu::ManagedCompositor compositor;
    constexpr unsigned width = 1920, height = 1080, frames = 12;
    // Odd stride and unaligned origin expose accidental padding reads.
    constexpr unsigned stride = width * 4 + 5;
    std::vector<uint8_t> storage(stride * height + 1, 0x73);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) storage[1 + y * stride + x * 4 + 3] = alpha;
    if (mixed) storage[1 + 3] = 117;
    G2DSurfaceView input{{width, height, stride, G2D_BGRA8888, G2D_ALPHA_STRAIGHT},
                         storage.data() + 1, storage.size() - 1, G2D_ACCESS_READ};
    std::vector<uint8_t> actual(32 * 32 * 4), expected(actual.size());
    G2DSurfaceView canvas{}, reference{};
    assert(g2d_view_init_packed(&canvas, actual.data(), 32, 32, G2D_BGRA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_view_init_packed(&reference, expected.data(), 32, 32, G2D_BGRA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    const G2DRect damage{0, 0, 32, 32}, layer{0, 0, width, height};
    uint64_t call_max = 0, call_total = 0;
    alpha_pixels = alpha_ns = alpha_calls = 0;
    // Warm the pool outside the measured interval. Changing only RGB still
    // forces reclassification, matching the historical invalidation rule.
    for (unsigned frame = 0; frame <= frames; ++frame)
    {
        if (!cached) storage[1] ^= 1;
        assert(compositor.begin(32, 32) == G2D_OK);
        assert(compositor.fill(damage, {7, 19, 37, 241}) == G2D_OK);
        measuring = frame != 0;
        const auto began = ablation_wall_ns();
        assert(compositor.composite(offscreen ? 64 : 0, 0, input, layer, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        const auto elapsed = ablation_wall_ns() - began;
        measuring = false;
        if (frame) { call_max = std::max(call_max, elapsed); call_total += elapsed; }
        assert(compositor.finish(canvas, damage) == G2D_OK);
        assert(g2d_fill_rect(&reference, &damage, {7, 19, 37, 241}) == G2D_OK);
        assert(g2d_composite(&reference, offscreen ? 64 : 0, 0, &input, &layer, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(actual == expected);
    }
    if (cached) assert(alpha_calls == 0 && alpha_pixels == 0);
    else
    {
        assert(alpha_calls == frames);
        const uint64_t pixels = mixed ? (ALPHA_VERSION == 13 ? 1 : 2)
                               : alpha == 255 || ALPHA_VERSION == 14 ? uint64_t(width) * height : 1;
        assert(alpha_pixels == pixels * frames);
    }
    printf("ABLATION_ALPHA case=%s frames=%u scanned_pixels=%llu logical_bytes=%llu classification_ns=%llu "
           "source_call_total_ns=%llu source_call_max_ns=%llu exact=1\n", name, frames,
           (unsigned long long)alpha_pixels, (unsigned long long)(alpha_pixels * 4),
           (unsigned long long)alpha_ns, (unsigned long long)call_total, (unsigned long long)call_max);
    assert(compositor.close() == G2D_OK);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !std::strcmp(argv[1], "--checked"))
    {
        ordered_native_frame(0);
        ordered_native_frame(1);
        ordered_native_frame(2);
        ordered_native_quarantine();
        independent_cursor_and_primary(false);
        independent_cursor_and_primary(true);
        backend_frame_and_native_presentation();
        partial_transfer_and_scanout_history();
        display_flip_delay_and_recovery();
        managed_backend(false);
        managed_backend(true);
        managed_backend(false, true);
        managed_backend(true, true);
        display_admission_and_changes();
        render_ownership_and_retry();
        backend_pixel_rejection_failures();
        dual_engine_quarantine();
        poll_clock_budget(false);
        poll_clock_budget(true);
        puts("ABLATION_CHECK exact=1 fences=1 quarantine=1 independent_cursor=1 clocks=1");
    }
    for (uint64_t posting : {0ULL, 230000ULL})
        for (uint64_t latency : {1000ULL, 50000ULL, 150000ULL, 500000ULL, 2000000ULL})
            polling(latency, posting);
    alpha_case("zero-changed", 0, false, false, false);
    alpha_case("zero-cached", 0, false, true, false);
    alpha_case("zero-offscreen", 0, true, false, false);
    alpha_case("opaque-changed", 255, false, false, false);
    alpha_case("mixed-changed", 0, false, false, true);
    alpha_case("opaque-cached", 255, false, true, false);
}
