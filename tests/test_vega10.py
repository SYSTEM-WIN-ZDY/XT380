import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
AMD = ROOT / "kmod/gpu/amd"


class Vega10Tests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("g++")
        if not compiler:
            raise unittest.SkipTest("A host C++ compiler is required")
        temporary = tempfile.TemporaryDirectory(prefix="xj380-vega10-")
        cls.addClassCleanup(temporary.cleanup)
        work = Path(temporary.name)
        cls.binary = work / "vega10"
        (work / "mm/alloc").mkdir(parents=True)
        (work / "mm/alloc/alloc.h").write_text("#pragma once\n#include <cstdlib>\n")
        (work / "krlibc.h").write_text("#pragma once\n#include <cstring>\n")
        (work / "proto.hpp").write_text("#pragma once\nvoid write_serial_fmt(const char *, ...);\n"
                                        "void write_serial_string(const char *);\n")
        (work / "fs/vfs").mkdir(parents=True)
        (work / "fs/vfs/vfs.h").write_text(
            "#pragma once\n#include <cstddef>\nenum { file_none = 1 };\nstruct vfs_node { int type; size_t size; };\n"
            "using vfs_node_t = vfs_node *;\nvfs_node_t vfs_open(const char *);\n"
            "int vfs_close(vfs_node_t);\nsize_t vfs_read(vfs_node_t, void *, size_t, size_t);\n"
        )
        sources = ("vega_io", "vega10_memory", "vega10_psp", "vega10_sdma", "vega10_firmware",
                   "vega10_copy_test", "vega10_mec", "vega10_compute_test", "vega10_backend", "probe")
        core = [ROOT / "kernel/graphics2d" / name for name in ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")]
        core.append(ROOT / "tests/graphics_perf_disabled.cpp")
        subprocess.run([
            compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
            "-I", work, "-I", AMD, "-idirafter", ROOT / "include",
            ROOT / "tests/vega10_copy_harness.cpp", *(AMD / (s + ".cpp") for s in sources),
            ROOT / "graphics/window/paint_batch.cpp",
            *core, "-o", cls.binary,
        ], check=True, timeout=60)

    def run_harness(self, *args):
        subprocess.run(
            [self.binary, *args], check=True, timeout=40,
            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"},
        )

    def test_vram_exclusions_fences_and_ring_wrap(self):
        self.run_harness()

    def test_product_admits_vega10_workstation_pci_ids(self):
        self.run_harness("pci-admission")

    def test_workstation_board_rom_and_direct_dce_pixels(self):
        firmware = self.check_firmware("sos", "mec", "rlc")
        for device in ("6861", "6863", "6868"):
            with self.subTest(device=device):
                self.run_harness("workstation-dce", firmware, device)

    def check_firmware(self, *names):
        firmware = os.environ.get("XJ380_VEGA10_FIRMWARE_DIR")
        if not firmware:
            self.skipTest("Set XJ380_VEGA10_FIRMWARE_DIR to the external linux-firmware 20241110 fixtures")
        manifest = (AMD / "vega10_firmware.cpp").read_text()
        for name in names:
            path = Path(firmware) / f"vega10_{name}.bin"
            self.assertIn(hashlib.sha256(path.read_bytes()).hexdigest(), manifest)
        return firmware

    def test_signed_inputs_psp_and_two_pixel_batches(self):
        self.run_harness(self.check_firmware("sos", "sdma", "sdma1"))

    def test_mec_firmware_ordered_pixel_batches_and_queue_retirement(self):
        self.run_harness("mec", self.check_firmware("sos", "mec", "rlc"))

    def test_device_frames_resident_damage_gop_and_recovery(self):
        self.run_harness("desktop", self.check_firmware("sos", "mec", "rlc"))

    def test_direct_dce_damage_binds_latched_scanout_and_retires(self):
        self.run_harness("dce", self.check_firmware("sos", "mec", "rlc"))

    def test_dce_admission_waits_for_startup_latch_and_keeps_mec_output(self):
        self.run_harness("dce-startup-latch", self.check_firmware("sos", "mec", "rlc"))

    def test_owned_gop_aperture_uses_mec_copy_and_retires(self):
        self.run_harness("gop-copy", self.check_firmware("sos", "mec", "rlc"))

    def test_small_aperture_retains_and_presents_device_surfaces(self):
        firmware = self.check_firmware("sos", "mec", "rlc")
        for case in ("dce-small-bar", "gop-copy-small-bar"):
            with self.subTest(case=case):
                self.run_harness(case, firmware)

    def test_first_device_output_rejects_corruption_after_completed_fence(self):
        firmware = self.check_firmware("sos", "mec", "rlc")
        for case in ("dce-corrupt", "gop-copy-corrupt"):
            with self.subTest(case=case):
                self.run_harness(case, firmware)

    def test_gfx900_program_rebuilds_byte_for_byte(self):
        if not shutil.which("clang++-18"):
            self.skipTest("AMDGPU-capable Clang 18 is required")
        subprocess.run(["python3", ROOT / "tools/gen_vega10_pixels.py", "--check"], check=True, timeout=40)


if __name__ == "__main__":
    unittest.main()
