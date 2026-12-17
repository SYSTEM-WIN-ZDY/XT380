// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <mutex>
#include <thread>
struct spin_t { std::mutex mutex; };
thread_local unsigned locked = 0;
void spin_lock(spin_t *lock) { lock->mutex.lock(); ++locked; }
void spin_unlock(spin_t *lock) { assert(locked); --locked; lock->mutex.unlock(); }
void *checked_malloc(size_t size) { assert(!locked); return std::malloc(size); }
void *checked_calloc(size_t count, size_t size) { assert(!locked); return std::calloc(count, size); }
void checked_free(void *ptr) { assert(!locked); std::free(ptr); }
struct lock_node { void *data; lock_node *next, *prev; size_t index; };
struct lock_queue { lock_node *head = nullptr, *tail = nullptr, *rr_cursor = nullptr; spin_t lock;
                    size_t size = 0, next_index = 0; };
#define queue_foreach(queue, name) for (lock_node *name = (queue)->head; name; name = name->next)
#include "poll_types.inc"
#include "fd_types.inc"
struct Node { unsigned type, fsid; void *handle; };
using vfs_node_t = Node *;
struct fd_file_handle { Node *node; };
struct Process { void *file_open = reinterpret_cast<void *>(1); } process;
using pcb_t = Process *;
struct Task { Process *parent_group = &process; } task;
using tcb_t = Task *;
#include "fd_api.inc"
Task *get_current_task() { return &task; }
lock_queue watches;
epoll_file_t epoll{&watches};
Node poll_node{file_epoll, 0, &epoll}, stream_node{file_stream, 1, nullptr};
fd_file_handle poll_handle{&poll_node}, stream_handle{&stream_node};
std::atomic<int> pins{0};
std::atomic<bool> poll_open{true}, stream_open{true}, ready{true}, interrupted{false};
// The two open descriptions are stable for the lifetime of this fixture.
// Operation pins and the stream's identity-only watch are counted separately.
struct FdOperationRecord { fd_file_handle *handle; } poll_record{&poll_handle}, stream_record{&stream_handle};
struct FdWatchTarget { std::atomic<unsigned> refs{0}; } stream_watch;
FdOperationRecord *fd_operation_acquire(int fd, int &error)
{
    assert(!locked);
    auto *record = fd == 5 && poll_open ? &poll_record : fd == 6 && stream_open ? &stream_record : nullptr;
    if (record) ++pins;
    error = record ? 0 : -EBADF;
    return record;
}
fd_file_handle *fd_operation_handle(FdOperationRecord *record) { return record ? record->handle : nullptr; }
void fd_operation_release(FdOperationRecord *record) { assert(!locked); if (record) --pins; }
void fd_watch_retain(FdWatchTarget *watch) { ++watch->refs; }
void fd_watch_release(FdWatchTarget *watch)
{
    assert(!locked);
    if (watch) assert(watch->refs.fetch_sub(1) > 0);
}
bool fd_watch_same(FdWatchTarget *first, FdWatchTarget *second) { return first && first == second; }
int fd_watch_create(FdOperationRecord *source, FdWatchTarget **watch)
{
    assert(!locked && source == &stream_record);
    *watch = &stream_watch;
    fd_watch_retain(*watch);
    return 0;
}
FdOperationRecord *fd_watch_acquire(FdWatchTarget *watch, int &error)
{
    assert(watch == &stream_watch && watch->refs > 0);
    return fd_operation_acquire(6, error);
}
std::mutex epoll_graph_mutex;
int mutex_lock(std::mutex *mutex) { assert(!locked); mutex->lock(); return 0; }
void mutex_unlock(std::mutex *mutex) { assert(!locked); mutex->unlock(); }
void empty() {}
struct Callback { int (*poll)(void *, size_t); } callback;
using vfs_callback_t = Callback *;
vfs_callback_t fs_callbacks[256];
std::atomic<bool> pause_poll{false}, in_poll{false}, finish_poll{false};
int vfs_poll(Node *, size_t events)
{
    assert(!locked && pins >= 2);
    if (pause_poll)
    {
        in_poll = true;
        while (!finish_poll) std::this_thread::yield();
    }
    return ready ? int(events & EPOLLIN) : 0;
}
void *current_user_pagedir() { return nullptr; }
bool copy_from_user_pagedir(void *, void *to, const void *from, size_t size)
{ assert(!locked); if (uintptr_t(from) < 4096) return false; memcpy(to, from, size); return true; }
bool copy_to_user_pagedir(void *, void *to, const void *from, size_t size)
{ assert(!locked); if (uintptr_t(to) < 4096) return false; memcpy(to, from, size); return true; }
bool signals_pending_quick(Task *) { return interrupted; }
uint64_t bootNanoTime()
{ return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
std::atomic<unsigned> sleeps{0};
void scheduler_sleep_ns(uint64_t ns) { assert(!locked); ++sleeps; std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }
std::atomic<uint32_t> generation{0};
uint32_t poll_readiness_snapshot() { return generation.load(); }
void poll_notify_readiness() { assert(!locked); ++generation; }
bool poll_node_notifies(Node *node) { return node == &stream_node; }
void poll_wait_readiness(uint32_t observed, uint64_t, bool notifying, bool watch_pipes)
{
    assert(!locked && pins == 1 && stream_watch.refs == 1 && notifying);
    assert(watch_pipes == bool(stream_node.type & file_pipe));
    if (observed == generation) scheduler_sleep_ns(1000000);
}
#define malloc checked_malloc
#define calloc checked_calloc
#define free checked_free
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define sys_(name, ...) uint64_t sys_##name(__VA_ARGS__, ...)
#include "epoll.inc"

int main()
{
    callback.poll = [](void *, size_t) { return 0; };
    fs_callbacks[1] = &callback;
    epoll_event event{}; event.events = EPOLLIN; event.data.u64 = 123;
    assert(!sys_epoll_ctl(5, EPOLL_CTL_ADD, 6, &event));
    assert(sys_epoll_ctl(5, EPOLL_CTL_ADD, 6, &event) == uint64_t(-EEXIST));
    epoll_event result{};
    assert(sys_epoll_wait(5, &result, 1, 0) == 1 && result.data.u64 == 123);
    assert(sys_epoll_wait(5, reinterpret_cast<epoll_event *>(1), 1, 0) == uint64_t(-EFAULT));
    // Mutation may happen during a provider callback; the waiter must hold a
    // value snapshot, no list spin lock or borrowed watch pointer.
    pause_poll = true;
    std::thread waiter([&] { assert(sys_epoll_wait(5, &result, 1, 0) == 1 && result.data.u64 == 123); });
    while (!in_poll) std::this_thread::yield();
    event.data.u64 = 456;
    assert(!sys_epoll_ctl(5, EPOLL_CTL_MOD, 6, &event));
    finish_poll = true;
    waiter.join();
    pause_poll = false;
    assert(sys_epoll_wait(5, &result, 1, 0) == 1 && result.data.u64 == 456);
    ready = false;
    assert(sys_epoll_wait(5, &result, 1, 3) == 0 && sleeps > 0);
    unsigned before = sleeps;
    stream_node.type = file_pipe;
    assert(sys_epoll_wait(5, &result, 1, 3) == 0 && sleeps > before);
    stream_node.type = file_stream;
    interrupted = true;
    assert(sys_epoll_wait(5, &result, 1, -1) == uint64_t(-EINTR));
    interrupted = false;
    std::thread blocking([&] { assert(sys_epoll_wait(5, &result, 1, -1) == 1); });
    while (!pins) std::this_thread::yield();
    poll_open = false; // Active wait retains the epoll file through logical close.
    ready = true;
    blocking.join();
    poll_open = true;
    assert(!sys_epoll_ctl(5, EPOLL_CTL_DEL, 6, nullptr));
    assert(sys_epoll_ctl(5, EPOLL_CTL_DEL, 6, nullptr) == uint64_t(-ENOENT));
    assert(watches.size == 0 && !watches.head && !watches.tail && pins == 0);
    assert(!watches.rr_cursor && !stream_watch.refs);
}
