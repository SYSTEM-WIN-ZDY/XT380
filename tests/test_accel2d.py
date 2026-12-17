"""Differential and lifetime checks against the production synchronous 2D layer."""
import os
from pathlib import Path
import shutil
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
    return source[start:end]


class Accel2DTests(unittest.TestCase):
    def test_cpu_pixels_views_and_surface_lifetimes(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-2d-") as directory:
            binary = Path(directory) / "accel2d-test"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-pthread", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-I", str(ROOT / "kernel/graphics2d"), "-idirafter", str(ROOT / "include"),
                str(ROOT / "tests/accel2d_harness.cpp"),
                *(str(ROOT / "kernel/graphics2d" / name) for name in ("surface.cpp", "cpu.cpp")),
                "-Wl,--wrap=malloc", "-Wl,--wrap=free", "-o", str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True, timeout=60,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_execution_sync_and_device_failure_recovery(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-2d-queue-") as directory:
            binary = Path(directory) / "queue-test"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-pthread", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-I", str(ROOT / "kernel/graphics2d"), "-idirafter", str(ROOT / "include"),
                str(ROOT / "tests/accel2d_queue_harness.cpp"),
                *(str(ROOT / "kernel/graphics2d" / name) for name in
                  ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")),
                "-Wl,--wrap=malloc", "-Wl,--wrap=free", "-o", str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True, timeout=90,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_existing_adapters_keep_rectangle_copy_and_alpha_semantics(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        sheet = (ROOT / "graphics/sheet.cpp").read_text()
        draw = (ROOT / "graphics/draw_sheet.cpp").read_text()
        pieces = [function(draw, signature) for signature in
                  ("static bool can_access_sheet_buffer(", "void draw_rect(")]
        pieces.append(function((ROOT / "graphics/draw.cpp").read_text(), "void rect("))
        pieces.extend(function(sheet, signature) for signature in (
            "static bool clip_sheet_copy_region(", "static void sheet_copy_2d(",
            "void copy_buffer_by_id(", "void copy_buffer_by_id_without_alpha(", "void copy_buffer_blend_by_id("))
        pieces.append(function((ROOT / "font/ttf/ttf.cpp").read_text(), "SHEET_BUFFER LCD_AlphaBlend("))
        with tempfile.TemporaryDirectory(prefix="xj380-2d-compat-") as directory:
            temporary = Path(directory)
            (temporary / "accel2d_compat_production.inc").write_text("\n\n".join(pieces))
            binary = temporary / "compat-test"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                "-fno-builtin", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-I", str(temporary), "-idirafter", str(ROOT / "include"),
                str(ROOT / "tests/accel2d_compat_harness.cpp"),
                str(ROOT / "kernel/graphics2d/surface.cpp"), str(ROOT / "kernel/graphics2d/cpu.cpp"),
                "-o", str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True, timeout=60,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_driver_and_frontend_headers_are_freestanding_c(self):
        compiler = shutil.which("clang") or shutil.which("cc")
        if not compiler:
            self.skipTest("A C compiler is required")
        subprocess.run([compiler, "-x", "c", "-std=c11", "-ffreestanding", "-nostdinc", "-Wall", "-Wextra",
                        "-Werror", "-I", str(ROOT / "include"), "-fsyntax-only", "-"],
                       input='#include <graphics/accel2d_driver3.h>\n#include <graphics/accel2d_display.h>\n'
                             '#include <graphics/gpu_platform.h>\n'
                             'int check(void) { return G2D_API_VERSION; }\n',
                       text=True, check=True)


if __name__ == "__main__":
    unittest.main()
