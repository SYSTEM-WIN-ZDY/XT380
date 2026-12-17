"""Exercise real pipe ioctl and syscall marshalling, including old-code failure controls."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    cursor = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[cursor] == "{") - (source[cursor] == "}")
        cursor += 1
    return source[start:cursor]


class PipeAvailableTests(unittest.TestCase):
    def execute(self, old_pipe=False, old_marshalling=False):
        handlers = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
        pipe = (ROOT / "OpenXJ380/driver/fs/vfs/pipefs.cpp").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-pipe-available-") as temporary:
            work = Path(temporary)
            body = function(pipe, "int pipefs_ioctl(")
            if old_pipe:
                body = "int pipefs_ioctl(void *, size_t, void *) { return -ENOSYS; }"
            (work / "pipe_ioctl.inc").write_text(body)
            types = (ROOT / "OpenXJ380/include/fs/vfs/vfs.h").read_text().splitlines()
            (work / "ioctl_type.inc").write_text(next(line for line in types if "(*vfs_ioctl_t)" in line))
            helpers = "\n".join(function(handlers, marker) for marker in (
                "static size_t ioctl_arg_size(", "static bool ioctl_reads_user(", "static bool ioctl_writes_user("))
            if old_marshalling:
                helpers = helpers.replace("    case FIONREAD:\n", "")
            (work / "ioctl_helpers.inc").write_text(helpers)
            (work / "ioctl.inc").write_text(function(handlers, "sys_(ioctl,"))
            binary = work / "pipe"
            subprocess.run(["clang++", "-std=c++17", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/pipe_available_harness.cpp"), "-o", str(binary)], check=True)
            return subprocess.run([str(binary)], capture_output=True, text=True, timeout=20,
                                  env={**os.environ, "ASAN_OPTIONS": "abort_on_error=1:detect_leaks=1",
                                       "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_pipe_bytes_and_syscall_output_are_safe(self):
        result = self.execute()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_old_pipe_and_raw_user_pointer_paths_fail(self):
        for arguments in ({"old_pipe": True}, {"old_marshalling": True}):
            with self.subTest(arguments=arguments):
                self.assertNotEqual(self.execute(**arguments).returncode, 0)


if __name__ == "__main__":
    unittest.main()
