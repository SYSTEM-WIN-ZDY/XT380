"""Exercise shared file IRQ scope through both production syscall dispatchers."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
HEADER = "include/syscall/file_io_scope.h"
DISPATCHERS = ("special/syscall.cpp", "OpenXJ380/kernel/syscall/syscall.cpp")


def function(source, marker):
    start = source.index(marker)
    first = source.index("{", start)
    depth, end = 1, first + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class FileIoScopeTests(unittest.TestCase):
    def test_classifier_uses_only_supported_file_entries(self):
        header = (ROOT / HEADER).read_text()
        self.assertTrue(header.startswith("#pragma once\n"))
        self.assertEqual((ROOT / HEADER).read_bytes(), (ROOT / "OpenXJ380" / HEADER).read_bytes())
        cases = set(re.findall(r"case ((?:SYS|XAPI)_[A-Z0-9_]+):", header))
        for path in DISPATCHERS:
            source = (ROOT / path).read_text().split('extern "C" uint64_t c_syscall_handler', 1)[1]
            dispatched = set(re.findall(r"case ((?:SYS|XAPI)_[A-Z0-9_]+):", source))
            self.assertFalse(cases - dispatched, (path, cases - dispatched))
            self.assertLess(source.index("uint64_t hw_fs_base = read_fsbase();"),
                            source.index("FileIoSyscallScope file_io("))
            self.assertLess(source.index("file_io.finish();"), source.index("signal_deliver_pending(regs);"))
            self.assertLess(source.index("file_io.finish();"), source.index('::"r"(fs_selector)'))
        required = {"SYS_OPEN", "SYS_OPENAT", "SYS_READ", "SYS_PREAD64", "SYS_READV", "SYS_WRITE", "SYS_PWRITE64",
                    "SYS_WRITEV", "SYS_CLOSE", "SYS_LSEEK", "SYS_STAT", "SYS_LSTAT", "SYS_FSTAT", "SYS_NEWFSTATAT",
                    "SYS_STATX", "SYS_MOUNT", "SYS_UMOUNT2", "SYS_ACCESS", "SYS_GETDENTS", "SYS_GETDENTS64", "SYS_READLINK", "SYS_GETCWD",
                    "SYS_CHDIR", "SYS_RENAME", "SYS_MKDIR", "SYS_FTRUNCATE", "SYS_FSYNC", "SYS_FDATASYNC",
                    "SYS_POLL", "SYS_SELECT", "SYS_PSELECT6", "SYS_FUTEX", "SYS_WAIT4", "SYS_SOCKET",
                    "XAPI_OPEN_FILE", "XAPI_SEARCH_FILE", "XAPI_FILE_DIALOG",
                    "XAPI_READ_FILE", "XAPI_WRITE_FILE", "XAPI_QUERY_FILE_ACCESS", "XAPI_REQUEST_FILE_ACCESS"}
        self.assertFalse(required - cases)
        excluded = {"SYS_IOCTL", "SYS_PIVOT_ROOT", "SYS_FORK", "SYS_EXECVE", "SYS_CLONE",
                    "SYS_MMAP", "SYS_MREMAP", "SYS_EXIT", "SYS_ARCH_PRCTL", "XAPI_EXECVE", "XAPI_FORK",
                    "XAPI_MAP_MEMORY", "XAPI_REQUEST_SPECIAL_PERMISSION", "XAPI_USER_LOGIN", "XAPI_POWER_ACTION"}
        self.assertFalse(excluded & cases)
        # Selected helpers neither borrow another CR3 nor change scheduler gates.
        helpers = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
        for marker in ("sys_(open,", "sys_(openat)", "sys_(read,", "sys_(write,", "sys_(stat,",
                       "sys_(readv,", "sys_(writev,", "sys_(socket,"):
            body = function(helpers, marker)
            self.assertNotRegex(body, r"switch_page_directory|set_cr3|disable_scheduler|scheduler_stop")

    def test_real_scope_dispatch_arguments_io_errors_and_return_boundary(self):
        with tempfile.TemporaryDirectory(prefix="xj380-file-irq-") as directory:
            work = Path(directory)
            (work / "syscall").mkdir()
            (work / "task").mkdir()
            (work / "krlibc.h").write_text("#pragma once\nbool are_interrupts_enabled();\n")
            (work / "proto.hpp").write_text("#pragma once\n#include <cstdint>\n"
                                            "void enable_intr();\nvoid disable_intr();\n")
            (work / "task/scheduler.h").write_text("#pragma once\nbool scheduler_is_enabled();\n")
            # Use the canonical numeric definitions, without importing the OS's
            # freestanding structs into this hosted mock runtime.
            definitions = []
            for name in ("include/syscall/syscall.h", "include/syscall/pxapi.h"):
                definitions += [line for line in (ROOT / name).read_text().splitlines()
                                if re.match(r"#define (?:SYS_|XAPI_)[A-Z0-9_]+\s", line)]
            (work / "syscall/syscall.h").write_text("#pragma once\n" + "\n".join(definitions) + "\n")
            (work / "syscall/file_io_scope.h").write_bytes((ROOT / HEADER).read_bytes())
            (work / "xauth.h").write_bytes((ROOT / "include/xauth.h").read_bytes())
            source = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
            signatures = {
                "sys_(socket,": ("uint64_t sys_socket(int domain, int type, int protocol, "
                                  "uint64_t, uint64_t, uint64_t, X64_REGS *)"),
                "sys_(openat)": ("uint64_t sys_openat(uint64_t arg0, uint64_t arg1, uint64_t arg2, uint64_t arg3, "
                                  "uint64_t, uint64_t, X64_REGS *)"),
                "sys_(read,": ("uint64_t sys_read(int fd, uint8_t *buffer, size_t size, "
                                 "uint64_t, uint64_t, uint64_t, X64_REGS *)"),
                "sys_(getdents,": ("uint64_t sys_getdents(int fd, struct dirent *dents, size_t size, "
                                     "uint64_t, uint64_t, uint64_t, X64_REGS *)"),
                "sys_(stat,": ("uint64_t sys_stat(char *fn, struct stat *buf, "
                                 "uint64_t, uint64_t, uint64_t, uint64_t, X64_REGS *)"),
            }
            handlers = []
            for marker, signature in signatures.items():
                original = function(source, marker)
                handlers.append(signature + "\n" + original[original.index("{"):])
            (work / "file_io_handlers.inc").write_text("\n".join(handlers))
            snippets = []
            for path, name in zip(DISPATCHERS, ("root", "provider")):
                source = (ROOT / path).read_text()
                entry = function(source, 'extern "C" uint64_t c_syscall_handler(')
                prefix = entry[entry.index("{") + 1:entry.index("    bool trace_grep =")]
                cases = []
                for number in ("SYS_OPENAT", "SYS_READ", "SYS_STAT", "SYS_GETDENTS", "SYS_SOCKET", "XAPI_OPEN_FILE",
                               "XAPI_REQUEST_FILE_ACCESS"):
                    start = entry.index("    case " + number + ":")
                    end = entry.index("break;", start) + len("break;")
                    cases.append(entry[start:end])
                finish = entry[entry.index("    file_io.finish();"):].splitlines()[0] + "\n"
                snippets.append("static uint64_t dispatch_" + name + "(X64_REGS *regs, uint64_t user_rsp)\n{\n" +
                                prefix +
                                "    if (early_return) return (uint64_t)-ECANCELED;\n    switch (syscall_number) {\n" +
                                "\n".join(cases) + "\n    }\n" + finish +
                                "    assert(irq == (entry_irq_for_tail && !no_interrupt));\n"
                                "    return (uint64_t)regs;\n}\n")
            (work / "file_io_dispatch.inc").write_text("\n".join(snippets))
            (work / "harness.cpp").write_text((ROOT / "tests/file_io_scope_harness.cpp").read_text())
            binary = work / "file-irq"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(work / "harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
