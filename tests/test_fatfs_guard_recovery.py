# SPDX-License-Identifier: Apache-2.0
"""Real FAT fail-stop guard/mutex, task exit, format and mount lifetimes."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

from test_block_access import function, host_core

ROOT = Path(__file__).resolve().parents[1]


class FatGuardRecoveryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not sys.platform.startswith("linux") or not shutil.which("clang++"):
            raise unittest.SkipTest("Linux and clang++ are required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-fat-guard-")
        cls.work = Path(cls.temporary.name)

        def write(name, content):
            target = cls.work / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(content)

        for name in ("mutex.h", "block_access.h"):
            shutil.copyfile(ROOT / "OpenXJ380/include" / name, cls.work / name)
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
    uint64_t tid = 1;
};
using tcb_t = thread_control_block *;
tcb_t get_current_task();
""")
        write("task/scheduler.h", """#pragma once
#include <task/pcb.h>
void scheduler_yield();
bool scheduler_task_referenced(tcb_t);
""")
        write("lock_queue.h", """#pragma once
struct lock_queue {};
inline lock_queue *queue_init() { static lock_queue queue; return &queue; }
inline void queue_destroy(lock_queue *) {}
""")
        for name in ("mm/heap.h", "krlibc.h", "proto.hpp", "smp/smp.h"):
            write(name, "#pragma once\n")
        write("block_access_host.inc", host_core(
            (ROOT / "OpenXJ380/driver/block_access.cpp").read_text()))
        source = (ROOT / "OpenXJ380/driver/fs/fatfs/fatfs.cpp").read_text()
        begin = source.index("static mutex_t fatfs_operate_lock")
        guard = source[begin:source.index("int fatfs_format_node(", begin)]
        if "void fatfs_quiescent_exit()" not in guard:
            guard += function(source, "void fatfs_quiescent_exit()")
        write("fat_guard.inc", guard)
        begin = source.index("void fatfs_init()")
        write("fat_init.inc", source[begin:source.index("    fatfs_id = vfs_regist(", begin)] + "}\n")
        write("fat_full_callbacks.inc", "\n".join(function(source, marker) for marker in (
            "int fatfs_set_serial(unsigned drive", "int fatfs_format_node(", "errno_t fatfs_mount(", "int fatfs_unmount_checked(", "void fatfs_unmount(",
            "bool fatfs_close(",
            "static int fatfs_prepare_unmount(")))
        # Full FatFs API bodies are unnecessary to prove fail-stop entry
        # rejection. Preserve each actual prefix through its locking guard;
        # a successful-path sentinel replaces the unrelated file operations.
        # The full format/mount/unmount/prepare functions above are unchanged.
        prefixes = []
        for marker, result in (
            ("int fatfs_mkdir(", "-1234"), ("int fatfs_mkfile(", "-1234"),
            ("size_t fatfs_readfile(", "size_t(1234)"), ("size_t fatfs_writefile(", "size_t(1234)"),
            ("void fatfs_open(", ""),
            ("int fatfs_stat(", "-1234"), ("int fatfs_delete(", "-1234"),
            ("int fatfs_rename(", "-1234"), ("static void fatfs_resize(", ""),
            ("int fatfs_ioctl(", "-1234"), ("int fatfs_poll(", "-1234"),
            ("void *fatfs_map(", "nullptr"), ("vfs_node_t fatfs_dup(", "nullptr"),
            ("errno_t fatfs_statfs(", "-1234"),
            ("static int dummy()", "-1234"),
        ):
            body = function(source, marker)
            gate = re.search(r"if\s*\(!fatfs_lock\(\)\)\s*(?:\{[^{}]*\}|return[^;]*;)", body)
            if not gate:
                raise AssertionError("Missing production fail-stop lock gate: " + marker)
            prefixes.append(body[:gate.end()] + "\n    ++past_guard; fatfs_unlock(); return " + result + ";\n}\n")
        write("fat_callback_gates.inc", "\n".join(prefixes))
        cls.binary = cls.work / "guard"
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                        "-O1", "-g", "-pthread", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                        "-I", str(cls.work), str(ROOT / "tests/fatfs_guard_recovery_harness.cpp"),
                        str(ROOT / "OpenXJ380/kernel/task/mutex.cpp"), "-o", str(cls.binary)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def scenario(self, name):
        subprocess.run([str(self.binary), name], check=True, timeout=20,
                       env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                            "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})

    def test_normal_recursive_guard_and_creator_exit_preserve_shared_mount(self):
        self.scenario("normal")

    def test_format_owner_killed_without_unwinding_retains_all_lifetimes(self):
        for mode in ("abandon_before_ticket", "abandon_live_ticket"):
            with self.subTest(mode=mode):
                self.scenario(mode)

    def test_two_waiters_wait_for_quiescence_and_both_observe_fail_stop(self):
        self.scenario("two_waiters")

    def test_outstanding_scope_tripwire_and_mutex_failure_are_permanent(self):
        for mode in ("tripwire", "destroyed_mutex"):
            with self.subTest(mode=mode):
                self.scenario(mode)

    def test_prepare_unmount_flushes_and_rejects_backend_failure(self):
        self.scenario("prepare_flush_failure")

    def test_format_flush_preflight_blocks_first_destructive_write(self):
        self.scenario("format_flush_failure")

    def test_unknown_flush_capability_rejects_zero_io(self):
        self.scenario("unknown_flush")

    def test_prepared_scope_owner_death_retains_mount_and_device(self):
        self.scenario("abandon_prepared")

    def test_late_checked_errors_retain_resources_and_release_both_lock_levels(self):
        for mode in ("late_close_failure", "late_unmount_failure"):
            with self.subTest(mode=mode):
                self.scenario(mode)


if __name__ == "__main__":
    unittest.main()
