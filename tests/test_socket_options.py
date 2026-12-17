"""Exercise option delivery, user copies, legacy providers and TCP/IP locking."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class SocketOptionTests(unittest.TestCase):
    def test_provider_extension_user_copy_and_pcb_options(self):
        with tempfile.TemporaryDirectory(prefix='xj380-socket-options-') as temporary:
            work = Path(temporary)
            module = (ROOT / 'OpenXJ380/kmod/netserver/netserver.cpp').read_text()
            vfs = (ROOT / 'OpenXJ380/driver/fs/vfs/socketfs.cpp').read_text()
            syscalls = (ROOT / 'OpenXJ380/kernel/syscall/sys.cpp').read_text()
            sources = [(module, 'static int xj380_provider_setsockopt('),
                       (vfs, 'int socket_provider_register_with_options('),
                       (vfs, 'int socket_provider_register('),
                       (vfs, 'static socket_setsockopt_fn socketfs_snapshot_setter('),
                       (vfs, 'int socket_unix_setsockopt('),
                       (vfs, 'int socket_setsockopt('), (syscalls, 'sys_(setsockopt,')]
            (work / 'socket_options.inc').write_text('\n'.join(function(source, marker) for source, marker in sources))
            binary = work / 'socket_options'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-O1', '-g', '-Wall', '-Wextra',
                            '-Werror', '-fsanitize=address,undefined', '-I', str(work),
                            str(ROOT / 'tests/socket_options_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
