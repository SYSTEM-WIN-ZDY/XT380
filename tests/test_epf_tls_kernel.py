# SPDX-License-Identifier: Apache-2.0
"""Execute FS setup and deferred TID clearing from the actual kernel source."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class EpfTlsKernelTests(unittest.TestCase):
    def test_native_fs_validation_and_quiescent_join_boundary(self):
        syscalls = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
        pcb = (ROOT / "OpenXJ380/kernel/task/pcb.cpp").read_text()
        for path in ('special/syscall.cpp', 'OpenXJ380/kernel/syscall/syscall.cpp'):
            dispatcher = (ROOT / path).read_text()
            start = dispatcher.index('case SYS_SCHED_YIELD:')
            self.assertIn('sys_yield(', dispatcher[start:dispatcher.index('break;', start)])
        code = '\n'.join((function(syscalls, 'sys_(arch_prctl,'),
                          function(syscalls, 'sys_(yield)'),
                          function(pcb, 'static void clear_child_tid_if_requested('),
                          function(pcb, 'void kill_thread(')))
        adapter = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cerrno>
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#define SYSCALL_FAULT_(error) uint64_t(-error)
#define SYSCALL_FAULT uint64_t(-ENOSYS)
#define ARCH_SET_GS 0x1001
#define ARCH_GET_GS 0x1004
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
static constexpr int TASK_IDLE_LEVEL = 0;
enum TaskStatus { RUNNING, DEATH };
struct Process { bool linux_abi; void *pagedir; };
struct Thread {
    uint64_t fs_base, fs, clear_child_tid;
    void *tid_directory;
    int task_level;
    TaskStatus status;
    Process *parent_group = nullptr;
    uint64_t user_gs_base = 0;
};
using tcb_t = Thread *;
static Thread task{0, 35, 0, nullptr, 3, RUNNING};
static uint64_t hardware_fs, hardware_gs;
static void *current_user_pagedir() { return &task; }
static void write_gsbase(uint64_t value) { hardware_gs = value; }
static uint64_t read_gsbase() { return hardware_gs; }
static bool quiescent;
static unsigned clears;
static unsigned yields;
static void scheduler_yield() { ++yields; }
static void task_request_termination(tcb_t t) { t->status = DEATH; }
static void futex_wake_user(void *dir, uint32_t *tid, bool, int, unsigned) {
    assert(quiescent && dir == &task && !*tid);
}
static tcb_t get_current_task() { return &task; }
static bool check_user_overflow(uint64_t address, uint64_t size)
{ return address >= (1ULL << 47) || size > (1ULL << 47) - address; }
static void write_fsbase(uint64_t value) { hardware_fs = value; }
static void write_serial_fmt(const char *) {}
static bool copy_to_user_pagedir(void *, void *out, const void *in, unsigned size)
{
    if (size == sizeof(int)) { assert(quiescent); ++clears; }
    std::memcpy(out, in, size);
    return true;
}
'''
        cases = r'''
int main()
{
    assert(sys_yield() == 0 && yields == 1);
    assert(sys_arch_prctl(ARCH_SET_FS, 0x4567000) == 0);
    assert(task.fs == 0 && task.fs_base == 0x4567000 && hardware_fs == task.fs_base);
    assert(sys_arch_prctl(ARCH_GET_FS, 0) == task.fs_base);
    assert(int64_t(sys_arch_prctl(ARCH_SET_FS, 1ULL << 47)) == -EINVAL);
    assert(task.fs_base == 0x4567000 && hardware_fs == task.fs_base);
    assert(int64_t(sys_arch_prctl(ARCH_SET_FS, ~0ULL)) == -EINVAL);
    assert(sys_arch_prctl(ARCH_SET_FS, 0) == 0 && !task.fs && !task.fs_base && !hardware_fs);
    Process linux_process{true, &task};
    task.parent_group = &linux_process;
    uint64_t base = 0;
    assert(sys_arch_prctl(ARCH_SET_GS, 0x400600000000) == 0);
    assert(sys_arch_prctl(ARCH_GET_GS, uint64_t(&base)) == 0 && base == 0x400600000000);
    assert(int64_t(sys_arch_prctl(ARCH_SET_GS, 1ULL << 47)) == -EPERM && hardware_gs == base);
    assert(int64_t(sys_arch_prctl(ARCH_GET_GS, 0)) == -EFAULT);
    assert(sys_arch_prctl(ARCH_GET_FS, uint64_t(&base)) == 0 && !base);
    int tid = 42;
    task.clear_child_tid = uint64_t(&tid); task.tid_directory = &task;
    kill_thread(&task);
    assert(task.status == DEATH && tid == 42 && !clears);
    quiescent = true;
    clear_child_tid_if_requested(&task);
    assert(tid == 0 && clears == 1 && !task.clear_child_tid && !task.tid_directory);
    clear_child_tid_if_requested(&task);
    assert(clears == 1);
    std::puts("Native FS setup and deferred TLS/stack reclamation boundary passed");
}
'''
        with tempfile.TemporaryDirectory(prefix='epf-tls-kernel-') as directory:
            work = Path(directory)
            source, binary = work / 'test.cpp', work / 'test'
            source.write_text(adapter + code + cases)
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            '-fno-omit-frame-pointer', '-no-pie', str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1',
                                'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
