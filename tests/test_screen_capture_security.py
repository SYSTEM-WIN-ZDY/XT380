"""Run production capture policy, mutex recovery, kernel ALERT, and fbdev access."""

import os
import shutil
import subprocess
import tempfile
import unittest
from i18n_test_support import prepare_i18n
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class ScreenCaptureSecurityTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("g++")
        if not compiler:
            raise unittest.SkipTest("A host C++ compiler is required")
        cls.directory = tempfile.TemporaryDirectory(prefix="xj380-capture-security-")
        cls.addClassCleanup(cls.directory.cleanup)
        tmp = Path(cls.directory.name)
        prepare_i18n(tmp, snapshot=True)

        def stub(name, text):
            path = tmp / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)

        for name in ["screen_capture.h", "mutex.h", "highlight_notice.h", "xhighlight.h", "ime_utf8.h"]:
            stub(name, (ROOT / "include" / name).read_text())
        stub("test_platform.h", r'''
#pragma once
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
enum TaskStatus { CREATE, RUNNING, WAIT, DEATH, START, FUTEX, OUT, ZOMBIE };
constexpr int TASK_APPLICATION_LEVEL = 2;
struct lock_queue;
struct process_control_block {
    TaskStatus status = RUNNING;
    char name[32] = "application";
    size_t pid = 7;
    bool screen_secret = false, screen_raw_mapped = false;
    process_control_block *screen_capture_next = nullptr;
    lock_queue *thread_queue = nullptr;
};
using pcb_t = process_control_block *;
struct thread_control_block {
    pcb_t parent_group;
    TaskStatus status = RUNNING;
    int task_level = TASK_APPLICATION_LEVEL;
};
using tcb_t = thread_control_block *;
extern thread_local unsigned test_spin_depth;
tcb_t get_current_task();
''')
        stub("cpu/lock.h", r'''
#pragma once
#include <test_platform.h>
#include <mutex>
struct spin_t {
    std::mutex lock;
    spin_t() = default;
    spin_t &operator=(spin_t &&) { assert(!test_spin_depth); return *this; }
};
#define SPIN_INIT {}
inline void spin_lock(spin_t *lock) { lock->lock.lock(); ++test_spin_depth; }
inline void spin_unlock(spin_t *lock) { assert(test_spin_depth); --test_spin_depth; lock->lock.unlock(); }
#define cpu_relax() ((void)0)
''')
        stub("task/pcb.h", "#pragma once\n#include <test_platform.h>\n")
        stub("lock_queue.h", r'''
#pragma once
#include <cpu/lock.h>
struct lock_node { void *data; lock_node *next; };
struct lock_queue { lock_node *head = nullptr; spin_t lock; };
inline lock_queue *queue_init() { assert(!test_spin_depth); return new lock_queue; }
inline void queue_destroy(lock_queue *queue) { assert(!test_spin_depth); delete queue; }
''')
        stub("task/scheduler.h", "#pragma once\n#include <test_platform.h>\nvoid scheduler_yield();\nbool scheduler_task_referenced(tcb_t);\n")
        stub("user/i18n.h", '#pragma once\n#include "host_i18n.h"\n')
        stub("user/ui_language.h", '#pragma once\n#include "host_i18n.h"\n')
        stub("smp/smp.h", r'''
#pragma once
#include <test_platform.h>
#define MAX_CPU_NUM 4
struct PROCESSOR_INFO { tcb_t current_task; };
uint64_t get_cpu_num();
PROCESSOR_INFO *get_cpu(uint64_t);
''')
        for name in ["krlibc.h", "proto.hpp", "mm/heap.h"]:
            stub(name, "#pragma once\n#include <test_platform.h>\n")
        fb = (ROOT / "driver/fbdev.cpp").read_text()
        begin = fb.index("static size_t fbdev_read(")
        stub("fb_read.inc", fb[begin:fb.index("static size_t fbdev_write(", begin)])
        begin = fb.index("static void *fbdev_map(")
        end = fb.index("\n}\n}\n\nvoid fbdev_setup", begin) + 2
        stub("fb_map.inc", fb[begin:end])
        cls.binary = tmp / "capture-security"
        subprocess.run([
            compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pthread",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(tmp),
            str(ROOT / "OpenXJ380/kernel/screen_capture.cpp"),
            str(ROOT / "OpenXJ380/kernel/task/mutex.cpp"),
            str(ROOT / "kernel/screen_capture_notice.cpp"),
            str(ROOT / "tests/screen_capture_security_harness.cpp"), "-o", str(cls.binary),
        ], check=True)

    def run_case(self, name):
        env = os.environ.copy()
        # LeakSanitizer needs ptrace, which the execution sandbox disallows.
        # AddressSanitizer and UndefinedBehaviorSanitizer stay enabled.
        env["ASAN_OPTIONS"] = "detect_leaks=0:abort_on_error=1"
        subprocess.run([str(self.binary), name], check=True, timeout=20, env=env)

    def test_process_lifetime_fork_idempotence_and_unreaped_exit(self):
        self.run_case("lifetime")

    def test_raw_read_and_mapping_cannot_bypass_protection(self):
        self.run_case("framebuffer")

    def test_delivery_serializes_activation_and_recovers_killed_callers(self):
        self.run_case("concurrency")

    def test_alert_is_sent_by_kernel_and_queue_failure_denies_pixels(self):
        self.run_case("notice")

    def test_lifecycle_hooks_and_shared_headers(self):
        source = (ROOT / "OpenXJ380/kernel/task/pcb.cpp").read_text()
        self.assertIn("screen_capture_process_exit(pcb);", source)
        self.assertIn("screen_capture_process_inherit(parent, child);", source)
        exec_source = source[source.index("uint64_t process_execve("):source.index("static void free_partial_process(")]
        self.assertNotIn("screen_capture_process_exit", exec_source)
        for prefix in ["", "OpenXJ380/"]:
            header = (ROOT / (prefix + "include/task/pcb.h")).read_text()
            self.assertIn("bool screen_secret;", header)
            self.assertIn("bool screen_raw_mapped;", header)
            self.assertIn("pcb_t screen_capture_next;", header)
        self.assertEqual((ROOT / "include/screen_capture.h").read_bytes(),
                         (ROOT / "OpenXJ380/include/screen_capture.h").read_bytes())


if __name__ == "__main__":
    unittest.main()
