"""Exercise real performance collection/control without privileged locks or a GPU."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class GraphicsPerfTests(unittest.TestCase):
    def test_dispatcher_excludes_foreign_calls_and_finishes_draws(self):
        compiler = shutil.which('g++')
        if not compiler:
            self.skipTest('A host C++ compiler is required')
        text = (ROOT / 'kmod/graphics/graphics.cpp').read_text()
        start = text.index('static bool graphics_syscall(')
        end = text.index('{', start) + 1
        depth = 1
        while depth:
            depth += (text[end] == '{') - (text[end] == '}')
            end += 1
        dispatcher = text[start:end]
        cases = sorted(set(re.findall(r'case (\w+):', dispatcher)))
        calls = set(re.findall(r'(?<![.\w])(\w+)\(', dispatcher))
        excluded = {'graphics_syscall', 'if', 'while', 'switch', 'uint64_t',
                    'performance', 'paint_call', 'lifetime'}
        stubs = '\n'.join('template<class... Args> static uint64_t ' + name +
                          '(Args...) { return 0; }' for name in sorted(calls - excluded))
        with tempfile.TemporaryDirectory(prefix='xj380-gfx-dispatch-perf-') as directory:
            work = Path(directory)
            (work / 'cpu').mkdir()
            (work / 'cpu/lock.h').write_text('''#pragma once
#include <cassert>
inline unsigned perf_spin_depth;
struct spin_t {};
#define SPIN_INIT {}
inline void spin_lock(spin_t *) { assert(!perf_spin_depth); ++perf_spin_depth; }
inline void spin_unlock(spin_t *) { assert(perf_spin_depth == 1); --perf_spin_depth; }
''')
            (work / 'dispatcher.cpp').write_text('''#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cpu/lock.h>
#include <graphics/gpu_platform.h>
#include <graphics/perf.h>
#define CONFIG_KERNEL_DEBUG_GRAPHICS_SYSCALL_TIMING 0
static bool winRD_lock = true, invalid_window;
struct XApiNotificationRequest;
struct X64_REGS { uint64_t rax{}, rdi{}, rsi{}, rdx{}, r10{}, r8{}, r9{}; };
struct WindowPaintCall {
    bool valid;
    void *state{};
    WindowPaintCall(uint64_t, uint64_t) : valid(!invalid_window) {}
};
struct WindowLifetimeGuard { explicit WindowLifetimeGuard(bool) {} };
extern "C" uint64_t gpu_now_ns() { assert(!perf_spin_depth); static uint64_t now; return ++now; }
enum { ''' + ', '.join(cases) + ' };\n' + stubs + '\n' + dispatcher + '''
int main()
{
    assert(graphics_perf_start(0));
    X64_REGS regs{};
    for (uint64_t number = 100000; number < 100100; ++number)
        assert(!graphics_syscall(number, &regs));
    assert(!graphics_syscall(XAPI_DRAW_RECT_FILL, nullptr));
    GraphicsPerfSnapshot data{};
    graphics_perf_snapshot(&data);
    assert(!data.stages[GFXPERF_APP_CALL].started && !data.stages[GFXPERF_APP_CALL].count);
    assert(graphics_syscall(XAPI_DRAW_RECT_FILL, &regs));
    graphics_perf_snapshot(&data);
    assert(data.stages[GFXPERF_APP_CALL].started == 1 && data.stages[GFXPERF_APP_CALL].count == 1);
    assert(!data.stages[GFXPERF_APP_CALL].failures);
    invalid_window = true;
    assert(graphics_syscall(XAPI_DRAW_RECT_FILL, &regs) && regs.rax == uint64_t(-EBADF));
    graphics_perf_snapshot(&data);
    assert(data.stages[GFXPERF_APP_CALL].started == 2 && data.stages[GFXPERF_APP_CALL].count == 2);
    assert(data.stages[GFXPERF_APP_CALL].failures == 1);
    assert(graphics_perf_stop(0));
}
''')
            binary = work / 'dispatcher'
            subprocess.run([
                compiler, '-std=c++17', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
                '-I', str(work), '-idirafter', str(ROOT / 'include'),
                str(work / 'dispatcher.cpp'), str(ROOT / 'graphics/perf.cpp'), '-o', str(binary),
            ], check=True, timeout=60)
            subprocess.run([binary], check=True, timeout=30, env={
                **os.environ, 'ASAN_OPTIONS': 'detect_leaks=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_sessions_histograms_concurrency_and_device(self):
        compiler = shutil.which('g++')
        if not compiler:
            self.skipTest('A host C++ compiler is required')
        with tempfile.TemporaryDirectory(prefix='xj380-gfxperf-') as directory:
            work = Path(directory)
            (work / 'cpu').mkdir()
            (work / 'cpu/lock.h').write_text('''#pragma once
#include <cassert>
#include <mutex>
inline thread_local unsigned perf_spin_depth;
struct spin_t { std::mutex mutex; };
#define SPIN_INIT {}
inline void spin_lock(spin_t *lock) { assert(!perf_spin_depth); lock->mutex.lock(); ++perf_spin_depth; }
inline void spin_unlock(spin_t *lock) { assert(perf_spin_depth == 1); --perf_spin_depth; lock->mutex.unlock(); }
''')
            (work / 'device.h').write_text('''#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <graphics/gpu_platform.h>
#define VFS_STATUS_FAILED (-1)
enum { DEVICE_STREAM };
struct device_t {
size_t (*read)(int, uint8_t *, size_t, size_t);
size_t (*write)(int, uint8_t *, size_t, size_t);
unsigned flag, type;
uint64_t size, max_size, sector_size;
char drive_name[50];
};
int regist_device(const char *, device_t);
''')
            (work / 'task').mkdir()
            (work / 'task/pcb.h').write_text('''#pragma once
#include <cstdint>
struct TestProcess { uint64_t pid; };
struct TestTask { TestProcess *parent_group; };
TestTask *get_current_task();
''')
            binary = work / 'perf'
            subprocess.run([
                compiler, '-std=c++17', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
                '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
                '-I', str(work), '-idirafter', str(ROOT / 'include'),
                str(ROOT / 'tests/graphics_perf_harness.cpp'),
                str(ROOT / 'graphics/perf.cpp'), str(ROOT / 'graphics/perf_device.cpp'), '-o', str(binary),
            ], check=True, timeout=60)
            subprocess.run([binary], check=True, timeout=30, env={
                **os.environ, 'ASAN_OPTIONS': 'detect_leaks=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
