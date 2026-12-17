"""Verify the guest's raw syscall probe and reject overwritten redirect logs."""
from pathlib import Path
import subprocess
import tempfile
import unittest

import fd_offsets


class FdOffsetsTests(unittest.TestCase):
    def test_real_fork_exec_and_shell_redirect_on_host_linux(self):
        with tempfile.TemporaryDirectory(prefix="xj380-fd-offset-probe-") as temporary:
            home = Path(temporary)
            (home / "fd-offset-out").mkdir()
            (home / "fd-fragment.txt").write_text(fd_offsets.FRAGMENT)
            fd_offsets.build_probe(Path(__file__).with_name("linux_fd_offsets.c"), home / "linux-fd-offsets")
            subprocess.run(["bash", "-c", fd_offsets.guest_checks(home)], check=True, timeout=30)
            result = fd_offsets.inspect_outputs(home)
            self.assertEqual(result["cases"], list(fd_offsets.CASES))
            self.assertEqual(result["concurrent_records"], 300)
            (home / "fd-redirect.log").write_text("parent-before\nparent-after\n-child-err\n")
            with self.assertRaisesRegex(AssertionError, "redirected log overwritten"):
                fd_offsets.inspect_outputs(home)

    def test_missing_or_failed_probe_cases_cannot_pass(self):
        complete = "\n".join("FD_CASE_PASS " + name for name in fd_offsets.CASES) + "\nFD_OFFSETS_PASS cases=6\n"
        self.assertEqual(fd_offsets.check_output(complete), list(fd_offsets.CASES))
        for invalid in (complete.replace("FD_CASE_PASS dup\n", ""),
                        complete + "FD_CASE_PASS dup\n", complete.replace("FD_CASE_PASS shared_reads", "FD_FAIL line=1")):
            with self.subTest(output=invalid), self.assertRaises(AssertionError):
                fd_offsets.check_output(invalid)
