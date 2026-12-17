"""Execute production Linux mkdir and single-component VFS creation under sanitizers."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class PosixMkdirTests(unittest.TestCase):
    def test_leaf_creation_permissions_modes_faults_and_parallel_siblings(self):
        vfs = (ROOT / 'OpenXJ380/driver/fs/vfs/vfs.cpp').read_text()
        syscalls = (ROOT / 'OpenXJ380/kernel/syscall/sys.cpp').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-posix-mkdir-') as temporary:
            work = Path(temporary)
            (work / 'vfs_mkdir.inc').write_text(function(vfs, 'errno_t vfs_mkdir_leaf_mode('))
            markers = ['sys_(mkdir,', 'sys_(mkdirat,']
            if 'static bool linux_mkdir_path_exists(' in syscalls:
                markers.insert(0, 'static bool linux_mkdir_path_exists(')
            (work / 'mkdir_syscalls.inc').write_text('\n'.join(function(syscalls, marker) for marker in markers))
            executable = work / 'mkdir'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-O1', '-g', '-pthread',
                            '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            '-fno-omit-frame-pointer', '-I', str(work),
                            str(ROOT / 'tests/posix_mkdir_harness.cpp'), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1:halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
