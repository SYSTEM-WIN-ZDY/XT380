"""Exercise production damage queuing and composition with host device adapters."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from test_window_paint import function

ROOT = Path(__file__).resolve().parents[1]


def write_gpu_registry(work):
    source = (ROOT / "graphics/window_gpu.cpp").read_text()
    registry = ("#include <graphics/rect_partition.h>\n" +
                source[source.index('extern "C" G2DStatus g2d_readback_image_checked('):source.index("namespace {")] +
                source[source.index("namespace {"):source.index("int image_error(")] + "}\n")
    names = ("bool window_gpu_snapshot_locked(", "const WindowGpuLayer *window_gpu_layer_locked(",
             "GfxRetainedImage *window_gpu_detach_locked(", "void window_gpu_release_layer(",
             "GfxRetainedImage *window_gpu_resize_locked(", "bool window_gpu_publish_paint_locked(",
             "G2DStatus window_gpu_readback(", "void window_gpu_retire_lost(")
    (work / "window_gpu_registry.inc").write_text(registry + "\n\n".join(function(source, name) for name in names))


class SheetDamageTests(unittest.TestCase):
    def test_overlapping_1080p_drag_and_alpha_mutation(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "graphics/sheet.cpp").read_text()
        parts = [source[source.index("typedef struct"):source.index("static size_t sheet_buffer_bytes(")],
                 source[source.index("bool sheet_contains("):source.index("void setBX(")],
                 source[source.index("void delete_sheet("):source.index("static bool is_raiseable_window_sheet(")],
                 source[source.index("static bool clip_refresh_region("):source.index("uint32_t get_hor()")]]
        with tempfile.TemporaryDirectory(prefix="xj380-sheet-scene-") as directory:
            work = Path(directory)
            write_gpu_registry(work)
            (work / "sheet_damage_production.inc").write_text("\n".join(parts))
            harness = (ROOT / "tests/sheet_damage_harness.cpp").read_text()
            # The reused harness main is renamed by the scene driver.
            end = harness.rfind("}")
            harness = harness[:end] + "    return 0;\n" + harness[end:]
            (work / "sheet_damage_harness.cpp").write_text(harness)
            device = (ROOT / "tests/graphics_delayed_device.h").read_text()
            device = device.replace("struct GraphicsDelayedDevice", "static uint64_t bench_uploaded_bytes;\nstruct GraphicsDelayedDevice", 1)
            device = device.replace("        const G2DRect area{0, 0, view->desc.width, view->desc.height};",
                "        bench_uploaded_bytes += uint64_t(view->desc.width) * view->desc.height * 4;\n"
                "        const G2DRect area{0, 0, view->desc.width, view->desc.height};", 1)
            (work / "graphics_delayed_device.h").write_text(device)
            (work / "scene.cpp").write_bytes((ROOT / "tests/sheet_scene_harness.cpp").read_bytes())
            binary = work / "scene"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                "-fno-pie", "-no-pie", "-I", str(work), "-idirafter", str(ROOT / "include"),
                str(work / "scene.cpp"), *[str(ROOT / p) for p in (
                    "kmod/graphics/managed_compositor.cpp", "tests/graphics_perf_disabled.cpp",
                    "kernel/graphics2d/surface.cpp", "kernel/graphics2d/cpu.cpp",
                    "kernel/graphics2d/driver.cpp", "kernel/graphics2d/execution.cpp")],
                "-Wl,--wrap=g2d_surface_create", "-o", str(binary)], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=120,
                env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_regions_bounded_capture_lifetime_and_continuous_writers(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "graphics/sheet.cpp").read_text()
        queue = source[source.index("typedef struct"):source.index("static size_t sheet_buffer_bytes(")]
        contains = source[source.index("bool sheet_contains("):source.index("void setBX(")]
        deletion = source[source.index("void delete_sheet("):source.index("static bool is_raiseable_window_sheet(")]
        compose = source[source.index("static bool clip_refresh_region("):source.index("uint32_t get_hor()")]
        with tempfile.TemporaryDirectory(prefix="xj380-sheet-damage-") as directory:
            tmp = Path(directory)
            write_gpu_registry(tmp)
            (tmp / "sheet_damage_production.inc").write_text(queue + "\n" + contains + "\n" + deletion + "\n" + compose)
            binary = tmp / "damage-test"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-function", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-fno-pie", "-no-pie", "-I", str(tmp), "-idirafter", str(ROOT / "include"),
                            str(ROOT / "tests/sheet_damage_harness.cpp"),
                            str(ROOT / "kmod/graphics/managed_compositor.cpp"),
                            str(ROOT / "tests/graphics_perf_disabled.cpp"),
                            str(ROOT / "kernel/graphics2d/surface.cpp"),
                            str(ROOT / "kernel/graphics2d/cpu.cpp"),
                            str(ROOT / "kernel/graphics2d/driver.cpp"),
                            str(ROOT / "kernel/graphics2d/execution.cpp"),
                            "-Wl,--wrap=g2d_surface_create", "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=60,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
