"""Exercise the production picker boundary and desktop launch policy under ASan."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ProcessLaunchTests(unittest.TestCase):
    def compile_and_run(self, source, harness):
        with tempfile.TemporaryDirectory(prefix='xj380-launch-') as directory:
            tmp = Path(directory)
            (tmp / 'xlaunch.h').write_text((ROOT / 'user/xapi/include/xlaunch.h').read_text())
            (tmp / 'production.inc').write_text(source)
            binary = tmp / 'test'
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                            '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-I', str(tmp),
                            str(ROOT / 'tests' / harness), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, 'UBSAN_OPTIONS': 'halt_on_error=1',
                                'ASAN_OPTIONS': 'detect_leaks=0'})

    def test_private_picker_channel(self):
        source = (ROOT / 'special/xtui.cpp').read_text()
        start = source.index('uint64_t do_xapi_FileDialog(')
        end = source.index('\nextern int clock_hour_offset;', start)
        self.compile_and_run(source[start:end], 'file_dialog_harness.cpp')

    def test_component_and_functional_launches(self):
        source = (ROOT / 'user/xapi/launch.cpp').read_text()
        self.compile_and_run(re.sub(r'^#include.*$', '', source, flags=re.M), 'process_launch_harness.cpp')

    def test_pipe_allocation_and_ownership(self):
        source = (ROOT / 'OpenXJ380/driver/fs/vfs/pipefs.cpp').read_text()
        pair = source[source.index('int pipefs_create_pair('):source.index('// A detached wake list')]
        close = source[source.index('bool pipefs_close('):source.index('int pipefs_poll(')]
        self.compile_and_run(pair + close, 'pipe_pair_harness.cpp')


if __name__ == '__main__':
    unittest.main()
