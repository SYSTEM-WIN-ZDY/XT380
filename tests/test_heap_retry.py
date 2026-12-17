# SPDX-License-Identifier: Apache-2.0
"""Large retry allocations must fit a real liballoc arena including metadata."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class HeapRetryTests(unittest.TestCase):
    def test_actual_allocator_large_malloc_realloc_alignment_and_overflow(self):
        archive = Path(os.environ.get("KERNEL_ALLOCATOR_ARCHIVE", str(ROOT / "liballoc-x86_64.a")))
        if not archive.is_file():
            self.skipTest("build the project to obtain its existing allocator archive")
        source = Path(os.environ.get("HEAP_RETRY_SOURCE", str(ROOT / "OpenXJ380/kernel/memory/heap.cpp"))).read_text()
        helpers = []
        if "static bool extend_heap_for_allocation(" in source:
            helpers.append(function(source, "static bool extend_heap_for_allocation("))
        else:
            helpers.append("static bool extend_heap_for_allocation(size_t size) { return kernel_heap_extend(size); }")
        for marker in ["static void *retry_heap_alloc(", 'extern "C" void *__wrap_malloc(',
                       'extern "C" void *__wrap_realloc(', 'extern "C" void *__wrap_aligned_alloc(',
                       'extern "C" void __wrap_free(']:
            helpers.append(function(source, marker))
        with tempfile.TemporaryDirectory(prefix="xj380-heap-retry-") as temporary:
            work = Path(temporary)
            (work / "production.inc").write_text("\n".join(helpers))
            executable = work / "heap"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-ffreestanding", "-fno-builtin", "-fno-stack-protector", "-fno-pie", "-fno-exceptions",
                            "-fno-rtti", "-nostdlib", "-static", "-I", str(work),
                            str(ROOT / "tests/heap_retry_harness.cpp"), str(archive), "-o", str(executable)],
                           check=True, timeout=45)
            for case in ["malloc", "realloc", "alignment", "overflow"]:
                with self.subTest(case=case):
                    subprocess.run([str(executable), case], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
