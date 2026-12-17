# SPDX-License-Identifier: Apache-2.0
"""All six directory hash versions checked against frozen independent debugfs output."""
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
ORACLE = ROOT / "tests/fixtures/ext4_directory_hash_oracle.json"


class Ext4DirectoryHashTests(unittest.TestCase):
    def test_528_frozen_linux_hash_vectors(self):
        frozen = json.loads(ORACLE.read_text())
        self.assertEqual(len(frozen["vectors"]), 528)
        with tempfile.TemporaryDirectory(prefix="xj380-directory-hash-") as directory:
            binary = Path(directory) / "hash"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            str(ROOT / "OpenXJ380/driver/fs/ext4/directory_hash.cpp"),
                            str(ROOT / "tests/ext4_directory_hash_harness.cpp"), "-o", str(binary)], check=True)
            requests = []
            for entry in frozen["vectors"]:
                requests.append(" ".join([str(entry["version"]), *entry["seed_words"], entry["name_hex"] or "-"]))
            result = subprocess.run([str(binary)], input="\n".join(requests) + "\n", text=True,
                                    capture_output=True, check=True, timeout=15,
                                    env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                         "UBSAN_OPTIONS": "halt_on_error=1"})
            lines = result.stdout.splitlines()
            self.assertEqual(len(lines), 528)
            for entry, line in zip(frozen["vectors"], lines):
                with self.subTest(version=entry["version"], name=entry["name_hex"], seed=entry["seed_words"]):
                    error, major, minor = line.split()
                    self.assertEqual((error, major, minor), ("0", entry["major"], entry["minor"]))

    def test_frozen_oracle_matches_independently_invoked_debugfs(self):
        frozen = json.loads(ORACLE.read_text())
        for entry in frozen["vectors"]:
            name = bytes.fromhex(entry["name_hex"])
            seed = b" -s " + entry["seed_uuid"].encode() if entry["seed_uuid"] else b""
            command = b"dx_hash -h " + str(entry["version"]).encode() + seed + b' "' + name + b'"'
            result = subprocess.run([b"debugfs", b"-R", command, b"/dev/null"], capture_output=True, timeout=10)
            actual = re.search(rb"is 0x([0-9a-fA-F]+) \(minor 0x([0-9a-fA-F]+)\)", result.stdout)
            self.assertIsNotNone(actual, result.stdout + result.stderr)
            self.assertEqual((int(actual[1], 16), int(actual[2], 16)),
                             (int(entry["major"], 16), int(entry["minor"], 16)))
        collision = json.loads((ROOT / "tests/fixtures/ext4_directory_hash_collision.json").read_text())
        self.assertEqual(collision["entries"][0]["major"], collision["entries"][1]["major"])
        for entry in collision["entries"]:
            command = ("dx_hash -h 1 -s " + collision["seed_uuid"] + ' "' + entry["name"] + '"').encode()
            result = subprocess.run([b"debugfs", b"-R", command, b"/dev/null"], capture_output=True, timeout=10)
            actual = re.search(rb"is 0x([0-9a-fA-F]+) \(minor 0x([0-9a-fA-F]+)\)", result.stdout)
            self.assertIsNotNone(actual, result.stdout + result.stderr)
            self.assertEqual((int(actual[1], 16), int(actual[2], 16)),
                             (int(entry["major"], 16), int(entry["minor"], 16)))


if __name__ == "__main__":
    unittest.main()
