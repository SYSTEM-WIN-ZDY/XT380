#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Actual devfs and FAT lifetime glue against the real bounded lease registry."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

from test_block_access import ROOT, function, host_core


class BlockGlueTest(unittest.TestCase):
    def test_devfs_identity_and_fat_mount_format_lifetimes(self):
        with tempfile.TemporaryDirectory(prefix="xj380-block-glue-") as temporary:
            work = Path(temporary)
            shutil.copyfile(ROOT / "OpenXJ380/include/block_access.h", work / "block_access.h")
            (work / "block_access_host.inc").write_text(host_core(
                (ROOT / "OpenXJ380/driver/block_access.cpp").read_text()))
            devfs = (ROOT / "OpenXJ380/driver/fs/vfs/dev.cpp").read_text()
            pieces = [function(devfs, "struct RegisteredDeviceHandle") + ";"]
            for marker in ("static uint64_t handle_generation(", "int block_access_resolve_node(",
                           "size_t devfs_read(", "size_t devfs_write(", "static errno_t devfs_ioctl(",
                           "static errno_t devfs_poll(", "static void *devfs_map("):
                pieces.append(function(devfs, marker))
            (work / "devfs_glue.inc").write_text("\n".join(pieces))
            fat = (ROOT / "OpenXJ380/driver/fs/fatfs/fatfs.cpp").read_text()
            (work / "fat_gate_helpers.inc").write_text("\n".join(function(fat, marker) for marker in
                ("static bool fatfs_has_failed(", "static void fatfs_poison(")))
            (work / "fat_glue.inc").write_text("\n".join(function(fat, marker) for marker in
                ("int fatfs_set_serial(unsigned drive", "int fatfs_format_node(", "errno_t fatfs_mount(", "int fatfs_unmount_checked(", "void fatfs_unmount(",
                 "bool fatfs_close(", "static int fatfs_prepare_unmount(")))
            binary = work / "harness"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-parameter", "-g", "-O1", "-fsanitize=address,undefined",
                            "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/block_access_glue_harness.cpp"), "-o", str(binary)], check=True)
            for case in ("normal", "failed_format", "failed_preflight", "failed_mount", "no_filesystem", "stale_devfs",
                         "stream_to_block", "block_to_stream", "unknown_flush", "late_close_error",
                         "late_unmount_error"):
                with self.subTest(case=case):
                    subprocess.run([str(binary), case], check=True,
                                   env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


if __name__ == "__main__":
    unittest.main()
