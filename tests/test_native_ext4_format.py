# SPDX-License-Identifier: Apache-2.0
"""Original offline ext4 formatter, Linux oracles, native writes and publication cuts."""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"


def run(*arguments, **options):
    result = subprocess.run(list(map(str, arguments)), capture_output=True, **options)
    if result.returncode:
        raise AssertionError(f"{arguments}: {result.returncode}\n"
                             f"{result.stdout.decode(errors='replace')}\n{result.stderr.decode(errors='replace')}")
    return result


class NativeExt4FormatTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("clang++", "nm", "debugfs", "e2fsck"):
            if not shutil.which(tool):
                raise unittest.SkipTest(tool + " is required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-native-format-")
        cls.work = Path(cls.temporary.name)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        cls.formatter = cls.work / "formatter"
        cls.faults = cls.work / "faults"
        units = ["native", "journal", "write", "directory_index", "directory_hash", "mapping", "orphan",
                 "xattr", "attributes", "namespace"]
        flags = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                 "-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        run(*flags, CORE / "format.cpp", ROOT / "tests/native_ext4_format_harness.cpp",
            *(CORE / (name + ".cpp") for name in units), "-o", cls.formatter)
        run(*flags, CORE / "format.cpp", ROOT / "tests/native_ext4_format_faults.cpp", CORE / "native.cpp",
            "-o", cls.faults)
        cls.initial = cls.work / "initial32.img"
        run(cls.formatter, cls.initial, 32, 4, "format", env=cls.environment)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def fsck(self, image, backup=None):
        arguments = ["e2fsck", "-fn"]
        if backup is not None:
            arguments.extend(("-b", str(backup), "-B", "4096"))
        result = run(*arguments, image)
        self.assertIn(b"Pass 5:", result.stdout)

    def test_bad_parameters_and_publication_failure_states(self):
        message = run(self.faults, self.initial, self.work, env=self.environment, timeout=45).stdout
        self.assertIn(b"13 invalid parameter/geometry cases rejected with zero I/O", message)
        self.assertIn(b"32 formatter failure states", message)
        self.assertIn(b"first error stops all I/O", message)
        valid = list(self.work.glob("valid-model*-cut*.img"))
        counts = re.search(rb"(\d+) intact old FS, (\d+) complete durable new FS", message)
        self.assertIsNotNone(counts)
        self.assertEqual(len(valid), int(counts[1]) + int(counts[2]))
        for image in valid:
            with self.subTest(crash=image.name):
                self.fsck(image)

    def test_freestanding_object_has_no_runtime_dependencies(self):
        output = self.work / "format.freestanding.o"
        run("clang++", "-std=gnu++17", "-O2", "-ffreestanding", "-fno-builtin", "-nostdinc", "-nostdlib",
            "-fno-exceptions", "-fno-rtti", "-fno-stack-protector", "-mno-red-zone",
            "-I", ROOT / "OpenXJ380/include", "-c", CORE / "format.cpp", "-o", output)
        self.assertEqual(run("nm", "-u", output).stdout, b"")

    def test_linux_clean_native_mutations_and_sparse_geometry(self):
        matrix = ((32, 4), (32, 5), (62, 4), (128, 4), (129, 4), (958, 32), (3073, 32), (8193, 4))
        features = {"has_journal", "ext_attr", "dir_index", "filetype", "extent", "64bit", "flex_bg",
                    "sparse_super", "large_file", "huge_file", "dir_nlink", "extra_isize", "metadata_csum"}
        for size, journal in matrix:
            with self.subTest(mib=size, journal_mib=journal):
                image = self.work / f"formatted-{size}MiB-j{journal}.img"
                run(self.formatter, image, size, journal, "format", env=self.environment, timeout=45)
                self.fsck(image)
                stats = run("debugfs", "-R", "stats", image).stdout.decode()
                actual = next(line.split(":", 1)[1].split() for line in stats.splitlines()
                              if line.startswith("Filesystem features:"))
                self.assertEqual(set(actual), features)
                if size >= 129:
                    self.fsck(image, 32768)
                if size == 8193:
                    self.fsck(image, 49 * 32768)
                with image.open("rb") as stream:
                    stream.seek(1024)
                    superblock = stream.read(1024)
                    groups = ((struct.unpack_from("<I", superblock, 4)[0] - 1) // 32768) + 1
                    stream.seek(4096)
                    descriptors = stream.read(groups * 64)
                    if size == 129:
                        table = struct.unpack_from("<I", descriptors, 64 + 8)[0]
                        # A 512-block inode table cannot fit the 256-block final group.
                        self.assertLess(table, 32768)
                    journal_inode = struct.unpack_from("<I", descriptors, 8)[0] * 4096 + 7 * 256
                    stream.seek(journal_inode + 0x3c)
                    journal_first, = struct.unpack("<I", stream.read(4))
                    stream.seek(journal_first * 4096 + 0x28)
                    self.assertEqual(struct.unpack(">I", stream.read(4))[0], 0x11)
                run(self.formatter, image, size, journal, "exercise-existing", env=self.environment, timeout=45)
                self.fsck(image)
                expected = bytes((i * 71 + 31) % 251 for i in range(4097))
                self.assertEqual(run("debugfs", "-R", "cat /format-proof", image).stdout, expected)
                value = self.work / "attribute.bin"
                run("debugfs", "-R", f"ea_get -f {value} /format-proof user.formatted", image)
                self.assertEqual(value.read_bytes(), b"9" * 600)
                self.assertNotIn(b"Inode:", run("debugfs", "-R", "stat /temporary", image).stdout)


if __name__ == "__main__":
    unittest.main()
