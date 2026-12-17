"""Exercise the production read-only link/address/route protocol against Linux UAPI layouts."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class RouteNetlinkTests(unittest.TestCase):
    def test_linux_dumps_errors_bounded_queue_and_concurrent_users(self):
        source = (ROOT / 'OpenXJ380/driver/fs/vfs/rtnetlink.cpp').read_text()
        header = (ROOT / 'OpenXJ380/include/net/socket.h').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-route-netlink-') as temporary:
            work = Path(temporary)
            (work / 'route_production.inc').write_text(re.sub(r'^#(?:include|define).*\n', '', source, flags=re.M))
            types = []
            for name in ('socket_ifreq', 'socket_netinfo', 'socket_ipv4_config', 'socket_provider'):
                start = header.index('typedef struct ' + name + ' {')
                end = header.index('} ' + name + '_t;', start) + len('} ' + name + '_t;')
                types.append(header[start:end])
            (work / 'provider.inc').write_text('\n'.join(types))
            socket_source = (ROOT / 'OpenXJ380/driver/fs/vfs/socketfs.cpp').read_text()
            syscall_source = (ROOT / 'OpenXJ380/kernel/syscall/sys.cpp').read_text()
            (work / 'interface_ioctl.inc').write_text('\n'.join(
                function(socket_source, marker)
                for marker in ('static bool socketfs_accessible(', 'static errno_t socketfs_ioctl(')))
            for marker in ('static size_t ioctl_arg_size(', 'static bool ioctl_reads_user(',
                           'static bool ioctl_writes_user('):
                handler = function(syscall_source, marker)
                self.assertIn('case SIOCGIFNAME:', handler)
                self.assertIn('case SIOCGIFINDEX:', handler)
            binary = work / 'route'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=gnu++17', '-pthread', '-O1', '-g',
                            '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I', str(work),
                            str(ROOT / 'tests/rtnetlink_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=45)


if __name__ == '__main__':
    unittest.main()
