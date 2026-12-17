"""Run real persistent special policy and its shared consent FIFO on host VFS adapters."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class SpecialPermissionTests(unittest.TestCase):
    def test_persistence_policy_consent_and_concurrent_requests(self):
        base = (ROOT / 'tests/permissions_harness.cpp').read_text()
        base = base[:base.index('static void custom(')]
        base = base.replace('#include "../include/', '#include "' + str(ROOT / 'include') + '/')
        base = base.replace('#include <initializer_list>', '#include <initializer_list>\n#include <vector>\n'
                            '#include <map>\n#include <string>\n#include <memory>\n#include <cstddef>')
        base = base.replace('Node *linkto = nullptr; };',
                            'Node *linkto = nullptr; size_t size = 0; std::vector<unsigned char> data; };')
        for marker in ['static Node *vfs_open(', 'static int vfs_close(']:
            body = function(base, marker)
            base = base.replace(body, body[:body.index('{')].rstrip() + ';')
        # Replace only the ordinary suite's special-policy stubs.
        start = base.index('// These tests exercise the ordinary engine;')
        end = base.index('#include "permissions_production.inc"', start)
        adapters = '#define SPECIAL_PERMISSION_ADAPTERS\n#include "' + str(
            ROOT / 'tests/special_permissions_harness.cpp') + '"\n#undef SPECIAL_PERMISSION_ADAPTERS\n'
        base = base[:start] + '#include "special_api.inc"\n' + adapters + base[end:]
        base += '\n#include "special_store_production.inc"\n'
        with tempfile.TemporaryDirectory(prefix='xj380-special-permissions-') as directory:
            tmp = Path(directory)
            (tmp / 'special_base.inc').write_text(base)
            for name, source in [('permissions_production.inc', 'OpenXJ380/kernel/user/permissions.cpp'),
                                 ('special_store_production.inc', 'OpenXJ380/kernel/user/special_permissions.cpp')]:
                text = (ROOT / source).read_text()
                (tmp / name).write_text(re.sub(r'^#include.*$', '', text, flags=re.M))
            for name, source in [('permissions_api.inc', 'include/user/permissions.h'),
                                 ('permissions_launch.inc', 'include/user/process_launch.h'),
                                 ('special_api.inc', 'include/user/special_permissions.h')]:
                text = (ROOT / source).read_text()
                (tmp / name).write_text(re.sub(r'^#(?:include|pragma).*$', '', text, flags=re.M))
            vfs = (ROOT / 'OpenXJ380/driver/fs/vfs/vfs.cpp').read_text()
            (tmp / 'permissions_normalize.inc').write_text(function(vfs, 'char *normalize_path('))
            binary = tmp / 'special-permissions'
            subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
                            '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-I', str(tmp),
                            str(ROOT / 'tests/special_permissions_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=45,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1',
                                'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'})

    def test_shared_abi_and_login_loading(self):
        headers = ['include/user/permission_types.h', 'OpenXJ380/include/user/permission_types.h',
                   'user/xapi/include/permission_types.h', 'OpenXJ380/user/xapi/include/permission_types.h']
        self.assertEqual(len({(ROOT / path).read_bytes() for path in headers}), 1)
        self.assertNotIn('/user/<username>/picture', (ROOT / headers[0]).read_text())
        for path in ['include/syscall/pxapi.h', 'OpenXJ380/include/syscall/pxapi.h',
                     'user/xapi/include/libsys.h', 'OpenXJ380/user/xapi/include/libsys.h']:
            self.assertRegex((ROOT / path).read_text(), r'#define XAPI_REQUEST_SPECIAL_PERMISSION\s+7502\b')
        for path in ['special/syscall.cpp', 'OpenXJ380/kernel/syscall/syscall.cpp']:
            self.assertIn('case XAPI_REQUEST_SPECIAL_PERMISSION:', (ROOT / path).read_text())
        # Production login/creation activation and permission loading are
        # exercised through the actual functions in test_auth.py. Their shared
        # helper no longer duplicates three textual load calls.


if __name__ == '__main__':
    unittest.main()
