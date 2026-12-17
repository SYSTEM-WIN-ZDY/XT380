// Rendering harnesses normally disable statistics. A native transport test
// opts in to check the backend's bounded submit/poll timing records. Count
// Intel cache synchronization separately without using the perf clock.
#include <graphics/perf.h>
#include <atomic>

GraphicsPerfStamp graphics_perf_begin(GraphicsPerfStage)
{
    return {};
}

static std::atomic<uint64_t> intel_sync_bytes{};
uint64_t graphics_perf_test_intel_sync_bytes()
{
    return intel_sync_bytes.load(std::memory_order_relaxed);
}
void graphics_perf_end(GraphicsPerfStage stage, GraphicsPerfStamp, uint64_t bytes, bool success)
{
    if (success && stage == GFXPERF_INTEL_SYNC) intel_sync_bytes.fetch_add(bytes, std::memory_order_relaxed);
}
void graphics_perf_cancel(GraphicsPerfStage, GraphicsPerfStamp) {}
void graphics_perf_commands(GraphicsPerfStamp, uint64_t, uint64_t) {}
void graphics_perf_composed_present(GraphicsPerfStamp) {}
bool graphics_perf_test_enabled{};
bool graphics_perf_enabled() { return graphics_perf_test_enabled; }

#include <graphics/cadence_policy.h>
uint8_t graphics_cadence_test_policy{};
uint8_t graphics_cadence_policy_requested() { return graphics_cadence_test_policy; }
uint8_t graphics_cadence_policy_applied() { return graphics_cadence_test_policy; }
void graphics_cadence_policy_latched(uint8_t, uint64_t) {}
void graphics_cadence_callback_record(uint64_t, uint64_t, bool, uint8_t) {}
void graphics_cadence_service(uint64_t, bool) {}
