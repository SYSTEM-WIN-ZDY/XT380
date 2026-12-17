"""Run the production permission engine with host scheduling and device adapters."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from i18n_test_support import prepare_i18n

ROOT = Path(__file__).resolve().parents[1]


class PermissionTests(unittest.TestCase):
    def test_policy_queue_and_lifecycle(self):
        source = (ROOT / 'OpenXJ380/kernel/user/permissions.cpp').read_text()
        api = (ROOT / 'include/user/permissions.h').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-permissions-') as directory:
            tmp = Path(directory)
            (tmp / 'permissions_production.inc').write_text(re.sub(r'^#include.*$', '', source, flags=re.M))
            vfs = (ROOT / 'OpenXJ380/driver/fs/vfs/vfs.cpp').read_text()
            normalize = vfs[vfs.index('char *normalize_path(const char *path)'):vfs.index('char *vfs_cwd_path_build(')]
            (tmp / 'permissions_normalize.inc').write_text(normalize)
            (tmp / 'permissions_api.inc').write_text(re.sub(r'^#(?:include|pragma).*$', '', api, flags=re.M))
            launch = (ROOT / 'include/user/process_launch.h').read_text()
            (tmp / 'permissions_launch.inc').write_text(re.sub(r'^#(?:include|pragma).*$', '', launch, flags=re.M))
            binary = tmp / 'permissions-test'
            subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-pthread', '-I', str(tmp),
                            str(ROOT / 'tests/permissions_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, 'UBSAN_OPTIONS': 'halt_on_error=1', 'ASAN_OPTIONS': 'detect_leaks=0'})

    def test_secure_dialog_input(self):
        source = (ROOT / 'graphics/permissions.cpp').read_text()
        api = (ROOT / 'include/user/permissions.h').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-permission-ui-') as directory:
            tmp = Path(directory)
            prepare_i18n(tmp)
            (tmp / 'permissions_gui_production.inc').write_text(re.sub(r'^#include.*$', '', source, flags=re.M))
            (tmp / 'permissions_api.inc').write_text(re.sub(r'^#(?:include|pragma).*$', '', api, flags=re.M))
            (tmp / 'ttf.h').write_text(
                'bool text_measure(const char *, int, bool, XTextMetrics *);\n'
                'bool ttf_text_draw(SHEET *, const XTextRequest *, const char *, XTextMetrics *);\n')
            binary = tmp / 'permissions-gui-test'
            subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-include', str(tmp / 'host_i18n.h'), '-I', str(tmp),
                            str(ROOT / 'tests/permissions_gui_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})

    def test_shared_abi(self):
        paths = ['include/user/permission_types.h', 'OpenXJ380/include/user/permission_types.h',
                 'user/xapi/include/permission_types.h']
        self.assertEqual(len({(ROOT / p).read_bytes() for p in paths}), 1)
        for path in ['include/user/permissions.h', 'include/user/process_launch.h', 'include/pipe.h']:
            self.assertEqual((ROOT / path).read_text(), (ROOT / 'OpenXJ380' / path).read_text())
        access_headers = ['include/user/file_access.h', 'OpenXJ380/include/user/file_access.h',
                          'user/xapi/include/file_access.h', 'OpenXJ380/user/xapi/include/file_access.h']
        self.assertEqual(len({(ROOT / path).read_bytes() for path in access_headers}), 1)
        for path in ['include/syscall/pxapi.h', 'OpenXJ380/include/syscall/pxapi.h',
                     'user/xapi/include/libsys.h', 'OpenXJ380/user/xapi/include/libsys.h']:
            text = (ROOT / path).read_text()
            for name, number in [('LIFT_PERMISSIONS', 7496), ('GET_CURRENT_PERMISSIONS', 7497),
                                 ('REQUEST_PERMISSIONS', 7498), ('SPAWN_INHERITED', 7499),
                                 ('QUERY_FILE_ACCESS', 7500), ('REQUEST_FILE_ACCESS', 7501)]:
                self.assertRegex(text, rf'#define XAPI_{name}\s+{number}\b')


if __name__ == '__main__':
    unittest.main()
