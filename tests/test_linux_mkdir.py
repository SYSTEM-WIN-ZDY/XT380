"""Linux mkdir must let mkdir -p traverse existing entries without creating them."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class LinuxMkdirTests(unittest.TestCase):
    def test_existing_entries_and_creation_permissions(self):
        source = (ROOT / 'OpenXJ380/kernel/syscall/sys.cpp').read_text()
        production = '\n'.join(function(source, marker) for marker in (
            'static bool linux_mkdir_path_exists(', 'sys_(mkdir,', 'sys_(mkdirat,'))
        with tempfile.TemporaryDirectory(prefix='xj380-linux-mkdir-') as temporary:
            work = Path(temporary)
            (work / 'mkdir.inc').write_text(production)
            executable = work / 'mkdir'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-O1', '-g',
                            '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            '-fno-omit-frame-pointer', '-I', str(work),
                            str(ROOT / 'tests/linux_mkdir_harness.cpp'), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
