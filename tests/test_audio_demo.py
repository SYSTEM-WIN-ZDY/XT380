"""Run the actual demo with denied files, long playback and device failures."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class AudioDemoTests(unittest.TestCase):
    def test_file_consent_errors_and_stream_cleanup(self):
        with tempfile.TemporaryDirectory(prefix="xj380-audio-demo-") as directory:
            work = Path(directory)
            for header in ("xaudio.h", "xaudio_player.h"):
                (work / header).write_bytes((ROOT / "user/xapi/include" / header).read_bytes())
            (work / "xtuiapi.h").write_text(
                '#pragma once\n#include <stdint.h>\n'
                'extern "C" void xapi_OutputSerial(char *);\n'
                'extern "C" void xapi_Sleep(unsigned long long);\n'
            )
            binary = work / "audio-demo"
            subprocess.run([
                "g++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(work),
                str(ROOT / "tests/audio_demo_harness.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True, timeout=30, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1",
            })


if __name__ == "__main__":
    unittest.main()
