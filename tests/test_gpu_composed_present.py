"""Check the production display worker against real GPU-only queue ownership."""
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


class ComposedPresentTests(unittest.TestCase):
    def run_runtime(self, cases):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "kmod/graphics/gpu_runtime.cpp").read_text()
        signatures = [
            "void announce_restored_frame(", "void log_frame_complete(", "void report_frame_timing(",
            "G2DSurfaceView mirror_view(", "void service_nvidia_display(",
            "G2DStatus activate_vega_display(", "void service_vega_display(", "void service_vega_restart(",
            "gpu::DisplayPatch display_overlay(", "G2DStatus firmware_binding_status(", "G2DStatus present_firmware(",
            "G2DStatus present_accelerated(",
        ]
        for signature in ("G2DStatus ensure_composed_surface(", "G2DStatus copy_composed_patch(",
                          "G2DStatus upload_display_patch(", "void release_composed_patch_surfaces(",
                          "G2DStatus prepare_composed_patches(",
                          "G2DStatus submit_resident_overlay(", "G2DStatus queue_composed_overlay_present(",
                          "bool take_composed_damage(", "bool stage_composed_damage(",
                          "G2DStatus present_composed_overlay("):
            if signature in source:
                signatures.append(signature)
        signatures += ["void graphics_gpu_frame_started(", "void graphics_gpu_frame_ready(",
                       "bool graphics_gpu_virgl_active(",
                       "uint32_t graphics_gpu_composed_format(", "bool graphics_gpu_can_present_composed(",
                       "bool graphics_gpu_live_paint_enabled(", "bool graphics_gpu_begin_composed_update(",
                       "bool graphics_gpu_begin_full_composition(", "void graphics_gpu_end_full_composition(",
                       "GraphicsGpuComposedSceneState graphics_gpu_composed_scene_state(",
                       "void graphics_gpu_invalidate_composed_scene(",
                       "G2DStatus graphics_gpu_present_composed(", "bool graphics_gpu_restore_composed_scene(",
                       "void graphics_gpu_service("]
        with tempfile.TemporaryDirectory(prefix="xj380-composed-present-") as directory:
            work = Path(directory)
            (work / "nvidia_stage.inc").write_text(function(source, "enum class NvidiaStage") + ";\n")
            (work / "gpu_composed_production.inc").write_text(
                "\n\n".join(function(source, signature) for signature in signatures))
            binary = work / "composed-present"
            command = [compiler, "-std=c++17", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-Werror",
                       "-fno-builtin", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                       "-fno-pie", "-no-pie", "-I", str(work), "-I", str(ROOT / "kernel/graphics2d"),
                       "-idirafter", str(ROOT / "include"),
                       str(ROOT / "tests/gpu_composed_present_harness.cpp"),
                       str(ROOT / "tests/graphics_perf_disabled.cpp")]
            command += [str(ROOT / "kernel/graphics2d" / name)
                        for name in ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")]
            subprocess.run(command + ["-Wl,--wrap=malloc", "-Wl,--wrap=free", "-o", str(binary)],
                           cwd=ROOT, check=True, timeout=120)
            for case in cases:
                with self.subTest(case=case):
                    subprocess.run([str(binary), case], check=True, timeout=60, env={
                        **os.environ, "ASAN_OPTIONS": os.environ.get(
                            "XJ380_ASAN_OPTIONS", "detect_leaks=1:halt_on_error=1"),
                        "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_overlay_preserves_completed_gpu_scene(self):
        self.run_runtime(["overlay", "virgl-overlay", "vmware-overlay", "intel-overlay", "nvidia-overlay", "vega-overlay"])

    def test_asynchronous_panel_memory_pressure_keeps_scene_visible(self):
        self.run_runtime(["direct-overlay-oom", "refresh-overlay-oom"])

    def test_native_panel_allocation_failure_retries_desktop_patches(self):
        self.run_runtime(["native-panel-oom"])

    def test_direct_frame_cursor_and_timing_handoff(self):
        self.run_runtime(["cursor", "timing", "nvidia-handoff", "vega-handoff", "full-repaint"])

    def test_queued_native_scanout_retries_busy(self):
        self.run_runtime(["queued-scanout-busy"])

    def test_composed_scanout_is_admitted_while_applications_paint(self):
        self.run_runtime(["present-behind-paints"])


if __name__ == "__main__":
    unittest.main()
