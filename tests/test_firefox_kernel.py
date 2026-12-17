# SPDX-License-Identifier: Apache-2.0
"""Exercise Linux stack publication, accounting and seccomp probing with the production VMA and BPF code."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from test_elf_loader import function

PROVIDER = Path(__file__).resolve().parents[1] / "OpenXJ380"


class FirefoxKernelTests(unittest.TestCase):
    def test_initial_stack_and_per_thread_filter(self):
        syscalls = (PROVIDER / "kernel/syscall/sys.cpp").read_text()
        task = (PROVIDER / "kernel/task/pcb.cpp").read_text()
        memory = (PROVIDER / "kernel/memory/vma.cpp").read_text()
        adapter = r'''
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <syscall/seccomp.h>
#include "vma.inc"
static void vfs_close(vfs_node *) { std::abort(); }
constexpr uint64_t BIG_USER_STACK = 12 << 20;
struct Process { vma_manager_t vma_manager; };
using pcb_t = Process *;
struct Thread {
    pcb_t parent_group;
    bool linux_no_new_privs;
    linux_seccomp_filter *linux_seccomp;
    size_t linux_seccomp_filters;
};
using tcb_t = Thread *;
static Thread current{};
static tcb_t get_current_task() { return &current; }
using page_directory_t = Thread;
static page_directory_t *current_user_pagedir() { return &current; }
static bool copy_from_user_pagedir(page_directory_t *, void *out, const void *src, size_t n)
{
    if (!src) return false;
    memcpy(out, src, n);
    return true;
}
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#define SYSCALL_FAULT_(error) uint64_t(-error)
'''
        cases = r'''
int main()
{
    Process process{};
    current.parent_group = &process;
    const uint64_t base = 0x400000000000;
    assert(register_linux_exec_stack(&process, base));
    auto *stack = process.vma_manager.vma_list;
    assert(stack && !strcmp(stack->vm_name, "[stack]"));
    assert(stack->vm_start == base && stack->vm_end == base + BIG_USER_STACK);
    assert(stack->vm_flags == (VMA_ANON | VMA_READ | VMA_WRITE | VMA_INITIAL_STACK));
    assert(!register_linux_exec_stack(&process, base));
    assert(process.vma_manager.vm_used == BIG_USER_STACK && !stack->vm_next);
    assert(linux_data_bytes_in_range(&process, 0, UINT64_MAX) == 0);
    // A matching display name must never exempt an ordinary writable mapping.
    stack->vm_flags &= ~VMA_INITIAL_STACK;
    assert(linux_data_bytes_in_range(&process, 0, UINT64_MAX) == BIG_USER_STACK);
    vma_free(stack);

    assert(int64_t(sys_seccomp(1, 1, 0)) == -EINVAL);
    assert(int64_t(sys_seccomp(1, 5, 0)) == -EINVAL);
    assert(int64_t(sys_seccomp(1, 0, 0)) == -EFAULT);
    linux_sock_filter deny = {6, 0, 0, LINUX_SECCOMP_ERRNO | EPERM};
    linux_sock_fprog program = {1, &deny};
    assert(int64_t(sys_seccomp(1, 0, uint64_t(&program))) == -EACCES);
    assert(!current.linux_seccomp);
    current.linux_no_new_privs = true;
    assert(sys_seccomp(1, 0, uint64_t(&program)) == 0);
    assert(current.linux_seccomp_filters == 1);
    linux_seccomp_data data{};
    auto decision = seccomp_chain_evaluate(current.linux_seccomp, &data);
    assert(decision.action == LINUX_SECCOMP_ERRNO && decision.data == EPERM);
    seccomp_filter_unref(current.linux_seccomp);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-firefox-kernel-") as directory:
            work = Path(directory)
            (work / "syscall").mkdir()
            (work / "syscall/seccomp.h").write_bytes((PROVIDER / "include/syscall/seccomp.h").read_bytes())
            vma = (PROVIDER / "include/mm/vma.h").read_text()
            (work / "vma.inc").write_text(re.sub(r"^#(?:include|pragma).*\n", "", vma, flags=re.M))
            bodies = [function(memory, name) for name in ("vma_t *vma_alloc(", "void vma_free(",
                                                         "vma_t *vma_find_intersection(", "int vma_insert(")]
            bodies += [function(task, "static bool register_linux_exec_stack("),
                       function(syscalls, "static uint64_t linux_data_bytes_in_range("),
                       syscalls[syscalls.index("#define SECCOMP_SET_MODE_STRICT"):syscalls.index("sys_(prctl,")]]
            (work / "test.cpp").write_text("\n".join([adapter, *bodies, cases]))
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-DXJ380_SECCOMP_HOST_TEST", "-fsanitize=address,undefined", "-I", str(work),
                            str(work / "test.cpp"), str(PROVIDER / "kernel/syscall/seccomp.cpp"),
                            "-o", str(work / "test")], check=True)
            subprocess.run([str(work / "test")], check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
