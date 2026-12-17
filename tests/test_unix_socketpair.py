"""Run actual Unix stream socketpair polling, endpoint close and ownership paths under sanitizers."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class UnixSocketpairTests(unittest.TestCase):
    def test_opposite_end_poll_close_races_and_reclamation(self):
        source = (ROOT / 'OpenXJ380/driver/fs/vfs/unixsock.cpp').read_text()
        header = (ROOT / 'OpenXJ380/include/net/unixsock.h').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-unix-pair-') as temporary:
            work = Path(temporary)
            (work / 'unix_api.inc').write_text(re.sub(r'^#(?:include|pragma).*\n', '', header, flags=re.M))
            (work / 'unix_production.inc').write_text(re.sub(r'^#include.*\n', '', source, flags=re.M))
            socket = (ROOT / 'OpenXJ380/include/net/socket.h').read_text()
            credentials = socket.index('struct socket_peercred\n')
            provider = socket.index('typedef struct socket_provider {')
            provider_end = socket.index('} socket_provider_t;', provider) + len('} socket_provider_t;')
            (work / 'provider.inc').write_text(socket[credentials:socket.index('};', credentials) + 2] +
                                              '\n' + socket[provider:provider_end])
            syscalls = (ROOT / 'OpenXJ380/kernel/syscall/sys.cpp').read_text()
            (work / 'pair_syscall.inc').write_text(function(syscalls, 'sys_(socketpair,'))
            binary = work / 'unix'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=gnu++17', '-pthread', '-O1', '-g',
                            '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-variable',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I', str(work),
                            str(ROOT / 'tests/unix_socketpair_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30)


if __name__ == '__main__':
    unittest.main()
