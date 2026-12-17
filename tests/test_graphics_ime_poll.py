"""Exercise optional IME polling without blocking the input owner on a window."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ImePollTests(unittest.TestCase):
    def test_contention_defers_focus_delivery_and_panel_without_losing_work(self):
        source = (ROOT / 'graphics/ime.cpp').read_text()
        begin = source.index('void graphics_ime_poll()')
        end = source.index('// The graphics worker', begin)
        production = source[begin:end]
        control = production.replace('if (!window_lifetime_try_lock()) return;', 'window_lifetime_lock();')
        adapter = r'''
#include <cassert>
#include <cstdint>
static void *sht_img = reinterpret_cast<void *>(1), *xwmii = sht_img;
static struct { unsigned sht_now; } ms_dec{1};
static bool busy, held;
static unsigned attempts, blocking_waits, services, clipboard, focus, deliveries, panels, pending;
static void clipboard_expire() { assert(!held); ++clipboard; }
static void ime_service() { assert(!held); ++services; }
[[maybe_unused]] static bool window_lifetime_try_lock() {
    ++attempts; if (busy) return false; assert(!held); held = true; return true;
}
[[maybe_unused]] static void window_lifetime_lock() { if (busy) ++blocking_waits; held = true; }
static void window_lifetime_unlock() { assert(held); held = false; }
static void dropdown_check_focus(unsigned value) { assert(held && value == ms_dec.sht_now); }
static void synchronize_focus() { assert(held); focus = ms_dec.sht_now; }
static void deliver_ready() { assert(held); deliveries += pending; pending = 0; }
static void render_panel() { assert(held); ++panels; }
'''
        checks = r'''
int main() {
    busy = true; pending = 2;
    for (unsigned i = 0; i < 100; ++i) graphics_ime_poll();
    assert(!blocking_waits && !held && !focus && !deliveries && !panels && pending == 2);
    assert(services == 100 && clipboard == 100);
    // The old target may disappear while its owner finishes. Retry must resolve
    // current focus rather than retain a pointer from a failed acquisition.
    ms_dec.sht_now = 2; busy = false;
    graphics_ime_poll();
    assert(focus == 2 && deliveries == 2 && panels == 1 && !held && !pending);
    graphics_ime_poll();
    assert(deliveries == 2 && panels == 2 && !held);
    sht_img = nullptr;
    graphics_ime_poll();
    assert(services == 102 && attempts == 102);
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-ime-poll-') as directory:
            work = Path(directory)
            for name, body in [('candidate', production), ('blocking-control', control)]:
                cpp, binary = work / (name + '.cpp'), work / name
                cpp.write_text(adapter + body + checks)
                subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                                '-fsanitize=address,undefined', '-fno-pie', '-no-pie', str(cpp),
                                '-o', str(binary)], check=True, timeout=30)
                result = subprocess.run([str(binary)], timeout=10, capture_output=True, text=True,
                                        env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1',
                                             'UBSAN_OPTIONS': 'halt_on_error=1'})
                if name == 'candidate':
                    self.assertEqual(result.returncode, 0, result.stderr)
                else:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn('blocking_waits', result.stderr)


if __name__ == '__main__':
    unittest.main()
