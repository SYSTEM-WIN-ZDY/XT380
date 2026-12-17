"""Check browser-local startup against the real ELF TLS image and ABI."""

from pathlib import Path
import os
import re
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class BrowserTlsRuntimeTests(unittest.TestCase):
    def test_image_bounds_and_cleanup(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-tls-unit-") as directory:
            executable = Path(directory) / "tls-unit"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-fno-pie", "-no-pie",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            str(ROOT / "tests/browser_tls_runtime_harness.cpp"), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}, timeout=10)

    def test_real_local_exec_tls(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-tls-elf-") as directory:
            # Match both the production compiler's default PIE model and a
            # non-PIE model, while linking ordinary static ET_EXEC test images.
            for model in ("-fno-pie", "-fPIE"):
                for optimization in ("-O1", "-O2", "-O3"):
                    startup = Path(directory) / (model + optimization + ".o")
                    subprocess.run([os.environ.get("CXX", "g++"), "-std=c++11", optimization, model,
                                    "-ffreestanding", "-fno-builtin", "-m64", "-mstackrealign",
                                    "-fno-stack-protector", "-fno-exceptions", "-fno-strict-aliasing",
                                    "-fshort-wchar", "-nostdinc", "-I" + str(ROOT / "user/xapi/include"),
                                    "-I" + str(ROOT / "user/include"), "-I" + str(ROOT / "include"),
                                    "-c", str(ROOT / "user/browser/browser_start.cpp"), "-o", str(startup)], check=True)
                    for name, defines in (("none", []), ("data", ["TEST_TLS_DATA"]), ("zero", ["TEST_TLS_ZERO"]),
                                          ("mixed", ["TEST_TLS_DATA", "TEST_TLS_ZERO"])):
                        with self.subTest(layout=name, optimization=optimization, code_model=model):
                            executable = Path(directory) / (name + model + optimization)
                            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++11", optimization, model,
                                            "-g", "-nostdlib", "-static", "-no-pie", "-ffreestanding", "-fno-builtin",
                                            "-fno-exceptions", "-fno-stack-protector", "-Wl,--build-id=none",
                                            "-Wl,-T," + str(ROOT / "user/browser/browser_eh_frame.ld"),
                                            "-DTEST_PRODUCTION_STARTUP", *("-D" + define for define in defines),
                                            str(ROOT / "tests/browser_tls_elf_harness.cpp"), str(startup),
                                            "-o", str(executable)], check=True)
                            self.check_descriptor(executable, bool(defines))
                            subprocess.run([str(executable)], check=True, timeout=10)

    def check_descriptor(self, executable, has_tls):
        symbols = subprocess.check_output(["nm", str(executable)], text=True)
        match = re.search(r"^([0-9a-f]+) \w __browser_tls_image$", symbols, re.MULTILINE)
        self.assertIsNotNone(match, symbols)
        address = int(match[1], 16)
        image = executable.read_bytes()
        self.assertEqual(image[:6], b"\x7fELF\x02\x01")
        phoff = struct.unpack_from("<Q", image, 32)[0]
        phsize, phcount = struct.unpack_from("<HH", image, 54)
        descriptor, tls = None, None
        for index in range(phcount):
            kind, flags, offset, virtual, _, filesz, memsz, alignment = struct.unpack_from(
                "<IIQQQQQQ", image, phoff + index * phsize)
            if kind == 1 and virtual <= address and address + 32 <= virtual + filesz:
                self.assertFalse(flags & 2, "TLS descriptor must reside in a read-only LOAD")
                descriptor = struct.unpack_from("<QQQQ", image, offset + address - virtual)
            elif kind == 7:
                tls = (virtual, filesz, memsz, alignment)
        self.assertIsNotNone(descriptor)
        if has_tls:
            self.assertIsNotNone(tls)
            self.assertEqual(descriptor, tls)
        else:
            self.assertIsNone(tls)
            self.assertEqual(descriptor[1:], (0, 0, 1))


if __name__ == "__main__":
    unittest.main()
