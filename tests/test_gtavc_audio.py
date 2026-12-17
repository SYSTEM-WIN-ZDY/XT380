# SPDX-License-Identifier: Apache-2.0
"""Exercise the real OSS adapter against the XAudio ABI without a VM or an OpenAL installation."""
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class GtavcAudioTests(unittest.TestCase):
    def test_dma_fault_recovery(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "oss-recovery"
            subprocess.run(["clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
                            "-I", str(ROOT), "-idirafter", str(ROOT / "include"),
                            str(Path(__file__).with_name("gtavc_audio_harness.c")), "-ldl", "-o", str(binary)],
                           check=True)
            subprocess.run([binary], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
