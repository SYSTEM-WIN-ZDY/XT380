# SPDX-License-Identifier: Apache-2.0
"""A failed file-map callback must remain a negative pointer-sized errno."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class TmpfsMapErrorTests(unittest.TestCase):
    def test_unsupported_mapping_cannot_be_reported_as_a_user_address(self):
        source = Path(os.environ.get("TMPFS_MAP_SOURCE", str(ROOT / "OpenXJ380/driver/fs/vfs/tmpfs.cpp"))).read_text()
        if "static void *tmpfs_map(" in source:
            implementation = function(source, "static void *tmpfs_map(")
            expression = "tmpfs_map"
        else:
            # Retain the original callback boundary in the negative control.
            implementation = function(source, "static int tmpfs_dummy(")
            expression = "reinterpret_cast<Map>(tmpfs_dummy)"
        with tempfile.TemporaryDirectory(prefix="xj380-tmpfs-map-error-") as temporary:
            work = Path(temporary)
            (work / "production.inc").write_text(implementation + "\n")
            (work / "callback.cpp").write_text('''
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
using Map = void *(*)(void *, void *, size_t, size_t, size_t, size_t);
struct TmpfsScope { TmpfsScope() {} ~TmpfsScope() {} };
struct tmpfs_entry_t { bool is_dir; void *backing; };
struct Callbacks { Map map; };
[[maybe_unused]] static void *unsupported(void *, void *, size_t, size_t, size_t, size_t)
{
    return reinterpret_cast<void *>(int64_t(-ENOSYS));
}
[[maybe_unused]] static Callbacks *memfile_backing_callbacks()
{
    static Callbacks callbacks{unsupported};
    return &callbacks;
}
#include "production.inc"
int main()
{
    Map callback = CALLBACK;
    tmpfs_entry_t file{false, nullptr};
    for (void *entry : {static_cast<void *>(&file), static_cast<void *>(nullptr)})
    {
        uintptr_t result = reinterpret_cast<uintptr_t>(callback(entry, reinterpret_cast<void *>(0x40000000),
                                                               0, 4096, 5, 2));
        if (result < uintptr_t(-4095))
        {
            std::fprintf(stderr, "map callback returned an errno as user address: %#llx\\n",
                         static_cast<unsigned long long>(result));
            return 1;
        }
    }
}
'''.replace("CALLBACK", expression))
            binary = work / "callback"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra",
                            "-Werror", "-fsanitize=address,undefined", str(work / "callback.cpp"), "-o", str(binary)],
                           check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=10,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
