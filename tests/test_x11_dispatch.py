"""Exercise the Xwayland loop's actual startup, ready, idle and error waits."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_graphics_mouse_input import function_source

ROOT = Path(__file__).resolve().parents[1]


class X11DispatchTests(unittest.TestCase):
    def test_busy_yield_keeps_startup_and_poll_fallback(self):
        source = (ROOT / "user/x11/main.cpp").read_text()
        server = function_source(source, "int run_server(")
        start = server.index("int activity = -1;")
        end = server.index(";", server.index("xapi_Sleep(", start)) + 1
        harness = r"""
#include <cassert>
#include <poll.h>
#include "user/wayland/dispatch_budget.h"
#include "OpenXJ380/user/wayland/server.h"

struct Client
{
    int fd;
    struct { unsigned begin, end; } output;
    xjwayland::FeedResult pending;
};
static Client client{}, wm_client{};
static int control_listener = 9, activity_result, polls, delays, yields;
static native_wayland::DispatchBudget dispatch_budget;
static void xapi_Sleep(int ms)
{
    assert(ms == 4 || ms == 0);
    if (ms) ++delays;
    else ++yields;
}

static int fake_poll(pollfd *channels, unsigned count, int timeout)
{
    assert(count == 3 && timeout == 4);
    assert(channels[0].events == POLLIN && channels[1].events == (POLLIN | POLLOUT));
    assert(channels[2].fd == control_listener && channels[2].events == POLLIN);
    ++polls;
    return activity_result;
}

#define poll fake_poll
""" + source[source.index("constexpr int x11_wait_ms"):source.index("int run_server(")] + r"""
#undef poll
static void dispatch(bool readiness_sent)
{
""" + server[start:end] + r"""
}

int main()
{
    wm_client.output.end = 5;
    client.pending = xjwayland::FeedResult::NeedsInput;
    dispatch(false);
    assert(delays == 1 && !polls && !yields);
    client.pending = xjwayland::FeedResult::Buffered;
    for (int i = 0; i < 16; ++i) dispatch(false);
    assert(delays == 2 && !polls && !yields);
    for (int i = 0; i < 15; ++i) dispatch(true);
    assert(!polls && !yields);
    client.pending = xjwayland::FeedResult::NeedsInput;
    activity_result = 1;
    dispatch(true);
    assert(polls == 1 && yields == 1 && delays == 2);
    for (int i = 0; i < 64; ++i) dispatch(true);
    assert(polls == 65 && yields == 5 && delays == 2);
    activity_result = 0;
    dispatch(true);
    assert(polls == 66 && yields == 5 && delays == 2);
    activity_result = -1;
    dispatch(true);
    assert(polls == 67 && yields == 5 && delays == 3);
}
"""
        with tempfile.TemporaryDirectory(prefix="xj380-x11-dispatch-") as directory:
            binary = Path(directory) / "dispatch"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++11", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT), "-x", "c++", "-", "-o", str(binary)],
                           input=harness, text=True, check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
