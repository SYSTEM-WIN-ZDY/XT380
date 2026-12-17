"""Exercise production mirror-copy policy with real CPU Surfaces and a bounded display adapter."""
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


class GpuPresentDamageTests(unittest.TestCase):
    def test_partial_pixels_retry_ownership_and_copy_counters(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "kmod/graphics/gpu_runtime.cpp").read_text()
        pieces = [function(source, signature) for signature in (
            "void announce_restored_frame(", "void log_frame_complete(", "void report_frame_timing(",
            "void graphics_gpu_frame_started(", "void graphics_gpu_frame_ready(", "G2DSurfaceView mirror_view(",
            "gpu::DisplayPatch display_overlay(", "G2DStatus firmware_binding_status(", "G2DStatus present_firmware(",
            "G2DStatus present_accelerated(",
            "bool graphics_gpu_prefer_cpu_compose(", "bool graphics_gpu_prefer_copy_groups(",
            "bool graphics_gpu_nvidia_paint_enabled(", "bool graphics_gpu_peek_mask_enabled(",
            "bool graphics_gpu_live_paint_enabled(",
            "G2DStatus ensure_composed_surface(", "G2DStatus copy_composed_patch(",
            "G2DStatus upload_display_patch(", "void release_composed_patch_surfaces(",
            "G2DStatus prepare_composed_patches(", "G2DStatus submit_resident_overlay(",
            "G2DStatus queue_composed_overlay_present(", "bool take_composed_damage(", "bool stage_composed_damage(",
            "G2DStatus present_composed_overlay(",
            "void graphics_gpu_invalidate_composed_scene(",
            "bool graphics_gpu_present_stats(", "void graphics_gpu_service(")]
        with tempfile.TemporaryDirectory(prefix="xj380-gpu-present-damage-") as directory:
            work = Path(directory)
            (work / "nvidia_stage.inc").write_text(function(source, "enum class NvidiaStage") + ";\n")
            (work / "gpu_present_production.inc").write_text("\n\n".join(pieces))
            binary = work / "present-damage"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-I", str(work), "-I", str(ROOT / "kernel/graphics2d"),
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/gpu_present_damage_harness.cpp"),
                str(ROOT / "kernel/graphics2d/surface.cpp"), str(ROOT / "kernel/graphics2d/cpu.cpp"),
                str(ROOT / "tests/graphics_perf_disabled.cpp"),
                "-o", str(binary),
            ], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=30, env={
                **os.environ, "ASAN_OPTIONS": os.environ.get(
                    "XJ380_ASAN_OPTIONS", "detect_leaks=1:halt_on_error=1"), "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
