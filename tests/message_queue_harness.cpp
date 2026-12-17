// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <new>
#include <thread>
#include <vector>
struct spin_t { std::atomic_flag held = ATOMIC_FLAG_INIT; };
#define SPIN_INIT {}
static thread_local unsigned locks;
static void spin_lock(spin_t *lock)
{ while (lock->held.test_and_set(std::memory_order_acquire)) std::this_thread::yield(); ++locks; }
static void spin_unlock(spin_t *lock)
{ assert(locks); --locks; lock->held.clear(std::memory_order_release); }
static std::atomic<int> allocations{0}, fail_allocation{-1};
static void *checked_malloc(size_t size)
{
    assert(!locks);
    if (fail_allocation >= 0 && fail_allocation.fetch_sub(1) == 0) return nullptr;
    void *result = std::malloc(size); if (result) ++allocations; return result;
}
static void *checked_calloc(size_t count, size_t size)
{ void *result = checked_malloc(count * size); if (result) std::memset(result, 0, count * size); return result; }
static void checked_free(void *value)
{ assert(!locks); if (value) --allocations; std::free(value); }
#include "vfs_types.inc"
struct vfs_node
{
    unsigned type;
    void *handle;
    uint64_t inode, dev;
    uint64_t size = uint64_t(-1);
    uint16_t fsid = 0;
    vfs_node *root = nullptr;
};
using vfs_node_t = vfs_node *;
struct fd_file_handle { vfs_node_t node; size_t offset, fd; uint64_t flags; };
struct lock_node { void *data; lock_node *next, *prev; size_t index; };
struct lock_queue
{
    lock_node *head = nullptr, *tail = nullptr, *rr_cursor = nullptr;
    spin_t lock;
    size_t size = 0, next_index = 0;
};
enum TaskStatus { RUNNING, DEATH, OUT, ZOMBIE, WAIT, START };
struct process
{
    lock_queue *file_open;
    TaskStatus status = RUNNING;
    size_t pid;
    bool notify_pcor_registered = false;
    uint64_t notify_pcor_func = 0;
    int notify_pcor_pipe_write_fd = -1;
    lock_queue *thread_queue = nullptr;
};
using pcb_t = process *;
struct task
{
    pcb_t parent_group;
    volatile TaskStatus status = RUNNING;
    size_t tid = 1;
    int message_pipe_read_fd = 5, message_pipe_write_fd = 6;
    unsigned task_level = 1;
    uint64_t wakeup_time = 0;
    bool kernel_exit_pending = false;
};
using tcb_t = task *;
static thread_local tcb_t current;
static tcb_t get_current_task() { return current; }
static bool signals_pending_quick(tcb_t task) { return task && task->kernel_exit_pending; }
static tcb_t referenced;
static bool scheduler_task_referenced(tcb_t task) { return task == referenced; }
// Message channels are pipes; they never acquire a seekable-file position or
// clone a process FD table. The FD harness executes those production paths.
static lock_queue *queue_init() { assert(false); return nullptr; }
static void queue_destroy(lock_queue *) { assert(false); }
static fd_file_handle *fd_dup(fd_file_handle *) { assert(false); return nullptr; }
static constexpr unsigned TASK_IDLE_LEVEL = 0;
static void scheduler_sleep_ns(uint64_t) { assert(!locks); std::this_thread::yield(); }
static void (*yield_action)();
static void scheduler_yield()
{
    assert(!locks);
    if (yield_action) yield_action();
    std::this_thread::yield();
}
static unsigned wakes, reschedules;
static void scheduler_wake_task(tcb_t task)
{
    assert(task);
    if (task->status == WAIT) { task->status = START; ++wakes; }
}
static int scheduler_wake_task_cpu(tcb_t task)
{
    assert(locks == 2 && task);
    if (task->status != WAIT) return -1;
    scheduler_wake_task(task);
    return 0;
}
static void scheduler_request_reschedule(unsigned cpu)
{ assert(!locks && cpu == 0); ++reschedules; }
static std::atomic<unsigned> notifications, pipe_notifications;
static void poll_notify_readiness() { assert(!locks); ++notifications; }
static void poll_notify_pipe_readiness() { assert(!locks); ++pipe_notifications; }
static lock_queue processes;
lock_queue *pcb_group_queue = &processes;
static unsigned closes;
static int vfs_close(vfs_node_t);
using MsgPrcor = void (*)(uint64_t, uint64_t, uint64_t);
struct MessageInfoFormat { MsgPrcor WinMpf; uint64_t msg_type, lData, hData; };
static unsigned diagnostics;
static bool try_write_serial_fmt(const char *, ...) { assert(!locks); ++diagnostics; return true; }
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define malloc checked_malloc
#define calloc checked_calloc
#define free checked_free
#include "fd_api.inc"
static void linux_id_map_file_close(LinuxIdMapFile *) { assert(false); }
#include "fd.inc"
#include "pipe_api.inc"
#include "pipe.inc"
#include "message.inc"
#undef malloc
#undef calloc
#undef free
static int vfs_close(vfs_node_t node)
{
    assert(!locks);
    ++closes;
    // Descriptor retirement also notifies poll. Isolate the endpoint close.
    const unsigned before = notifications, pipe_before = pipe_notifications;
    assert(pipefs_close(node->handle));
    if (node->type & file_pipe) assert(notifications == before + 1 && pipe_notifications == pipe_before);
    delete node;
    return 0;
}
static void callback(uint64_t, uint64_t, uint64_t) {}
static process kernel_process{nullptr, RUNNING, 0};
static task worker{&kernel_process};
static uint64_t next_inode = 1;
struct Pair
{
    lock_queue table, threads;
    process owner{&table, RUNNING, next_inode};
    task receiver{&owner, RUNNING, next_inode};
    lock_node process_entry{&owner, nullptr, nullptr, 0};
    lock_node task_entry{&receiver, nullptr, nullptr, 0};
    pipe_info_t *pipe;
    vfs_node_t reader, writer;
    uint64_t inode;
    Pair()
    {
        current = &worker;
        owner.thread_queue = &threads;
        threads.head = threads.tail = &task_entry;
        process_entry.next = processes.head;
        if (processes.head) processes.head->prev = &process_entry;
        processes.head = &process_entry;
        inode = next_inode++;
        pipe = new (checked_malloc(sizeof(pipe_info_t))) pipe_info_t{};
        pipe->buf = static_cast<char *>(checked_malloc(PIPE_BUFF));
        pipe->read_fds = pipe->write_fds = 1;
        auto *rs = static_cast<pipe_specific_t *>(checked_calloc(1, sizeof(pipe_specific_t)));
        auto *ws = static_cast<pipe_specific_t *>(checked_calloc(1, sizeof(pipe_specific_t)));
        reader = new vfs_node{file_pipe, rs, inode, 7};
        writer = new vfs_node{file_pipe, ws, inode, 7};
        *rs = {false, pipe, reader}; *ws = {true, pipe, writer};
        pipe->read_spec = rs; pipe->write_spec = ws;
        install(reader, 5); install(writer, 6);
    }
    void install(vfs_node_t node, int fd)
    {
        auto *handle = static_cast<fd_file_handle *>(checked_malloc(sizeof(fd_file_handle)));
        *handle = {node, 0, 0, O_CLOEXEC};
        assert(fd_install_handle(&owner, handle, fd, true) == fd);
    }
    void close(int fd)
    { if (auto *handle = fd_detach_descriptor(&owner, size_t(fd))) assert(!fd_retire_handle(handle)); }
    int post(uint64_t serial)
    {
        MessageInfoFormat value{callback, 10, serial + 100, serial};
        return message_post_window(&receiver, value, inode);
    }
    MessageInfoFormat read()
    {
        MessageInfoFormat value{};
        assert(pipe->ptr >= sizeof(value));
        assert(pipefs_read(reader->handle, &value, 0, sizeof(value)) == sizeof(value));
        return value;
    }
    ~Pair()
    {
        current = &worker;
        close(5); close(6);
        message_delivery_pump(kMessageLimitGlobal);
        if (process_entry.prev) process_entry.prev->next = process_entry.next;
        else processes.head = process_entry.next;
        if (process_entry.next) process_entry.next->prev = process_entry.prev;
    }
};
static void pump(size_t count = 256) { current = &worker; message_delivery_pump(count); }

static void test_pipe_readiness_transitions()
{
    for (bool packet : {false, true})
    {
        Pair pair;
        char bytes[PIPE_BUFF] = {};
        const unsigned general = notifications, edges = pipe_notifications;
        const unsigned initial_wakes = wakes, initial_requests = reschedules;
        auto park = [&](task_block_list_t &head)
        {
            assert(!head.next);
            current = &pair.receiver;
            current->status = WAIT;
            auto *waiter = pipe_prepare_waiter();
            assert(waiter);
            head.next = &waiter->node;
            current = &worker;
        };
        auto check_wakes = [&](unsigned count)
        {
            assert(pair.receiver.status == START);
            assert(wakes == initial_wakes + count && reschedules == initial_requests + count);
        };
        auto write_bytes = [&](size_t size)
        {
            if (packet) assert(pipefs_try_write_packet(pair.writer, bytes, size) == int(size));
            else assert(pipefs_write(pair.writer->handle, bytes, 0, size) == size);
        };
        auto read_bytes = [&](size_t size)
        { assert(pipefs_read(pair.reader->handle, bytes, 0, size) == size); };

        assert(pipefs_write(pair.writer->handle, bytes, 0, 0) == 0);
        assert(pipefs_try_write_packet(pair.writer, bytes, 0) == -EINVAL);
        assert(pipe_notifications == edges);
        park(pair.pipe->blocking_read);
        write_bytes(1);
        check_wakes(1);
        assert(pipe_notifications == edges + 1);
        write_bytes(PIPE_BUFF - 1);
        assert(pipefs_try_write_packet(pair.writer, bytes, 1) == -EAGAIN);
        read_bytes(0);
        assert(pipe_notifications == edges + 1);

        park(pair.pipe->blocking_write);
        read_bytes(1);
        check_wakes(2);
        assert(pipe_notifications == edges + 2);
        // A two-byte writer still has to wait when only one byte is free.
        // Its second wake must not require a second writable transition.
        park(pair.pipe->blocking_write);
        read_bytes(1);
        check_wakes(3);
        read_bytes(PIPE_BUFF - 2);
        assert(pipe_notifications == edges + 2);
        write_bytes(PIPE_BUFF);
        assert(pipe_notifications == edges + 3 && notifications == general);

        if (packet)
        {
            read_bytes(PIPE_BUFF);
            assert(pipe_notifications == edges + 4 && notifications == general);
            park(pair.pipe->blocking_read);
            pair.close(6);
            assert(pipefs_read(pair.reader->handle, bytes, 0, 1) == 0);
        }
        else
        {
            park(pair.pipe->blocking_write);
            pair.close(5);
            assert(int64_t(pipefs_write(pair.writer->handle, bytes, 0, 1)) == -EPIPE);
        }
        check_wakes(4);
        assert(pipe_notifications == edges + (packet ? 4U : 3U));
    }
}

static void test_full_pipe_window_gate_and_fairness()
{
    Pair blocked, healthy;
    std::memset(blocked.pipe->buf, 0x31, PIPE_BUFF);
    blocked.pipe->ptr = PIPE_BUFF;
    std::mutex window_gate;
    std::unique_lock<std::mutex> held(window_gate);
    std::atomic<bool> consumer_started{false}, consumer_finished{false};
    std::thread consumer([&]
    {
        current = &blocked.receiver;
        consumer_started = true;
        std::lock_guard<std::mutex> ui(window_gate);
        char bytes[PIPE_BUFF];
        assert(pipefs_read(blocked.reader->handle, bytes, 0, sizeof(bytes)) == sizeof(bytes));
        consumer_finished = true;
    });
    while (!consumer_started) std::this_thread::yield();
    current = &worker;
    for (unsigned i = 0; i < 100; ++i) assert(!blocked.post(i));
    assert(!healthy.post(999));
    pump(50);
    assert(!consumer_finished && blocked.pipe->ptr == PIPE_BUFF);
    assert(healthy.read().hData == 999); // A blocked FIFO never stalls another pipe.
    held.unlock();
    consumer.join();
    pump(128);
    for (unsigned i = 0; i < 100; ++i)
    {
        auto value = blocked.read();
        assert(value.WinMpf == callback && value.hData == i && value.lData == i + 100);
    }
    assert(!message_pending_count);
}
static void test_atomic_packet_and_safe_waiter()
{
    Pair pair;
    current = &worker;
    MessageInfoFormat packet{callback, 1, 2, 3};
    pair.pipe->ptr = PIPE_BUFF - sizeof(packet) + 1;
    std::memset(pair.pipe->buf, 0x27, PIPE_BUFF);
    assert(pipefs_try_write_packet(pair.writer, &packet, sizeof(packet)) == -EAGAIN);
    for (unsigned i = 0; i < PIPE_BUFF; ++i) assert(pair.pipe->buf[i] == 0x27);
    pair.pipe->ptr = 0;
    pair.receiver.status = WAIT;
    current = &pair.receiver;
    auto *waiter = pipe_prepare_waiter();
    pair.pipe->blocking_read.next = &waiter->node;
    current = &worker;
    unsigned before = wakes;
    assert(pipefs_try_write_packet(pair.writer, &packet, sizeof(packet)) == int(sizeof(packet)));
    assert(wakes == before + 1 && pair.receiver.status == START);
    assert(pair.read().hData == 3);
    // A detached waiter may outlive a dead TCB. Identity is checked under the
    // process/thread lists before dereferencing it; recycled TIDs cannot wake.
    auto *dead = new task{&pair.owner};
    dead->tid = 900;
    current = dead;
    waiter = pipe_prepare_waiter();
    pair.pipe->blocking_read.next = &waiter->node;
    delete dead;
    current = &worker;
    assert(pipefs_try_write_packet(pair.writer, &packet, sizeof(packet)) == int(sizeof(packet)));
    assert(wakes == before + 1);
}
static void test_pipe_wait_does_not_restore_a_dead_task()
{
    Pair pair;
    current = &pair.receiver;
    current->status = DEATH;
    PipeWaiter *waiter = pipe_prepare_waiter();
    int before = allocations;
    spin_lock(&pair.pipe->lock);
    assert(!pipe_wait_on(pair.pipe, &pair.pipe->blocking_read, waiter));
    assert(current->status == DEATH && !pair.pipe->blocking_read.next && allocations == before - 1);
    current->status = RUNNING;
    yield_action = [] { current->status = DEATH; yield_action = nullptr; };
    waiter = pipe_prepare_waiter();
    spin_lock(&pair.pipe->lock);
    assert(!pipe_wait_on(pair.pipe, &pair.pipe->blocking_read, waiter));
    assert(current->status == DEATH);
    current = &worker;
    MessageInfoFormat value{callback, 1, 2, 3};
    assert(pipefs_try_write_packet(pair.writer, &value, sizeof(value)) == int(sizeof(value)));
    assert(pair.receiver.status == DEATH); // The detached stale waiter cannot revive it.
}

static void test_close_reuse_exit_and_notification()
{
    Pair old, replacement;
    auto *producer = new task{&kernel_process};
    current = producer;
    assert(!old.post(1));
    producer->status = DEATH;
    assert(fd_operation_thread_exit(producer));
    delete producer; // Queued ticket has no producer/PCB reference.
    pump();
    assert(old.read().hData == 1);
    current = &worker;
    assert(!old.post(2));
    unsigned closed_before = closes;
    old.close(6);
    assert(closes == closed_before); // Kernel ticket retains only old handle.
    // Reuse the exact numeric descriptor with another endpoint. The queued
    // record is cancelled, never looked up through the reused descriptor.
    old.install(new vfs_node{0, nullptr, 700, 7}, 6);
    pump();
    assert(closes == closed_before + 1 && !old.pipe->ptr);
    assert(old.post(3) == -EBADF);
    assert(!replacement.pipe->ptr);
    replacement.owner.notify_pcor_registered = true;
    replacement.owner.notify_pcor_func = reinterpret_cast<uintptr_t>(callback);
    replacement.owner.notify_pcor_pipe_write_fd = 6;
    assert(!message_post_notification(replacement.owner.pid, 40, 50));
    pump();
    auto value = replacement.read();
    assert(value.WinMpf == callback && value.msg_type == 40 && value.hData == 50);
    assert(message_post_notification(900000, 1, 1) == -ESRCH);
    assert(message_post_window(&replacement.receiver, value, replacement.inode + 1) == -EBADF);
    // Exec's O_CLOEXEC retirement cancels the old callback pipe.
    assert(!replacement.post(5));
    while (auto *handle = fd_detach_matching(&replacement.owner, 0, size_t(-1), true)) fd_retire_handle(handle);
    pump();
}
static void test_limits_and_allocation_failures()
{
    current = &worker;
    std::vector<Pair *> pairs;
    for (unsigned channel = 0; channel < 8; ++channel)
    {
        auto *pair = new Pair;
        pairs.push_back(pair);
        pair->pipe->ptr = PIPE_BUFF;
        for (unsigned i = 0; i < kMessageLimitPerPipe; ++i) assert(!pair->post(i));
        if (!channel)
        {
            unsigned logged = diagnostics;
            assert(pair->post(99999) == -EAGAIN);
            assert(pair->post(99999) == -EAGAIN);
            assert(diagnostics == logged + 1);
        }
    }
    assert(message_pending_count == kMessageLimitGlobal);
    {
        Pair extra;
        assert(extra.post(0) == -ENOBUFS);
        assert(message_pending_count == kMessageLimitGlobal);
    }
    // Extra's destructor only cancels/drains its own descriptors; force-close
    // these destinations first, then drain every retained ticket.
    for (auto *pair : pairs) pair->close(6);
    pump(kMessageLimitGlobal);
    assert(!message_pending_count);
    for (auto *pair : pairs) delete pair;
    Pair valid;
    for (int point = 0; point < 4; ++point)
    {
        fail_allocation = point;
        assert(valid.post(10) == -ENOMEM);
        fail_allocation = -1;
        assert(!message_pending_count);
    }
    assert(!valid.post(11));
    valid.close(5); // Reader loss reports EPIPE and releases retained writer.
    pump();
    assert(!message_pending_count);
}
int main()
{
    current = &worker;
    message_worker_ready = true;
    (void)message_delivery_worker;
    (void)message_report_failure_once;
    test_pipe_readiness_transitions();
    test_full_pipe_window_gate_and_fairness();
    test_atomic_packet_and_safe_waiter();
    test_pipe_wait_does_not_restore_a_dead_task();
    test_close_reuse_exit_and_notification();
    test_limits_and_allocation_failures();
    assert(!message_pending_count && !message_ready && !processes.head && !allocations);
    puts("GUI queue full-pipe window-gate cycle, packet FIFO/fairness, bounds, FD reuse/exec and owner exit passed");
}
