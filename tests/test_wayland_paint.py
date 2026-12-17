"""Exercise the shared Wayland/Xwayland CPU presentation path during resize."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_graphics_mouse_input import function_source


ROOT = Path(__file__).resolve().parents[1]


class WaylandPaintTests(unittest.TestCase):
    def test_software_pixel_conversion_and_lifetime(self):
        with tempfile.TemporaryDirectory(prefix="xj380-wayland-pixels-") as directory:
            binary = Path(directory) / "pixels"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++11", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", str(ROOT / "tests/wayland_software_pixels_harness.cpp"),
                            "-o", str(binary)], check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=15)

    def test_stale_paints_are_dropped_without_disconnect_or_false_presentation(self):
        source = (ROOT / "user/wayland/main.cpp").read_text()
        present = function_source(source, "bool present(void *context,")
        # Compile the actual paint transaction and its serial diagnostics. The
        # kernel's size and generation guards are exercised by test_window_paint.
        transaction = present[present.index("static_assert(sizeof(XCOLORA)"):]
        harness = r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "user/wayland/software_pixels.h"

using INT64 = int64_t;
using HDLE = uint64_t;
using XCOLORA = uint32_t;
static native_wayland::SoftwarePixels software_pixels;
static INT64 begin_result, end_result;
static unsigned writes, commits;
static bool presented;
static INT64 xapi_BeginPaint(HDLE, unsigned, unsigned) { return begin_result; }
static void xapi_WriteBufferA(HDLE, int, int, unsigned, unsigned, void *) { ++writes; }
static INT64 xapi_EndPaint(HDLE, HDLE) { ++commits; return end_result; }
static void serial(const char *message) { presented = strstr(message, "presented=1") != nullptr; }

static bool submit()
{
    struct Window { HDLE handle; unsigned frame_count; } native{1, 0}, *window = &native;
    const unsigned surface = 7, width = 1, height = 1;
    xjwayland::Frame frame{};
    frame.width = frame.height = frame.content_width = frame.content_height = frame.scale = 1;
    frame.stride = 4;
    const uint8_t frame_pixels[4] = {};
    void *snapshot = nullptr;
""" + transaction + r"""

int main()
{
    begin_result = -EAGAIN;
    presented = true;
    assert(submit() && !presented && !writes && !commits);
    begin_result = 123;
    end_result = -EAGAIN;
    presented = true;
    assert(submit() && !presented && writes == 1 && commits == 1);
    end_result = 0;
    assert(submit() && presented && writes == 2 && commits == 2);
    end_result = -EIO;
    assert(!submit() && !presented);
    begin_result = -EBADF;
    assert(!submit() && !presented && writes == 3 && commits == 3);
    software_pixels.reset();
}
"""
        with tempfile.TemporaryDirectory(prefix="xj380-wayland-paint-") as directory:
            binary = Path(directory) / "paint"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT), "-x", "c++", "-", "-o", str(binary)],
                           input=harness, text=True, check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
