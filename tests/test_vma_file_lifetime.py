# SPDX-License-Identifier: Apache-2.0
"""Exercise production VMA inode pins independently of open descriptor numbers."""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class VmaFileLifetimeTests(unittest.TestCase):
    def test_mapping_split_fork_cleanup_and_failed_preparation(self):
        header = (ROOT / 'include/mm/vma.h').read_text()
        provider = (ROOT / 'OpenXJ380/include/mm/vma.h').read_text()
        # The provider additionally names its render and shared mapping flags.
        self.assertEqual(header.split('#include', 1)[1], provider.split('#include', 1)[1])
        source = (ROOT / 'OpenXJ380/kernel/memory/vma.cpp').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-vma-file-') as temporary:
            work = Path(temporary)
            (work / 'vma_types.inc').write_text(re.sub(r'^#(?:include|pragma).*\n', '', header, flags=re.M))
            (work / 'vma_production.inc').write_text(re.sub(r'^#include.*\n', '', source, flags=re.M))
            binary = work / 'vma-file'
            subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-O1', '-g', '-Wall', '-Wextra',
                            '-Werror', '-Wno-unused-but-set-variable', '-fsanitize=address,undefined',
                            '-fno-omit-frame-pointer', '-I', str(work),
                            str(ROOT / 'tests/vma_file_lifetime_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15)


if __name__ == '__main__':
    unittest.main()
