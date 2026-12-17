#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "special/boot_splash.h"
#include <boot_poll.h>

BootPollHook    boot_poll_hook = nullptr;
static uint64_t clock_ns;
static uint64_t nanoTime()
{
    clock_ns += BootSplash::FrameNs;
    return clock_ns;
}

#include "boot_poll_production.inc"

static constexpr char                Label[] = "Starting...";
static std::array<uint8_t, 128 * 16> glyphs;

struct Screen
{
    static constexpr unsigned Width = 128, Height = 48, Stride = Width + 9, Guard = 32;
    std::vector<uint8_t>      bytes  = std::vector<uint8_t>(Stride * Height * 4 + Guard * 2, 0x35);
    FrameBufferConfig         config = {bytes.data() + Guard, Stride, Width, Height, kRGBR};

    uint8_t *pixel(unsigned x, unsigned y)
    {
        return config.frame_buffer + (y * Stride + x) * 4;
    }

    uint8_t letter(unsigned index)
    {
        return pixel((Width - (sizeof(Label) - 1) * 8) / 2 + index * 8, 16)[0];
    }
};

static void check_bounds_and_formats()
{
    for (PixelFormat format : {kRGBR, kBGRR})
    {
        Screen screen;
        screen.config.pixel_format = format;
        BootSplash splash;
        assert(splash.start(screen.config, 16, glyphs.data(), 0));
        splash.poll(500000000);
        for (unsigned y = 0; y < Screen::Height; ++y)
            for (unsigned x = 0; x < Screen::Stride; ++x)
            {
                uint8_t *pixel = screen.pixel(x, y);
                unsigned left  = (Screen::Width - 88) / 2;
                bool     ink =
                    y >= 16 && y < 32 && x >= left && x < left + 88 && ((x - left) % 8 == 0 || (x - left) % 8 == 7);
                if (ink)
                {
                    assert(pixel[0] == pixel[1] && pixel[1] == pixel[2]);
                    assert(pixel[0] >= 0x78 && pixel[0] <= 0xe8);
                }
                else
                    assert(pixel[0] == 0x35 && pixel[1] == 0x35 && pixel[2] == 0x35);
                assert(pixel[3] == 0x35);
            }
        for (unsigned index = 0; index < Screen::Guard; ++index)
        {
            assert(screen.bytes[index] == 0x35);
            assert(screen.bytes[screen.bytes.size() - 1 - index] == 0x35);
        }
        splash.stop();
    }

    Screen     screen;
    auto       unchanged = screen.bytes;
    BootSplash invalid;
    auto       config   = screen.config;
    config.frame_buffer = nullptr;
    assert(!invalid.start(config, 16, glyphs.data(), 0));
    config                       = screen.config;
    config.horizontal_resolution = 87;
    assert(!invalid.start(config, 16, glyphs.data(), 0));
    config                      = screen.config;
    config.pixels_per_scan_line = 127;
    assert(!invalid.start(config, 16, glyphs.data(), 0));
    assert(!invalid.start(screen.config, -1, glyphs.data(), 0));
    assert(!invalid.start(screen.config, 33, glyphs.data(), 0));
    assert(!invalid.start(screen.config, 16, nullptr, 0));
    invalid.poll(BootSplash::FrameNs);
    invalid.stop();
    assert(screen.bytes == unchanged);
}

static void check_fade_and_timing()
{
    Screen             screen;
    BootSplash         splash;
    constexpr uint64_t started = 10000000000ULL;
    assert(splash.start(screen.config, 16, glyphs.data(), started));
    auto initial = screen.bytes;
    splash.poll(started - 1);
    splash.poll(started + BootSplash::FrameNs - 1);
    assert(screen.bytes == initial);

    unsigned                peaks_seen = 0, previous_peak = 0;
    std::array<uint8_t, 11> previous = {};
    previous.fill(0x78);
    for (uint64_t elapsed = BootSplash::FrameNs; elapsed < BootSplash::CycleNs; elapsed += BootSplash::FrameNs)
    {
        splash.poll(started + elapsed);
        uint8_t  brightest = 0x78;
        unsigned peak      = 0;
        for (unsigned index = 0; index < 11; ++index)
        {
            uint8_t gray   = screen.letter(index);
            int     change = int(gray) - previous[index];
            assert(change >= -32 && change <= 32); // Each letter fades over several frames.
            previous[index] = gray;
            if (gray > brightest)
            {
                brightest = gray;
                peak      = index;
            }
        }
        if (brightest > 0xc0)
        {
            assert(peak >= previous_peak && peak <= previous_peak + 1);
            previous_peak  = peak;
            peaks_seen    |= 1U << peak;
        }
        auto current = screen.bytes;
        splash.poll(started + elapsed - 1); // An older concurrent clock sample must not rewind a frame.
        assert(screen.bytes == current);
    }
    assert(peaks_seen == (1U << 11) - 1);
    splash.poll(started + BootSplash::CycleNs);
    assert(screen.bytes == initial); // The highlight wraps outside the visible text.
    splash.stop();
}

static void check_concurrent_stop()
{
    for (unsigned attempt = 0; attempt < 12; ++attempt)
    {
        Screen     screen;
        BootSplash splash;
        assert(splash.start(screen.config, 16, glyphs.data(), 0));
        std::atomic<uint64_t>    tick{BootSplash::FrameNs};
        std::atomic<unsigned>    polls{0};
        std::atomic<bool>        finish{false};
        std::vector<std::thread> workers;
        for (unsigned cpu = 0; cpu < 4; ++cpu)
            workers.emplace_back([&]() {
                while (!finish.load())
                {
                    splash.poll(tick.fetch_add(BootSplash::FrameNs));
                    polls.fetch_add(1);
                }
            });
        while (polls.load() < 1000)
            std::this_thread::yield();
        splash.stop();
        auto     stopped = screen.bytes;
        unsigned target  = polls.load() + 1000;
        while (polls.load() < target)
            std::this_thread::yield();
        finish.store(true);
        for (auto &worker : workers)
            worker.join();
        splash.poll(UINT64_MAX);
        assert(screen.bytes == stopped); // Includes callbacks that raced the stop.
    }
}

static unsigned hook_calls;
static void     hook(uint64_t now)
{
    assert(now > 0);
    if (++hook_calls == 3) __atomic_store_n(&boot_poll_hook, nullptr, __ATOMIC_RELEASE);
}

static void check_boot_waits()
{
    // Execute the production delay and HPET wait loops with an advancing clock.
    for (unsigned which = 0; which < 3; ++which)
    {
        hook_calls = 0;
        __atomic_store_n(&boot_poll_hook, hook, __ATOMIC_RELEASE);
        if (which == 0) delay_ns(BootSplash::FrameNs * 8);
        if (which == 1) nsleep(BootSplash::FrameNs * 8);
        if (which == 2) boot_poll_idle();
        assert(hook_calls == 3 && boot_poll_hook == nullptr);
        boot_poll(clock_ns);
        assert(hook_calls == 3);
    }
}

int main()
{
    glyphs.fill(0x81); // Fixed first/last columns make padding and glyph boundaries observable.
    check_bounds_and_formats();
    check_fade_and_timing();
    check_concurrent_stop();
    check_boot_waits();
    std::puts("Boot splash: grayscale sweep, timing, bounds, concurrent stop and bootstrap waits PASS");
}
