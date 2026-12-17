"""Exercise native pointer leases with the production controller and raw queue."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_graphics_input_queue import LOCK_ADAPTER

ROOT = Path(__file__).resolve().parents[1]


class NativePointerCaptureTests(unittest.TestCase):
    def test_public_capture_and_control_headers_match(self):
        for name in ('xpointer_capture.h', 'xwindow_control.h'):
            self.assertEqual((ROOT / 'include' / name).read_bytes(),
                             (ROOT / 'user/xapi/include' / name).read_bytes())

    def test_real_controller_queue_lifetimes_and_failed_delivery(self):
        with tempfile.TemporaryDirectory(prefix='xj380-native-pointer-') as directory:
            work = Path(directory)
            (work / 'graphics/window').mkdir(parents=True)
            (work / 'cpu').mkdir()
            (work / 'ps2').mkdir()
            (work / 'syscall').mkdir()
            (work / 'cpu/lock.h').write_text(LOCK_ADAPTER)
            (work / 'fixture.h').write_bytes((ROOT / 'tests/native_pointer_capture_fixture.h').read_bytes())
            for name in ('graphics/window/window.h', 'graphics/permissions.h', 'ps2/mouse.h',
                         'syscall/message_queue.h'):
                (work / name).write_text('#pragma once\n#include <fixture.h>\n')
            for name in ('graphics/pointer_capture.h', 'graphics/raw_input.h',
                         'xpointer_capture.h', 'xwindow_control.h'):
                (work / name).write_bytes((ROOT / 'include' / name).read_bytes())
            binary = work / 'capture'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-O1', '-g', '-pthread',
                            '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            '-fno-omit-frame-pointer', '-fno-pie', '-no-pie', '-I', str(work),
                            '-idirafter', str(ROOT / 'include'),
                            str(ROOT / 'graphics/raw_input.cpp'), str(ROOT / 'graphics/pointer_capture.cpp'),
                            str(ROOT / 'tests/native_pointer_capture_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0',
                                'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
