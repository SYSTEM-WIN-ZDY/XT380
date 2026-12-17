# SPDX-License-Identifier: Apache-2.0
"""Actual trusted format adapter, recoverable mutex, formatter and block leases.

Only platform IRQ instructions, VFS and backend storage are simulated. The
production authorization ordering, captured devfs identity, lease tables,
formatter and quarantine paths execute unchanged under ASan and UBSan.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

from test_block_access import function, host_core

ROOT = Path(__file__).resolve().parents[1]


class Ext4FormatAdapterTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not sys.platform.startswith("linux") or not shutil.which("clang++"):
            raise unittest.SkipTest("Linux and clang++ are required")
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-format-adapter-")
        cls.work = Path(cls.temporary.name)

        def write(name, content):
            target = cls.work / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(content)

        for name in ("mutex.h", "block_access.h", "fs/ext4/ext4.h", "efi/root_binding.h", "installer/progress.h"):
            target = cls.work / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / "OpenXJ380/include" / name, target)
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
        write("fs/vfs/vfs.h", """#pragma once
#include <cstddef>
#include <cstdint>
struct vfs_node {
    uint64_t size = 0;
    uint32_t type = 1, refcount = 1;
    int fsid = 23;
    void *handle = nullptr;
};
using vfs_node_t = vfs_node *;
constexpr uint32_t file_block = 1;
""")
        for name in ("mm/heap.h", "krlibc.h", "proto.hpp", "smp/smp.h"):
            write(name, "#pragma once\n")
        source = (ROOT / "OpenXJ380/driver/fs/ext4/ext4.cpp").read_text()
        write("format_context.inc", function(source, "struct FormatContext") + ";\n")
        start = source.index("// A dead owner")
        write("format_guard.inc", source[start:source.index("static int failure(", start)])
        start = source.index("static bool format_fail_io(")
        write("format_callbacks.inc", source[start:source.index("static struct vfs_callback callbacks", start)])
        write("format_adapter.inc", function(source, "static int format_offline(") + "\n" +
              function(source, "int ext4fs_format_node(") + "\n" +
              function(source, "int ext4fs_format_window("))
        write("format_ready.inc", function(source, "int ext4fs_factory_ready("))
        write("format_exit.inc", function(source, "void ext4fs_quiescent_exit()"))
        device = (ROOT / "OpenXJ380/driver/fs/vfs/dev.cpp").read_text()
        start = device.index("struct RegisteredDeviceHandle")
        # This harness exercises the registration resolver, not the separate
        # whole-tree source-capture API and its VFS traversal dependencies.
        write("format_devfs_identity.inc", device[start:device.index("// Original registration-based node capture", start)])
        core = (ROOT / "OpenXJ380/driver/block_access.cpp").read_text()
        write("block_access_host.inc", host_core(core))
        # The factory-build suite shares these platform seams, then links its
        # own actual adapter/importer bodies instead of the format-only binary.
        if getattr(cls, "fixtures_only", False):
            return
        cls.binary = cls.work / "adapter"
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-pthread",
                        "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(cls.work),
                        str(ROOT / "tests/ext4_format_adapter_harness.cpp"),
                        str(ROOT / "OpenXJ380/kernel/task/mutex.cpp"),
                        str(ROOT / "OpenXJ380/driver/fs/ext4/format.cpp"), "-o", str(cls.binary)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def scenario(self, name):
        subprocess.run([str(self.binary), name], check=True, timeout=20,
                       env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                            "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})

    def test_success_geometry_phases_reference_and_lease_release(self):
        self.scenario("success")

    def test_factory_readiness_query_rejects_known_blockers_without_side_effects(self):
        self.scenario("readiness")

    def test_unknown_flush_capability_rejects_zero_io(self):
        self.scenario("unknown_flush")

    def test_mount_alias_readonly_conflicts_and_disjoint_partition(self):
        self.scenario("conflicts")

    def test_bad_options_geometry_device_identity_and_context_zero_io(self):
        self.scenario("rejections")

    def test_allocation_failures_and_reference_overflow_release_every_pin(self):
        self.scenario("allocation")

    def test_backend_errors_retain_context_and_poison_only_failed_extent(self):
        for mode in ("preflight_flush", "short_write", "metadata_flush", "final_flush"):
            with self.subTest(mode=mode):
                self.scenario(mode)

    def test_read_short_and_callback_range_errors_stop_io(self):
        for mode in ("short_read", "read_bounds", "write_bounds"):
            with self.subTest(mode=mode):
                self.scenario(mode)

    def test_real_guard_abandonment_keeps_workspace_pins_and_tcb_reuse_poison(self):
        for mode in ("abandon_before_ticket", "abandon_live_ticket"):
            with self.subTest(mode=mode):
                self.scenario(mode)


if __name__ == "__main__":
    unittest.main()
