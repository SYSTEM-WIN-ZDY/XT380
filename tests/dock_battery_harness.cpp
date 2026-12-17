#include "../user/dock/battery_status.h"
#include "../include/user/dock_settings.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/types.h>

using UINT32 = uint32_t;
using UINT64 = uint64_t;
static unsigned g_handle = 1;
static UINT64 g_width = 1280;
static DockBatteryStatus g_battery;
static UINT32 pixels[24][1280];
static unsigned questions, stats_calls, clock_calls;
static int last_battery_x;

#include "constants.inc"

static void xapi_DrawRect(unsigned, int x1, int y1, int x2, int y2, UINT32 color, bool)
{
    assert(x1 >= 0 && x2 >= x1 && x2 < (int)g_width && y1 >= 0 && y2 >= y1 && y2 < 24);
    for (int y = y1; y <= y2; ++y)
        for (int x = x1; x <= x2; ++x) pixels[y][x] = color;
}

static void xtext_draw_ui_row(unsigned, int, int, int, char *text, int, UINT32)
{
    assert(!strcmp(text, "?"));
    ++questions;
}

static void draw_system_stats() { ++stats_calls; }
static void draw_time() { ++clock_calls; }

#include "painting.inc"

static std::string supplied;
static bool read_error;
static unsigned closes;
static int test_open(const char *path, int flags)
{
    assert(!strcmp(path, "/proc/power_supply") && flags == O_RDONLY);
    return supplied.empty() ? -1 : 42;
}
static ssize_t test_read(int fd, void *data, size_t capacity)
{
    assert(fd == 42);
    if (read_error) return -1;
    size_t count = std::min(capacity, supplied.size());
    memcpy(data, supplied.data(), count);
    return (ssize_t)count;
}
static void test_close(int fd) { assert(fd == 42); ++closes; }

#include "sampling.inc"

static std::string status(bool present, bool valid, int percent)
{
    return "version=1\nstate=ready\npresent=" + std::to_string(present) + "\nvalid=" + std::to_string(valid) +
           "\ncapacity_percent=" + std::to_string(percent) + "\nupdated_ns=123456789012345\n";
}

int main()
{
    assert(!sample_battery_status() && !g_battery.present);
    for (unsigned percent : {0, 1, 10, 11, 20, 21, 99, 100})
    {
        supplied = status(true, true, (int)percent);
        sample_battery_status();
        assert(g_battery.present && g_battery.valid && g_battery.percent == percent);
        assert(!g_battery.charging);
        DockBatteryLevel expected = percent > 20 ? DOCK_BATTERY_GREEN :
                                    percent > 10 ? DOCK_BATTERY_ORANGE : DOCK_BATTERY_RED;
        assert(dock_battery_level(g_battery) == expected);
        memset(pixels, 0, sizeof(pixels));
        draw_battery(100);
        UINT32 color = percent > 20 ? USAGE_GREEN : percent > 10 ? USAGE_ORANGE : USAGE_RED;
        int fill = (int)((percent * 20 + 50) / 100);
        if (percent && !fill) fill = 1;
        for (int x = 101; x <= 120; ++x)
            assert(pixels[8][x] == (x <= 100 + fill ? color : USAGE_BACKGROUND));
        assert(pixels[6][100] == (percent ? BLACK : USAGE_RED));
        assert(pixels[10][123] == (percent ? BLACK : USAGE_RED));
        assert(!questions);
    }

    const std::string discharging = status(true, true, 55) + "charging=0\ndischarging=1\n";
    const std::string charging = status(true, true, 55) + "charging=1\ndischarging=0\n";
    for (bool hardware : {false, true})
    {
        g_settings.show_hardware_usage = hardware;
        int x = battery_x1();
        supplied = charging;
        assert(!sample_battery_status() && g_battery.charging && g_battery.percent == 55);
        draw_topbar_status();
        assert(pixels[8][x + 12] == BLACK && pixels[15][x + 9] == BLACK);
        assert(pixels[12][x + 8] == BLACK && pixels[12][x + 13] == BLACK);
        assert(pixels[12][x + 7] == USAGE_GREEN && pixels[12][x + 14] == USAGE_BACKGROUND);

        supplied = discharging;
        assert(!sample_battery_status() && !g_battery.charging && g_battery.percent == 55);
        draw_topbar_status();
        assert(pixels[8][x + 12] == USAGE_BACKGROUND && pixels[15][x + 9] == USAGE_GREEN);
        assert(pixels[12][x + 8] == USAGE_GREEN && pixels[12][x + 13] == USAGE_BACKGROUND);
    }

    DockBatteryStatus parsed{};
    for (const std::string &malformed : {
             std::string(""), status(true, true, -1), status(false, true, 10), status(true, true, 101),
             status(true, false, 0), std::string("version=2\npresent=1\nvalid=1\ncapacity_percent=10\n"),
             status(true, true, 10) + "present=0\n",
             std::string("version=1\npresent=1\nvalid=1\ncapacity_percent=1x\n"),
             std::string("version=1\npresent=1\nvalid=1\ncapacity_percent=10"),
             std::string("version=1\npresent=1\nvalid=1\ncapacity_percent=999999999999999999999999\n")})
        assert(!dock_parse_battery_status(malformed.c_str(), &parsed));
    for (const char *fields : {"discharging=1\n", "charging=2\n", "charging=1x\n", "charging=1\ncharging=0\n"})
    {
        supplied = status(true, true, 55) + fields;
        assert(dock_parse_battery_status(supplied.c_str(), &parsed) && parsed.valid && !parsed.charging);
    }
    supplied = status(true, false, -1) + "charging=1\n";
    sample_battery_status();
    assert(g_battery.present && !g_battery.valid && !g_battery.charging);
    draw_battery(100);
    assert(questions == 1 && dock_battery_level(g_battery) == DOCK_BATTERY_UNKNOWN);
    supplied.clear();
    assert(!sample_battery_status() && g_battery.present && !g_battery.valid);
    supplied = status(true, true, 50) + "charging=1\n";
    assert(!sample_battery_status() && g_battery.charging);
    read_error = true;
    assert(!sample_battery_status() && !g_battery.valid && !g_battery.charging);
    read_error = false;
    assert(!sample_battery_status() && g_battery.valid && closes);

    int right = system_stats_x2();
    int clock = clock_x1();
    assert(system_stats_width() == 90 && system_stats_x1() == right - 90);
    for (bool hardware : {false, true})
        for (bool present : {false, true})
        {
            g_settings.show_hardware_usage = hardware;
            g_battery.present = present;
            int expected_width = (hardware ? 56 : 0) + (present ? 24 + (hardware ? 10 : 0) : 0);
            assert(system_stats_width() == expected_width);
            assert(clock_x1() == clock && system_stats_x2() == right);
            unsigned before = stats_calls;
            memset(pixels, 0, sizeof(pixels));
            draw_topbar_status();
            assert(stats_calls == before + hardware);
            last_battery_x = right - (hardware ? 90 : 24);
            if (present) assert(pixels[6][last_battery_x] == BLACK);
        }
    supplied = status(false, false, -1) + "charging=1\n";
    g_battery.present = true;
    assert(sample_battery_status() && !g_battery.present && !g_battery.charging);
    for (unsigned width : {320, 640, 800, 1280})
    {
        g_width = width;
        g_settings.show_hardware_usage = true;
        g_battery = {true, true, 21, false};
        draw_topbar_status();
        assert(system_stats_x1() >= topbar_x1() + 32);
    }
    g_settings.show_hardware_usage = false;
    g_battery.present = false;
    for (uint8_t alpha : {0, 96, 255})
    {
        g_settings.shortcut_bar_alpha = alpha;
        draw_topbar_status();
        assert(pixels[0][topbar_x2() - 1] == (0xffffff00U | alpha));
    }
    puts("Dock battery PASS: protocol, exact thresholds, proportional fill, charging bolt, unknown/absent state "
         "and clock-anchored layout");
}
