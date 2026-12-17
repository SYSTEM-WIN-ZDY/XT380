"""Run production access handlers with ordinary and explicitly enabled tracing."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class LinuxTraceTests(unittest.TestCase):
    def test_completion_queries_do_not_write_to_uart_by_default(self):
        source = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
        markers = ("static bool linux_desktop_sandbox_trace(", "static bool busybox_debug_current_linux_abi()",
                   "sys_(access,", "sys_(faccessat)", "sys_(faccessat2)")
        production = "\n".join(function(source, marker) for marker in markers)
        harness = r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include "user/linux_trace.h"
struct Process { bool linux_abi; const char *name; size_t pid; } process{true, "bash", 42};
struct Task { Process *parent_group; } task{&process};
using tcb_t = Task *;
static Task *current = &task;
static Task *get_current_task() { return current; }
constexpr size_t USER_PATH_MAX = 4096;
constexpr unsigned AT_SYMLINK_NOFOLLOW = 0x100;
static uintptr_t arg0, arg1, arg2, arg3;
static unsigned writes, accesses;
static uint64_t access_result;
static int copy_string_from_user(char **out, const char *in, size_t)
{ *out = strdup(in); return 0; }
static char *vfs_cwd_path_build(const char *path) { return strdup(path); }
static int resolve_user_path_at(int, char *path, char **out) { *out = strdup(path); return 0; }
static uint64_t access_kernel_path(const char *, uint64_t, unsigned = 0)
{ ++accesses; return access_result; }
static void write_serial_fmt(const char *, ...)
{
    assert(CONFIG_TRACE_LINUX_ABI && "path queries blocked on a diagnostic UART");
    ++writes;
}

static bool try_write_serial_fmt(const char *, ...)
{
    assert(false && "ordinary shell access unexpectedly triggered sandbox tracing");
    return false;
}
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
''' + production + r'''
int main()
{
    char path[] = "/usr/bin/bash";
    for (unsigned i = 0; i < 256; ++i)
    {
        access_result = i & 1 ? uint64_t(-EACCES) : 0;
        arg1 = 4;
        assert(sys_access(path) == access_result);
        arg0 = uintptr_t(-100); arg1 = reinterpret_cast<uintptr_t>(path); arg2 = 4; arg3 = 0;
        assert(sys_faccessat() == access_result);
        assert(sys_faccessat2() == access_result);
    }
    assert(accesses == 768 && writes == (CONFIG_TRACE_LINUX_ABI ? accesses : 0));
    char ns_path[] = "/proc/self/ns/pid";
    arg1 = 4;
    assert(sys_access(ns_path) == access_result);
    assert(writes == (CONFIG_TRACE_LINUX_ABI ? accesses : 0));
    current = nullptr;
    assert(!busybox_debug_current_linux_abi());
    current = &task; task.parent_group = nullptr;
    assert(!busybox_debug_current_linux_abi());
    task.parent_group = &process; process.linux_abi = false;
    assert(!busybox_debug_current_linux_abi());
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-linux-trace-") as directory:
            work = Path(directory)
            (work / "probe.cpp").write_text(harness)
            for enabled in (0, 1):
                with self.subTest(trace=enabled):
                    binary = work / ("probe-" + str(enabled))
                    subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-Wall",
                                    "-Wextra", "-Werror", "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                                    "-DCONFIG_TRACE_LINUX_ABI=" + str(enabled),
                                    "-iquote", str(ROOT / "OpenXJ380/include"), str(work / "probe.cpp"),
                                    "-o", str(binary)], check=True)
                    subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
