"""Execute blocking/nonblocking wait4 with exit, disappearance and signal races."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Wait4SleepTests(unittest.TestCase):
    def test_blocked_parent_releases_cpu_and_rechecks_child_state(self):
        source = (ROOT / 'OpenXJ380/kernel/syscall/sys.cpp').read_text()
        begin = source.index('sys_(wait4,')
        first = source.index('{', begin)
        depth, end = 1, first + 1
        while depth:
            depth += (source[end] == '{') - (source[end] == '}')
            end += 1
        with tempfile.TemporaryDirectory(prefix='xj380-wait4-sleep-') as directory:
            work = Path(directory)
            (work / 'wait4_production.inc').write_text(source[begin:end])
            binary = work / 'wait4'
            subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
                            '-fsanitize=address,undefined', '-I', str(work),
                            str(ROOT / 'tests/wait4_sleep_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1',
                                'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
