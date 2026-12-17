# SPDX-License-Identifier: Apache-2.0
"""Execute the shared hotplug worker with bounded scheduler adapters."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def worker(source):
    start = source.index('static void usb_hotplug_worker(')
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class UsbHotplugWorkerTests(unittest.TestCase):
    def test_scan_cadence_sleeps_in_shared_worker(self):
        production = []
        for namespace, filename in (
            ('shared', 'OpenXJ380/kmod/xhci/usb_core.cpp'),
        ):
            production.append('namespace ' + namespace + ' {\n' + worker((ROOT / filename).read_text()) + '\n}')
        program = r'''
#include <cassert>
#include <cstdint>
struct StopWorker {};
static unsigned scans, sleeps;
static bool scan_pending;
static void usb_scan_all_hubs()
{
    // Each scan must be followed by a scheduler sleep before the next scan.
    assert(!scan_pending && scans == sleeps);
    ++scans;
    scan_pending = true;
}
static void scheduler_sleep_ns(uint64_t nanoseconds)
{
    assert(scan_pending && nanoseconds == 20000000ULL);
    scan_pending = false;
    if (++sleeps == 3) throw StopWorker{};
}
''' + '\n'.join(production) + r'''
int main()
{
    void (*workers[])(void *) = {shared::usb_hotplug_worker};
    for (auto run : workers)
    {
        scans = sleeps = 0;
        scan_pending = false;
        try { run(nullptr); }
        catch (const StopWorker &) {}
        assert(scans == 3 && sleeps == 3 && !scan_pending);
    }
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-usb-worker-') as temporary:
            work = Path(temporary)
            source = work / 'worker.cpp'
            source.write_text(program)
            binary = work / 'worker'
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=5)


if __name__ == '__main__':
    unittest.main()
