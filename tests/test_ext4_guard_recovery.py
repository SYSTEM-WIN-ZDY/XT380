# SPDX-License-Identifier: Apache-2.0
"""Production Guard plus production recoverable mutex, with task death and I/O observations."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Ext4GuardRecoveryTests(unittest.TestCase):
    def test_abandonment_quarantine_exit_hook_and_atomic_handoff(self):
        source = (ROOT / "OpenXJ380/driver/fs/ext4/ext4.cpp").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-ext4-guard-") as directory:
            work = Path(directory)

            def write(name, content):
                target = work / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(content)

            shutil.copy(ROOT / "OpenXJ380/include/mutex.h", work / "mutex.h")
            write("cpu/lock.h", """#pragma once
struct spin_t { unsigned unused; };
#define SPIN_INIT spin_t{0}
void spin_lock(spin_t *);
void spin_unlock(spin_t *);
void test_relax();
#define cpu_relax() test_relax()
""")
            write("task/pcb.h", """#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cpu/lock.h>
struct process_control_block {};
using pcb_t = process_control_block *;
enum TaskStatus { CREATE, RUNNING, WAIT, DEATH, START, FUTEX, OUT, ZOMBIE };
struct thread_control_block {
    pcb_t parent_group = nullptr;
    TaskStatus status = RUNNING;
    unsigned ime_storage_depth = 0;
    std::atomic<bool> referenced{false};
};
using tcb_t = thread_control_block *;
tcb_t get_current_task();
""")
            write("task/scheduler.h", "#pragma once\n#include <task/pcb.h>\nvoid scheduler_yield();\nbool scheduler_task_referenced(tcb_t);\n")
            write("lock_queue.h", """#pragma once
struct lock_queue {};
inline lock_queue *queue_init() { static lock_queue queue; return &queue; }
inline void queue_destroy(lock_queue *) {}
""")
            for header in ("mm/heap.h", "krlibc.h", "proto.hpp", "smp/smp.h"):
                write(header, "#pragma once\n")
            for name, begin, end in (
                ("ext4_large_reads.inc", "struct LargeReadCache", "struct Mount;"),
                ("ext4_format_context.inc", "struct FormatContext", "static mutex_t operation_lock;"),
                ("ext4_guard_production.inc", "// A dead owner", "static int failure("),
                ("ext4_guard_io.inc", "static bool read_uncached(", "static Node *attach("),
                ("ext4_guard_mutable.inc", "static int mutable_mount(", "static int refresh("),
                ("ext4_guard_destroy.inc", "static void destroy(", "static int metadata("),
                ("ext4_guard_finalize.inc", "static int finalize_node(", "static void close_node("),
                ("ext4_guard_prepare_unmount.inc", "static int prepare_unmount(", "static int unmount_checked("),
                ("ext4_guard_unmount.inc", "static int unmount_checked(", "static void unmount_volume("),
                ("ext4_guard_exit.inc", "void ext4fs_quiescent_exit()", "void ext4fs_init()"),
                ("ext4_guard_finish.inc", "int ext4fs_finish_all()", "void ext4fs_quiescent_exit()"),
            ):
                first = source.index(begin)
                write(name, source[first:source.index(end, first)])
            # Keep the real mount-validation/Guard/poison prelude unchanged.
            # A sentinel stands in for all device publication after that gate.
            begin = source.index("static int mount_volume(")
            end = source.index("    vfs_node_t device = open_mount_device(source);", begin)
            write("ext4_guard_mount_gate.inc", source[begin:end] +
                  "    (void)writable; (void)kernel_on_esp; ++mount_past_gate; return 12345;\n}\n")
            binary = work / "guard"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-pthread",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            str(ROOT / "tests/ext4_guard_recovery_harness.cpp"),
                            str(ROOT / "OpenXJ380/kernel/task/mutex.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=20,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
