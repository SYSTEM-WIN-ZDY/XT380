"""Keep initial argv/envp strings compatible with libc and process-title writers."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class UserStackStringTests(unittest.TestCase):
    def test_order_contiguity_title_write_and_failed_copy(self):
        source = (ROOT / 'OpenXJ380/kernel/task/pcb.cpp').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-stack-strings-') as temporary:
            work = Path(temporary)
            (work / 'stack_strings.inc').write_text(function(source, 'static bool push_user_strings('))
            binary = work / 'stack_strings'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-O1', '-g', '-Wall', '-Wextra',
                            '-Werror', '-fsanitize=address,undefined', '-I', str(work),
                            str(ROOT / 'tests/user_stack_strings_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
