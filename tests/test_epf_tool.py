"""Native EPF producer, malformed ELF rejection, atomic CLI and Ninja wiring."""
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "OpenXJ380/tools/elf_to_epf.py"
SPEC = importlib.util.spec_from_file_location("native_epf_converter", TOOL)
CONVERTER = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = CONVERTER
SPEC.loader.exec_module(CONVERTER)


def elf_fixture(pie=False, runtime=False, relro=False):
    base = 0 if pie else 0x400000
    data = bytearray(0x2180)
    ident = b"\x7fELF\x02\x01\x01" + bytes(9)
    programs = [(1, 4, 0, base, base, 512, 512, 4096),
                (1, 5, 0x1000, base + 0x1000, base + 0x1000, 32, 32, 4096),
                (1, 6, 0x2000, base + 0x2000, base + 0x2000, 0x180, 0x2000, 4096)]
    if runtime:
        programs.append((2, 6, 0x2000, base + 0x2000, base + 0x2000, 64, 64, 8))
        for i, (tag, value) in enumerate(((7, base + 0x2080), (8, 24), (9, 24), (0, 0))):
            struct.pack_into("<QQ", data, 0x2000 + i * 16, tag, value)
        struct.pack_into("<QQq", data, 0x2080, base + 0x2100, 8, base + 0x1000)
    if relro:
        programs.append((0x6474e552, 4, 0x2000, base + 0x2000, base + 0x2000, 0x180, 0x1000, 1))
    struct.pack_into("<16sHHIQQQIHHHHHH", data, 0, ident, 3 if pie else 2, 62, 1,
                     base + 0x1000, 64, 0, 0, 64, 56, len(programs), 0, 0, 0)
    for i, program in enumerate(programs):
        struct.pack_into("<IIQQQQQQ", data, 64 + i * 56, *program)
    data[0x1000:0x1020] = bytes([0x90] * 31 + [0xc3])
    return data


def epf_segments(data):
    offset = struct.unpack_from("<Q", data, 56)[0]
    count = struct.unpack_from("<I", data, 80)[0]
    return [struct.unpack_from("<IIQQQQQQQ", data, offset + i * 64) for i in range(count)]


class EpfToolTests(unittest.TestCase):
    def test_fixed_image_preserves_code_data_bss_and_header_contract(self):
        source = elf_fixture()
        data = CONVERTER.convert(source)
        self.assertEqual(data[:8], b"$EPF\x01\x00\x08\x01")
        self.assertEqual(struct.unpack_from("<HHHHII", data, 8), (2, 62, 0x0380, 1, 0, 128))
        self.assertEqual(struct.unpack_from("<QQQQ", data, 24), (0, 0x400000, 0x1000, 0x4000))
        self.assertEqual(struct.unpack_from("<Q", data, 72)[0], len(data))
        loads = epf_segments(data)
        self.assertEqual([load[3] for load in loads], [0, 0x1000, 0x2000])
        for load in loads:
            self.assertEqual(load[2] % load[6], 0)
            self.assertEqual(load[3] % load[6], 0)
            self.assertFalse(load[1] & 2 and load[1] & 4)
        self.assertEqual(data[loads[1][2]:loads[1][2] + 32], source[0x1000:0x1020])
        self.assertEqual(loads[2][4:6], (0x180, 0x2000))

    def test_pie_uses_epf_relative_directory_without_section_table(self):
        data = CONVERTER.convert(elf_fixture(pie=True, runtime=True))
        self.assertEqual(struct.unpack_from("<I", data, 16)[0], 1)
        self.assertEqual(struct.unpack_from("<QQ", data, 24), (1, 0))
        self.assertEqual(struct.unpack_from("<Q", data, 64)[0], 0)
        self.assertEqual(struct.unpack_from("<I", data, 84)[0], 0)
        segments = epf_segments(data)
        self.assertEqual(len(segments), 5)
        metadata, directory = segments[-2:]
        self.assertEqual(metadata[1], 0x80000001)
        self.assertEqual(directory[:2], (2, 0x80000000))
        values = [struct.unpack_from("<IIQ", data, directory[2] + i * 16) for i in range(4)]
        self.assertEqual(values, [(6, 1, metadata[3] + 64), (7, 1, 1), (8, 1, 32), (0, 0, 0)])
        self.assertEqual(struct.unpack_from("<QqIIQ", data, metadata[2] + 64), (0x2100, 0x1000, 0, 5, 0))
        self.assertEqual(struct.unpack_from("<Q", data, 48)[0], 0x5000)

    def test_fixed_runtime_addends_are_converted_from_absolute_va_to_rva(self):
        data = CONVERTER.convert(elf_fixture(runtime=True))
        metadata = epf_segments(data)[-2]
        self.assertEqual(struct.unpack_from("<QqIIQ", data, metadata[2] + 64), (0x2100, 0x1000, 0, 5, 0))

    def test_relative_scalar_can_span_adjacent_writable_elf_loads(self):
        source = elf_fixture(pie=True, runtime=True)
        struct.pack_into("<H", source, 56, 5)
        struct.pack_into("<Q", source, 64 + 2 * 56 + 40, 0x1000)
        struct.pack_into("<IIQQQQQQ", source, 64 + 4 * 56, 1, 6, 0, 0x3000, 0x3000, 0, 0x1000, 4096)
        struct.pack_into("<Q", source, 0x2080, 0x2ffc)
        data = CONVERTER.convert(source)
        metadata = epf_segments(data)[-2]
        self.assertEqual(struct.unpack_from("<Q", data, metadata[2] + 64)[0], 0x2ffc)
        struct.pack_into("<Q", source, 64 + 2 * 56 + 40, 0xfff)
        with self.assertRaises(CONVERTER.EpfError):
            CONVERTER.convert(source)

    def test_resolved_fixed_relro_is_read_only_and_bss_remains_writable(self):
        data = CONVERTER.convert(elf_fixture(relro=True))
        segments = epf_segments(data)
        self.assertEqual([segment[3] for segment in segments], [0, 0x1000, 0x2000, 0x3000])
        self.assertEqual(segments[2][1], 0x80000001)
        self.assertEqual(segments[3][1], 0x80000003)
        self.assertEqual(segments[3][4:6], (0, 0x1000))
        self.assertEqual(struct.unpack_from("<Q", data, 24)[0], 0)
        for source in (elf_fixture(pie=True, runtime=True, relro=True), elf_fixture(runtime=True, relro=True)):
            converted = CONVERTER.convert(source)
            self.assertTrue(struct.unpack_from("<Q", converted, 24)[0] & 8)
            self.assertEqual(epf_segments(converted)[-1][:2], (5, 0x80000000))

    def test_relro_may_cover_zero_tail_of_last_load_page_but_not_an_unmapped_page(self):
        for pie in (False, True):
            source = elf_fixture(pie=pie, relro=True)
            struct.pack_into("<Q", source, 64 + 2 * 56 + 40, 0x180)
            data = CONVERTER.convert(source)
            self.assertEqual(epf_segments(data)[2][5], 0x180)
            struct.pack_into("<Q", source, 64 + 3 * 56 + 40, 0x2000)
            with self.assertRaises(CONVERTER.EpfError):
                CONVERTER.convert(source)

    def test_unaligned_elf_load_prefix_is_preserved_with_zero_padding(self):
        source = elf_fixture()
        struct.pack_into("<QQ", source, 64 + 2 * 56 + 16, 0x402180, 0x402180)
        struct.pack_into("<Q", source, 64 + 2 * 56 + 8, 0x2180)
        source.extend(bytes(range(128)) * 3)
        data = CONVERTER.convert(source)
        last = epf_segments(data)[-1]
        self.assertEqual(last[3:6], (0x2000, 0x300, 0x2180))
        self.assertEqual(data[last[2]:last[2] + 0x180], bytes(0x180))
        self.assertEqual(data[last[2] + 0x180:last[2] + 0x300], source[0x2180:0x2300])

    def test_malformed_or_unsupported_elf_is_rejected(self):
        source = elf_fixture(pie=True, runtime=True)
        cases = [source[:length] for length in (0, 63, 64, 128)]
        for offset, fmt, value in ((4, "B", 1), (5, "B", 2), (18, "H", 183), (24, "Q", 0x3000),
                                   (32, "Q", (1 << 64) - 1), (54, "H", 0), (56, "H", 257),
                                   (64 + 56 + 4, "I", 7), (64 + 56 + 48, "Q", 3),
                                   (0x2000, "Q", 1), (0x2018, "Q", 25), (0x2028, "Q", 16),
                                   (0x2038, "Q", 1), (0x2088, "Q", (1 << 32) | 8),
                                   (0x2088, "Q", 1), (0x2080, "Q", 0x1000), (0x2090, "Q", 1 << 63)):
            changed = bytearray(source)
            struct.pack_into("<" + fmt, changed, offset, value)
            cases.append(changed)
        for index, changed in enumerate(cases):
            with self.subTest(index=index), self.assertRaises(CONVERTER.EpfError):
                CONVERTER.convert(changed)
        for kind in (3, 7, 0x6474e550, 0x6474e553, 99):
            changed = elf_fixture()
            struct.pack_into("<H", changed, 56, 4)
            struct.pack_into("<IIQQQQQQ", changed, 64 + 3 * 56, kind, 4, 0, 0, 0, 0, 0, 1)
            with self.subTest(segment=kind), self.assertRaises(CONVERTER.EpfError):
                CONVERTER.convert(changed)

    def test_cli_handles_spaces_and_keeps_existing_output_on_error(self):
        with tempfile.TemporaryDirectory(prefix="xj380-epf-producer-") as directory:
            work = Path(directory)
            source = work / "native input.elf"
            output = work / "nested/epf output.epf"
            source.write_bytes(elf_fixture())
            subprocess.run([sys.executable, TOOL, source, "--output", output], check=True)
            previous = output.read_bytes()
            self.assertEqual(previous, CONVERTER.convert(source.read_bytes()))
            source.write_bytes(b"bad ELF")
            failed = subprocess.run([sys.executable, TOOL, source, "--output", output], capture_output=True)
            self.assertNotEqual(failed.returncode, 0)
            self.assertIn(b"elf_to_epf:", failed.stderr)
            self.assertEqual(output.read_bytes(), previous)
            failed = subprocess.run([sys.executable, TOOL, output, "--output", output], capture_output=True)
            self.assertNotEqual(failed.returncode, 0)
            self.assertEqual(output.read_bytes(), previous)
            with source.open("wb") as stream:
                stream.truncate(CONVERTER.MAX_FILE + 1)
            failed = subprocess.run([sys.executable, TOOL, source, "--output", output], capture_output=True)
            self.assertNotEqual(failed.returncode, 0)
            self.assertEqual(output.read_bytes(), previous)
            failed = subprocess.run([sys.executable, TOOL, work, "--output", output], capture_output=True)
            self.assertNotEqual(failed.returncode, 0)
            self.assertIn(b"regular ELF file", failed.stderr)
            self.assertFalse(list(output.parent.glob("*.tmp")))


class EpfNinjaTests(unittest.TestCase):
    def test_both_generators_offer_explicit_epf_companions_without_replacing_all(self):
        with tempfile.TemporaryDirectory(prefix="xj380-epf-graphs-") as directory:
            for index, project in enumerate((ROOT, ROOT / "OpenXJ380")):
                output = Path(directory) / f"graph-{index}.ninja"
                subprocess.run([sys.executable, "tools/gen_ninja.py", "--out", output], cwd=project,
                               env=os.environ.copy(), check=True, capture_output=True)
                text = output.read_text()
                converter = "OpenXJ380/tools/elf_to_epf.py" if index == 0 else "tools/elf_to_epf.py"
                self.assertIn("rule elf_to_epf\n", text)
                self.assertIn("build epf: phony out/shell.epf", text)
                self.assertIn("build out/shell.epf: elf_to_epf out/shell.elf | " + converter, text)
                default_all = next(line for line in text.splitlines() if line.startswith("build all: phony"))
                self.assertNotIn("out/shell.epf", default_all)
                self.assertIn("out/ld-epf-x86_64.epf", default_all)
                self.assertIn("out/libepf-cxx-tls.eps", default_all)
                self.assertIn("out/epf-cxx-tls-demo.epf", default_all)
                self.assertIn("rule epf_rtld_cxx\n", text)
                self.assertIn("build epf_cxx_tls: phony out/ld-epf-x86_64.epf out/libepf-runtime.eps "
                              "out/libepf-cxx-tls.eps out/epf-cxx-tls-demo.epf", text)


if __name__ == "__main__":
    unittest.main()
