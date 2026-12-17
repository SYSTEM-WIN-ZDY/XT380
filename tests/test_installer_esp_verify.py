# SPDX-License-Identifier: Apache-2.0
"""Independent bounded ESP readback and final-sector preparation on real FAT32."""
from pathlib import Path
import hashlib
import os
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def run(*args, **kwargs):
    result = subprocess.run(list(map(str, args)), capture_output=True, **kwargs)
    if result.returncode:
        raise AssertionError((args, result.returncode, result.stdout, result.stderr))
    return result


class InstallerEspVerificationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("clang++", "mkfs.fat", "mmd", "mcopy", "mtype", "fsck.fat"):
            if not shutil.which(tool):
                raise unittest.SkipTest(tool + " is required")
        cls.temp = tempfile.TemporaryDirectory(prefix="xj380-installer-esp-verify-")
        cls.work = Path(cls.temp.name)
        cls.binary = cls.work / "verify"
        source = ROOT / "OpenXJ380/kernel/installer/esp_verify.cpp"
        run("clang++", "-std=gnu++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-idirafter", ROOT / "OpenXJ380/include",
            source, ROOT / "tests/installer_esp_verify_harness.cpp", "-o", cls.binary)
        cls.env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                       UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.loader, cls.kernel, placeholder = [cls.work / p for p in ("loader", "kernel", "placeholder")]
        cls.loader.write_bytes(bytes((i * 37 + 9) & 255 for i in range(2049)))
        cls.kernel.write_bytes(bytes((i * 93 + 17) & 255 for i in range(32771)))
        placeholder.write_bytes(bytes(96))
        cls.image = cls.work / "inactive.img"
        with cls.image.open("wb") as stream:
            stream.truncate(64 * 1048576)
        run("mkfs.fat", "-F", "32", "-s", "1", "-S", "512", "-R", "32", cls.image)
        for name in ("/EFI", "/EFI/BOOT", "/EFI/XJ380", "/system"):
            run("mmd", "-i", cls.image, "::" + name)
        for source, name in ((placeholder, "/EFI/XJ380/root.bin"), (cls.loader, "/EFI/BOOT/BOOTX64.EFI"),
                             (cls.kernel, "/system/kernel.krl")):
            run("mcopy", "-i", cls.image, source, "::" + name)
        run("fsck.fat", "-n", cls.image)
        cls.original = hashlib.sha256(cls.image.read_bytes()).hexdigest()

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_read_only_preparation_then_one_sector_host_publication(self):
        publication = self.work / "publication.bin"
        result = run(self.binary, "publish", self.image, self.loader, self.kernel, publication, env=self.env)
        self.assertIn(b"PASS", result.stdout)
        self.assertEqual(hashlib.sha256(self.image.read_bytes()).hexdigest(), self.original)
        data = publication.read_bytes()
        self.assertEqual(len(data), 520)
        offset = struct.unpack_from("<Q", data)[0]
        activated = self.work / "activated.img"
        shutil.copyfile(self.image, activated)
        with activated.open("r+b") as stream:
            stream.seek(offset)
            stream.write(data[8:])
            stream.flush()
            os.fsync(stream.fileno())
        before, after = self.image.read_bytes(), activated.read_bytes()
        self.assertEqual(before[:offset], after[:offset])
        self.assertEqual(before[offset + 96:], after[offset + 96:])
        binding = run("mtype", "-i", activated, "::/EFI/XJ380/root.bin").stdout
        self.assertEqual(binding, data[8:104])
        self.assertEqual(binding[:8], b"XJROOT01")
        self.assertEqual(run("mtype", "-i", activated, "::/system/kernel.krl").stdout, self.kernel.read_bytes())
        self.assertEqual(run("mtype", "-i", activated, "::/EFI/BOOT/BOOTX64.EFI").stdout,
                         self.loader.read_bytes())
        run("fsck.fat", "-n", activated)

    def test_every_read_failure_stops_and_invalid_memory_parameters_make_no_io(self):
        result = run(self.binary, "faults", self.image, self.loader, self.kernel, self.work / "unused",
                     env=self.env, timeout=120)
        self.assertIn(b"PASS", result.stdout)
        self.assertEqual(hashlib.sha256(self.image.read_bytes()).hexdigest(), self.original)

    def test_geometry_namespace_mirrors_payload_chains_and_lost_allocations_are_refused(self):
        result = run(self.binary, "corrupt", self.image, self.loader, self.kernel, self.work / "unused",
                     env=self.env)
        self.assertIn(b"corruptions=22", result.stdout)
        self.assertEqual(hashlib.sha256(self.image.read_bytes()).hexdigest(), self.original)


if __name__ == "__main__":
    unittest.main()
