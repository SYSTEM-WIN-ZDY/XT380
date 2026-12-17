"""Run real VFS mutations, permission snapshots and trusted settings notices."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from i18n_test_support import prepare_i18n

ROOT = Path(__file__).resolve().parents[1]


def definition(source, marker):
    start = source.index(marker)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class SettingsNoticeTests(unittest.TestCase):
    def test_read_only_stdio_never_opens_a_mutable_xfile(self):
        source = (ROOT / 'user/xapi/stdio.cpp').read_text()
        functions = '\n'.join(definition(source, marker) for marker in
                              ['FILE *fopen(', 'int fclose(', 'int fgetc(', 'size_t fread(',
                               'int fseek(', 'long ftell(', 'int ungetc('])
        names = {'FILE': 'SnapshotFile', 'fopen': 'snapshot_open', 'fclose': 'snapshot_close',
                 'fgetc': 'snapshot_getc', 'fread': 'snapshot_read', 'fseek': 'snapshot_seek',
                 'ftell': 'snapshot_tell', 'ungetc': 'snapshot_ungetc',
                 'stdin': 'snapshot_stdin', 'stdout': 'snapshot_stdout', 'stderr': 'snapshot_stderr',
                 'open': 'checked_open', 'close': 'checked_close', 'read': 'checked_read'}
        functions = re.sub(r'\b(' + '|'.join(names) + r')\b', lambda match: names[match.group()], functions)
        program = r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#define READ 2U
#define WRITE 4U
#define APPEND 8U
#define PLUS 16U
#define CANREAD(flag) ((flag) & READ || (flag) & PLUS)
#define CANWRITE(flag) ((flag) & WRITE || (flag) & PLUS || (flag) & APPEND)
using UINT64 = uint64_t;
static const uint64_t XFA_READ = 1, XFA_WRITE = 2, XFA_CREATE = 64;
struct SnapshotFile {
    int fd; unsigned mode, fileSize; unsigned char *buffer;
    unsigned bufferSize, p; unsigned char eof, read_flag; char *name;
};
struct XFILE { uint64_t length; void *buffer; };
static SnapshotFile *snapshot_stdin, *snapshot_stdout, *snapshot_stderr;
static bool force_read_error;
static int open_descriptors, reads;
static int checked_open(const char *path, int flags, int = 0)
{
    assert(flags == O_RDONLY);
    int fd = ::open(path, flags);
    if (fd >= 0) ++open_descriptors;
    return fd;
}
static int checked_close(int fd) { --open_descriptors; return ::close(fd); }
static ssize_t checked_read(int fd, void *buffer, size_t length)
{
    ++reads;
    if (force_read_error) { errno = EIO; return -1; }
    return ::read(fd, buffer, length);
}
static int xj380_auto_file_access(const char *, uint64_t) { assert(false); return -1; }
static XFILE *xapi_OpenFile(char *) { assert(false && "read-only streams must not use XFILE"); return nullptr; }
static void xapi_CloseFile(XFILE *) { assert(false); }
static uint64_t xapi_CreateFile(char *) { assert(false); return 0; }
''' + functions + r'''
int main()
{
    char path[] = "/tmp/xj380-read-only-stream-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && ::write(fd, "abcdef", 6) == 6); ::close(fd);
    SnapshotFile *file = snapshot_open(path, "rb");
    assert(file && open_descriptors == 0 && reads == 1);
    char buffer[16] = {};
    assert(snapshot_read(buffer, 2, 2, file) == 2 && !memcmp(buffer, "abcd", 4));
    assert(snapshot_tell(file) == 4);
    assert(snapshot_ungetc('X', file) == 'X' && snapshot_getc(file) == 'X');
    assert(snapshot_getc(file) == 'e' && snapshot_getc(file) == 'f' && snapshot_getc(file) == EOF);
    assert(snapshot_seek(file, 0, SEEK_SET) == 0 && snapshot_getc(file) == 'a');
    assert(snapshot_close(file) == 0 && open_descriptors == 0);
    fd = ::open(path, O_RDONLY);
    assert(fd >= 0 && ::read(fd, buffer, 6) == 6 && !memcmp(buffer, "abcdef", 6)); ::close(fd);
    force_read_error = true;
    assert(!snapshot_open(path, "r") && errno == EIO && open_descriptors == 0);
    force_read_error = false;
    fd = ::open(path, O_WRONLY | O_TRUNC); assert(fd >= 0); ::close(fd);
    file = snapshot_open(path, "rb");
    assert(file && snapshot_getc(file) == EOF && snapshot_close(file) == 0);
    unlink(path);
    puts("Read-only stdio snapshots preserve reads/seek/pushback and never write the source or leak descriptors");
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-read-only-stdio-') as directory:
            work = Path(directory)
            path = work / 'stdio.cpp'
            path.write_text(program)
            binary = work / 'stdio-test'
            subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-Wno-sign-compare', '-fsanitize=address,undefined', '-fno-pie', '-no-pie',
                            str(path), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0',
                                'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_vfs_success_identity_coalescing_and_failures(self):
        base = (ROOT / 'tests/permissions_harness.cpp').read_text()
        base = base[:base.index('static void custom(')]
        base = base.replace('#include "../include/', '#include "' + str(ROOT / 'include') + '/')
        base = base.replace('Node *linkto = nullptr; };',
                            'Node *linkto = nullptr; size_t size = 0; void *handle = nullptr; };')
        vfs = (ROOT / 'OpenXJ380/driver/fs/vfs/vfs.cpp').read_text()
        rename = definition(vfs, 'errno_t vfs_rename(')
        legacy = definition(rename, '    if ((node->type & file_symlink)')
        rename = rename.replace(legacy, '    if (node->type & file_symlink) return -EOPNOTSUPP;')
        mutations = '\n'.join(definition(vfs, marker) for marker in
                              ['size_t vfs_write(', 'size_t vfs_write_fast(',
                               'errno_t vfs_resize(', 'errno_t vfs_resize_fast(']) + '\n' + rename
        with tempfile.TemporaryDirectory(prefix='xj380-settings-notice-') as directory:
            work = Path(directory)
            prepare_i18n(work, snapshot=True)
            (work / 'settings_base.inc').write_text(base)
            for name, path in [
                ('permissions_api.inc', 'include/user/permissions.h'),
                ('permissions_launch.inc', 'include/user/process_launch.h'),
                ('permissions_production.inc', 'OpenXJ380/kernel/user/permissions.cpp'),
                ('settings_notice_production.inc', 'kernel/settings_change_notice.cpp'),
            ]:
                source = (ROOT / path).read_text()
                (work / name).write_text(re.sub(r'^#(?:include|pragma).*$', '', source, flags=re.M))
            (work / 'permissions_normalize.inc').write_text(definition(vfs, 'char *normalize_path('))
            (work / 'settings_vfs.inc').write_text(mutations)
            for name in ('ime_utf8.h', 'xhighlight.h'):
                (work / name).write_bytes((ROOT / 'include' / name).read_bytes())
            binary = work / 'settings-notice'
            subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-Wno-unused-function', '-pthread', '-fsanitize=address,undefined',
                            '-fno-pie', '-no-pie', '-include', str(work / 'host_i18n.h'), '-I', str(work),
                            str(ROOT / 'tests/settings_notice_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0',
                                'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
