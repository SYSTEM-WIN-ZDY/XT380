"""Exercise the production startup state and Bash readiness bootstrap."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ShellStartupTests(unittest.TestCase):
    def test_startup_state(self):
        with tempfile.TemporaryDirectory(prefix="xj380-shell-state-") as directory:
            binary = Path(directory) / "state"
            subprocess.run(["rustc", "--edition=2024", "--test", str(ROOT / "user/busyterm_shell.rs"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15)

    def test_ready_before_user_bashrc_exit_127(self):
        with tempfile.TemporaryDirectory(prefix="xj380-shell-ready-") as directory:
            home = Path(directory)
            (home / ".bashrc").write_text("printf initialized >\"$HOME/user-rc-ran\"\nexit 127\n")
            reader, writer = os.pipe()
            try:
                process = subprocess.Popen(["bash", "--noprofile", "--norc", "-c",
                                            'exec 9>&"$1"; . "$2"', "fixture", str(writer),
                                            str(ROOT / "resources/busyterm/bashrc")],
                                           pass_fds=(writer,), env={**os.environ, "HOME": str(home)})
                os.close(writer)
                writer = -1
                self.assertEqual(process.wait(timeout=15), 127)
                self.assertEqual(os.read(reader, 10), b"R")
                self.assertEqual((home / "user-rc-ran").read_text(), "initialized")
            finally:
                os.close(reader)
                if writer >= 0:
                    os.close(writer)


if __name__ == "__main__":
    unittest.main()
