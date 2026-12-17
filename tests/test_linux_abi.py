"""Exercise the production Linux ABI with checked adapters."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from linux_abi_test_support import without_includes, write_pid_identity
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class LinuxAbiTests(unittest.TestCase):
    def test_wait_wake_lifetime_and_signal_context(self):
        with tempfile.TemporaryDirectory(prefix="xj380-linux-abi-") as temporary:
            work = Path(temporary)
            write_pid_identity(work)
            header = without_includes(ROOT / "OpenXJ380/include/syscall/signal.h")
            # System C++ threading headers may already declare POSIX macros;
            # the kernel's types/constants are tested in a separate namespace.
            macros = re.findall(r"^#define\s+(\w+)", header, re.M)
            header = "\n".join("#undef " + name for name in macros) + "\n" + header
            pcb = (ROOT / "OpenXJ380/include/task/pcb.h").read_text()
            first = pcb.index("typedef struct registers")
            interrupt_frame = pcb[first:pcb.index("} registers_t;", first) + len("} registers_t;")]
            exit_status = without_includes(ROOT / "OpenXJ380/include/task/exit_status.h")
            (work / "types.inc").write_text(
                without_includes(ROOT / "OpenXJ380/include/cpu/longm.h") + "\n" + interrupt_frame + "\n" +
                exit_status + header + "\n" + without_includes(ROOT / "OpenXJ380/include/syscall/seccomp.h"))
            (work / "signals.inc").write_text(without_includes(ROOT / "OpenXJ380/kernel/syscall/signal.cpp"))
            (work / "futex.inc").write_text(without_includes(ROOT / "OpenXJ380/kernel/task/futex.cpp"))
            source = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
            proto = (ROOT / "OpenXJ380/include/proto.hpp").read_text()
            lazyalloc = (ROOT / "OpenXJ380/include/mm/lazyalloc.h").read_text()
            stack_size = re.search(r"^#define BIG_USER_STACK\b.*", proto, re.M).group()
            (work / "syscalls.inc").write_text("\n".join((
                function(source, "sys_(getcpu,"),
                function(source, "sys_(uname,"),
                function(source, "sys_(clone3,"),
                function(source, "static bool scheduler_query_is_current("),
                function(source, "static bool scheduler_affinity_target_exists("),
                function(source, "sys_(sched_getaffinity,"),
                function(lazyalloc, "class MmOperationScope") + ";",
                function(source, "static struct rlimit linux_data_limit_current("),
                stack_size,
                function(source, "sys_(prlimit64,"),
            )))
            executable = work / "linux-abi"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-pthread", "-O1", "-g",
                            "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-variable",
                            "-DCONFIG_USER_STACK_SIZE=12582912",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/linux_abi_harness.cpp"), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=20,
                           env={**os.environ, "ASAN_OPTIONS": os.environ.get(
                                'XJ380_HARNESS_ASAN_OPTIONS', "detect_leaks=1:halt_on_error=1")})


if __name__ == "__main__":
    unittest.main()
