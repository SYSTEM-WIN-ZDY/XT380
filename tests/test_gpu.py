"""Production GPU transport checks, independent of any kernel/desktop mock."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class GpuTests(unittest.TestCase):
    def test_svga_restart_owner_and_binding(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-svga-restart-") as work:
            binary = Path(work) / "restart"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/svga_restart_harness.cpp"),
                *(str(ROOT / "kmod/gpu/svga" / name) for name in
                  ("svga_command.cpp", "vmware_svga.cpp", "svga_fifo.cpp")), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_virtio_reset_and_restart_ownership(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-virtio-restart-") as work:
            binary = Path(work) / "restart"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"),
                str(ROOT / "tests/virtio_restart_harness.cpp"),
                *(str(ROOT / "kmod/gpu/virtio" / name) for name in
                  ("virtio_transport.cpp", "virtio_gpu.cpp", "split_queue.cpp")), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_svga_quiesce_observes_accepted_native_work(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-svga-quiesce-") as work:
            binary = Path(work) / "quiesce"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/svga_quiesce_harness.cpp"),
                *(str(ROOT / "kmod/gpu/svga" / name) for name in
                  ("svga_command.cpp", "vmware_svga.cpp", "svga_fifo.cpp")), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_skylake_execlists_submission_and_retirement(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-skylake-execlists-") as work:
            binary = Path(work) / "render"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/intel_skylake_render_harness.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_skylake_render.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_skylake_compute.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_skylake_compute_state_and_fences(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-skylake-compute-") as work:
            binary = Path(work) / "compute"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/intel_skylake_compute_harness.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_skylake_compute.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_haswell_render_ring_submission_and_retirement(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-haswell-render-ring-") as work:
            binary = Path(work) / "ring"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/intel_render_ring_harness.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_render_ring.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_compute.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_haswell_compute_state_and_fences(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-haswell-compute-") as work:
            binary = Path(work) / "compute"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/intel_compute_harness.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_compute.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_haswell_device_ownership_and_blt_readback(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-intel-owner-") as work:
            binary = Path(work) / "owner"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/intel_device_harness.cpp"),
                *(str(ROOT / "kmod/gpu/intel" / name) for name in
                  ("intel_backend.cpp", "intel_device.cpp", "intel_display.cpp", "intel_ring.cpp", "intel_memory.cpp",
                   "intel_compute.cpp", "intel_render_ring.cpp",
                   "intel_command.cpp")),
                str(ROOT / "kmod/graphics/managed_compositor.cpp"),
                str(ROOT / "tests/graphics_perf_disabled.cpp"),
                *(str(ROOT / "kernel/graphics2d" / name) for name in
                  ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")),
                "-Wl,--wrap=g2d_register_driver3", "-o", str(binary),
            ], check=True)
            # Includes exhaustive native pixel and fault recovery cases.
            subprocess.run([binary], check=True, timeout=120,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_managed_desktop_snapshots_and_batching(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-managed-compositor-") as work:
            binary = Path(work) / "compositor"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/managed_compositor_harness.cpp"),
                str(ROOT / "kmod/graphics/managed_compositor.cpp"),
                str(ROOT / "tests/graphics_perf_disabled.cpp"),
                *(str(ROOT / "kernel/graphics2d" / name) for name in
                  ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")),
                "-Wl,--wrap=g2d_surface_create", "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_haswell_ring_submission_and_retirement(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-intel-ring-") as work:
            binary = Path(work) / "ring"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/intel_ring_harness.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_ring.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_command.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_skylake_gen9_blt_ring_submission_and_retirement(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-skylake-ring-") as work:
            binary = Path(work) / "ring"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/intel_skylake_ring_harness.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_skylake_ring.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_command.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_skylake_gen9_device_ownership_and_blt_readback(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-skylake-owner-") as work:
            binary = Path(work) / "owner"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/intel_skylake_device_harness.cpp"),
                *(str(ROOT / "kmod/gpu/intel" / name) for name in
                  ("intel_skylake_device.cpp", "intel_skylake_ring.cpp", "intel_skylake_display.cpp", "intel_skylake_cursor.cpp", "intel_skylake_backend.cpp", "intel_memory.cpp",
                   "intel_skylake_compute.cpp", "intel_skylake_render.cpp", "intel_command.cpp")),
                str(ROOT / "kmod/graphics/managed_compositor.cpp"),
                str(ROOT / "tests/graphics_perf_disabled.cpp"),
                *(str(ROOT / "kernel/graphics2d" / name) for name in ("surface.cpp", "cpu.cpp")),
                str(ROOT / "kernel/graphics2d/driver.cpp"), str(ROOT / "kernel/graphics2d/execution.cpp"),
                "-Wl,--wrap=g2d_register_driver3", "-Wl,--wrap=g2d_register_display", "-o", str(binary),
            ], check=True)
            # Includes exhaustive native pixel and fault recovery cases.
            subprocess.run([binary], check=True, timeout=120,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})
            subprocess.run([binary, "--gen95"], check=True, timeout=120,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_intel_ggtt_page_tables_and_quarantine(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-intel-memory-") as work:
            binary = Path(work) / "memory"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/intel_memory_harness.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_memory.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_intel_generation_specific_blt_wire_and_rejection(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-intel-wire-") as work:
            binary = Path(work) / "wire"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/intel_command_harness.cpp"),
                str(ROOT / "kmod/gpu/intel/intel_command.cpp"),
                str(ROOT / "kernel/graphics2d/surface.cpp"), str(ROOT / "kernel/graphics2d/cpu.cpp"),
                "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_svga_mob_page_tables_and_allocation_rollback(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-svga-memory-") as work:
            binary = Path(work) / "memory"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/svga_memory_harness.cpp"),
                str(ROOT / "kmod/gpu/svga/svga_memory.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_svga_fifo_atomic_publication_and_bounds(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-svga-fifo-") as work:
            binary = Path(work) / "fifo"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/svga_fifo_harness.cpp"),
                str(ROOT / "kmod/gpu/svga/svga_fifo.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_dma_queue_ownership_and_device_responses(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-gpu-queue-") as work:
            binary = Path(work) / "queue"
            subprocess.run([
                compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                "-idirafter", str(ROOT / "include"), str(ROOT / "tests/gpu_queue_harness.cpp"),
                str(ROOT / "kmod/gpu/virtio/split_queue.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([binary], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
