# SPDX-License-Identifier: Apache-2.0
"""Execute the actual mutex, termination protocol and kill entry points."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class KernelOperationExitTests(unittest.TestCase):
    def test_owners_finish_before_single_and_group_exit(self):
        with tempfile.TemporaryDirectory(prefix='xj380-kernel-exit-') as temporary:
            work = Path(temporary)

            def write(name, text):
                path = work / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text)

            write('task/pcb.h', r'''#pragma once
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <thread>
struct spin_t {
    std::atomic<unsigned> locked{0}; bool saved = false;
    spin_t() = default;
    spin_t &operator=(const spin_t &) { locked=0; return *this; }
};
#define SPIN_INIT spin_t{}
extern thread_local bool irq_enabled;
extern thread_local unsigned spin_depth;
static inline void spin_lock(spin_t *s) {
    unsigned expected=0;
    while (!s->locked.compare_exchange_weak(expected,1)) { expected=0; std::this_thread::yield(); }
    s->saved=irq_enabled; irq_enabled=false; ++spin_depth;
}
static inline void spin_unlock(spin_t *s) {
    bool restore=s->saved; --spin_depth; s->locked.store(0); irq_enabled=restore;
}
struct lock_node { void *data; lock_node *next=nullptr; };
struct lock_queue { spin_t lock; lock_node *head=nullptr; };
inline lock_queue *queue_init() { return nullptr; }
inline void queue_destroy(lock_queue *) {}
#define queue_foreach(q,n) for (lock_node *n=(q)->head; n; n=n->next)
enum TaskStatus { CREATE, RUNNING, WAIT, DEATH, START, FUTEX, OUT, ZOMBIE };
struct process_control_block;
struct thread_control_block;
using pcb_t=process_control_block *;
using tcb_t=thread_control_block *;
struct process_control_block {
    char name[32]="test"; int pid=1, exit_code=0; TaskStatus status=RUNNING; lock_queue *thread_queue=nullptr;
    bool linux_abi=false;
    uint32_t kernel_operation_pins=0; uint8_t kernel_exit_request=0; int kernel_exit_code=0;
};
struct thread_control_block {
    pcb_t parent_group=nullptr; int task_level=1; TaskStatus status=RUNNING; uint64_t tid=1;
    uint32_t kernel_operation_depth=0, kernel_boundary_depth=0;
    bool kernel_operation_pinned=false, kernel_exit_pending=false;
};
constexpr int TASK_IDLE_LEVEL=3;
extern pcb_t kernel_group;
void kill_proc(pcb_t,int,bool);
''')
            write('task/scheduler.h', '''#pragma once
#include <task/pcb.h>
tcb_t get_current_task();
void scheduler_yield();
bool scheduler_task_referenced(tcb_t);
''')
            write('cpu/lock.h', '''#pragma once
#include <task/pcb.h>
#define cpu_relax() std::this_thread::yield()
inline bool are_interrupts_enabled() { return irq_enabled; }
inline void disable_intr() { irq_enabled=false; }
inline void enable_intr() { irq_enabled=true; }
''')
            write('proto.hpp', '''#pragma once
#include <task/scheduler.h>
#include <cpu/lock.h>
#define EXPORT_SYMBOL(x)
int write_serial_fmt(const char *, ...);
''')
            write('lock_queue.h', '#pragma once\n#include <task/pcb.h>\n')
            for name in ('mm/heap.h', 'smp/smp.h'):
                write(name, '#pragma once\n')
            write('krlibc.h', '#pragma once\n#include <cstddef>\n')
            write('mutex.h', (ROOT/'OpenXJ380/include/mutex.h').read_text())
            write('task/exit_status.h', (ROOT/'OpenXJ380/include/task/exit_status.h').read_text())
            write('task/termination.h', (ROOT/'OpenXJ380/include/task/termination.h').read_text())
            termination = (ROOT/'OpenXJ380/kernel/task/termination.cpp').read_text()
            # Only intercept the final privileged park. Exit requests themselves
            # execute production code and must not unwind an owner's live scope.
            termination = termination.replace('asm volatile("hlt");', 'throw Parked{};')
            write('termination.inc', termination)
            pcb = (ROOT/'OpenXJ380/kernel/task/pcb.cpp').read_text()
            lazy = (ROOT/'OpenXJ380/kernel/memory/lazyalloc.cpp').read_text()
            ahci = (ROOT/'OpenXJ380/driver/ahci/ahci.cpp').read_text()
            guard = ahci[ahci.index('class AhciOperationGuard'):ahci.index('size_t ahci_read(')]
            actual = '\n'.join((function(pcb,'void kill_proc('), function(pcb,'void kill_thread('),
                                 function(lazy,'void mm_op_lock_acquire('),
                                 function(lazy,'void mm_op_lock_release('),guard))
            write('actual.inc', actual)
            # Successful exec abandons the C dispatcher stack. Execute its
            # actual final handoff, intercepting only the user-mode transfer.
            # Earlier image/FD/IPC reclamation must have completed first.
            image = function(pcb, 'uint64_t process_execve(')
            handoff = image.index('    switch_task_to_user_mode(current_task);')
            self.assertGreater(handoff, image.index('free_owned_pointer_queue(old_virt_queue);'))
            self.assertGreater(handoff, image.index('free_envp(kargv);'))
            entry = function(pcb, 'static void switch_task_to_user_mode(')
            tail = entry.rindex('    close_interrupt;')
            end = entry.index('    write_kgsbase(', tail)
            self.assertGreater(tail, entry.index('free(new_path);'))
            self.assertGreater(tail, entry.index('build_user_stack('))
            write('exec_transfer.inc', 'static void exec_transfer(tcb_t task, page_directory_t *target_dir)\n{\n'
                  + entry[tail:end] + '    test_user_transfer(task);\n}\n')
            write('test.cpp', r'''
#include <atomic>
#include <chrono>
#include <cstdio>
#include <task/exit_status.h>
#include <task/termination.h>
#include <mutex.h>
#include <cpu/lock.h>
struct Parked {};
thread_local bool irq_enabled=true;
thread_local unsigned spin_depth=0;
thread_local tcb_t current=nullptr;
bool no_interrupt=false;
static std::atomic<unsigned> yields{0}, notifications{0};
static process_control_block system_process;
pcb_t kernel_group=&system_process;
tcb_t get_current_task() { return current; }
void scheduler_yield() { assert(!spin_depth); ++yields; std::this_thread::yield(); }
bool scheduler_task_referenced(tcb_t) { return false; }
int write_serial_fmt(const char *,...) { return 0; }
// These native processes have no Linux PID namespace or tracer.
struct LinuxPidNamespace;
static LinuxPidNamespace *linux_process_scope(pcb_t p) { assert(!p->linux_abi); return nullptr; }
static LinuxPidNamespace *linux_process_init_scope(pcb_t p) { return linux_process_scope(p); }
static void linux_pid_namespace_close(LinuxPidNamespace *scope) { assert(!scope); }
static void linux_ptrace_process_exit(pcb_t p) { assert(!p->linux_abi && !p->kernel_operation_pins); }
static bool notify_parent_exit(pcb_t p,int code) {
    assert(!spin_depth && !p->kernel_operation_pins && p->status==ZOMBIE && p->exit_code==code);
    ++notifications; return true;
}
static void kill_proc0(pcb_t p) { assert(!p->kernel_operation_pins); }
#include "termination.inc"
#include "MUTEX_SOURCE"
static mutex_t user_memory_lock={SPIN_INIT,MUTEX_UNLOCKED,nullptr,nullptr,0,true};
static mutex_t ahci_operate_lock={SPIN_INIT,MUTEX_UNLOCKED,nullptr,nullptr,0,false};
#include "actual.inc"
struct Transferred {};
static unsigned transfers=0;
struct page_directory_t {} user_directory;
static page_directory_t *active_directory=&user_directory;
static page_directory_t *get_current_directory() { assert(!irq_enabled); return active_directory; }
static void switch_page_directory(page_directory_t *value) { assert(!irq_enabled); active_directory=value; }
#define close_interrupt disable_intr()
static void test_user_transfer(tcb_t task) {
    assert(task==current && !spin_depth && !irq_enabled);
    assert(!task->kernel_boundary_depth && !task->kernel_operation_depth && !task->kernel_exit_pending);
    ++transfers; throw Transferred{};
}
#include "exec_transfer.inc"
struct Fixture {
    process_control_block process;
    thread_control_block a,b;
    lock_node na,nb;
    lock_queue threads;
    Fixture() {
        process.pid=2; a.parent_group=b.parent_group=&process;
        a.tid=10; b.tid=11; na.data=&a; nb.data=&b; na.next=&nb;
        threads.head=&na; process.thread_queue=&threads; current=&a; irq_enabled=true;
    }
};
static void boundary_exit(KernelBoundaryScope &boundary) {
    bool parked=false;
    try { boundary.finish(); } catch (const Parked &) { parked=true; }
    assert(parked && !spin_depth);
}
static void nested_single_exit() {
    Fixture f; KernelBoundaryScope boundary;
    mm_op_lock_acquire(); mm_op_lock_acquire();
    {
        AhciOperationGuard io;
        assert(f.a.kernel_operation_depth==3 && f.process.kernel_operation_pins==1);
        kill_thread(&f.a);
        assert(f.a.status==RUNNING && f.a.kernel_exit_pending);
    }
    mm_op_lock_release();
    assert(f.a.kernel_operation_depth==1 && f.a.status==RUNNING);
    mm_op_lock_release();
    assert(!f.a.kernel_operation_depth && f.a.kernel_operation_pinned && f.a.status==RUNNING);
    assert(user_memory_lock.state==MUTEX_UNLOCKED && ahci_operate_lock.state==MUTEX_UNLOCKED);
    boundary_exit(boundary);
    assert(f.a.status==DEATH && f.process.status==RUNNING && !f.process.kernel_operation_pins);
}
static void group_exit(bool zombie) {
    Fixture f; KernelBoundaryScope boundary;
    unsigned before=notifications;
    {
        AhciOperationGuard io;
        kill_proc(&f.process,77,zombie);
        assert(f.process.status==RUNNING && f.a.status==RUNNING && f.b.status==DEATH);
        assert(process_has_kernel_operations(&f.process) && process_termination_requested(&f.process));
        assert(notifications==before);
    }
    assert(f.a.status==RUNNING && f.process.kernel_operation_pins==1);
    boundary_exit(boundary);
    assert(f.process.status==(zombie?ZOMBIE:DEATH) && f.a.status==DEATH);
    assert(!f.process.kernel_operation_pins && !process_termination_requested(&f.process));
    assert(notifications==before+(zombie?1:0));
}
static void already_waiting(bool disk) {
    Fixture owner,waiter;
    current=&owner.a; KernelBoundaryScope boundary;
    if (disk) { kernel_operation_enter(); assert(!mutex_lock(&ahci_operate_lock)); }
    else mm_op_lock_acquire();
    std::atomic<bool> acquired{false};
    std::thread other([&] {
        current=&waiter.a; KernelBoundaryScope return_scope;
        if (disk) { AhciOperationGuard io; acquired=true; }
        else { mm_op_lock_acquire(); acquired=true; mm_op_lock_release(); }
        return_scope.finish();
    });
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while (!__atomic_load_n(&waiter.process.kernel_operation_pins,__ATOMIC_ACQUIRE)) {
        assert(std::chrono::steady_clock::now()<deadline); std::this_thread::yield();
    }
    assert(!acquired); kill_proc(&owner.process,3,true);
    assert(owner.a.status==RUNNING);
    if (disk) { assert(!mutex_unlock(&ahci_operate_lock)); kernel_operation_leave(current); }
    else mm_op_lock_release();
    boundary_exit(boundary); other.join();
    assert(acquired && !waiter.process.kernel_operation_pins && waiter.a.status==RUNNING);
}
static void group_with_waiter() {
    Fixture f; current=&f.a; KernelBoundaryScope boundary;
    unsigned before=notifications; mm_op_lock_acquire();
    std::atomic<bool> stopped{false};
    std::thread other([&] {
        current=&f.b; KernelBoundaryScope return_scope;
        mm_op_lock_acquire(); mm_op_lock_release();
        boundary_exit(return_scope); stopped=true;
    });
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while (__atomic_load_n(&f.process.kernel_operation_pins,__ATOMIC_ACQUIRE)!=2) {
        assert(std::chrono::steady_clock::now()<deadline);std::this_thread::yield();
    }
    kill_proc(&f.process,42,true);
    assert(f.process.status==RUNNING && f.a.status==RUNNING && f.b.status==RUNNING);
    mm_op_lock_release(); boundary_exit(boundary); other.join();
    assert(stopped && f.process.status==ZOMBIE && !f.process.kernel_operation_pins);
    assert(notifications==before+1 && f.a.status==DEATH && f.b.status==DEATH);
}
static void reject_late_admission() {
    Fixture f; kill_thread(&f.a); bool parked=false;
    try { kernel_operation_enter(); } catch (const Parked &) { parked=true; }
    assert(parked && !f.a.kernel_operation_depth && !f.process.kernel_operation_pins);
}
static void repeated_exec_and_later_exit() {
    Fixture f;
    unsigned before=transfers;
    for (unsigned image=0; image<3; ++image) {
        // Model an exec syscall whose dispatcher frame is abandoned, rather
        // than destroyed by C++ stack unwinding at the user-mode transfer.
        kernel_boundary_enter();
        mm_op_lock_acquire(); mm_op_lock_release();
        bool transferred=false;
        try { exec_transfer(&f.a,&user_directory); } catch (const Transferred &) { transferred=true; }
        assert(transferred && !f.a.kernel_boundary_depth && !f.process.kernel_operation_pins);
        enable_intr(); // The intercepted iret would restore the user IF bit.
    }
    assert(transfers==before+3);
    KernelBoundaryScope later;
    mm_op_lock_acquire(); kill_thread(&f.a); mm_op_lock_release();
    boundary_exit(later);
    assert(f.a.status==DEATH && !f.process.kernel_operation_pins && !f.a.kernel_boundary_depth);
}
static void initial_entry_without_syscall() {
    Fixture f; page_directory_t bootstrap_directory;
    active_directory=&bootstrap_directory;
    bool transferred=false;
    try { exec_transfer(&f.a,&user_directory); } catch (const Transferred &) { transferred=true; }
    assert(transferred && active_directory==&user_directory && !f.a.kernel_boundary_depth);
    assert(!f.process.kernel_operation_pins && !spin_depth);
}
static void exec_cancelled_before_user_transfer() {
    Fixture f;
    unsigned before=transfers, notified=notifications;
    kernel_boundary_enter();
    mm_op_lock_acquire(); kill_proc(&f.process,91,true); mm_op_lock_release();
    assert(f.a.kernel_operation_pinned && !f.a.kernel_operation_depth && f.a.kernel_boundary_depth==1);
    bool parked=false;
    try { exec_transfer(&f.a,&user_directory); } catch (const Parked &) { parked=true; }
    assert(parked && transfers==before && notifications==notified+1);
    assert(f.process.status==ZOMBIE && f.a.status==DEATH && !f.process.kernel_operation_pins);
    assert(!f.a.kernel_boundary_depth && !f.a.kernel_operation_depth && !spin_depth);
}
int main() {
    system_process.pid=0;
    nested_single_exit(); group_exit(true); group_exit(false);
    already_waiting(false); already_waiting(true); group_with_waiter(); reject_late_admission();
    initial_entry_without_syscall(); repeated_exec_and_later_exit(); exec_cancelled_before_user_transfer();
    assert(!spin_depth && yields>0);
    puts("Production termination: locks, group exit, waiters, admission, repeated exec and cancelled transfer passed");
}
'''.replace('MUTEX_SOURCE',str(ROOT/'OpenXJ380/kernel/task/mutex.cpp')))
            binary=work/'test'
            subprocess.run(['clang++','-std=c++17','-pthread','-Wall','-Wextra','-Werror','-g','-O1',
                            '-fsanitize=address,undefined','-fno-omit-frame-pointer','-I',str(work),
                            str(work/'test.cpp'),'-o',str(binary)],check=True)
            subprocess.run([str(binary)],check=True,timeout=30,
                           env={**os.environ,'ASAN_OPTIONS':'detect_leaks=0:abort_on_error=1',
                                'UBSAN_OPTIONS':'halt_on_error=1:print_stacktrace=1'})


if __name__ == '__main__':
    unittest.main()
