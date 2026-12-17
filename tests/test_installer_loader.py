#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Actual loader page/read/source helpers with host firmware protocol doubles."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCENARIOS = ('source_hd', 'source_cd2048', 'source_sata_zero', 'source_duplicate', 'source_wrong_pci', 'source_wrong_class',
             'source_overflow', 'source_volume_mismatch', 'source_usb', 'source_relative',
             'pages', 'empty', 'per_package_budget', 'total_budget', 'size_error', 'read_error',
             'short_read', 'close_error', 'allocate_error', 'allocate_high', 'magic', 'numbers',
             'missing', 'open_error', 'chunked', 'chunked_short', 'zero_read', 'invalid_read',
             'late_read_error', 'large_package', 'limit_boundary', 'total_overflow',
             'fallback_any', 'fallback_address', 'fallback_growing', 'fallback_bad_stride',
             'fallback_reserved', 'fallback_overflow', 'fallback_pool_error')


class InstallerLoaderTest(unittest.TestCase):
    def test_actual_loader_helpers(self):
        with tempfile.TemporaryDirectory(prefix='xj380-installer-loader-') as temporary:
            work = Path(temporary)
            root_helpers = None
            for loader, include in (('boot/bootx64.c', 'boot/include'),
                                    ('OpenXJ380/boot/bootx64.c', 'OpenXJ380/boot/include')):
                source = (ROOT / loader).read_text()
                begin = source.index('// Original installer RAM/source handoff (Apache-2.0).')
                end = source.index('// Read this fixed-size file without allocating', begin)
                helpers = source[begin:end]
                if root_helpers is None:
                    root_helpers = helpers
                else:
                    self.assertEqual(root_helpers, helpers)
                (work / 'installer_loader_helpers.inc').write_text(helpers)
                binary = work / ('loader-' + include.replace('/', '-'))
                subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-D_GNU_SOURCE', '-Wall', '-Wextra',
                                '-Werror', '-g', '-O1', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                                '-I', str(ROOT / include), '-I', str(work),
                                str(ROOT / 'tests/installer_loader_harness.c'), '-o', str(binary)], check=True)
                for scenario in SCENARIOS:
                    with self.subTest(loader=loader, scenario=scenario):
                        subprocess.run([str(binary), scenario], check=True,
                                       env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
                # ASan reserves its shadow gap above 4 GiB. A separate plain
                # host process exercises a real mapped 5-GiB physical stand-in.
                high_binary = binary.with_name(binary.name + '-above-4g')
                subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-D_GNU_SOURCE', '-Wall', '-Wextra',
                                '-Werror', '-O1', '-I', str(ROOT / include), '-I', str(work),
                                str(ROOT / 'tests/installer_loader_harness.c'), '-o', str(high_binary)], check=True)
                subprocess.run([str(high_binary), 'above_4g'], check=True)
                subprocess.run([str(high_binary), 'fallback_above_4g'], check=True)


if __name__ == '__main__':
    unittest.main()
