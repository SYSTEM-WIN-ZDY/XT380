"""Exercise the actual display worker and Intel owners across a lost GPU scene."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def definition(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class IntelRuntimeRecoveryTests(unittest.TestCase):
    def run_backend(self, skylake):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        if (ROOT / ".dontclean").exists():
            self.fail("Workspace is protected by .dontclean")
        source = (ROOT / "kmod/graphics/gpu_runtime.cpp").read_text()
        signatures = [
            "void announce_restored_frame(", "void log_frame_complete(", "void report_frame_timing(",
            "void graphics_gpu_frame_started(", "void graphics_gpu_frame_ready(",
            "G2DSurfaceView mirror_view(", "gpu::DisplayPatch display_overlay(", "G2DStatus firmware_binding_status(",
            "G2DStatus present_firmware(",
            "G2DStatus start_cpu_output(", "void finish_failed_initialization(", "void begin_recovery(",
            "void start_intel_gen95_preparation(", "bool check_gen95_recovery_binding(",
            "void service_intel_gen95_display(",
            "G2DStatus present_accelerated(", "G2DStatus ensure_composed_surface(",
            "G2DStatus copy_composed_patch(", "G2DStatus upload_display_patch(", "void release_composed_patch_surfaces(",
            "G2DStatus prepare_composed_patches(",
            "G2DStatus submit_resident_overlay(", "bool graphics_gpu_live_paint_enabled(",
            "G2DStatus queue_composed_overlay_present(",
            "bool take_composed_damage(", "bool stage_composed_damage(", "G2DStatus present_composed_overlay(",
            "uint32_t graphics_gpu_composed_format(",
            "bool graphics_gpu_can_present_composed(",
            "void graphics_gpu_invalidate_composed_scene(",
            "G2DStatus graphics_gpu_present_composed(", "bool graphics_gpu_restore_composed_scene(",
            "void graphics_gpu_service(",
        ]
        state = ";\n".join(definition(source, signature) for signature in (
            "enum class Output", "enum class ScenePatchRetry", "enum class NvidiaStage", "struct DisplayState")) + ";\n"
        # Keep production state fields intact. Only hardware binding types are
        # replaced: one real Intel owner is attached; other devices reject use.
        for before, after in [
            ("gpu::VirglBackend", "UnusedOutput"), ("gpu::VmwareBackend", "UnusedOutput"),
            ("gpu::HaswellBackend", "OwnerSlot"), ("gpu::SkylakeBackend", "OwnerSlot"),
            ("gpu::VirtioGpu", "UnusedOutput"), ("gpu::VmwareSvga", "UnusedOutput"),
            ("gpu::VirtioResource", "void"),
        ]:
            self.assertIn(before, state)
            state = state.replace(before, after)
        with tempfile.TemporaryDirectory(prefix="xj380-intel-runtime-") as directory:
            work = Path(directory)
            (work / "intel_runtime_state.inc").write_text(state)
            (work / "intel_gen95_stage.inc").write_text(definition(source, "enum class Gen95Stage") + ";\n")
            (work / "intel_runtime_production.inc").write_text(
                "\n\n".join(definition(source, signature) for signature in signatures))
            (work / "intel_gen95_prepare.inc").write_text(
                definition(source, "G2DStatus prepare_intel_gen95("))
            # Haswell's executable needs the same Gen9 selector called by the
            # runtime, without linking an unused second complete GPU owner.
            selector = definition((ROOT / "kmod/gpu/intel/intel_skylake_device.cpp").read_text(),
                                  "bool SkylakeGpu::supports(")
            (work / "intel_runtime_skylake_selector.inc").write_text(selector)
            binary = work / "runtime-recovery"
            backend_sources = (
                ("intel_skylake_device.cpp", "intel_skylake_ring.cpp", "intel_skylake_display.cpp",
                 "intel_skylake_cursor.cpp", "intel_skylake_backend.cpp", "intel_skylake_compute.cpp",
                 "intel_skylake_render.cpp") if skylake else
                ("intel_backend.cpp", "intel_device.cpp", "intel_display.cpp", "intel_ring.cpp",
                 "intel_compute.cpp", "intel_render_ring.cpp")
            )
            command = [compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                       "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                       "-I", str(work), "-idirafter", str(ROOT / "include"),
                       "-DXJ380_RUNTIME_SKYLAKE=" + str(int(skylake)),
                       str(ROOT / "tests/intel_runtime_recovery_harness.cpp")]
            command += [str(ROOT / "kmod/gpu/intel" / name)
                        for name in (*backend_sources, "intel_memory.cpp", "intel_command.cpp")]
            command.append(str(ROOT / "kmod/graphics/managed_compositor.cpp"))
            command += [str(ROOT / "tests/graphics_perf_disabled.cpp")]
            command += [str(ROOT / "kernel/graphics2d" / name)
                        for name in ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")]
            command += ["-Wl,--wrap=g2d_register_driver3"]
            if skylake:
                command += ["-Wl,--wrap=g2d_register_display"]
            subprocess.run(command + ["-o", str(binary)], check=True, cwd=ROOT, timeout=120)
            subprocess.run([str(binary)], check=True, timeout=45, env={
                **os.environ, "ASAN_OPTIONS": "detect_leaks=1:halt_on_error=1",
                "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_haswell_runtime_waits_for_complete_scene(self):
        self.run_backend(False)

    def test_skylake_runtime_waits_for_complete_scene(self):
        self.run_backend(True)


if __name__ == "__main__":
    unittest.main()
