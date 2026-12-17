"""Protect the native float formatting used by litehtml's font cache keys."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class TextFloatTests(unittest.TestCase):
    def test_fixed_decimal_matches_host_and_preserves_font_sizes(self):
        with tempfile.TemporaryDirectory(prefix="xj380-text-float-") as directory:
            work = Path(directory)
            flags = ["-O1", "-g", "-fno-pie", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                     "-ffunction-sections", "-fdata-sections", "-fvisibility=hidden", "-fno-builtin"]
            runtime = work / "krlibc.o"
            command = [os.environ.get("CXX", "g++"), "-std=c++11", *flags, "-ffreestanding", "-fshort-wchar",
                       "-nostdinc", "-I", str(ROOT / "user/xapi/include"), "-I", str(ROOT / "user/include"),
                       "-I", str(ROOT / "include"), "-Dsnprintf=xapi_text_snprintf", "-Dvsnprintf=xapi_text_vsnprintf",
                       "-c", str(ROOT / "user/xapi/krlibc.cpp"), "-o", str(runtime)]
            build = subprocess.run(command, capture_output=True, text=True, timeout=60)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            harness = work / "probe.cpp"
            harness.write_text(r'''
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <set>
#include <string>
#include <vector>
extern "C" int xapi_text_snprintf(char *, std::size_t, const char *, ...);
extern "C" int xapi_text_vsnprintf(char *, std::size_t, const char *, va_list);

static void compare(const char *format, double value)
{
    for (const std::size_t capacity : {0U, 1U, 3U, 12U, 1600U})
    {
        char actual[1600], expected[1600];
        std::memset(actual, 0x5a, sizeof(actual));
        std::memset(expected, 0x5a, sizeof(expected));
        const int a = xapi_text_snprintf(actual, capacity, format, value);
        const int b = std::snprintf(expected, capacity, format, value);
        if (a != b || std::memcmp(actual, expected, sizeof(actual)))
        {
            std::fprintf(stderr, "format=%s bits=%a capacity=%zu result=%d/%d actual=%.*s expected=%.*s\n",
                         format, value, capacity, a, b, (int)capacity, actual, (int)capacity, expected);
            std::abort();
        }
    }
}

static int via_va_list(char *buffer, std::size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    const int result = xapi_text_vsnprintf(buffer, size, format, args);
    va_end(args);
    return result;
}

int main()
{
    const std::vector<double> values {0.0, -0.0, 1.0, 1.25, 2.5, 3.5, 9.99995, -0.9999995, 123456.125,
        std::numeric_limits<double>::max(), std::numeric_limits<double>::min(),
        std::numeric_limits<double>::denorm_min(), std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()};
    for (const auto value : values)
        for (const char *format : {"%f", "%F", "%.0f", "%.2f", "%+.6f", "%020.4f", "%-20.4f",
                                   "%#.0f", "%.18f", "%.324f", "%.1100f"}) compare(format, value);
    std::uint64_t bits = 0x123456789abcdef0ULL;
    for (unsigned i = 0; i < 128; ++i)
    {
        bits = bits * 6364136223846793005ULL + 1;
        double value;
        std::memcpy(&value, &bits, sizeof(value));
        compare("%+.6f", value);
        compare("%.18f", value);
    }
    std::set<std::string> keys;
    for (const float size : {8.0f, 16.0f, 24.0f, 36.0f})
    {
        char key[64];
        const auto length = xapi_text_snprintf(key, sizeof(key), "%f", static_cast<double>(size));
        assert(length > 0 && std::string(key) == std::to_string(size));
        keys.insert(key);
    }
    assert(keys.size() == 4);
    char actual[64], expected[64];
    const int a = via_va_list(actual, sizeof(actual), "%s %.*f %d", "font", 3, 24.125, 7);
    const int b = std::snprintf(expected, sizeof(expected), "%s %.*f %d", "font", 3, 24.125, 7);
    assert(a == b && std::strcmp(actual, expected) == 0);
    assert(xapi_text_snprintf(nullptr, 0, "%.2000000000f", 1.0) == 2000000002);
}
''')
            executable = work / "probe"
            command = [os.environ.get("CXX", "g++"), "-std=c++17", *flags, "-no-pie", str(harness),
                       str(runtime), "-Wl,--gc-sections", "-o", str(executable)]
            build = subprocess.run(command, capture_output=True, text=True, timeout=60)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=30,
                                 env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                      "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
