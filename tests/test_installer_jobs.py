# SPDX-License-Identifier: Apache-2.0
"""Actual job admission and block registry, with explicit platform seams."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_block_access import host_core

ROOT = Path(__file__).resolve().parents[1]


class InstallerJobsTests(unittest.TestCase):
    def test_opaque_handles_lifetimes_authorization_and_worker_snapshots(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-installer-jobs-") as temporary:
            work = Path(temporary)
            for name in ("installer/jobs.h", "installer/factory.h", "installer/package.h", "installer/progress.h", "installer/payloads.h", "installer/disk_layout.h", "block_access.h",
                         "efi/installer_handoff.h", "installer_protocol.h", "user/permission_types.h",
                         "fs/vfs/devfs.h"):
                target = work / name
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / "OpenXJ380/include" / name, target)
            (work / "fs/vfs/vfs.h").write_text('''#pragma once
#include <stdint.h>
#include <stddef.h>
struct vfs_node { uint32_t refcount; uint32_t device; uint64_t generation; uint64_t size; bool retiring; };
using vfs_node_t = vfs_node *;
void vfs_child_lock();
void vfs_child_unlock();
bool vfs_node_retiring_locked(vfs_node_t);
int vfs_close(vfs_node_t);
''')
            (work / "krlibc.h").write_text('#pragma once\n#include <stddef.h>\n#include <stdint.h>\n')
            (work / "device.h").write_text('#pragma once\n#include <fs/vfs/vfs.h>\nstruct device_t {};\n')
            (work / "llist.h").write_text('#pragma once\nstruct llist_header { void *next, *prev; };\n')
            (work / "task").mkdir()
            (work / "task/pcb.h").write_text('''#pragma once
#include <stdint.h>
#include <stddef.h>
#define TASK_KERNEL_LEVEL 0
#define TASK_IDLE_LEVEL 1
#define TASK_APPLICATION_LEVEL 2
enum TaskStatus { RUNNING, WAIT, DEATH, OUT };
struct process_control_block { uint64_t pid; };
using pcb_t = process_control_block *;
struct thread_control_block { uint64_t tid; TaskStatus status; int task_level; pcb_t parent_group; bool admin; };
using tcb_t = thread_control_block *;
tcb_t get_current_task();
bool scheduler_task_referenced(tcb_t);
extern pcb_t kernel_group;
''')
            (work / "task/scheduler.h").write_text('#pragma once\n#include <task/pcb.h>\n')
            (work / "user/permissions.h").write_text('''#pragma once
#include <user/permission_types.h>
bool permissions_have(uint8_t);
''')
            (work / "cpu").mkdir()
            (work / "cpu/lock.h").write_text('''#pragma once
#include <mutex>
struct spin_t { std::mutex value; };
#define SPIN_INIT {}
extern thread_local unsigned host_lock_depth;
static inline void spin_lock(spin_t *lock) { lock->value.lock(); ++host_lock_depth; }
static inline void spin_unlock(spin_t *lock) { --host_lock_depth; lock->value.unlock(); }
''')
            registry = (ROOT / "OpenXJ380/driver/block_access.cpp").read_text()
            (work / "block_access_host.inc").write_text(host_core(registry))
            (work / "jobs_production.inc").write_text(
                '#include "' + str(ROOT / "OpenXJ380/kernel/installer/jobs.cpp") + '"\n')
            binary = work / "jobs"
            command = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                       "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-pthread", "-I", str(work),
                       str(ROOT / "tests/installer_jobs_harness.cpp"), "-o", str(binary)]
            compiled = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            scenarios = ("normal", "no-admin", "not-ready", "fat-profile", "source-target", "slice-target",
                         "readonly-target", "sector-target", "no-flush", "mounted-target", "stale-select",
                         "owner", "owner-reuse", "epoch", "options", "cancel", "duplicate", "worker",
                         "stale-worker", "source-worker", "factory-error", "factory-quarantine", "abandon",
                         "snapshot-race", "pin-overflow", "retain-quarantine", "close-quarantine", "capacity",
                         "counter", "queue-failure", "incomplete-factory", "ambiguous-activation",
                         "unflagged-io-error", "probe-quarantine", "job-capacity", "raw-slot",
                         "revoked-admission", "revoked-during-select", "null-arguments", "live-worker-reap",
                         "worker-cookie-reuse", "worker-tid-mismatch")
            for scenario in scenarios:
                with self.subTest(scenario=scenario):
                    result = subprocess.run([str(binary), scenario], capture_output=True, text=True,
                                            env=environment, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            print(f"{len(scenarios)} actual installer job scenarios passed", flush=True)


if __name__ == "__main__":
    unittest.main()
