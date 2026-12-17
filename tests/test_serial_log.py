"""Exercise production capture and the asynchronous file writer with adapted VFS."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SerialLogTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which('g++')
        if not compiler:
            raise unittest.SkipTest('A host C++ compiler is required')
        cls.directory = tempfile.TemporaryDirectory(prefix='xj380-serial-log-')
        work = Path(cls.directory.name)
        source = (ROOT / 'kernel/serial_log.cpp').read_text()
        (work / 'serial_log_production.inc').write_text(
            re.sub(r'^#include[^\n]*\n', '', source, flags=re.MULTILINE))
        cls.binary = work / 'serial-log'
        subprocess.run([
            compiler, '-std=gnu++17', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
            '-I', str(work), str(ROOT / 'tests/serial_log_harness.cpp'), '-o', str(cls.binary)
        ], check=True, timeout=60)

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def run_case(self, scenario):
        subprocess.run([str(self.binary), scenario], check=True, timeout=30, env={
            **os.environ, 'ASAN_OPTIONS': 'detect_leaks=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_boot_before_filesystem(self): self.run_case('boot')
    def test_previous_boot_is_preserved(self): self.run_case('rotate')
    def test_rotation_failure_preserves_current_boot_file(self): self.run_case("rotate-failure")
    def test_readonly_root_uses_tmp(self): self.run_case('readonly')
    def test_symlink_is_preserved(self): self.run_case('symlink')
    def test_storage_unavailable_retains_boot_memory(self): self.run_case('unavailable')
    def test_short_writes_keep_exact_bytes(self): self.run_case('short')
    def test_storage_errors_retry_without_duplicates(self): self.run_case('retry')
    def test_file_size_limit_keeps_start_of_boot(self): self.run_case('limit')
    def test_xapi_append_is_synced_before_queued_output(self): self.run_case('sync')
    def test_interrupt_contention_overflow_wrap_and_concurrency(self): self.run_case('queue')
    def test_start_failure_is_retryable_and_success_is_once(self): self.run_case('start')
    def test_queue_overflow_is_explicit_in_file(self): self.run_case('overflow')


if __name__ == '__main__':
    unittest.main()
