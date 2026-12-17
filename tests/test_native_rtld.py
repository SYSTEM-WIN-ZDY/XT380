# SPDX-License-Identifier: Apache-2.0
"""Execute the real interpreter and toolchain-generated ELF files on Linux.

Linux only supplies mmap/files/initial exec. This is our PT_INTERP, parser,
symbol resolver, relocator, constructors, CRT and finalizers throughout.
"""
from pathlib import Path
import os
import struct
import subprocess
import tempfile
import unittest

from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "OpenXJ380/user/rtld"
PASS = b"RTLD_DEMO PASS initial=41 relocations=ok bss=ok private=ok\nRTLD_DEMO FINI\n"


def phdrs(data):
    table = struct.unpack_from("<Q", data, 32)[0]
    stride, count = struct.unpack_from("<HH", data, 54)
    return [struct.unpack_from("<IIQQQQQQ", data, table + index * stride) for index in range(count)]


def dynamic_offset(data, tag):
    segment = next(p for p in phdrs(data) if p[0] == 2)
    for offset in range(segment[2], segment[2] + segment[5], 16):
        kind, value = struct.unpack_from("<QQ", data, offset)
        if kind == tag:
            return offset, value
    raise AssertionError(f"missing dynamic tag {tag}")


def file_offset(data, address):
    for p in phdrs(data):
        if p[0] == 1 and p[3] <= address < p[3] + p[5]:
            return p[2] + address - p[3]
    raise AssertionError(f"unmapped file address {address}")


class NativeRtldTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-rtld-host-")
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.work = Path(cls.temporary.name)
        objects = {}
        flags = ["-O2", "-g", "-std=c11", "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
                 "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-fPIC", "-Wall", "-Wextra", "-Werror",
                 "-I", str(ROOT / "OpenXJ380/include")]
        for name in ("rtld.c", "tls.c", "thread.S", "start.S", "abi_note.S", "crt0.S", "demo.c", "demo_library.c"):
            obj = cls.work / (name + ".o")
            extra = ["-fvisibility=hidden"] if name in ("rtld.c", "tls.c") else []
            subprocess.run(["clang", *flags, *extra, "-c", str(SOURCE / name), "-o", str(obj)], check=True)
            objects[name] = obj
        cls.objects = objects
        cls.link_flags = ["--build-id=none", "--no-undefined", "-z", "max-page-size=0x1000", "-z", "separate-code",
                          "-z", "now", "-z", "relro", "-z", "noexecstack"]
        cls.interpreter = cls.work / "ld-xj380.so.1"
        subprocess.run(["ld", *cls.link_flags, "--hash-style=both", "-shared", "-Bsymbolic", "-e", "_start",
                        *[str(objects[name]) for name in ("rtld.c", "tls.c", "thread.S", "start.S", "abi_note.S")],
                        "-o", str(cls.interpreter)], check=True)

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(dir=self.work)
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.library = self.root / "libnative-demo.so.1"
        self.program = self.root / "demo.elf"
        self.link()

    def link(self, hash_style="both", runpath=None):
        subprocess.run(["ld", *self.link_flags, "--hash-style=" + hash_style, "-shared", "-soname", self.library.name,
                        str(self.objects["demo_library.c"]), str(self.objects["abi_note.S"]), "-o", str(self.library)],
                       check=True)
        subprocess.run(["ld", *self.link_flags, "--hash-style=" + hash_style, "-pie", "-e", "_start",
                        "--dynamic-linker", str(self.interpreter), "-rpath", str(runpath or self.root),
                        *[str(self.objects[name]) for name in ("demo.c", "crt0.S", "abi_note.S")], str(self.library),
                        "-o", str(self.program)], check=True)

    def execute(self, status=0):
        result = subprocess.run([str(self.program)], capture_output=True, timeout=5)
        self.assertEqual(result.returncode, status, result.stdout + result.stderr)
        if status == 0:
            self.assertEqual(result.stdout, PASS)
            self.assertEqual(result.stderr, b"")
        else:
            self.assertIn(b"ld-xj380:", result.stderr)
        return result

    def test_real_interpreter_and_all_four_relocations(self):
        self.execute()
        relocations = subprocess.check_output(
            ["readelf", "-r", str(self.program), str(self.library), str(self.interpreter)])
        for kind in (b"R_X86_64_RELATIVE", b"R_X86_64_64", b"R_X86_64_GLOB_DAT", b"R_X86_64_JUMP_SLO"):
            self.assertIn(kind, relocations)

    def test_sysv_and_gnu_hash_without_section_headers(self):
        for style in ("sysv", "gnu"):
            with self.subTest(style=style):
                self.link(style)
                for path in (self.program, self.library):
                    data = bytearray(path.read_bytes())
                    struct.pack_into("<Q", data, 40, 0)
                    struct.pack_into("<HHH", data, 58, 0, 0, 0)
                    path.write_bytes(data)
                self.execute()

    def test_runpath_origin_expansion(self):
        self.link(runpath="$ORIGIN")
        self.execute()

    def test_product_user_demo_reports_addresses_and_private_data(self):
        source = ROOT / "user/rtld_demo"
        objects = []
        for name in ("main.c", "library.c"):
            obj = self.root / (name + ".o")
            subprocess.run(["clang", "-O2", "-g", "-std=c11", "-ffreestanding", "-fno-builtin",
                            "-fno-stack-protector", "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-fPIC",
                            "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "OpenXJ380/include"),
                            "-I", str(SOURCE), "-c", str(source / name), "-o", str(obj)], check=True)
            objects.append(obj)
        library = self.root / "librtld-demo.so.1"
        program = self.root / "rtld-demo.elf"
        subprocess.run(["ld", *self.link_flags, "--hash-style=both", "-shared", "-soname", library.name,
                        str(objects[1]), str(self.objects["abi_note.S"]), "-o", str(library)], check=True)
        subprocess.run(["ld", *self.link_flags, "--hash-style=both", "-pie", "-e", "_start",
                        "--dynamic-linker", str(self.interpreter), "-rpath", "$ORIGIN", str(objects[0]),
                        str(self.objects["crt0.S"]), str(self.objects["abi_note.S"]), str(library),
                        "-o", str(program)], check=True)
        children = []
        logs = [self.root / name for name in ("user-a.log", "user-b.log")]
        try:
            children = [subprocess.Popen([str(program), str(log)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                        for log in logs]
            reports = []
            for child, log in zip(children, logs):
                stdout, stderr = child.communicate(timeout=5)
                self.assertEqual(child.returncode, 0, stdout + stderr)
                report = log.read_text()
                reports.append(report)
                for expected in ("[PASS] constructor and BSS\n", "[PASS] RELATIVE / GLOB_DAT / 64 relocations\n",
                                 "[PASS] JUMP_SLOT: demo_add(1) = 56\n", "[PASS] undefined weak symbol = NULL\n",
                                 "[PASS] process-private data across scheduling\n",
                                 "RTLD_USER_DEMO PASS\nRTLD_USER_DEMO FINI\n"):
                    self.assertIn(expected, report)
                self.assertNotIn("FAIL", report)
                self.assertIn("main address = 0x", report)
                self.assertIn("library function = 0x", report)
            self.assertNotEqual(reports[0].splitlines()[1], reports[1].splitlines()[1])  # Distinct PIDs.
        finally:
            for child in children:
                if child.poll() is None:
                    child.kill()
                    child.wait()
        relocations = subprocess.check_output(["readelf", "-rW", str(program), str(library)])
        for kind in (b"R_X86_64_RELATIVE", b"R_X86_64_64", b"R_X86_64_GLOB_DAT", b"R_X86_64_JUMP_SLOT"):
            self.assertIn(kind, relocations)
        library.unlink()
        result = subprocess.run([str(program)], capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 127)
        self.assertIn(b"cannot open library", result.stderr)

    def test_concurrent_processes_have_private_library_data(self):
        paths = [self.root / name for name in ("first.txt", "second.txt")]
        children = [subprocess.Popen([str(self.program), str(path)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                    for path in paths]
        try:
            for child in children:
                out, err = child.communicate(timeout=5)
                self.assertEqual(child.returncode, 0, out + err)
            for path in paths:
                self.assertEqual(path.read_bytes(), PASS)
        finally:
            for child in children:
                if child.poll() is None:
                    child.kill()
                    child.wait()

    def test_missing_library_and_missing_strong_symbol_fail_cleanly(self):
        original = self.library.read_bytes()
        self.library.unlink()
        self.assertIn(b"cannot open library", self.execute(127).stderr)
        self.library.write_bytes(original.replace(b"native_demo_add\0", b"native_demo_bad\0"))
        self.assertIn(b"undefined symbol", self.execute(127).stderr)

    def test_native_abi_version_is_checked(self):
        data = bytearray(self.library.read_bytes())
        offset = data.index(b"XJ380\0")
        struct.pack_into("<I", data, offset + 8, 4)
        self.library.write_bytes(data)
        self.assertIn(b"unsupported native ABI version", self.execute(127).stderr)

    def test_truncated_library_and_dynamic_string_bounds(self):
        original = self.library.read_bytes()
        self.library.write_bytes(original[:50])
        self.execute(127)
        data = bytearray(original)
        offset, _ = dynamic_offset(data, 10)  # DT_STRSZ
        struct.pack_into("<Q", data, offset + 8, 1)
        self.library.write_bytes(data)
        self.assertIn(b"string offset out of bounds", self.execute(127).stderr)

    def test_bad_relocation_destination_and_unsupported_type(self):
        original = self.library.read_bytes()
        _, address = dynamic_offset(original, 7)  # DT_RELA
        offset = file_offset(original, address)
        for field, value in ((0, (1 << 47) - 8), (8, 5)):  # Out of range, then R_X86_64_COPY.
            data = bytearray(original)
            struct.pack_into("<Q", data, offset + field, value)
            self.library.write_bytes(data)
            self.execute(127)

    def test_kernel_native_image_mapping_and_rollback(self):
        kernel_program = self.root / "kernel-demo.elf"
        subprocess.run(["ld", *self.link_flags, "--hash-style=both", "-pie", "-e", "_start",
                        "--dynamic-linker", "/system/lib/ld-xj380-x86_64.so.1",
                        *[str(self.objects[name]) for name in ("demo.c", "crt0.S", "abi_note.S")], str(self.library),
                        "-o", str(kernel_program)], check=True)
        for filename in ("krlibc.h", "proto.hpp", "mm/lazyalloc.h", "mm/page.h"):
            path = self.root / filename
            path.parent.mkdir(exist_ok=True)
            path.write_text("#pragma once\n")
        for filename in ("mm/uaccess.h", "user/elf_reader.h"):
            (self.root / filename).parent.mkdir(exist_ok=True)
            (self.root / filename).write_bytes((ROOT / "OpenXJ380/include" / filename).read_bytes())
        source = (ROOT / "OpenXJ380/kernel/user/user.cpp").read_text()
        structure = source[source.index("typedef struct loaded_user_elf"):
                           source.index("} loaded_user_elf_t;") + len("} loaded_user_elf_t;")]
        signatures = ("static int read_elf_file_range(", "struct ElfVfsSource",
                      "static bool elf_range_in_file(", "static int find_elf_interpreter(",
                      "static bool zero_user_elf_range(", "static int load_user_elf_image(")
        definitions = (function(source, item) + (";" if item.startswith("struct ") else "")
                       for item in signatures)
        (self.root / "production.inc").write_text('#include "user/elf_reader.h"\n' + structure +
                                                "\n" + "\n\n".join(definitions))
        binary = self.root / "kernel-loader"
        subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-conversion-null",
                        "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g", "-no-pie",
                        "-I", str(self.root),
                        str(ROOT / "tests/native_elf_loader_harness.cpp"), "-o", str(binary)], check=True)
        subprocess.run([str(binary), str(kernel_program), str(self.interpreter)], check=True, timeout=30,
                       env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                            "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
