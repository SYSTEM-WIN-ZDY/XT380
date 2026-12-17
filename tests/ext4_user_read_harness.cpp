// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <vector>

constexpr size_t step = 64 * 1024, start = 13;
constexpr unsigned file_none = 1, file_socket = 2, file_pipe = 4, file_ptmx = 8, file_pts = 16, file_block = 32;
constexpr int VFS_STATUS_FAILED = -1;
struct Node { unsigned type = file_none; size_t size = 8 * step; void *handle = nullptr; } node;
struct fd_file_handle { Node *node; size_t offset = start; int flags = 0; } descriptor{&node};
struct pipe_info_t { int write_fds; };
struct pipe_specific_t { pipe_info_t *info; };
struct Process { bool linux_abi = true; } process;
struct Task { Process *parent_group = &process; } task;
using pcb_t = Process *;
using page_directory_t = void;
Task *get_current_task() { return &task; }
void *current_user_pagedir() { return nullptr; }
struct FdOperation
{
    int acquire(int fd) { return fd == 7 ? 0 : -EBADF; }
    fd_file_handle *get() { return &descriptor; }
};
struct FdPositionScope { int acquire(FdOperation &, void * = nullptr, bool = true) { return 0; } };
bool eventfd_is_node(Node *) { return false; }
bool inotify_is_node(Node *) { return false; }
bool socket_unix_seqpacket(fd_file_handle *) { return false; }
bool procfs_file_has_dynamic_size(Node *) { return false; }
int vfs_check_caller_view(Node *) { return 0; }
int vfs_last_error() { return EIO; }
void vfs_update(Node *) {}
void scheduler_yield() { std::abort(); }
int64_t eventfd_read_user(fd_file_handle *, void *, size_t) { std::abort(); }
int64_t inotify_read_user(fd_file_handle *, void *, size_t) { std::abort(); }
int64_t unix_packet_receive_buffer_user(fd_file_handle *, void *, size_t, int) { std::abort(); }
int64_t unix_message_receive_user(fd_file_handle *, msghdr &, void *, int) { std::abort(); }
size_t pty_read_nonblocking(Node *, void *, size_t) { std::abort(); }
bool checked_mul_size(size_t a, size_t b, size_t *out) { return !__builtin_mul_overflow(a, b, out); }
bool checked_add_size(size_t a, size_t b, size_t *out) { return !__builtin_add_overflow(a, b, out); }

using Sizes = std::vector<size_t>;
Sizes allocations, requests, copies;
size_t alloc_limit, fault_on_copy, fail_on_read;
bool is_ext4;
bool ext4fs_owns_node(Node *) { return is_ext4; }

void *allocate_bounce(size_t size)
{
    allocations.push_back(size);
    return size <= alloc_limit ? std::malloc(size) : nullptr;
}

bool copy_from_user_pagedir(void *, void *out, const void *in, size_t bytes)
{
    std::memcpy(out, in, bytes);
    return true;
}

bool copy_to_user_pagedir(void *, void *out, const void *in, size_t bytes)
{
    copies.push_back(bytes);
    if (copies.size() == fault_on_copy) return false;
    std::memcpy(out, in, bytes);
    return true;
}

// Adjacent 64 KiB spans must differ so a repeated offset or source is visible.
uint8_t sample(size_t offset) { return uint8_t(offset + offset / step); }

size_t vfs_read(Node *file, uint8_t *out, size_t offset, size_t bytes)
{
    requests.push_back(bytes);
    if (requests.size() == fail_on_read) return size_t(VFS_STATUS_FAILED);
    if (offset >= file->size) return 0;
    bytes = std::min(bytes, file->size - offset);
    for (size_t i = 0; i < bytes; ++i) out[i] = sample(offset + i);
    return bytes;
}

ssize_t socket_read(Node *file, uint8_t *out, size_t bytes) { return vfs_read(file, out, 0, bytes); }

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define unlikely(x) (x)
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define sys_(name, ...) uint64_t sys_##name(__VA_ARGS__)
#define malloc allocate_bounce
#include "user_read.inc"
#undef malloc

constexpr size_t length = 3 * step + 23;
uint8_t output[length + 1];

void reset(unsigned type = file_none)
{
    node = Node{type};
    descriptor = fd_file_handle{&node};
    is_ext4 = true;
    alloc_limit = SIZE_MAX;
    fault_on_copy = fail_on_read = 0;
    allocations.clear();
    requests.clear();
    copies.clear();
    std::memset(output, 0xee, sizeof(output));
}

void check_output(size_t offset, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) assert(output[i] == sample(offset + i));
    for (size_t i = bytes; i < sizeof(output); ++i) assert(output[i] == 0xee);
}

int main()
{
    reset();
    assert(sys_read(7, output, 4096) == 4096);
    assert(allocations == Sizes({4096}) && requests == Sizes({4096}) && copies == Sizes({4096}));
    check_output(start, 4096);

    reset();
    assert(sys_read(7, output, length) == length);
    assert(requests == Sizes({2 * step, step + 23}) && copies == Sizes({step, step, step, 23}));
    assert(descriptor.offset == start + length);
    check_output(start, length);

    reset();
    assert(sys_pread(7, output, length, 71) == length);
    assert(requests == Sizes({2 * step, step + 23}) && descriptor.offset == start);
    check_output(71, length);

    reset();
    constexpr size_t first = step + 37;
    iovec entries[] = {{output, first}, {nullptr, 0}, {output + first, length - first}};
    assert(sys_readv(7, entries, 3) == length);
    assert(requests == Sizes({first, length - first}) && descriptor.offset == start + length);
    check_output(start, length);

    for (size_t fault : {1, 2, 3, 4})
    {
        reset();
        fault_on_copy = fault;
        size_t completed = (fault - 1) * step;
        assert(sys_read(7, output, length) == (completed ? completed : uint64_t(-EFAULT)));
        assert(descriptor.offset == start + completed);
        check_output(start, completed);
    }
    reset();
    fault_on_copy = 2;
    assert(sys_pread(7, output, length, 71) == step && descriptor.offset == start);
    check_output(71, step);
    reset();
    fault_on_copy = 2;
    assert(sys_readv(7, entries, 3) == step && descriptor.offset == start + step);
    assert(requests == Sizes({first}));
    check_output(start, step);

    reset();
    node.size = start + step + 7;
    assert(sys_read(7, output, length) == step + 7 && descriptor.offset == node.size);
    assert(requests == Sizes({2 * step}) && copies == Sizes({step, 7}));
    check_output(start, step + 7);
    reset();
    fail_on_read = 2;
    assert(sys_read(7, output, length) == 2 * step && descriptor.offset == start + 2 * step);
    check_output(start, 2 * step);

    reset();
    alloc_limit = step;
    assert(sys_read(7, output, length) == length);
    assert(allocations == Sizes({2 * step, step}) && requests == Sizes({step, step, step, 23}));
    check_output(start, length);
    reset();
    alloc_limit = 0;
    assert(sys_read(7, output, length) == uint64_t(-ENOMEM));
    assert(allocations == Sizes({2 * step, step}) && requests.empty() && descriptor.offset == start);

    for (unsigned type : {file_none, file_socket, file_block, file_pts})
    {
        reset(type);
        is_ext4 = type != file_none;
        assert(sys_read(7, output, length) == length);
        assert(allocations == Sizes({step}) && requests == Sizes({step, step, step, 23}));
    }
    reset(file_pipe);
    assert(sys_read(7, output, length) == step && requests == Sizes({step}));
}
