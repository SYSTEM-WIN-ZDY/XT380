#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Actual bounded registry and device/partition glue, with host IRQ shims."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    brace = source.index("{", start)
    depth = 1
    end = brace + 1
    while depth:
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
        end += 1
    return source[start:end]


def host_core(source):
    source = source.replace("#include <task/pcb.h>", "")
    source = source.replace("#include <task/scheduler.h>", "")
    source = source.replace(function(source, "static uint64_t access_irq_save("),
                            "static uint64_t access_irq_save() { ++host_lock_depth; return 0; }")
    source = source.replace(function(source, "static void access_irq_restore("),
                            "static void access_irq_restore(uint64_t) { --host_lock_depth; }")
    return source


class BlockAccessTest(unittest.TestCase):
    def test_actual_registry_and_device_glue(self):
        with tempfile.TemporaryDirectory(prefix="xj380-block-access-") as temporary:
            work = Path(temporary)
            shutil.copyfile(ROOT / "OpenXJ380/include/block_access.h", work / "block_access.h")
            core = (ROOT / "OpenXJ380/driver/block_access.cpp").read_text()
            (work / "block_access_host.inc").write_text(host_core(core))
            device = (ROOT / "OpenXJ380/driver/device.cpp").read_text()
            pieces = [function(device, "class DeviceManagementGuard") + ";"]
            for marker in ("static int register_device(", "int regist_device(", "int regist_durable_block_device(",
                           "int regist_partition_device(",
                           "void delete_device(", "bool have_vdisk(", "device_t *get_device("):
                pieces.append(function(device, marker))
            partition = (ROOT / "OpenXJ380/driver/fs/partition.cpp").read_text()
            # Skip the forward declarations while extracting the real backends.
            for marker in ("size_t partition_read(int part, uint8_t *buf, size_t number, size_t lba)\n{",
                           "size_t partition_write(int part, uint8_t *buf, size_t number, size_t lba)\n{"):
                pieces.append(function(partition, marker))
            (work / "device_glue.inc").write_text("\n".join(pieces))
            compiler = os.environ.get("CXX", "clang++")
            binary = work / "harness"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-pthread", "-I", str(work),
                            str(ROOT / "tests/block_access_harness.cpp"), "-o", str(binary)], check=True)
            for scenario in ("ranges", "generation", "tickets", "abandon", "exclusive_abandon", "management",
                             "scan", "race", "capabilities", "reap_lease", "reap_io", "reap_management",
                             "reap_shared", "windows", "window_io_abandon", "glue"):
                with self.subTest(scenario=scenario):
                    subprocess.run([str(binary), scenario], check=True,
                                   env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


if __name__ == "__main__":
    unittest.main()
