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
#include <atomic>
#include <set>
#include <string>

using errno_t = int;
constexpr int EOK = 0, MUTEX_UNLOCKED = 0;
#define SPIN_INIT {}
constexpr int O_NONBLOCK = 04000, O_CLOEXEC = 02000000;
constexpr int EPOLLIN = 1, EPOLLOUT = 4;
constexpr int file_dir = 2, file_stream = 8, file_delete = 0x4000, file_unlinked = 0x8000;
constexpr int IME_FILE_READ = 1, FIONREAD = 0x541b;
struct spin_t { std::mutex value; };
thread_local unsigned spin_depth, child_depth;
void spin_lock(spin_t *lock) { lock->value.lock(); ++spin_depth; }
void spin_unlock(spin_t *lock) { --spin_depth; lock->value.unlock(); }
std::mutex child_lock;
void vfs_child_lock() { assert(!spin_depth); child_lock.lock(); ++child_depth; }
void vfs_child_unlock() { --child_depth; child_lock.unlock(); }
struct mutex_t { int spin, status; void *owner, *waiters; int depth; bool recursive; };
struct vfs_node
{
    uint16_t type = 0, fsid = 0;
    void *handle = nullptr;
    uint64_t size = 0, flags = 0;
    char *name = nullptr;
    vfs_node *root = nullptr, *parent = nullptr;
    uint64_t inode = 0, dev = 0;
    uint32_t refcount = 1;
};
using vfs_node_t = vfs_node *;
vfs_node_t rootdir;
bool readable = true;
bool vfs_check_access(vfs_node_t, const char *, int) { assert(!spin_depth && !child_depth); return readable; }
int vfs_last_error() { return EACCES; }
bool vfs_node_retiring_locked(vfs_node_t) { assert(child_depth); return false; }
int vfs_close(vfs_node_t node)
{
    assert(!spin_depth && !child_depth);
    vfs_child_lock();
    assert(node->refcount > 0);
    --node->refcount;
    vfs_child_unlock();
    return 0;
}
#include "vfs_types.inc"
struct fd_file_handle { vfs_node_t node; uint64_t flags; };
struct Process { void *pagedir = nullptr; } process;
struct Task { Process *parent_group = &process; };
thread_local Task current;
Task *get_current_task() { return &current; }
bool signals_pending_quick(Task *) { return false; }
void scheduler_sleep_ns(uint64_t ns) { assert(!spin_depth && !child_depth); std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }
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
void mutex_lock(mutex_t *lock) { assert(!spin_depth && !child_depth); host_lock(lock).lock(); }
void mutex_unlock(mutex_t *lock) { host_lock(lock).unlock(); }
void mutex_destroy(mutex_t *lock)
{
    std::lock_guard<std::mutex> guard(lock_registry);
    locks.erase(lock);
}
bool copy_to_user_pagedir(void *, void *to, const void *from, size_t size)
{
    assert(!spin_depth && !child_depth);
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

void *checked_malloc(size_t size) { assert(!spin_depth && !child_depth); return malloc(size); }
void *checked_calloc(size_t count, size_t size) { assert(!spin_depth && !child_depth); return calloc(count, size); }
void checked_free(void *value) { assert(!spin_depth && !child_depth); free(value); }
#define malloc checked_malloc
#define calloc checked_calloc
#define free checked_free
#include "inotify.inc"
#undef malloc
#undef calloc
#undef free

struct Record { InotifyEvent header; std::string name; };
std::vector<Record> consume(fd_file_handle *handle)
{
    alignas(8) char data[4096];
    int64_t length = inotify_read_user(handle, data, sizeof(data));
    if (length == -EAGAIN) return {};
    assert(length > 0 && length <= int64_t(sizeof(data)));
    std::vector<Record> records;
    for (size_t offset = 0; offset < size_t(length);)
    {
        InotifyEvent header;
        memcpy(&header, data + offset, sizeof(header));
        assert(header.len % 4 == 0 && header.len <= 256 && offset + 16 + header.len <= size_t(length));
        std::string name;
        if (header.len) { assert(memchr(data + offset + 16, 0, header.len)); name = data + offset + 16; }
        records.push_back({header, name});
        offset += 16 + header.len;
    }
    return records;
}

int main()
{
    assert(inotify_create(1) == -EINVAL);
    reject_install = true;
    assert(inotify_create(O_NONBLOCK) == -EMFILE);
    reject_install = false;
    int fd = inotify_create(O_NONBLOCK | O_CLOEXEC);
    auto *handle = descriptors[fd];
    assert(inotify_is_node(handle->node) && !inotify_is_node(nullptr));
    assert(handle->flags == uint64_t(O_NONBLOCK | O_CLOEXEC));
    vfs_node mount, directory, moved_directory, file;
    directory.root = moved_directory.root = file.root = &mount;
    directory.inode = 2; directory.type = moved_directory.type = file_dir;
    moved_directory.inode = 3;
    file.inode = 4; file.parent = &directory; file.name = const_cast<char *>("first.js");
    assert(inotify_add(handle, &directory, 0) == -EINVAL);
    assert(inotify_add(handle, &file, IN_MODIFY | IN_ONLYDIR) == -ENOTDIR);
    readable = false;
    assert(inotify_add(handle, &directory, IN_CREATE) == -EACCES);
    readable = true;
    int wd = inotify_add(handle, &directory, IN_CREATE | IN_DELETE | IN_MODIFY | IN_MOVED_FROM | IN_MOVED_TO);
    assert(wd > 0 && directory.refcount == 2);
    assert(inotify_add(handle, &directory, IN_CREATE | IN_MASK_CREATE) == -EEXIST);
    assert(inotify_add(handle, &directory, IN_ATTRIB | IN_MASK_ADD) == wd);
    assert(directory.refcount == 2);
    vfs_child_lock();
    inotify_vfs_child_locked(&directory, &file, file.name, IN_CREATE);
    vfs_child_unlock();
    assert(callbacks->poll(handle->node->handle, EPOLLIN | EPOLLOUT) == EPOLLIN);
    char buffer[128];
    assert(inotify_read_user(handle, buffer, 16) == -EINVAL);
    assert(inotify_read_user(handle, reinterpret_cast<void *>(1), sizeof(buffer)) == -EFAULT);
    int available = 0;
    assert(callbacks->ioctl(handle->node->handle, FIONREAD, &available) == 0 && available == 28);
    auto events = consume(handle);
    assert(events.size() == 1 && events[0].header.wd == wd && events[0].header.mask == IN_CREATE &&
           events[0].name == "first.js");
    assert(consume(handle).empty());
    inotify_vfs_event(&file, IN_MODIFY); inotify_vfs_event(&file, IN_MODIFY);
    events = consume(handle);
    assert(events.size() == 1 && events[0].header.mask == IN_MODIFY);
    int target_wd = inotify_add(handle, &moved_directory, IN_MOVED_TO);
    int self_wd = inotify_add(handle, &file, IN_MOVE_SELF | IN_DELETE_SELF);
    vfs_child_lock();
    file.parent = &moved_directory; file.name = const_cast<char *>("renamed.js");
    inotify_vfs_move_locked(&file, &directory, "first.js");
    vfs_child_unlock();
    events = consume(handle);
    assert(events.size() == 3 && events[0].header.mask == IN_MOVED_FROM && events[0].name == "first.js");
    assert(events[1].header.wd == target_wd && events[1].header.mask == IN_MOVED_TO &&
           events[1].name == "renamed.js" && events[0].header.cookie &&
           events[0].header.cookie == events[1].header.cookie);
    assert(events[2].header.wd == self_wd && events[2].header.mask == IN_MOVE_SELF);
    vfs_child_lock();
    inotify_vfs_unlink_locked(&file, &moved_directory, file.name);
    vfs_child_unlock();
    events = consume(handle);
    assert(events.size() == 2 && events[0].header.mask == IN_DELETE_SELF && events[1].header.mask == IN_IGNORED);
    assert(file.refcount == 1 && inotify_remove(handle, self_wd) == -EINVAL);
    assert(inotify_remove(handle, target_wd) == 0 && moved_directory.refcount == 1);
    events = consume(handle); assert(events.size() == 1 && events[0].header.mask == IN_IGNORED);
    assert(inotify_add(handle, &directory, IN_MODIFY | IN_ONESHOT) == wd);
    file.parent = &directory;
    inotify_vfs_event(&file, IN_MODIFY); inotify_vfs_event(&file, IN_MODIFY);
    events = consume(handle);
    assert(events.size() == 2 && events[0].header.mask == IN_MODIFY && events[1].header.mask == IN_IGNORED);
    assert(directory.refcount == 1);
    wd = inotify_add(handle, &directory, IN_CREATE);
    for (int index = 0; index < 400; ++index)
    {
        std::string name = "file-" + std::to_string(index);
        vfs_child_lock(); inotify_vfs_child_locked(&directory, &file, name.c_str(), IN_CREATE); vfs_child_unlock();
    }
    unsigned normal = 0, overflow = 0;
    do
    {
        events = consume(handle);
        for (auto &event : events)
        {
            if (event.header.mask == IN_Q_OVERFLOW) { ++overflow; assert(event.header.wd == -1); }
            else ++normal;
        }
    } while (!events.empty());
    assert(normal == 256 && overflow == 1);
    std::atomic<bool> finished{false};
    std::mutex results_lock;
    std::set<std::string> names;
    unsigned read_count = 0;
    auto reader = [&]()
    {
        do
        {
            auto records = consume(handle);
            std::lock_guard<std::mutex> guard(results_lock);
            for (auto &event : records)
            {
                assert(event.header.mask == IN_CREATE && names.insert(event.name).second);
                ++read_count;
            }
        } while (!finished.load() || callbacks->poll(handle->node->handle, EPOLLIN));
    };
    std::thread first(reader), second(reader);
    for (int index = 0; index < 100; ++index)
    {
        std::string name = "concurrent-" + std::to_string(index);
        vfs_child_lock(); inotify_vfs_child_locked(&directory, &file, name.c_str(), IN_CREATE); vfs_child_unlock();
    }
    finished = true;
    first.join(); second.join();
    assert(read_count == 100);
    // Alias lookup must reuse the inode watch without retaining a second vnode.
    vfs_node alias;
    alias.root = file.root; alias.dev = file.dev; alias.inode = file.inode;
    int inode_wd = inotify_add(handle, &file, IN_MODIFY);
    assert(inotify_add(handle, &alias, IN_MODIFY | IN_MASK_ADD) == inode_wd && alias.refcount == 1);
    // Producers never own instance storage outside notification_lock. Closing
    // the final FD while the same inode keeps changing must detach every watch
    // before disposal, without taking VFS locks from the registry lock.
    std::atomic<bool> started{false};
    std::thread producer([&]() {
        started = true;
        for (int index = 0; index < 1000; ++index) inotify_vfs_event(&file, IN_MODIFY);
    });
    while (!started.load()) std::this_thread::yield();
    fd_retire_handle(handle);
    producer.join();
    assert(directory.refcount == 1 && file.refcount == 1);
    for (auto *entry : watch_index) assert(entry == nullptr);
    return 0;
}
