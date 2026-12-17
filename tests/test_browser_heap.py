"""Exercise the real browser-only stdlib heap under fragmentation and concurrency."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class BrowserHeapTests(unittest.TestCase):
    def test_production_allocator(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-heap-") as directory:
            work = Path(directory)
            runtime = work / "stdlib.o"
            flags = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie",
                     "-ffunction-sections", "-fdata-sections", "-fvisibility=hidden", "-fno-builtin"]
            names = ("malloc", "calloc", "realloc", "free", "brk", "sbrk", "environ", "errno")
            subprocess.run(["g++", "-std=c++11", *flags, "-ffreestanding", "-fshort-wchar", "-nostdinc",
                            "-I", str(ROOT / "user/xapi/include"), "-I", str(ROOT / "user/include"),
                            "-I", str(ROOT / "include"), "-DXAPI_HEAP_BINS=1",
                            *[f"-D{name}=xapi_test_{name}" for name in names],
                            "-c", str(ROOT / "user/xapi/stdlib.cpp"), "-o", str(runtime)], check=True, timeout=60)
            symbols = subprocess.check_output(["nm", str(runtime)], text=True)
            self.assertNotIn("_GLOBAL__sub_I", symbols, "heap must work before TLS/startup constructors")
            binary = work / "probe"
            subprocess.run(["g++", "-std=c++17", *flags, "-pthread", "-no-pie", "-Wl,--gc-sections",
                            str(ROOT / "tests/browser_heap_harness.cpp"), str(runtime), "-o", str(binary)],
                           check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=30, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})

    def test_browser_only_build_selection(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-heap-graph-") as directory:
            for enabled in ("1", "0"):
                graph = Path(directory) / ("heap-" + enabled + ".ninja")
                subprocess.run(["python3", "tools/gen_ninja.py", "--out", str(graph)], cwd=ROOT,
                               env={**os.environ, "BROWSER_HEAP_BINS": enabled}, check=True, timeout=60,
                               stdout=subprocess.DEVNULL)
                lines = graph.read_text().splitlines()
                browser = next(line for line in lines if line.startswith("build out/browser.elf:"))
                self.assertEqual("out/browser/stdlib_bins.o" in browser, enabled == "1")
                self.assertEqual("out/xapi/stdlib.cpp.o" in browser, enabled == "0")
                calculator = next(line for line in lines if line.startswith("build out/calc.elf:"))
                self.assertIn("out/xapi/stdlib.cpp.o", calculator)
                self.assertNotIn("out/browser/stdlib_bins.o", calculator)


if __name__ == "__main__":
    unittest.main()
