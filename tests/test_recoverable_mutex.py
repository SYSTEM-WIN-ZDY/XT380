"""Exercise production mutex recovery with terminal and still-executing owners."""
import os
import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


class RecoverableMutexTests(unittest.TestCase):
    def test_owner_lifetime_and_normal_mutex_semantics(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = pathlib.Path(directory)

            def stub(path, text):
                target = tmp / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(text)

            shutil.copy(ROOT / 'OpenXJ380/include/mutex.h', tmp / 'mutex.h')
            stub('cpu/lock.h', r'''
#pragma once
#include <cassert>
struct spin_t { bool held; };
#define SPIN_INIT spin_t{false}
inline void spin_lock(spin_t *lock) { assert(!lock->held); lock->held = true; }
inline void spin_unlock(spin_t *lock) { assert(lock->held); lock->held = false; }
#define cpu_relax() ((void)0)
''')
            stub('task/pcb.h', r'''
#pragma once
#include <cstddef>
#include <cstdint>
#include <cpu/lock.h>
struct process_control_block {};
using pcb_t = process_control_block *;
enum TaskStatus { CREATE, RUNNING, WAIT, DEATH, START, FUTEX, OUT, ZOMBIE };
struct thread_control_block { pcb_t parent_group; TaskStatus status; };
using tcb_t = thread_control_block *;
tcb_t get_current_task();
''')
            stub('task/scheduler.h', '#pragma once\n#include <task/pcb.h>\nvoid scheduler_yield();\nbool scheduler_task_referenced(tcb_t);\n')
            stub('smp/smp.h', r'''
#pragma once
#include <task/pcb.h>
#define MAX_CPU_NUM 4
struct PROCESSOR_INFO { tcb_t current_task; };
uint64_t get_cpu_num();
PROCESSOR_INFO *get_cpu(uint64_t);
''')
            stub('lock_queue.h', r'''
#pragma once
struct lock_queue {};
inline lock_queue *queue_init() { return new lock_queue; }
inline void queue_destroy(lock_queue *queue) { delete queue; }
''')
            stub('mm/heap.h', '#pragma once\n')
            stub('krlibc.h', '#pragma once\n')
            stub('proto.hpp', '#pragma once\n')
            stub('test.cpp', r'''
#include <mutex.h>
#include <smp/smp.h>
#include <cassert>
#include <cerrno>
#include <cstdio>
static process_control_block process, other;
static thread_control_block owner{&process, RUNNING}, waiter{&other, RUNNING};
static PROCESSOR_INFO cpus[MAX_CPU_NUM] = {{&owner}, {&waiter}};
static tcb_t current = &owner;
static mutex_t mutex;
static int yields, phase;
static tcb_t selected, previous;
tcb_t get_current_task() { return current; }
bool scheduler_task_referenced(tcb_t task)
{
    if (task == selected || task == previous) return true;
    for (const auto &cpu : cpus) if (cpu.current_task == task) return true;
    return false;
}
uint64_t get_cpu_num() { return MAX_CPU_NUM; }
PROCESSOR_INFO *get_cpu(uint64_t i) { assert(i < MAX_CPU_NUM); return &cpus[i]; }
void scheduler_yield()
{
    assert(!mutex.lock.held); // Yield must never run under the metadata spin lock.
    assert(++yields < 10);
    assert(mutex.owner == &owner && mutex.state == MUTEX_LOCKED && mutex.rcc == 1);
    if (phase == 0)
    {
        assert(owner.status == RUNNING);
        owner.status = DEATH; // Even terminal status is insufficient while still on CPU 0.
        phase = 1;
    }
    else if (phase == 1)
    {
        assert(owner.status == DEATH && cpus[0].current_task == &owner);
        assert(!mutex_abort_for_process(&mutex, &process));
        cpus[0].current_task = nullptr;
        phase = 2;
    }
    else
    {
        assert(phase == 3); // An ordinary mutex must wait for explicit unlock.
        current = &owner;
        assert(mutex_unlock(&mutex) == 0);
        current = &waiter;
    }
}
int main()
{
    assert(mutex_lock_recoverable(nullptr) == -EINVAL);
    mutex_create(&mutex, false);
    assert(mutex_lock(&mutex) == 0);
    assert(mutex_lock_recoverable(&mutex) == -EDEADLK);
    current = &waiter;
    assert(!mutex_abort_for_process(&mutex, &process)); // A live owner stays authoritative.
    bool recovered = false;
    assert(mutex_lock_recoverable(&mutex, &recovered) == 0 && recovered);
    assert(yields == 2 && phase == 2 && mutex.owner == &waiter && mutex.rcc == 1);
    assert(mutex_unlock(&mutex) == 0);
    assert(mutex_destroy(&mutex) == 0);
    assert(mutex_lock_recoverable(&mutex) == -EINVAL);

    mutex_create(&mutex, true);
    recovered = true;
    assert(mutex_lock_recoverable(&mutex, &recovered) == 0 && !recovered);
    assert(mutex_lock_recoverable(&mutex) == 0 && mutex.rcc == 2);
    current = &owner;
    assert(mutex_unlock(&mutex) == -EPERM);
    current = &waiter;
    assert(mutex_unlock(&mutex) == 0 && mutex.rcc == 1);
    assert(mutex_unlock(&mutex) == 0);
    assert(mutex_destroy(&mutex) == 0);

    mutex_create(&mutex, false);
    current = &owner;
    owner.status = OUT;
    cpus[0].current_task = nullptr;
    assert(mutex_lock(&mutex) == 0);
    assert(!mutex_abort_for_process(&mutex, &other));
    selected = &owner;
    assert(!mutex_abort_for_process(&mutex, &process));
    selected = nullptr;
    previous = &owner;
    assert(!mutex_abort_for_process(&mutex, &process));
    previous = nullptr;
    assert(mutex_abort_for_process(&mutex, &process));
    assert(mutex.owner == nullptr && mutex.rcc == 0 && mutex.state == MUTEX_UNLOCKED);
    assert(mutex_lock(&mutex) == 0);
    current = &waiter;
    phase = 3;
    yields = 0;
    assert(mutex_lock(&mutex) == 0 && yields == 1); // Recovery is strictly opt-in.
    assert(mutex_unlock(&mutex) == 0);
    assert(mutex_destroy(&mutex) == 0);
    puts("Recoverable mutex owner lifetime tests passed");
}
''')
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-fsanitize=address,undefined',
                            '-I', str(tmp), str(tmp / 'test.cpp'),
                            str(ROOT / 'OpenXJ380/kernel/task/mutex.cpp'), '-o', str(tmp / 'test')], check=True)
            subprocess.run([str(tmp / 'test')], check=True,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})


if __name__ == '__main__':
    unittest.main()
