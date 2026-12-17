"""Exercise zero-length writes and ext4 write batching through the real syscalls."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class ZeroWriteTests(unittest.TestCase):
    def test_zero_scalar_and_vector_writes_regular_socket_and_faults(self):
        source = (ROOT / 'OpenXJ380/kernel/syscall/sys.cpp').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-zero-write-') as temporary:
            work = Path(temporary)
            limits = [line for line in source.splitlines() if line.startswith('static constexpr size_t USER_IO')]
            (work / 'zero_write_limits.inc').write_text('\n'.join(limits) + '\n')
            markers = ['static uint8_t *allocate_user_io_bounce(', 'static int64_t write_from_user_buffer(',
                       'sys_(write,', 'sys_(writev,', 'sys_(pwrite,']
            (work / 'zero_write.inc').write_text('\n'.join(function(source, marker) for marker in markers))
            binary = work / 'zero_write'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-O1', '-g', '-Wall', '-Wextra',
                            '-Werror', '-fsanitize=address,undefined', '-I', str(work),
                            str(ROOT / 'tests/zero_write_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
