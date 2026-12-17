# SPDX-License-Identifier: Apache-2.0
"""Actual GPT parser and root selector reject ambiguous bindings without mounts."""
from pathlib import Path
import os
import struct
import subprocess
import tempfile
import unittest
import uuid
import zlib

ROOT = Path(__file__).resolve().parents[1]


def disk_fixture():
    raw = bytearray(1024 * 512)
    raw[510:512] = b"\x55\xaa"
    raw[450] = 0xEE
    struct.pack_into("<II", raw, 454, 1, 1023)
    types = ["0fc63daf-8483-4772-8e79-3d69d8477de4", "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"]
    identifiers = [uuid.UUID(int=i).bytes_le for i in (1, 2, 3)]
    for i, (kind, start, end) in enumerate(zip(types, (40, 701), (700, 900))):
        offset = 1024 + i * 128
        raw[offset:offset + 16] = uuid.UUID(kind).bytes_le
        raw[offset + 16:offset + 32] = identifiers[i + 1]
        struct.pack_into("<QQ", raw, offset + 32, start, end)
    raw[512:520] = b"EFI PART"
    struct.pack_into("<IIIIQQQQ", raw, 520, 0x10000, 92, 0, 0, 1, 1023, 34, 990)
    raw[568:584] = identifiers[0]
    struct.pack_into("<QIII", raw, 584, 2, 128, 128, zlib.crc32(raw[1024:17408]))
    struct.pack_into("<I", raw, 528, zlib.crc32(raw[512:604]))
    return raw


class BoundRootSelectionTests(unittest.TestCase):
    def test_actual_gpt_inventory_selector_and_no_fallback(self):
        source = (ROOT / "OpenXJ380/driver/fs/partition.cpp").read_text()

        def function(marker):
            start = source.index(marker)
            while source.find(";", start) < source.index("{", start):
                start = source.index(marker, start + len(marker))
            first = source.index("{", start)
            depth, end = 1, first + 1
            while depth:
                depth += (source[end] == "{") - (source[end] == "}")
                end += 1
            return source[start:end]

        markers = ["static void partition_dump_prefix(", "static bool partition_read_exact(",
                   "void format_guid(", "bool is_partition_used(", "static bool partition_lba_range_is_valid(",
                   "static bool partition_guid_present(", "static uint32_t partition_crc32(",
                   "static bool partition_gpt_image_backup_matches(",
                   "static bool partition_gpt_is_strict(", "static bool parse_gpt_partitions(",
                   "static bool try_gpt_at_lba1(", "bool parser_block_device(",
                   "static int partition_select_bound_root(", "static int partition_mount_bound_root(",
                   "void mount_root("]
        types = (ROOT / "OpenXJ380/include/fs/partition.h").read_text()
        types = "\n".join(line for line in types.splitlines() if not line.startswith("#include"))
        with tempfile.TemporaryDirectory(prefix="xj380-bound-selector-") as directory:
            work = Path(directory)
            (work / "partition_types.inc").write_text(types)
            (work / "usb_boot_diagnostics.h").write_bytes((ROOT / "OpenXJ380/include/usb_boot_diagnostics.h").read_bytes())
            identity = function("struct PartitionGptIdentity") + ";\n"
            (work / "partition_production.inc").write_text("\n".join(function(marker) for marker in markers))
            (work / "partition_identity.inc").write_text(identity)
            (work / "disk.img").write_bytes(disk_fixture())
            binary = work / "selector"
            subprocess.run(["clang++", "-std=c++17", "-DXHCI_BUILTIN", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            "-iquote", str(ROOT / "OpenXJ380/include/efi"),
                            str(ROOT / "tests/bound_root_selection_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary), str(work / "disk.img")], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
