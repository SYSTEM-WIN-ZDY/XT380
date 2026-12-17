"""Join the production Paint recorder, compositor and Intel display owners."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class IntelPaintBatchTests(unittest.TestCase):
    def run_backend(self, skylake):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        if (ROOT / ".dontclean").exists():
            self.fail("Workspace is protected by .dontclean")
        with tempfile.TemporaryDirectory(prefix="xj380-intel-paint-") as directory:
            work = Path(directory)
            # Replace only kernel heap/libc/log declarations with hosted ones.
            # Paint, the compositor, G2D and both GPU owners are compiled intact.
            (work / "mm/alloc").mkdir(parents=True)
            (work / "mm/alloc/alloc.h").write_text("#pragma once\n#include <cstdlib>\n")
            (work / "krlibc.h").write_text("#pragma once\n#include <cstring>\n")
            (work / "proto.hpp").write_text("#pragma once\nvoid write_serial_fmt(const char *, ...);\n")
            backend_sources = (
                ("intel_skylake_device.cpp", "intel_skylake_ring.cpp", "intel_skylake_display.cpp",
                 "intel_skylake_cursor.cpp", "intel_skylake_backend.cpp", "intel_skylake_compute.cpp",
                 "intel_skylake_render.cpp") if skylake else
                ("intel_backend.cpp", "intel_device.cpp", "intel_display.cpp", "intel_ring.cpp",
                 "intel_compute.cpp", "intel_render_ring.cpp")
            )
            binary = work / "intel-paint"
            command = [compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                       "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                       "-I", str(work), "-idirafter", str(ROOT / "include"),
                       "-DXJ380_PAINT_SKYLAKE=" + str(int(skylake)),
                       str(ROOT / "tests/intel_paint_batch_harness.cpp"),
                       str(ROOT / "graphics/window/paint_batch.cpp")]
            common_sources = ("intel_memory.cpp", "intel_command.cpp")
            command += [str(ROOT / "kmod/gpu/intel" / name) for name in (*backend_sources, *common_sources)]
            command.append(str(ROOT / "kmod/graphics/managed_compositor.cpp"))
            command += [str(ROOT / "tests/graphics_perf_disabled.cpp")]
            command += [str(ROOT / "kernel/graphics2d" / name)
                        for name in ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")]
            command += ["-Wl,--wrap=g2d_register_driver3"]
            if skylake:
                command += ["-Wl,--wrap=g2d_register_display"]
            subprocess.run(command + ["-o", str(binary)], check=True, cwd=ROOT, timeout=120)
            subprocess.run([str(binary)], check=True, timeout=60, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=1:halt_on_error=1",
                "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_haswell_paint_reaches_native_scanout(self):
        self.run_backend(False)

    def test_skylake_paint_reaches_native_scanout(self):
        self.run_backend(True)


if __name__ == "__main__":
    unittest.main()
