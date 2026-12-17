"""Execute the real module-local diagnostic queue and file worker with adapted VFS."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class GraphicsDiagnosticLogTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which('g++')
        if not compiler:
            raise unittest.SkipTest('A host C++ compiler is required')
        cls.directory = tempfile.TemporaryDirectory(prefix='xj380-graphics-file-log-')
        work = Path(cls.directory.name)
        source = (ROOT / 'kmod/graphics/diagnostic_log.cpp').read_text()
        (work / 'graphics_diagnostic_log_production.inc').write_text(
            re.sub(r'^#include[^\n]*\n', '', source, flags=re.MULTILINE).replace(
                'memcpy(record.bytes, data, length);', 'diagnostic_before_copy(at); memcpy(record.bytes, data, length);'))
        cls.binary = work / 'log'
        subprocess.run([compiler, '-std=c++17', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                        '-pthread', '-fsanitize=address,undefined',
                        '-fno-omit-frame-pointer', '-fno-pie', '-no-pie', '-I', str(work),
                        '-Wl,--build-id=sha1,-T,' + str(ROOT / 'kmod/graphics/build_id.ld'),
                        str(ROOT / 'tests/graphics_diagnostic_log_harness.cpp'), '-o', str(cls.binary)],
                       check=True, timeout=60)
        notes = subprocess.check_output(['readelf', '-n', cls.binary], text=True)
        cls.build_id = re.search(r'Build ID: ([0-9a-f]{40})\b', notes)[1]

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def test_capture_never_writes_serial_or_vfs(self): self.case('capture')
    def test_rotation_truncates_stale_fat_size(self): self.case('rotate')
    def test_rotation_copies_large_blocks_and_exact_tail(self): self.case('rotate-large')
    def test_batching_preserves_records_and_drains_backlog_promptly(self): self.case('batch')
    def test_rotation_failure_preserves_current(self): self.case('rotate-failure')
    def test_short_writes(self): self.case('short')
    def test_retry_keeps_exact_offsets(self): self.case('retry')
    def test_readonly_root_uses_tmp(self): self.case('readonly')
    def test_unavailable_storage_preserves_records(self): self.case('unavailable')
    def test_pressure_drops_whole_records(self): self.case('overflow')
    def test_truncated_format_is_dropped(self): self.case('format')
    def test_file_limit_preserves_start(self): self.case('limit')
    def test_concurrent_records_are_complete_and_ordered(self): self.case('concurrent')
    def test_multiple_producers_preserve_whole_records(self): self.case('mpsc')
    def test_unpublished_ticket_blocks_consumer_without_blocking_other_producers(self): self.case('unpublished')
    def test_thread_creation_retry_and_zero_tid(self): self.case('start')

    def case(self, scenario):
        subprocess.run([str(self.binary), scenario, self.build_id], check=True, timeout=30,
                       env={**os.environ, 'ASAN_OPTIONS': os.environ.get('ASAN_OPTIONS', 'detect_leaks=1'), 'UBSAN_OPTIONS': 'halt_on_error=1'})
