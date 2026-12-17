# SPDX-License-Identifier: Apache-2.0
"""The actual disk oracle must preserve Unicode FAT long filenames."""
import importlib.util
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('fat32_export_runner', ROOT / 'tests/run_installer_native_qemu.py')
RUNNER = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = RUNNER
SPEC.loader.exec_module(RUNNER)


class InstallerFat32ExportTests(unittest.TestCase):
    def test_actual_mtools_unicode_export_overrides_generic_c_locale(self):
        for tool in ('mkfs.vfat', 'mcopy'):
            if not shutil.which(tool):
                self.skipTest(tool + ' required')
        with tempfile.TemporaryDirectory(prefix='xj380-fat32-unicode-export-') as temporary:
            work = Path(temporary)
            image = work / 'root.img'
            with image.open('xb') as stream:
                stream.truncate(64 << 20)
            RUNNER.run('mkfs.vfat', '-F', '32', image)
            names = ['星星点灯.mp3', 'NetLock_Főtanúsítvány.crt']
            for index, name in enumerate(names):
                source = work / name
                source.write_bytes(b'payload-' + bytes([index]))
                RUNNER.run('mcopy', '-i', image, source, '::/' + name, env={'LC_ALL': 'C.UTF-8'})
            exported = work / 'exported'
            exported.mkdir()
            RUNNER.export_fat32_tree(image, exported)
            self.assertEqual({p.name for p in exported.iterdir()}, set(names))
            for index, name in enumerate(names):
                self.assertEqual((exported / name).read_bytes(), b'payload-' + bytes([index]))


if __name__ == '__main__':
    unittest.main()
