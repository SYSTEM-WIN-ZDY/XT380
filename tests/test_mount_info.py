"""Exercise the product mount query with real handler code and host VFS adapters."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class MountInfoTests(unittest.TestCase):
    def test_pipe_mount_root_retires_covered_handle_and_remains_browsable(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "OpenXJ380/driver/fs/vfs/pipefs.cpp").read_text()
        def function(marker):
            start = source.index(marker)
            end = source.index("{", start) + 1
            depth = 1
            while depth:
                depth += (source[end] == "{") - (source[end] == "}")
                end += 1
            return source[start:end]
        with tempfile.TemporaryDirectory(prefix="xj380-pipe-mount-root-") as directory:
            work = Path(directory)
            (work / "pipe_mount.inc").write_text("\n\n".join(function(marker) for marker in
                ("void pipefs_open(", "int pipefs_mount(", "errno_t pipefs_stat(")))
            binary = work / "pipe-mount"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-I", str(work), str(ROOT / "tests/pipe_mount_root_harness.cpp"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_actual_mount_enumeration_root_nested_paths_and_permissions(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "special/xfile.cpp").read_text()
        start = source.index("static int xfile_snapshot_mount_points(")
        end = source.index("uint64_t do_xapi_QueryMountInfo(")
        with tempfile.TemporaryDirectory(prefix="xj380-mount-points-") as directory:
            work = Path(directory)
            (work / "xmount.h").write_bytes((ROOT / "include/xmount.h").read_bytes())
            (work / "mount_points.inc").write_text(source[start:end])
            binary = work / "mount-points"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-I", str(work), str(ROOT / "tests/mount_points_harness.cpp"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_mount_identity_capacity_errors_and_user_memory(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        self.assertEqual((ROOT / "include/xmount.h").read_bytes(),
                         (ROOT / "user/xapi/include/xmount.h").read_bytes())
        source = (ROOT / "special/xfile.cpp").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-mount-info-") as directory:
            work = Path(directory)
            (work / "xmount.h").write_bytes((ROOT / "include/xmount.h").read_bytes())
            (work / "mount_info.inc").write_text(source[source.index("uint64_t do_xapi_QueryMountInfo("):])
            binary = work / "mount-info"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-I", str(work), str(ROOT / "tests/mount_info_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
