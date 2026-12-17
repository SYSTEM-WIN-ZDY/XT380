# SPDX-License-Identifier: Apache-2.0
"""Exercise the production Rust callback/dispatcher and its bounded queue."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from i18n_test_support import build_i18n_object

ROOT = Path(__file__).resolve().parents[1]


class LauncherUiTests(unittest.TestCase):
    def test_actual_callback_main_thread_dispatch_and_concurrent_queue(self):
        rustc = os.environ.get("RUSTC") or shutil.which("rustc")
        if not rustc:
            self.skipTest("rustc is required")
        with tempfile.TemporaryDirectory(prefix="xj380-launcher-ui-") as temporary:
            binary = Path(temporary) / "launcher-tests"
            i18n = build_i18n_object(temporary)
            result = subprocess.run([rustc, "--edition=2024", "--test", "-A", "dead_code", "-O",
                                     "-C", "link-arg=" + str(i18n),
                                     str(ROOT / "user/launcher/launcher.rs"), "-o", str(binary)],
                                    capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary), "--nocapture"], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("2 passed", result.stdout)

    def test_generated_graph_rebuilds_launcher_when_queue_changes(self):
        with tempfile.TemporaryDirectory(prefix="xj380-launcher-graph-") as temporary:
            output = Path(temporary) / "build.ninja"
            result = subprocess.run([sys.executable, str(ROOT / "tools/gen_ninja.py"), "--out", str(output)],
                                    cwd=ROOT, capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            graph = output.read_text()
            block = graph.split("build out/launcher/launcher.rs.o:", 1)[1].split("\nbuild ", 1)[0]
            self.assertIn("user/launcher/input.rs", block)


if __name__ == "__main__":
    unittest.main()
