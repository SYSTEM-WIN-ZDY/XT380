# SPDX-License-Identifier: Apache-2.0
"""Actual GPT writer: independent IEEE CRC/header checks and first-error stop.

This does not test durable flush, installation power-cut atomicity or DMA
cancellation. The recording backend never accesses a real block device.
"""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest
import uuid
import zlib

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    brace = source.index("{", start)
    position, depth = brace + 1, 1
    while depth:
        if source[position] == "{":
            depth += 1
        elif source[position] == "}":
            depth -= 1
        position += 1
    return source[start:position]


class InstallerGptTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-installer-gpt-")
        cls.work = Path(cls.temporary.name)
        source = (ROOT / "special/xinstaller.cpp").read_text()
        partition = (ROOT / "OpenXJ380/include/fs/partition.h").read_text()
        mbr = source[source.index("typedef struct {\n    uint8_t status;"):
                     source.index("static volatile int g_installer_running")]
        types = partition[partition.index("struct GPT_DPT {"):partition.index("struct MBR_DPTE {")]
        bodies = [function(source, marker) for marker in (
            "static bool installer_write_sectors(", "static uint32_t installer_crc32(",
            "static void installer_fill_guid(", "static bool installer_write_gpt(")]
        (cls.work / "installer_gpt_production.inc").write_text(mbr + types + "\n".join(bodies))
        cls.binary = cls.work / "harness"
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                        "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(cls.work),
                        str(ROOT / "tests/installer_gpt_harness.cpp"), "-o", str(cls.binary)], check=True)
        cls.environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def capture(self, name, total=131072, first=2048, last=None, sector=512, tail=0,
                failure=0, persistence=0, missing=False, expected=True):
        if last is None:
            last = total - 2049
        output = self.work / (name + ".capture")
        subprocess.run([str(self.binary), str(output), str(total * sector + tail), str(sector), str(first),
                        str(last), str(failure), str(persistence), str(int(missing)), str(int(expected))],
                       check=True, capture_output=True, env=self.environment)
        data = output.read_bytes()
        self.assertEqual(data[:8], b"GPTTEST1")
        result, calls, count = struct.unpack_from("<III", data, 8)
        self.assertEqual(bool(result), expected)
        offset, writes = 20, []
        for _ in range(count):
            lba, sectors, persisted = struct.unpack_from("<QII", data, offset)
            offset += 16
            writes.append((lba, sectors, persisted, data[offset:offset + sectors * sector]))
            offset += sectors * sector
        self.assertEqual(offset, len(data))
        self.assertEqual(calls, count)
        return calls, writes

    def verify(self, total, first, last, writes):
        self.assertEqual([(w[0], w[1]) for w in writes],
                         [(0, 1), (2, 32), (total - 33, 32), (1, 1), (total - 1, 1)])
        for _, sectors, persisted, data in writes:
            self.assertEqual(persisted, sectors * 512)
            self.assertEqual(len(data), sectors * 512)
        protective = writes[0][3]
        self.assertEqual(protective[:446], bytes(446))
        self.assertEqual(protective[450], 0xEE)
        self.assertEqual(struct.unpack_from("<II", protective, 454), (1, min(total - 1, 0xFFFFFFFF)))
        self.assertEqual(protective[462:510], bytes(48))
        self.assertEqual(protective[510:512], b"\x55\xaa")
        table = writes[1][3]
        self.assertEqual(table, writes[2][3])
        self.assertEqual(uuid.UUID(bytes_le=table[:16]), uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b"))
        self.assertNotEqual(table[16:32], bytes(16))
        self.assertEqual(uuid.UUID(bytes_le=table[16:32]).version, 4)
        self.assertEqual(struct.unpack_from("<QQQ", table, 32), (first, last, 0))
        self.assertEqual(table[56:128].decode("utf-16-le").rstrip("\0"), "XJ380")
        self.assertEqual(table[128:], bytes(16384 - 128))
        headers = []
        for write, current, alternate, table_lba in ((writes[3], 1, total - 1, 2),
                                                      (writes[4], total - 1, 1, total - 33)):
            raw = bytearray(write[3])
            values = struct.unpack_from("<8sIIIIQQQQ16sQIII", raw)
            (magic, revision, size, checksum, reserved, my_lba, alt_lba, usable_first, usable_last,
             disk_guid, entries_lba, entries_count, entries_size, entries_crc) = values
            self.assertEqual((magic, revision, size, reserved), (b"EFI PART", 0x10000, 92, 0))
            self.assertEqual((my_lba, alt_lba, entries_lba), (current, alternate, table_lba))
            self.assertEqual((usable_first, usable_last), (first, last))
            self.assertEqual((entries_count, entries_size), (128, 128))
            self.assertEqual(entries_crc, zlib.crc32(table))
            self.assertNotEqual(disk_guid, bytes(16))
            self.assertEqual(uuid.UUID(bytes_le=disk_guid).version, 4)
            struct.pack_into("<I", raw, 16, 0)
            self.assertEqual(checksum, zlib.crc32(raw[:size]))
            self.assertEqual(raw[size:], bytes(512 - size))
            headers.append(values)
        self.assertEqual(headers[0][9], headers[1][9])
        self.assertEqual(headers[0][10:], (2, 128, 128, zlib.crc32(table)))
        self.assertEqual(headers[1][10:], (total - 33, 128, 128, zlib.crc32(table)))

    def test_both_headers_and_tables_with_independent_crc_oracle(self):
        matrix = ((4096, 34, 4096 - 34), (131072, 2048, 131072 - 2049),
                  (0xFFFFFFFF, 2048, 0xFFFFFFFF - 34), (0x100000000, 2048, 0x100000000 - 34),
                  (0x100001000, 2048, 0x100001000 - 34))
        for index, (total, first, last) in enumerate(matrix):
            with self.subTest(total=total):
                calls, writes = self.capture("valid" + str(index), total, first, last)
                self.assertEqual(calls, 5)
                self.verify(total, first, last, writes)

    def test_invalid_geometry_has_zero_backend_io(self):
        cases = ({"missing": True}, {"sector": 0}, {"sector": 256}, {"sector": 4096},
                 {"sector": 513}, {"total": 0}, {"total": 4095}, {"tail": 1}, {"first": 0},
                 {"first": 33}, {"first": 2048, "last": 2048}, {"first": 2049, "last": 2048},
                 {"last": 131072 - 33}, {"last": (1 << 64) - 1}, {"first": (1 << 64) - 1})
        for index, arguments in enumerate(cases):
            with self.subTest(arguments=arguments):
                calls, writes = self.capture("invalid" + str(index), expected=False, **arguments)
                self.assertEqual((calls, writes), (0, []))

    def test_first_failure_stops_without_followup_backend_requests(self):
        for cut in range(1, 6):
            for persistence in range(3):
                with self.subTest(cut=cut, persistence=persistence):
                    calls, writes = self.capture(f"failure-{cut}-{persistence}", failure=cut,
                                                 persistence=persistence, expected=False)
                    self.assertEqual(calls, cut)
                    self.assertEqual(len(writes), cut)
                    self.assertEqual(writes[-1][2], 0 if persistence == 0 else
                                     len(writes[-1][3]) // 2 if persistence == 1 else len(writes[-1][3]))

    @unittest.skipUnless(shutil.which("sgdisk"), "sgdisk independent host oracle unavailable")
    def test_linux_gpt_tool_accepts_recorded_success(self):
        total = 131072
        _, writes = self.capture("linux-oracle", total=total)
        image = self.work / "recorded-success.img"
        with image.open("wb") as output:
            output.truncate(total * 512)
            for lba, _, persisted, data in writes:
                output.seek(lba * 512)
                output.write(data[:persisted])
        result = subprocess.run(["sgdisk", "--verify", str(image)], capture_output=True, check=True,
                                env={**os.environ, "LC_ALL": "C"})
        self.assertIn(b"No problems found", result.stdout)


if __name__ == "__main__":
    unittest.main()
