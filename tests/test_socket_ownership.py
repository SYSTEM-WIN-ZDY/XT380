"""Check actual socket descriptor allocation consumes its implementation exactly once on every failure."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class SocketOwnershipTests(unittest.TestCase):
    def test_partial_allocation_and_install_failures(self):
        source = (ROOT / 'OpenXJ380/driver/fs/vfs/socketfs.cpp').read_text()
        socket = (ROOT / 'OpenXJ380/include/net/socket.h').read_text()
        start = socket.index('typedef struct socket_provider {')
        with tempfile.TemporaryDirectory(prefix='xj380-socket-owner-') as directory:
            work = Path(directory)
            (work / 'provider.inc').write_text(socket[start:socket.index('} socket_provider_t;', start) + len('} socket_provider_t;')])
            (work / 'socket_allocation.inc').write_text(function(source, 'static inline bool socketfs_provider_valid(') + '\n' +
                                                       function(source, 'static errno_t socketfs_del(') + '\n' +
                                                       function(source, 'static int socketfs_publish(') + '\n' +
                                                       function(source, 'int socketfs_alloc_fd_with_provider('))
            binary = work / 'sockets'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=gnu++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I', str(work),
                            str(ROOT / 'tests/socket_ownership_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
