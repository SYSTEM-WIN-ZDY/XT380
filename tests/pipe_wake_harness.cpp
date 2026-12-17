// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <stddef.h>

enum TaskStatus { WAIT, START, RUNNING };
struct Process;
constexpr int TASK_IDLE_LEVEL = 1;
struct Task { size_t tid; TaskStatus status; int cpu_id; Process *parent_group; int task_level = 0; };
using tcb_t = Task *;
struct task_block_list_t { task_block_list_t *next; tcb_t thread; };
struct lock_node { void *data; lock_node *next; };
struct lock_queue { bool lock; lock_node *head; };
struct Process { lock_queue *thread_queue; };
using pcb_t = Process *;

static lock_queue groups, threads;
static lock_queue *pcb_group_queue;
static unsigned wake_calls, requests, requested_cpu, thread_locks;
static tcb_t current;

static tcb_t get_current_task() { return current; }

static void spin_lock(bool *lock)
{
    assert(!*lock);
    if (lock != &groups.lock)
    {
        assert(groups.lock);
        ++thread_locks;
    }
    *lock = true;
}

static void spin_unlock(bool *lock)
{
    assert(*lock);
    if (lock == &groups.lock) assert(!threads.lock);
    *lock = false;
}

static int scheduler_wake_task_cpu(tcb_t task)
{
    assert(groups.lock && threads.lock);
    ++wake_calls;
    if (task->status != WAIT) return -1;
    task->status = START;
    return task->cpu_id;
}

static void scheduler_request_reschedule(unsigned cpu)
{
    assert(!groups.lock && !threads.lock);
    ++requests;
    requested_cpu = cpu;
}

#include "pipe_wake.inc"

static task_block_list_t *detach(Task &task)
{
    current = &task;
    auto *prepared = pipe_prepare_waiter();
    current = nullptr;
    assert(prepared);
    // Model the list's last reference after an unrelated wake withdrew the caller.
    task_block_list_t head{&prepared->node, nullptr};
    return pipe_detach_waiters(&head);
}

int main()
{
    Process process{&threads};
    Task waiter{42, WAIT, 0, &process}, stale{42, WAIT, 3, &process};
    lock_node thread{&waiter, nullptr};
    threads.head = &thread;
    lock_node group{&process, nullptr};
    groups.head = &group;
    lock_queue other_threads[50]{};
    Process others[50]{};
    lock_node entries[50]{};
    for (unsigned i = 0; i < 50; ++i)
    {
        others[i].thread_queue = &other_threads[i];
        entries[i] = {&others[i], groups.head};
        groups.head = &entries[i];
    }

    pipe_wake_waiters(detach(waiter)); // No process list during early boot.
    pcb_group_queue = &groups;
    pipe_wake_waiters(detach(stale)); // Same TID, identity is no longer published.
    waiter.tid = 41;
    auto *old = detach(waiter);
    waiter.tid = 42;
    pipe_wake_waiters(old); // Reused address, detached waiter has the old TID.
    assert(!wake_calls && !requests && waiter.status == WAIT && stale.status == WAIT);
    assert(thread_locks == 2);

    // An exited process and thread may both be gone before the waker runs.
    auto *retired = new Task{42, WAIT, 0, new Process{nullptr}};
    old = detach(*retired);
    delete retired->parent_group;
    delete retired;
    pipe_wake_waiters(old);
    assert(thread_locks == 2 && !wake_calls && !requests);

    // Even a matching address/TID in another process cannot redeem a stale wake.
    waiter.parent_group = &others[0];
    old = detach(waiter);
    waiter.parent_group = &process;
    pipe_wake_waiters(old);
    assert(thread_locks == 3 && !wake_calls && !requests);

    for (unsigned cpu : {0U, 3U})
    {
        waiter.cpu_id = cpu;
        waiter.status = WAIT;
        wake_calls = requests = thread_locks = 0;
        requested_cpu = 99;
        pipe_wake_waiters(detach(waiter));
        assert(wake_calls == 1 && waiter.status == START && requests == 1 && requested_cpu == cpu);
        assert(thread_locks == 1);
        pipe_wake_waiters(detach(waiter));
        waiter.status = RUNNING;
        pipe_wake_waiters(detach(waiter));
        assert(wake_calls == 3 && requests == 1 && waiter.status == RUNNING);
        assert(thread_locks == 3);
        assert(!groups.lock && !threads.lock);
    }
    // Tasks without a parent still use the original exhaustive lookup.
    waiter.parent_group = nullptr;
    waiter.status = WAIT;
    wake_calls = requests = thread_locks = 0;
    pipe_wake_waiters(detach(waiter));
    assert(thread_locks == 51 && wake_calls == 1 && requests == 1 && waiter.status == START);
    assert(!groups.lock && !threads.lock);
}
