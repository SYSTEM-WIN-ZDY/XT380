"""Exercise the actual bootstrap text animation and its display handoff."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


class BootSplashTests(unittest.TestCase):
    def test_production_animation_and_bootstrap_waits(self):
        with tempfile.TemporaryDirectory(prefix="xj380-boot-splash-") as temporary:
            work = Path(temporary)
            (work / "efi").mkdir()
            (work / "efi/fbc.h").write_text('#include "' + str(ROOT / "include/efi/fbc.h") + '"\n')
            (work / "boot_poll.h").write_text('#include "' + str(ROOT / "OpenXJ380/include/boot_poll.h") + '"\n')
            delay = (ROOT / "OpenXJ380/kernel/cpu/delay.cpp").read_text()
            hpet = (ROOT / "OpenXJ380/kernel/intr/hpet.cpp").read_text()
            production = function(delay, "void boot_poll_idle()") + function(delay, "void delay_ns(")
            production += function(hpet, "void nsleep(")
            (work / "boot_poll_production.inc").write_text(production)
            binary = work / "splash"
            subprocess.run(["clang++", "-std=c++17", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            "-I", str(ROOT), str(ROOT / "tests/boot_splash_harness.cpp"), "-o", str(binary)],
                           check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_stops_before_runtime_display_and_failure_diagnostics(self):
        source = (ROOT / "special/main.cpp").read_text()
        startup = function(source, 'extern "C" void KernelMain(')
        self.assertLess(startup.rindex("stop_boot_progress_animation();"), startup.index("scheduler_start();"))
        self.assertLess(startup.index("scheduler_start();"), startup.index("gpu_boot_display_release();"))
        stop = function(source, "static void stop_boot_progress_animation()")
        self.assertLess(stop.index("__atomic_store_n(&boot_poll_hook, nullptr"), stop.index("g_boot_splash.stop();"))
        failure = function(source, "static void installer_boot_require(")
        self.assertLess(failure.index("stop_boot_progress_animation();"), failure.index("rect(*fbc_addr"))


if __name__ == "__main__":
    unittest.main()
