#include <graphics/cadence_policy.h>
#include <graphics/diagnostic_log.h>

extern void write_serial_fmt(const char *, ...);
namespace {
uint8_t requested{};
uint64_t applied_identity{};
uint64_t last_fence{};
uint64_t callbacks[2][2]{}, maximum[2][2]{}, invalid[2]{}, lost{};
unsigned metadata_busy;
gpu::CadenceSchedule schedule;
}
uint8_t graphics_cadence_policy_requested() { return __atomic_load_n(&requested, __ATOMIC_ACQUIRE); }
uint64_t graphics_cadence_policy_identity()
{
    return __atomic_load_n(&applied_identity, __ATOMIC_ACQUIRE);
}

uint8_t graphics_cadence_policy_applied() { return graphics_cadence_policy_identity() & 1U; }
void graphics_cadence_policy_latched(uint8_t policy, uint64_t fence)
{
    __atomic_store_n(&last_fence, fence, __ATOMIC_RELEASE);
    // The serialized native backend is the sole policy writer. Repeated
    // batches in one mode keep the epoch; any actual mode switch advances it.
    const uint64_t before = graphics_cadence_policy_identity();
    if ((before & 1U) != policy)
        __atomic_store_n(&applied_identity, ((before >> 1) + 1) * 2 + policy, __ATOMIC_RELEASE);
}
void graphics_cadence_callback_record(uint64_t begin, uint64_t end, bool submit, uint8_t policy)
{
    if (policy > 1) return;
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&metadata_busy, &expected, 1U, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    {
        __atomic_add_fetch(&lost, 1ULL, __ATOMIC_RELAXED);
        return;
    }
    ++callbacks[policy][submit];
    if (end < begin) ++invalid[policy];
    else if (maximum[policy][submit] < end - begin) maximum[policy][submit] = end - begin;
    __atomic_store_n(&metadata_busy, 0U, __ATOMIC_RELEASE);
}
void graphics_cadence_service(uint64_t now, bool desktop)
{
    static unsigned previous = ~0U;
    // Login and first-account setup must not consume the experiment windows.
    if (!desktop && previous == ~0U) return;
    const bool first = previous == ~0U;
    const auto phase = schedule.update(now, desktop);
    const auto mode = gpu::CadenceSchedule::policy(phase);
    __atomic_store_n(&requested, mode, __ATOMIC_RELEASE);
    if (phase != previous)
    {
        previous = phase;
        write_serial_fmt("INPUT_AB phase=%u requested=%u ns=%llu (0=current,1=v12-observe)\n",phase,unsigned(mode),now);
        graphics_diagnostics_printf("INPUT_AB schema=1 phase=%u requested=%u ns=%llu\n",phase,unsigned(mode),now);
    }
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&metadata_busy, &expected, 1U, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    uint64_t counts[2][2]{}, maxima[2][2]{}, bad[2]{};
    for (unsigned p = 0; p < 2; ++p)
    {
        bad[p] = invalid[p];
        invalid[p] = 0;
        for (unsigned kind = 0; kind < 2; ++kind)
        {
            counts[p][kind] = callbacks[p][kind];
            maxima[p][kind] = maximum[p][kind];
            callbacks[p][kind] = maximum[p][kind] = 0;
        }
    }
    __atomic_store_n(&metadata_busy, 0U, __ATOMIC_RELEASE);
    const auto dropped = __atomic_exchange_n(&lost, 0ULL, __ATOMIC_RELAXED);
    // Discard boot/self-test callbacks from the first desktop observation.
    if (first) return;
    for (unsigned p = 0; p < 2; ++p)
        if (counts[p][0] || counts[p][1] || dropped)
            graphics_diagnostics_printf("GPU_CALLBACK schema=1 ns=%llu phase=%u requested=%u applied=%u policy=%u fence=%llu polls=%llu submits=%llu poll_max_ns=%llu submit_max_ns=%llu lost=%llu invalid=%llu\n",
                now, phase, unsigned(mode), unsigned(graphics_cadence_policy_applied()), p,
                __atomic_load_n(&last_fence, __ATOMIC_ACQUIRE), counts[p][0], counts[p][1],
                maxima[p][0], maxima[p][1], dropped, bad[p]);
}
