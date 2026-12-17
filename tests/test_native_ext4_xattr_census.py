# SPDX-License-Identifier: Apache-2.0
"""Keep the global recovery EA-owner proof across bounded counter batches."""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest

from test_native_ext4_xattr import crc32c

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "OpenXJ380/driver/fs/ext4"


def run(*arguments, **options):
    result = subprocess.run(list(map(str, arguments)), capture_output=True, **options)
    if result.returncode:
        raise AssertionError(f"{arguments}: {result.stdout!r}\n{result.stderr.decode(errors='replace')}")
    return result


class NativeExt4XattrCensusTests(unittest.TestCase):
    def test_two_batches_recover_and_reject_an_unrelated_inactive_owner_mismatch(self):
        for program in ("clang++", "mke2fs", "debugfs", "e2fsck"):
            if not shutil.which(program):
                self.skipTest(program + " is required")
        with tempfile.TemporaryDirectory(prefix="xj380-ea-census-") as temporary:
            work = Path(temporary)
            binary = work / "census"
            run("clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                *(CORE / (name + ".cpp") for name in ("native", "journal", "write", "directory_index",
                                                       "directory_hash", "mapping", "namespace", "xattr", "orphan")),
                ROOT / "tests/native_ext4_xattr_census_harness.cpp", "-o", binary)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            fixture = work / "fixture.img"
            with fixture.open("wb") as stream:
                stream.truncate(64 * 1024 * 1024)
            run("mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-I", "256", "-N", "2048",
                "-O", "^orphan_file", "-E", "lazy_itable_init=0,lazy_journal_init=0", fixture)
            empty = work / "empty"
            empty.write_bytes(b"")
            commands = []
            for index in range(1100):
                value = bytearray((byte * 37 + index) & 255 for byte in range(600))
                struct.pack_into("<I", value, 0, index)
                payload = work / f"value-{index}"
                payload.write_bytes(value)
                commands += [f"write {empty} /ea{index:04d}",
                             f"ea_set -f {payload} /ea{index:04d} user.big"]
            script = work / "debugfs.commands"
            script.write_text("\n".join(commands) + "\n")
            run("debugfs", "-w", "-f", script, fixture)
            run("e2fsck", "-fn", fixture)
            pending, recovered = work / "pending.img", work / "recovered.img"
            result = run(binary, fixture, pending, "cut", env=environment, timeout=120)
            self.assertIn(b"torn external EA checkpoint", result.stdout)
            result = run(binary, pending, recovered, "recover", env=environment, timeout=120)
            self.assertIn(b"1100 distinct EA blocks recovered", result.stdout)
            run("e2fsck", "-fn", recovered)

            # The last file is not in the interrupted operation. Corrupt only
            # its legal-looking EA reference count and reseal the block CRC.
            # A journal-target-only census would miss this second-batch owner.
            report = run("debugfs", "-R", "stat /ea1099", fixture).stdout
            physical = int(re.search(rb"File ACL:\s*(\d+)", report)[1])
            data = bytearray(pending.read_bytes())
            offset = physical * 4096
            self.assertEqual(struct.unpack_from("<I", data, offset + 4)[0], 1)
            struct.pack_into("<I", data, offset + 4, 2)
            struct.pack_into("<I", data, offset + 16, 0)
            features = struct.unpack_from("<I", data, 1024 + 0x60)[0]
            seed = (struct.unpack_from("<I", data, 1024 + 0x270)[0] if features & 0x2000 else
                    crc32c(0xFFFFFFFF, data[1024 + 0x68:1024 + 0x78]))
            checksum = crc32c(crc32c(seed, struct.pack("<Q", physical)), data[offset:offset + 4096])
            struct.pack_into("<I", data, offset + 16, checksum)
            bad = work / "unrelated-owner-mismatch.img"
            bad.write_bytes(data)
            result = run(binary, bad, work / "unused.img", "reject", env=environment, timeout=120)
            self.assertIn(b"second-batch owner mismatch refused without writes", result.stdout)
            self.assertEqual(bad.read_bytes(), data)


if __name__ == "__main__":
    unittest.main()
