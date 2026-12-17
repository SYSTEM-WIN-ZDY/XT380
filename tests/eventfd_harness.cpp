// SPDX-License-Identifier: Apache-2.0
// Checked host adapters execute the production counter, not a second model.
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <chrono>
#include <vector>

using errno_t = int;
constexpr int EOK = 0, SPIN_INIT = 0, MUTEX_UNLOCKED = 0;
constexpr int O_NONBLOCK = 04000, O_CLOEXEC = 02000000, O_RDWR = 2;
constexpr int EPOLLIN = 1, EPOLLOUT = 4;
constexpr int file_stream = 8, file_delete = 0x4000;
struct mutex_t { int spin, status; void *owner, *waiters; int depth; bool recursive; };
struct vfs_node { uint16_t type, fsid; void *handle; uint64_t size, flags; char *name; };
using vfs_node_t = vfs_node *;
#include "vfs_types.inc"
struct fd_file_handle { vfs_node_t node; uint64_t flags; };
struct Process { void *pagedir = nullptr; } process;
struct Task { Process *parent_group = &process; };
thread_local Task current;
Task *get_current_task() { return &current; }
bool signals_pending_quick(Task *) { return false; }
void scheduler_sleep_ns(uint64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }
void empty() {}
std::mutex lock_registry;
std::map<mutex_t *, std::unique_ptr<std::recursive_mutex>> locks;
std::recursive_mutex &host_lock(mutex_t *lock)
{
    std::lock_guard<std::mutex> guard(lock_registry);
    auto &entry = locks[lock];
    if (!entry) entry.reset(new std::recursive_mutex);
    return *entry;
}
void mutex_lock(mutex_t *lock) { host_lock(lock).lock(); }
void mutex_unlock(mutex_t *lock) { host_lock(lock).unlock(); }
void mutex_destroy(mutex_t *lock)
{
    std::lock_guard<std::mutex> guard(lock_registry);
    locks.erase(lock);
}
bool copy_to_user_pagedir(void *, void *to, const void *from, size_t size)
{
    if (uintptr_t(to) < 4096) return false;
    memcpy(to, from, size);
    return true;
}
bool copy_from_user_pagedir(void *, void *to, const void *from, size_t size)
{
    if (uintptr_t(from) < 4096) return false;
    memcpy(to, from, size);
    return true;
}
vfs_callback *callbacks;
int vfs_regist_checked(const char *, vfs_callback *table, int, uint64_t, int *id)
{
    callbacks = table;
    *id = 17;
    return 0;
}
vfs_node_t vfs_node_alloc(vfs_node_t, const char *name)
{
    auto *node = static_cast<vfs_node_t>(calloc(1, sizeof(vfs_node)));
    node->name = strdup(name);
    return node;
}
std::vector<fd_file_handle *> descriptors;
bool reject_install = false;
int fd_install_handle(Process *, fd_file_handle *handle, int, bool)
{
    if (reject_install) return -EMFILE;
    descriptors.push_back(handle);
    return int(descriptors.size() - 1);
}
int fd_retire_handle(fd_file_handle *handle)
{
    callbacks->close(handle->node->handle);
    free(handle->node->name);
    free(handle->node);
    free(handle);
    return 0;
}
#include "eventfd.inc"

int main()
{
    assert(eventfd_create(0, 2) == -EINVAL);
    reject_install = true;
    assert(eventfd_create(0, O_NONBLOCK) == -EMFILE);
    reject_install = false;
    int fd = eventfd_create(2, O_NONBLOCK | O_CLOEXEC);
    auto *handle = descriptors[fd];
    uint64_t value = 0, one = 1;
    assert(eventfd_is_node(handle->node) && !eventfd_is_node(nullptr));
    assert((handle->flags & O_CLOEXEC) && (handle->flags & O_NONBLOCK));
    assert(callbacks->poll(handle->node->handle, EPOLLIN | EPOLLOUT) == (EPOLLIN | EPOLLOUT));
    assert(eventfd_read_user(handle, reinterpret_cast<void *>(1), 8) == -EFAULT);
    assert(eventfd_read_user(handle, &value, 16) == 8 && value == 2);
    assert(eventfd_read_user(handle, &value, 8) == -EAGAIN);
    assert(callbacks->poll(handle->node->handle, EPOLLIN | EPOLLOUT) == EPOLLOUT);
    assert(eventfd_write_user(handle, &one, 7) == -EINVAL);
    assert(eventfd_write_user(handle, reinterpret_cast<void *>(1), 8) == -EFAULT);
    value = ~uint64_t(0);
    assert(eventfd_write_user(handle, &value, 8) == -EINVAL);
    value--;
    assert(eventfd_write_user(handle, &value, 8) == 8);
    assert(callbacks->poll(handle->node->handle, EPOLLOUT) == 0);
    assert(eventfd_write_user(handle, &one, 8) == -EAGAIN);
    assert(eventfd_read_user(handle, &value, 8) == 8 && value == ~uint64_t(0) - 1);

    std::vector<std::thread> writers;
    for (unsigned i = 0; i < 8; ++i)
        writers.emplace_back([&] { for (unsigned j = 0; j < 2000; ++j)
            assert(eventfd_write_user(handle, &one, 8) == 8); });
    for (auto &thread : writers) thread.join();
    assert(eventfd_read_user(handle, &value, 8) == 8 && value == 16000);

    auto *semaphore = descriptors[eventfd_create(2, 1 | O_NONBLOCK)];
    assert(eventfd_read_user(semaphore, &value, 8) == 8 && value == 1);
    assert(eventfd_read_user(semaphore, &value, 8) == 8 && value == 1);
    assert(eventfd_read_user(semaphore, &value, 8) == -EAGAIN);
    auto *blocking = descriptors[eventfd_create(0, 0)];
    std::thread waiter([&] { uint64_t result;
        assert(eventfd_read_user(blocking, &result, 8) == 8 && result == 1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(eventfd_write_user(blocking, &one, 8) == 8);
    waiter.join();
    for (auto *entry : descriptors) fd_retire_handle(entry);
}
