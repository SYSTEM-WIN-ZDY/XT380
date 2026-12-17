"""Check NVIDIA firmware admission, GSP startup and pixel programs on a host."""

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
NVIDIA = ROOT / "kmod/gpu/nvidia"


class NvidiaBlackwellTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("g++")
        if not compiler:
            raise unittest.SkipTest("A host C++ compiler is required")
        work = tempfile.TemporaryDirectory(prefix="xj380-nvidia-gsp-")
        cls.addClassCleanup(work.cleanup)
        directory = Path(work.name)
        cls.binary = directory / "nvidia"
        cls.copy_binary = directory / "nvidia-copy"
        boot_sources = ("firmware.cpp", "gsp_queue.cpp", "boot.cpp", "falcon.cpp")
        cls.compile_harness(compiler, "nvidia_gsp_harness.cpp", cls.binary, boot_sources,
                            link_args=("-Wl,--wrap=memcpy",))
        core = [ROOT / "kernel/graphics2d" / name for name in ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")]
        core += [ROOT / "tests/graphics_perf_disabled.cpp", ROOT / "graphics/window/paint_batch.cpp",
                 ROOT / "kmod/graphics/managed_compositor.cpp"]
        hosted = directory / "include"
        # Compile the production recorder with hosted heap, libc and logging declarations.
        for filename, declaration in {
            "mm/alloc/alloc.h": "#include <cstdlib>",
            "krlibc.h": "#include <cstring>",
            "proto.hpp": "void write_serial_fmt(const char *, ...);\nvoid write_serial_string(const char *);",
            "fs/vfs/vfs.h": (
                "#include <cstddef>\nenum { file_none = 1 };\nstruct vfs_node { int type; size_t size; };\n"
                "using vfs_node_t = vfs_node *;\nvfs_node_t vfs_open(const char *);\n"
                "int vfs_close(vfs_node_t);\nsize_t vfs_read(vfs_node_t, void *, size_t, size_t);"
            ),
        }.items():
            header = hosted / filename
            header.parent.mkdir(parents=True, exist_ok=True)
            header.write_text(f"#pragma once\n{declaration}\n")
        cls.compile_harness(compiler, "nvidia_copy_harness.cpp", cls.copy_binary,
                            boot_sources + ("copy_engine.cpp", "copy_channel.cpp", "copy_probe.cpp",
                                            "copy_backend.cpp", "compute_engine.cpp", "gr_channel.cpp", "gr_probe.cpp",
                                            "scanout.cpp", "probe.cpp"),
                            core, hosted, link_args=("-Wl,--wrap=malloc",))

    @staticmethod
    def compile_harness(compiler, harness, binary, sources, extra_sources=(), hosted=None, link_args=()):
        subprocess.run([
            compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
            "-pthread", "-fno-builtin",
            *(("-I", str(hosted)) if hosted else ()), "-idirafter", str(ROOT / "include"),
            str(ROOT / "tests" / harness),
            *(str(NVIDIA / file) for file in sources),
            *map(str, extra_sources),
            *link_args,
            "-o", str(binary),
        ], check=True, timeout=60)

    @staticmethod
    def run_harness(binary, *arguments):
        subprocess.run([binary, *arguments], check=True, timeout=30, env={
            **os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1",
        })

    def test_boundaries_and_variable_reads_of_firmware(self):
        self.run_harness(self.binary, "firmware")

    def test_command_and_completion_queue_wrap_and_corruption(self):
        self.run_harness(self.binary, "queue")

    def test_completion_queue_checks_the_copied_status_payload(self):
        self.run_harness(self.binary, "queue-snapshot")

    def test_mailbox_startup_and_dma_ownership(self):
        self.run_harness(self.binary, "boot")

    def test_fsp_ready_before_wpr_ownership_check_after_d3hot(self):
        for case in ("fsp-powering-up", "fsp-wpr-owned", "fsp-wpr-unreadable"):
            with self.subTest(case=case):
                self.run_harness(self.binary, case)

    def test_r570_extended_guest_handshake_precedes_static_hardware_query(self):
        self.run_harness(self.binary, "guest-extension")

    def test_blackwell_board_admission(self):
        self.run_harness(self.binary, "boards")

    def test_desktop_selects_the_firmware_console_before_offscreen_gpu(self):
        self.run_harness(self.copy_binary, "desktop-selection")

    def test_blackwell_console_requires_retained_display_counter_progress(self):
        for case in ("console-slow-counter", "console-head-fault-before", "console-head-fault-after",
                     "console-counter-reset"):
            with self.subTest(case=case):
                self.run_harness(self.binary, case)

    def test_ada_firmware_and_board_rom_bounds(self):
        self.run_harness(self.binary, "ada-firmware")

    def test_ada_firmware_probe_checks_pci_and_restores_decode(self):
        self.run_harness(self.binary, "ada-probe")

    def test_ada_eeprom_grant_before_board_firmware_is_read(self):
        self.run_harness(self.binary, "ada-eeprom")

    def test_ada_sec2_boot_rpc_and_dma_ownership(self):
        self.run_harness(self.binary, "ada-boot")

    def test_ada_console_boot_preserves_bar1_and_scanning_heads(self):
        self.run_harness(self.binary, "ada-console")

    def test_ada_copy_channel_and_resident_surfaces(self):
        self.run_harness(self.copy_binary, "ada")

    def test_ada_graphics_context_and_resident_compute_frames(self):
        self.run_harness(self.copy_binary, "ada-gr")

    def test_ada_console_and_hybrid_display_from_resident_surface(self):
        self.run_harness(self.copy_binary, "ada-scanout")

    def test_ampere_pci_and_falcon_boot(self):
        self.run_harness(self.binary, "ampere-probe")
        self.run_harness(self.binary, "ampere-boot")

    def test_ampere_console_boot_preserves_bar1_and_scanning_heads(self):
        self.run_harness(self.binary, "ampere-console")

    def test_ampere_copy_and_compute_channels(self):
        self.run_harness(self.copy_binary, "ampere")
        self.run_harness(self.copy_binary, "ampere-gr")

    def test_ampere_console_and_hybrid_display_from_resident_surface(self):
        self.run_harness(self.copy_binary, "ampere-scanout")

    def test_copy_engine_batch_readback_and_failures(self):
        self.run_harness(self.copy_binary)

    def test_graphics_context_and_resident_compute_frames(self):
        self.run_harness(self.copy_binary, "gr")

    def test_gr_context_uses_firmware_pm_size_and_alignment(self):
        self.run_harness(self.copy_binary, "gr-context-pm")

    def test_gr_context_omits_unsupported_optional_buffers(self):
        self.run_harness(self.copy_binary, "gr-context-optional")

    def test_gr_context_fecs_uses_coherent_system_memory(self):
        self.run_harness(self.copy_binary, "gr-context-fecs")

    def test_idle_gsp_fault_blocks_copy_and_compute_submission(self):
        self.run_harness(self.copy_binary, "idle-copy")
        self.run_harness(self.copy_binary, "idle-gr")

    def test_firmware_fault_replays_cpu_frame_after_rm_free(self):
        self.run_harness(self.copy_binary, "fault-replay")

    def test_resumes_native_display_only_after_late_completion_and_rm_retirement(self):
        self.run_harness(self.binary, "restart-pci-binding")
        self.run_harness(self.copy_binary, "display-restart")

    def test_display_restart_rechecks_bar_after_gsp_notifications(self):
        self.run_harness(self.copy_binary, "display-restart-binding")

    def test_firmware_busy_free_is_retryable_and_preserves_dma(self):
        self.run_harness(self.copy_binary, "busy-free")

    def test_startup_retries_busy_frees_before_reopening_compact_graphics(self):
        self.run_harness(self.copy_binary, "startup-busy-free")

    def test_copy_admission_preserves_compute_on_dma_pressure(self):
        self.run_harness(self.copy_binary, "copy-admission-pressure")

    def test_firmware_fault_during_channel_admission_preserves_rm_acknowledgement(self):
        self.run_harness(self.copy_binary, "admission-fault")

    def test_console_and_hybrid_display_from_resident_surface(self):
        self.run_harness(self.copy_binary, "scanout")

    def test_copy_and_display_retry_after_gsp_notifications(self):
        self.run_harness(self.copy_binary, "copy-notifications")
        self.run_harness(self.copy_binary, "present-notifications")

    def test_delayed_status_replay_waits_for_verified_successor(self):
        self.run_harness(self.copy_binary, "delayed-status")

    def test_command_backpressure_keeps_unsent_requests_retryable(self):
        self.run_harness(self.copy_binary, "command-backpressure")

    def test_console_alias_mismatch_republishes_resident_gpu_frame(self):
        self.run_harness(self.copy_binary, "console-alias")

    def test_console_binding_is_checked_before_and_after_native_and_gop_writes(self):
        self.run_harness(self.copy_binary, "scanout-binding")

    def test_hybrid_output_checks_the_display_owners_bar_and_power(self):
        self.run_harness(self.copy_binary, "hybrid-output-binding")

    def test_full_surface_transfers_reuse_staging_on_direct_and_hybrid_scanout(self):
        self.run_harness(self.copy_binary, "surface-transfer")

    def test_resident_compaction_preserves_live_pixels_and_scanout(self):
        self.run_harness(self.copy_binary, "resident-compaction")

    def test_resident_compaction_pins_dma_until_late_completion(self):
        self.run_harness(self.copy_binary, "resident-compaction-late")

    def test_product_window_paint_reaches_resident_composition_and_scanout(self):
        self.run_harness(self.copy_binary, "product-paint")

    def test_compute_program_source_fingerprint(self):
        sources = (NVIDIA / "compute_pixels.cu").read_bytes() + (NVIDIA / "compute_pixels.h").read_bytes()
        for header in ("compute_pixels_binary.h", "compute_pixels_ada_binary.h", "compute_pixels_ampere_binary.h",
                       "compute_pixels_turing_binary.h"):
            self.assertIn("Source SHA-256 " + hashlib.sha256(sources).hexdigest(),
                          (NVIDIA / header).read_text())

    def test_reassemble_sm120_pixel_program(self):
        self.reassemble_pixel_program(120)

    def test_reassemble_sm89_pixel_program(self):
        self.reassemble_pixel_program(89)

    def test_reassemble_sm86_pixel_program(self):
        self.reassemble_pixel_program(86)

    def test_reassemble_sm75_pixel_program(self):
        self.reassemble_pixel_program(75)

    def test_turing_pci_and_firmware_variant_and_rom_validation(self):
        self.run_harness(self.binary, "turing-firmware")

    def test_turing_legacy_falcon_boot_and_console_ownership(self):
        self.run_harness(self.binary, "turing-boot")

    def test_turing_copy_and_compute_channels(self):
        self.run_harness(self.copy_binary, "turing")
        self.run_harness(self.copy_binary, "turing-gr")

    def test_turing_console_and_hybrid_display_from_resident_surface(self):
        self.run_harness(self.copy_binary, "turing-scanout")

    def reassemble_pixel_program(self, sm):
        ptxas = os.environ.get("NVIDIA_PTXAS") or shutil.which("ptxas")
        clang = os.environ.get("NVIDIA_CLANG") or shutil.which("clang++")
        if not ptxas or not clang:
            self.skipTest("Clang and NVIDIA ptxas are required to reproduce device code")
        subprocess.run([sys.executable, ROOT / "tools/gen_nvidia_pixels.py",
                        "--clang", clang, "--ptxas", ptxas, "--sm", str(sm), "--check"], check=True, timeout=120)

    def test_signed_570_190_containers(self):
        self.check_signed_containers(
            "blackwell", "XJ380_NVIDIA_FIRMWARE_DIR", "actual",
            ("ga102-gsp-570.190.bin", "gb202-bootloader-570.190.bin", "gb202-fmc-570.190.bin"),
        )

    def test_signed_ada_570_190_containers(self):
        self.check_signed_containers(
            "ada", "XJ380_NVIDIA_ADA_FIRMWARE_DIR", "ada-actual",
            ("ga102-gsp-570.190.bin", "ad102-bootloader-570.190.bin", "ad102-booter-load-570.190.bin"),
        )

    def test_signed_ampere_570_190_containers(self):
        self.check_signed_containers(
            "ampere", "XJ380_NVIDIA_AMPERE_FIRMWARE_DIR", "ampere-actual",
            ("ga102-gsp-570.190.bin", "ga102-bootloader-570.190.bin", "ga102-booter-load-570.190.bin"),
        )

    def test_signed_turing_570_190_containers(self):
        self.check_signed_containers(
            "turing", "XJ380_NVIDIA_TURING_FIRMWARE_DIR", "turing-actual",
            ("tu102-gsp-570.190.bin", "tu102-bootloader-570.190.bin", "tu102-booter-load-570.190.bin",
             "tu116-booter-load-570.190.bin", "tu102-sec2-loader-570.190.bin"),
        )

    def check_signed_containers(self, family, env_name, case, names):
        asset_dir = os.environ.get(env_name)
        if not asset_dir:
            self.skipTest(f"Set {env_name} for the external signed fixture")
        prepare = [sys.executable, ROOT / "tools/prepare_nvidia_firmware.py", "--family", family]
        with tempfile.TemporaryDirectory(prefix="xj380-nvidia-firmware-") as folder:
            subprocess.run([*prepare, asset_dir, "--system-root", folder], check=True, timeout=30)
            staged = Path(folder) / "system/firmware/nvidia"
            self.run_harness(self.binary, case, *(staged / name for name in names))
            with (staged / names[2]).open("r+b") as modified:
                byte = modified.read(1)
                modified.seek(0)
                modified.write(bytes([byte[0] ^ 0x80]))
            rejected = subprocess.run([*prepare, staged], capture_output=True, text=True, timeout=30)
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn("unexpected SHA-256 digest", rejected.stderr)


if __name__ == "__main__":
    unittest.main()
