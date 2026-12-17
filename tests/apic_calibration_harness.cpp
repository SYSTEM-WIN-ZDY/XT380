#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

constexpr uint32_t LAPIC_REG_SPURIOUS = 0xf0, LAPIC_REG_TIMER = 0x320;
constexpr uint32_t LAPIC_REG_TIMER_DIV = 0x3e0, LAPIC_REG_TIMER_INITCNT = 0x380;
constexpr uint32_t LAPIC_REG_TIMER_CURCNT = 0x390;
static uint64_t clock_ns, loaded_at, hpet_step, load_return_delay, poll_spike, read_before, read_after;
static uint32_t rate_num, rate_den, final_count, timer_mode;
static unsigned clock_reads, counter_reads, status_logs, fallback_logs;
static bool stopped_hpet, backward_hpet, dead_counter, reversed_counter, wide_samples;

static uint64_t nanoTime()
{
    ++clock_reads;
    clock_ns += hpet_step;
    if (clock_reads == 4) clock_ns += poll_spike;
    if (stopped_hpet) return 1000000000ULL;
    if (backward_hpet && clock_reads > 3) return 1;
    return clock_ns;
}
static void lapic_write(uint32_t reg, uint64_t value)
{
    if (reg == LAPIC_REG_TIMER) timer_mode = (uint32_t)value;
    if (reg != LAPIC_REG_TIMER_INITCNT) return;
    if (value == 0xffffffffU)
    {
        loaded_at = clock_ns;
        clock_ns += load_return_delay;
    }
    else final_count = (uint32_t)value;
}
static uint32_t lapic_read(uint32_t reg)
{
    if (reg == LAPIC_REG_TIMER) return timer_mode;
    assert(reg == LAPIC_REG_TIMER_CURCNT);
    ++counter_reads;
    // Reject the first very imprecise pair, then prefer a tighter one.
    uint64_t delay = wide_samples && counter_reads <= 2 ? 9000000 : read_before;
    clock_ns += delay;
    uint64_t elapsed_ticks = (clock_ns - loaded_at) * rate_num / rate_den;
    uint32_t value = elapsed_ticks >= 0xffffffffU ? 0 : 0xffffffffU - (uint32_t)elapsed_ticks;
    if (dead_counter) value = 0;
    if (reversed_counter) value = 1000000 + counter_reads;
    clock_ns += read_after;
    return value;
}
static uint64_t lapic_id() { return 2; }
static void write_serial_string(const char *message)
{
    assert(std::strstr(message, "fallback"));
    ++fallback_logs;
}
static void write_serial_fmt(const char *format, ...)
{
    assert(std::strstr(format, "APIC timer:"));
    ++status_logs;
}

static bool kvm_clock;
static bool kvm_clock_supported() { return kvm_clock; }

#include "apic_calibration.inc"

static void reset()
{
    clock_ns = 1000000000;
    loaded_at = 0;
    hpet_step = 1000;
    load_return_delay = poll_spike = read_before = read_after = 0;
    rate_num = rate_den = 1;
    final_count = timer_mode = 0;
    clock_reads = counter_reads = status_logs = fallback_logs = 0;
    stopped_hpet = backward_hpet = dead_counter = reversed_counter = wide_samples = kvm_clock = false;
}
static void expect_calibrated(uint32_t expected)
{
    init_lApic();
    assert(final_count >= (uint64_t)expected * 95 / 100 && final_count <= (uint64_t)expected * 105 / 100);
    assert(timer_mode == (32U | 1U << 17));
    assert(status_logs == 1 && fallback_logs == 0);
    assert(counter_reads <= 6 && clock_reads < 100000);
}
static void expect_fallback()
{
    init_lApic();
    assert(final_count == 0x100000 && timer_mode == (32U | 1U << 17));
    assert(status_logs == 1 && fallback_logs == 1);
    assert(counter_reads <= 6 && clock_reads <= 100010);
}
static bool estimate(LapicClockSample start, LapicClockSample end, uint32_t *value)
{
    uint64_t elapsed, uncertainty;
    return lapic_calibration_value(start, end, value, &elapsed, &uncertainty, LAPIC_TIMER_PERIOD_NS);
}

int main()
{
    reset(); expect_calibrated(4000000);
    reset(); kvm_clock = true; expect_calibrated(250000);
    reset(); rate_den = 10; expect_calibrated(400000); // Native 100MHz, not hard-coded QEMU.
    reset(); load_return_delay = 17327343; expect_calibrated(4000000);
    reset(); poll_spike = 18327343; expect_calibrated(4000000);
    reset(); read_before = 300000; read_after = 100000; expect_calibrated(4000000);
    reset(); wide_samples = true; expect_calibrated(4000000);
    reset(); stopped_hpet = true; expect_fallback();
    reset(); backward_hpet = true; expect_fallback();
    reset(); dead_counter = true; expect_fallback();
    reset(); reversed_counter = true; expect_fallback();
    reset(); read_before = 20000000; read_after = 20000000; expect_fallback();
    reset(); poll_spike = 300000000; expect_fallback();

    uint32_t value = 0;
    assert(estimate({1000000, 1000000, 0xffffffffU}, {19327343, 19327343, 0xffffffffU - 18327343}, &value));
    assert(value == 4000000); // Old fixed-1ms formula instead produced 73,309,372.
    uint64_t near_limit = UINT64_MAX - 30000000;
    assert(estimate({near_limit, near_limit + 20000, 30000000},
                    {near_limit + 12000000, near_limit + 12040000, 18000000}, &value));
    assert(value >= 3980000 && value <= 4020000);
    // Unequal brackets still contain the true device sample; wide ones fail.
    assert(estimate({0, 100000, 30000000}, {10100000, 10800000, 19800000}, &value));
    assert(value >= 3800000 && value <= 4200000);
    assert(!estimate({0, 1000000, 30000000}, {11000000, 13000000, 19000000}, &value));
    assert(!estimate({200, 100, 30000000}, {11000000, 11000100, 19000000}, &value));
    assert(!estimate({0, 1, 30000000}, {10000000, 10000001, 0}, &value));
    assert(!estimate({0, 1, 30000000}, {10000000, 10000001, 30000001}, &value));
    assert(!estimate({0, 1, 30000000}, {10000000, 10000001, 29999999}, &value));
    assert(!estimate({0, 1, 30000000}, {UINT64_MAX - 1, UINT64_MAX, 19000000}, &value));
    std::puts("APIC calibration: real elapsed, bracket uncertainty, delayed MMIO, overshoot, bounds and finite fallback PASS");
}
