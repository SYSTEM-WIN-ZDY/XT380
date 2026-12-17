// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

struct spin_t { std::mutex mutex; };
static thread_local unsigned held_locks;
static thread_local spin_t *pause_lock;
static std::atomic<bool> lock_entered{false}, lock_continue{false};
static void spin_lock(spin_t *lock)
{
    lock->mutex.lock();
    ++held_locks;
    if (pause_lock == lock)
    {
        lock_entered = true;
        while (!lock_continue.load()) std::this_thread::yield();
        pause_lock = nullptr;
    }
}
static void spin_unlock(spin_t *lock) { assert(held_locks); --held_locks; lock->mutex.unlock(); }
static std::atomic<int> allocation_fail{-1}, live_allocations{0};
static thread_local bool pause_allocation;
static std::atomic<bool> allocation_entered{false}, allocation_continue{false};
static void *checked_malloc(size_t bytes)
{
    assert(!held_locks);
    if (pause_allocation)
    {
        allocation_entered = true;
        while (!allocation_continue.load()) std::this_thread::yield();
        pause_allocation = false;
    }
    if (allocation_fail.load() >= 0 && allocation_fail.fetch_sub(1) == 0) return nullptr;
    void *result = std::malloc(bytes);
    if (result) ++live_allocations;
    return result;
}
static void checked_free(void *pointer)
{
    assert(!held_locks);
    if (pointer) --live_allocations;
    std::free(pointer);
}
struct lock_node { void *data; lock_node *next, *prev; size_t index; };
struct lock_queue
{
    lock_node *head = nullptr, *tail = nullptr, *rr_cursor = nullptr;
    spin_t lock;
    size_t size = 0, next_index = 0;
};
enum TaskStatus { RUNNING, DEATH, OUT, ZOMBIE, WAIT };
struct task { TaskStatus status = RUNNING; };
using tcb_t = task *;
struct process
{
    size_t pid = 0, ppid = 0, child_index = 0;
    process *parent_task = nullptr;
    lock_queue *child_pcb = nullptr, *thread_queue = nullptr, *ipc_queue = nullptr;
    TaskStatus status = RUNNING;
    uint32_t fd_cleanup_state = 0;
    bool linux_abi = false;
    bool kernel_operations = false, cpu_referenced = false;
    unsigned sigchld = 0;
    tcb_t wait_owner = nullptr;
    int exit_code = 0;
    char name[8] = "process";
};
using pcb_t = process *;
struct ipc_message { int pid; uint8_t type, data[64]; size_t index; };
using ipc_message_t = ipc_message *;
static constexpr uint8_t IPC_MSG_TYPE_EPID = 5;
static lock_queue all_processes, adopted, kernel_messages;
static lock_queue *pcb_group_queue = &all_processes;
static process kernel;
static pcb_t kernel_group = &kernel;
static task reaper_owner;
static tcb_t get_current_task() { return &reaper_owner; }
static bool process_has_kernel_operations(pcb_t process) { return process->kernel_operations; }
static bool scheduler_process_referenced(pcb_t process) { return process->cpu_referenced; }
static constexpr int SIGCHLD = 17;
static int expected_signal_messages = -1;
static int signal_send_process(pcb_t parent, int signal)
{
    // The process-list lock must retain the current parent, and the IPC lock
    // must be released before the signal path takes thread/scheduler locks.
    assert(held_locks == 1 && parent->linux_abi && signal == SIGCHLD);
    bool found = false, zombie = false;
    for (lock_node *node = all_processes.head; node; node = node->next)
    {
        if (node->data == parent) found = true;
        auto *child = static_cast<pcb_t>(node->data);
        if (child->parent_task == parent && child->status == ZOMBIE) zombie = true;
    }
    assert(found && zombie);
    if (expected_signal_messages >= 0)
        assert(parent->ipc_queue && parent->ipc_queue->size == size_t(expected_signal_messages));
    ++parent->sigchld;
    return 0;
}
static void write_serial_fmt(const char *, ...) { assert(!held_locks); }
static void kill_proc0(pcb_t) { assert(false); }
#define queue_foreach(queue, node) for (lock_node *node = (queue)->head; node; node = node->next)
#define malloc checked_malloc
#define free checked_free
// Unprotected-task adapter; protected owners execute production code in test_kernel_operation_exit.py.
static bool process_request_termination(pcb_t process, int code, bool)
{
    process->exit_code = code;
    if (process->thread_queue)
    {
        spin_lock(&process->thread_queue->lock);
        for (lock_node *node = process->thread_queue->head; node; node = node->next)
            if (node->data) static_cast<tcb_t>(node->data)->status = DEATH;
        spin_unlock(&process->thread_queue->lock);
    }
    process->status = DEATH;
    return true;
}
#include "process_exit_production.inc"
#undef malloc
#undef free

static lock_node *append(lock_queue &queue, void *data, size_t index)
{
    auto *node = static_cast<lock_node *>(checked_malloc(sizeof(lock_node)));
    assert(node);
    *node = {data, nullptr, queue.tail, index};
    if (queue.tail) queue.tail->next = node;
    else queue.head = node;
    queue.tail = node;
    if (!queue.rr_cursor) queue.rr_cursor = node;
    ++queue.size;
    if (queue.next_index <= index) queue.next_index = index + 1;
    return node;
}
static void clear(lock_queue &queue, bool messages = false)
{
    while (queue.head)
    {
        lock_node *node = queue.head;
        queue.head = node->next;
        if (messages) checked_free(node->data);
        checked_free(node);
    }
    queue.tail = queue.rr_cursor = nullptr;
    queue.size = queue.next_index = 0;
}
static void initialize()
{
    assert(!all_processes.head && !adopted.head && !kernel_messages.head);
    kernel.pid = 1;
    kernel.child_pcb = &adopted;
    kernel.ipc_queue = &kernel_messages;
}
static void notification_retains_parent_through_publication()
{
    lock_queue family, old_family, parent_messages, threads;
    process child;
    auto *parent = new process;
    parent->pid = 2;
    parent->linux_abi = true;
    parent->parent_task = kernel_group;
    parent->child_pcb = &family;
    parent->ipc_queue = &parent_messages;
    child.pid = 3;
    child.parent_task = parent;
    child.thread_queue = &threads;
    child.child_pcb = &old_family;
    append(adopted, parent, 0);
    append(family, &child, 0);
    append(all_processes, parent, 0);
    append(all_processes, &child, 1);

    // The parent disappears during the message allocation. The actual
    // collector reparents the child before the actual publisher reloads it.
    allocation_entered = false;
    allocation_continue = false;
    std::thread exiting([&] { pause_allocation = true; kill_proc(&child, 0x12345678, true); });
    while (!allocation_entered.load()) std::this_thread::yield();
    assert(child.status == ZOMBIE);
    assert(detach_process_child(parent));
    delete parent;
    allocation_continue = true;
    exiting.join();
    assert(!parent_messages.head && kernel_messages.size == 1 && !family.head);
    auto *message = static_cast<ipc_message_t>(kernel_messages.head->data);
    assert(message->pid == 3 && message->type == IPC_MSG_TYPE_EPID);
    assert(message->data[0] == 0x78 && message->data[1] == 0x56 && message->data[2] == 0x34 &&
           message->data[3] == 0x12);
    assert(kernel_messages.head == kernel_messages.tail && kernel_messages.rr_cursor == kernel_messages.head);
    assert(kernel_messages.head->index == 0 && kernel_messages.next_index == 1);
    clear(kernel_messages, true);
    clear(adopted);
    clear(all_processes);
}
static void notification_failure_and_original_parent()
{
    lock_queue family, parent_messages, threads;
    process parent, child;
    parent.pid = 4;
    parent.child_pcb = &family;
    parent.ipc_queue = &parent_messages;
    child.pid = 5;
    child.parent_task = &parent;
    child.thread_queue = &threads;
    append(all_processes, &parent, 0);
    append(all_processes, &child, 1);
    for (int failure = 0; failure < 2; ++failure)
    {
        allocation_fail = failure;
        kill_proc(&child, -1, true);
        allocation_fail = -1;
        assert(child.status == ZOMBIE && !parent_messages.head);
    }
    parent_messages.next_index = size_t(-1);
    assert(!notify_parent_exit(&child, 0) && !parent_messages.head);
    parent_messages.next_index = 7;
    assert(notify_parent_exit(&child, 255));
    assert(notify_parent_exit(&child, 256));
    assert(parent_messages.size == 2 && parent_messages.head->index == 7 && parent_messages.tail->index == 8);
    assert(parent_messages.head->next == parent_messages.tail && parent_messages.tail->prev == parent_messages.head);
    assert(parent_messages.rr_cursor == parent_messages.head && parent_messages.next_index == 9);
    clear(parent_messages, true);
    clear(all_processes);
}
static void linux_notification_survives_message_failure()
{
    lock_queue messages, threads;
    process parent, child;
    parent.pid = 20;
    parent.linux_abi = true;
    parent.ipc_queue = &messages;
    child.pid = 21;
    child.parent_task = &parent;
    child.thread_queue = &threads;
    append(all_processes, &parent, 0);
    append(all_processes, &child, 1);
    expected_signal_messages = 0;
    for (int failure = 0; failure < 2; ++failure)
    {
        allocation_fail = failure;
        kill_proc(&child, 0, true);
        allocation_fail = -1;
        assert(child.status == ZOMBIE && !messages.head);
        assert(parent.sigchld == unsigned(failure + 1));
    }
    messages.next_index = size_t(-1);
    assert(!notify_parent_exit(&child, 0) && parent.sigchld == 3);
    messages.next_index = 0;
    expected_signal_messages = 1;
    assert(notify_parent_exit(&child, 0) && parent.sigchld == 4);
    expected_signal_messages = -1;
    parent.linux_abi = false;
    assert(notify_parent_exit(&child, 0) && parent.sigchld == 4);
    clear(messages, true);
    clear(all_processes);
}

static void deferred_kill_serializes_parent_collection()
{
    lock_queue family, threads;
    auto *parent = new process;
    parent->pid = 6;
    parent->parent_task = kernel_group;
    parent->child_pcb = &family;
    process child;
    child.pid = 7;
    child.parent_task = parent;
    child.thread_queue = &threads;
    child.fd_cleanup_state = 4;
    task first, second;
    append(threads, &first, 0);
    append(threads, &second, 1);
    append(adopted, parent, 0);
    append(all_processes, parent, 0);
    append(all_processes, &child, 1);
    lock_node *original = append(family, &child, 9);
    lock_entered = false;
    lock_continue = false;
    std::thread killer([&] { pause_lock = &family.lock; assert(kill_proc_deferred(&child, -9)); });
    while (!lock_entered.load()) std::this_thread::yield();
    std::atomic<bool> collecting{false}, collected{false};
    std::thread collector([&] {
        collecting = true;
        assert(detach_process_child(parent));
        delete parent;
        collected = true;
    });
    while (!collecting.load()) std::this_thread::yield();
    assert(!collected.load());
    lock_continue = true;
    killer.join();
    collector.join();
    assert(child.parent_task == kernel_group && child.ppid == 1 && child.status == DEATH);
    assert(first.status == DEATH && second.status == DEATH && child.fd_cleanup_state == 4);
    assert(child.exit_code == -9 && adopted.size == 1 && adopted.head == original && adopted.tail == original);
    assert(adopted.rr_cursor == original && child.child_index == original->index && !family.head && !family.size);
    assert(kill_proc_deferred(&child, -10) && adopted.size == 1 && adopted.head == original);
    clear(threads);
    clear(adopted);
    clear(all_processes);
}
static void missing_lookup_never_dereferences_stale_pointer()
{
    auto *withdrawn = new process;
    delete withdrawn;
    assert(!kill_proc_deferred(withdrawn, -1));
    assert(!notify_parent_exit(withdrawn, -1));
    assert(!kill_proc_deferred(nullptr, -1));
    append(all_processes, kernel_group, 0);
    assert(!kill_proc_deferred(kernel_group, -1));
    clear(all_processes);
}

static void live_adopted_child_exits_after_parent_collection()
{
    lock_queue family, grandchildren;
    process parent, child;
    parent.pid = 30;
    parent.parent_task = kernel_group;
    parent.child_pcb = &family;
    child.pid = 31;
    child.parent_task = &parent;
    child.child_pcb = &grandchildren;
    child.linux_abi = true;
    append(adopted, &parent, 0);
    append(family, &child, 0);
    append(all_processes, &parent, 0);
    append(all_processes, &child, 1);
    assert(!find_reapable_child(kernel_group));
    assert(detach_process_child(&parent));
    assert(child.parent_task == kernel_group && child.status == RUNNING);
    assert(!find_reapable_child(kernel_group));

    kill_proc(&child, 0, true);
    assert(child.status == ZOMBIE);
    child.kernel_operations = true;
    assert(!find_reapable_child(kernel_group));
    child.kernel_operations = false;
    child.cpu_referenced = true;
    assert(!find_reapable_child(kernel_group));
    child.cpu_referenced = false;
    child.fd_cleanup_state = 4;
    assert(!find_reapable_child(kernel_group));
    child.fd_cleanup_state = 2;
    assert(find_reapable_child(kernel_group) == &child);
    assert(child.status == WAIT && child.wait_owner == &reaper_owner);
    clear(kernel_messages, true);
    clear(adopted);
    clear(all_processes);

    child.wait_owner = nullptr;
    child.status = ZOMBIE;
    child.parent_task = &parent;
    append(family, &child, 0);
    assert(!find_reapable_child(&parent)); // Ordinary Linux parents retain their wait status.
    clear(family);
}
int main()
{
    initialize();
    notification_retains_parent_through_publication();
    notification_failure_and_original_parent();
    linux_notification_survives_message_failure();
    deferred_kill_serializes_parent_collection();
    missing_lookup_never_dereferences_stale_pointer();
    live_adopted_child_exits_after_parent_collection();
    assert(!held_locks && live_allocations.load() == 0);
    std::puts("actual exit publication/deferred collection lifetime: passed");
}
