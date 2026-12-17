// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <sys/socket.h>
#include <sys/uio.h>
#include <vector>
#include "zero_write_limits.inc"

constexpr unsigned file_socket = 1, file_pipe = 2, file_none = 4;
constexpr int VFS_STATUS_FAILED = -1, SIGPIPE = 13;
struct Node { unsigned type = 0; uint64_t size = 64; } node;
struct fd_file_handle { Node *node; uint64_t flags = O_RDWR; size_t offset = 9; } descriptor{&node};
struct Process { void *pagedir = nullptr; bool linux_abi = true; uint64_t pid = 1; } process;
struct Task { Process *parent_group = &process; } task;
using pcb_t = Process *;
using page_directory_t = void;
Task *get_current_task() { return &task; }
void *current_user_pagedir() { return nullptr; }
int pins = 0, writes = 0, copies = 0;
bool is_event = false;
struct FdOperation
{
    bool active = false;
    int acquire(int fd) { if (fd != 7) return -EBADF; ++pins; active = true; return 0; }
    fd_file_handle *get() { return &descriptor; }
    ~FdOperation() { if (active) --pins; }
};
struct FdPositionScope { int acquire(FdOperation &, void * = nullptr, bool = true) { assert(pins); return 0; } };
// This fixture covers ordinary files, pipes and stream sockets.
using Sizes = std::vector<size_t>;
Sizes allocations, requests, offsets, copy_sizes;
std::vector<uint8_t> committed;
size_t alloc_limit = SIZE_MAX, fault_on_copy, short_on_write, fail_on_write;
void *active_bounce;
bool is_ext4 = false;
bool ext4fs_owns_node(Node *) { return is_ext4; }
int vfs_check_caller_view(Node *) { return 0; }
enum class LinuxIdMapFileKind;
bool procfs_is_linux_id_map_node(Node *, LinuxIdMapFileKind &) { return false; }
int write_linux_id_map(const FdOperation &, fd_file_handle *, const uint8_t *, size_t) { std::abort(); }
bool linux_desktop_sandbox_trace(Task *) { return false; }
bool try_write_serial_fmt(const char *, ...) { std::abort(); }
bool socket_unix_seqpacket(fd_file_handle *) { return false; }
int64_t unix_packet_send_buffer_user(fd_file_handle *, const uint8_t *, size_t, int) { std::abort(); }
int64_t unix_message_send_user(fd_file_handle *, const msghdr &, uint64_t) { std::abort(); }
void *allocate_bounce(size_t size)
{
    assert(!active_bounce);
    allocations.push_back(size);
    if (size > alloc_limit) return nullptr;
    active_bounce = std::malloc(size);
    assert(active_bounce);
    return active_bounce;
}
void release_bounce(void *pointer)
{
    assert(pointer == active_bounce);
    std::free(pointer);
    active_bounce = nullptr;
}
bool eventfd_is_node(Node *) { return is_event; }
// Filesystem event descriptors have their own production harness.
bool inotify_is_node(Node *) { return false; }
int64_t eventfd_write_user(fd_file_handle *, const void *, size_t size) { return size < 8 ? -EINVAL : 8; }
bool trace_xbps_task() { return false; }
void mirror_linux_output_to_serial(const char *, const void *, size_t) {}
bool user_range_mapped(void *, const void *p, size_t) { return uintptr_t(p) >= 4096; }
bool copy_from_user_pagedir(void *, void *out, const void *in, size_t count)
{
    ++copies;
    if (uintptr_t(in) < 4096) return false;
    copy_sizes.push_back(count);
    if (copy_sizes.size() == fault_on_copy)
    {
        // A page fault can leave part of the failed segment in the bounce buffer.
        std::memcpy(out, in, count / 2);
        return false;
    }
    memcpy(out, in, count); return true;
}
ssize_t socket_write(Node *, void *, size_t size) { assert(size && pins); ++writes; return size; }
size_t vfs_write(Node *, void *data, size_t offset, size_t size)
{
    assert(size && pins && data == active_bounce);
    ++writes;
    requests.push_back(size);
    offsets.push_back(offset);
    if (requests.size() == fail_on_write) return size_t(VFS_STATUS_FAILED);
    if (requests.size() == short_on_write) size /= 2;
    if (node.type == file_none && offset + size > node.size) node.size = offset + size;
    auto *begin = static_cast<uint8_t *>(data);
    committed.insert(committed.end(), begin, begin + size);
    return size;
}
void vfs_update(Node *) {}
int vfs_last_error() { return EIO; }
void signal_send_process(Process *, int) {}
bool checked_mul_size(size_t a, size_t b, size_t *out)
{ if (b && a > SIZE_MAX / b) return false; *out = a * b; return true; }
bool checked_add_size(size_t a, size_t b, size_t *out)
{ if (a > SIZE_MAX - b) return false; *out = a + b; return true; }
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define unlikely(x) (x)
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define sys_(name, ...) uint64_t sys_##name(__VA_ARGS__)
#define malloc allocate_bounce
#define free release_bounce
#include "zero_write.inc"
#undef free
#undef malloc

constexpr size_t step = USER_IO_BOUNCE_BYTES, part = 2 * step, batch = 6 * step, start = 9;
static_assert(step == 64 * 1024);
static uint8_t payload[batch + part + 13];

static void reset()
{
    assert(!active_bounce && !pins);
    node.type = file_none;
    node.size = start;
    is_ext4 = true;
    descriptor.flags = O_RDWR;
    descriptor.offset = start;
    writes = copies = 0;
    alloc_limit = SIZE_MAX;
    fault_on_copy = short_on_write = fail_on_write = 0;
    allocations.clear();
    requests.clear();
    offsets.clear();
    copy_sizes.clear();
    committed.clear();
}

static void check_data(size_t bytes, bool positioned = false)
{
    assert(!pins && !active_bounce);
    assert(committed.size() == bytes && (!bytes || !std::memcmp(committed.data(), payload, bytes)));
    assert(descriptor.offset == start + (positioned ? 0 : bytes));
}

static void ext4_writes()
{
    // Give adjacent segments distinct data to catch repeated source offsets.
    for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = uint8_t(i + i / step);
    for (size_t size : {step, part, part + 1, batch})
    {
        reset();
        assert(sys_write(7, payload, size) == size);
        assert(allocations == Sizes({size}) && requests == Sizes({size}));
        check_data(size);
    }
    reset();
    assert(sys_pwrite(7, payload, sizeof(payload), 71) == sizeof(payload));
    assert(allocations == Sizes({batch}) && requests == Sizes({batch, part + 13}));
    assert(offsets == Sizes({71, 71 + batch}) && copy_sizes == Sizes({part, part, part, part, 13}));
    check_data(sizeof(payload), true);

    reset();
    descriptor.flags |= O_APPEND;
    descriptor.offset = 0;
    assert(sys_write(7, payload, sizeof(payload)) == sizeof(payload));
    assert(offsets == Sizes({start, start + batch}) && node.size == start + sizeof(payload));
    check_data(sizeof(payload));

    reset();
    alloc_limit = part;
    assert(sys_write(7, payload, sizeof(payload)) == sizeof(payload));
    assert(allocations == Sizes({batch, part}) && requests == Sizes({part, part, part, part, 13}));
    check_data(sizeof(payload));
    reset();
    alloc_limit = step;
    assert(sys_write(7, payload, batch) == batch);
    assert(allocations == Sizes({batch, part, step}) && requests == Sizes(6, step));
    check_data(batch);
    reset();
    alloc_limit = 0;
    assert(sys_write(7, payload, batch) == uint64_t(-ENOMEM));
    assert(allocations == Sizes({batch, part, step}) && !copies && !writes);
    check_data(0);

    // Test faults at all 128 KiB boundaries, including the short final tail
    // and a fault after a preceding 384 KiB batch has reached the filesystem.
    for (size_t failed = 1; failed <= 5; ++failed)
    {
        reset();
        fault_on_copy = failed;
        size_t done = (failed - 1) * part;
        assert(sys_write(7, payload, sizeof(payload)) == (done ? done : uint64_t(-EFAULT)));
        assert(copy_sizes.size() == failed);
        Sizes complete;
        if (done >= batch) complete.push_back(batch);
        if (done % batch) complete.push_back(done % batch);
        assert(requests == complete);
        check_data(done);
    }
    reset();
    short_on_write = 1;
    assert(sys_write(7, payload, sizeof(payload)) == batch / 2);
    assert(requests == Sizes({batch}) && copies == 3);
    check_data(batch / 2);
    reset();
    fault_on_copy = 3;
    short_on_write = 1;
    assert(sys_write(7, payload, batch) == part);
    assert(requests == Sizes({2 * part}));
    check_data(part);
    reset();
    fail_on_write = 2;
    assert(sys_write(7, payload, sizeof(payload)) == batch);
    assert(offsets == Sizes({start, start + batch}));
    check_data(batch);

    reset();
    iovec entries[] = {{payload, 1}, {payload + 1, batch}, {payload + batch + 1, 1}};
    fault_on_copy = 5; // Includes two iovec descriptors and the initial one-byte payload.
    assert(sys_writev(7, entries, 3) == 1 + part);
    assert(requests == Sizes({1, part}) && copies == 5);
    check_data(1 + part);
}

int main()
{
    for (unsigned type : {0u, file_socket})
    {
        node.type = type;
        int before_writes = writes, before_copies = copies;
        assert(sys_write(7, nullptr, 0) == 0);
        assert(sys_writev(7, nullptr, 0) == 0);
        iovec empty[] = {{nullptr, 0}, {reinterpret_cast<void *>(1), 0}};
        assert(sys_writev(7, empty, 2) == 0);
        assert(writes == before_writes && copies == before_copies + 2 && descriptor.offset == 9);
        assert(sys_write(-1, nullptr, 0) == uint64_t(-EBADF));
        assert(sys_write(8, nullptr, 0) == uint64_t(-EBADF));
        assert(sys_writev(8, nullptr, 0) == uint64_t(-EBADF));
        assert(sys_write(7, nullptr, 1) == uint64_t(-EFAULT));
        assert(sys_writev(7, nullptr, 1) == uint64_t(-EFAULT));
        uint8_t payload[] = {'a', 'b'};
        iovec mixed[] = {{nullptr, 0}, {payload, 2}, {nullptr, 0}};
        assert(sys_writev(7, mixed, 3) == 2);
        descriptor.offset = 9;
        iovec fault[] = {{payload, 2}, {nullptr, 1}};
        assert(sys_writev(7, fault, 2) == 2);
        descriptor.offset = 9;
    }
    for (unsigned type : {file_none, file_socket, file_pipe})
    {
        node.type = type;
        for (bool ext4 : {false, true})
        {
            is_ext4 = ext4;
            for (bool pressure : {false, true})
            {
                alloc_limit = pressure ? step : SIZE_MAX;
                descriptor.offset = 0;
                writes = 0;
                assert(sys_write(7, payload, 3 * step) == 3 * step);
                assert(writes == (type == file_none && ext4 && !pressure ? 1 : 3));
                assert(descriptor.offset == (type == file_none ? 3 * step : 0));
            }
        }
    }
    ext4_writes();
    is_event = true;
    assert(sys_write(7, nullptr, 0) == uint64_t(-EINVAL));
    assert(!pins);
}
