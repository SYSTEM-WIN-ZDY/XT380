// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using spin_t = std::mutex;
#define SPIN_INIT {}
void spin_lock(spin_t *lock) { lock->lock(); }
void spin_unlock(spin_t *lock) { lock->unlock(); }

struct ClockTime { int64_t seconds; };
static constexpr uint64_t second = 1000000000ULL;
static constexpr uint64_t utc_epoch = 1794916800ULL;
static std::atomic<uint64_t> counter{990000000};
static std::atomic<unsigned> rtc_reads{0};
static std::atomic<unsigned> sampled_offset{99};
static bool advancing;

void time_read_offset(ClockTime *time, int offset)
{
    sampled_offset = offset;
    ++rtc_reads;
    time->seconds = utc_epoch + offset * 3600;
    std::this_thread::yield(); // Let first readers race while CMOS I/O is slow.
}

void time_read(ClockTime *time) { time_read_offset(time, 8); }
int64_t mktime(ClockTime *time) { return time->seconds; }
uint64_t nanoTime() { return advancing ? counter.fetch_add(10000) : counter.load(); }

#define tm ClockTime
#include "realtime_production.inc"
#undef tm

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "phase"))
    {
        uint64_t first = realtime_ns();
        counter = 1005000000;
        uint64_t next = realtime_ns();
        assert(next >= first && next - first == 15000000);
        counter = 3005000000;
        assert(realtime_ns() - next == 2 * second);
        assert(rtc_reads == 1); // Regular reads must not keep sampling slow CMOS.
    }
    else if (!strcmp(argv[1], "utc"))
    {
        assert(realtime_ns() == utc_epoch * second);
        assert(sampled_offset == 0); // Native desktop timezone is display-only.
    }
    else if (!strcmp(argv[1], "no-clock"))
    {
        counter = 0;
        assert(realtime_ns() == utc_epoch * second);
        counter = 500000000;
        assert(realtime_ns() == utc_epoch * second);
        counter = 1500000000;
        assert(realtime_ns() == (utc_epoch + 1) * second);
    }
    else if (!strcmp(argv[1], "race"))
    {
        advancing = true;
        std::atomic<bool> start{false};
        std::vector<std::thread> readers;
        for (unsigned cpu = 0; cpu < 4; ++cpu)
        {
            readers.emplace_back([&]
            {
                while (!start.load()) std::this_thread::yield();
                uint64_t previous = 0;
                for (unsigned i = 0; i < 20000; ++i)
                {
                    uint64_t now = realtime_ns();
                    assert(now >= utc_epoch * second && now >= previous);
                    previous = now;
                }
            });
        }
        start = true;
        for (auto &reader : readers) reader.join();
        assert(rtc_reads <= 4);
    }
    else assert(false);
    puts("realtime clock passed");
}
