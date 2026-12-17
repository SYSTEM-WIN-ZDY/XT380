"""Execute production poll waits with deadlines, signals and descriptor churn."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function
from linux_abi_test_support import without_includes

ROOT = Path(__file__).resolve().parents[1]


class PollWaitTests(unittest.TestCase):
    def test_poll_releases_cpu_without_retaining_descriptors(self):
        source = (ROOT / 'OpenXJ380/kernel/syscall/sys.cpp').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-poll-wait-') as directory:
            work = Path(directory)
            types = (ROOT / 'OpenXJ380/include/fs/vfs/vfs.h').read_text()
            start = types.index('enum {\n    file_none')
            (work / 'fd_types.inc').write_text(types[start:types.index('};', start) + 2])
            (work / 'poll_production.inc').write_text(function(source, 'static bool poll_node_notifies(') +
                                                       '\n' + function(source, 'static uint64_t poll_kernel_fds('))
            waiter = without_includes(ROOT / 'OpenXJ380/kernel/task/poll.cpp')
            (work / 'poll_state.inc').write_text(waiter[:waiter.index('void poll_notify_readiness(')])
            (work / 'poll_waiter.inc').write_text('\n'.join(function(waiter, marker) for marker in (
                'void poll_notify_readiness(', 'void poll_notify_pipe_readiness(', 'void poll_wait_readiness(')))
            (work / 'poll_syscall.inc').write_text(function(source, 'static uint64_t poll_user_fds(') +
                                                   '\n' + function(source, 'sys_(poll,'))
            binary = work / 'poll'
            subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I', str(work),
                            str(ROOT / 'tests/poll_wait_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, 'ASAN_OPTIONS': 'abort_on_error=1:detect_leaks=1',
                                'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
