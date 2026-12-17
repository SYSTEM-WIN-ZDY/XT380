// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstddef>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include <sys/socket.h>
#include <poll.h>
#include <fcntl.h>
constexpr int SOCK_TYPE_MASK = 15;

struct spin_t { unsigned value; };
#define SPIN_INIT spin_t{0}
thread_local unsigned held_locks;
static thread_local unsigned lock_acquisitions, credential_reads;
static spin_t *namespace_lock;
static thread_local spin_t *outer_lock;
void spin_lock(spin_t *lock)
{
    // Only namespace -> endpoint is legal, never endpoint -> endpoint.
    if (!held_locks) outer_lock = lock;
    else assert(held_locks == 1 && outer_lock == namespace_lock && lock != namespace_lock);
    while (__atomic_exchange_n(&lock->value, 1, __ATOMIC_ACQUIRE)) std::this_thread::yield();
    ++held_locks;
    ++lock_acquisitions;
}
void spin_unlock(spin_t *lock)
{
    --held_locks;
    __atomic_store_n(&lock->value, 0, __ATOMIC_RELEASE);
}
void scheduler_yield() { assert(!held_locks); std::this_thread::yield(); }
using mutex_t = std::mutex;
static std::atomic<bool> bind_waiting, pause_creation, creation_started;
int mutex_lock(mutex_t *gate)
{
    assert(!held_locks);
    if (!gate->try_lock())
    {
        bind_waiting = true;
        gate->lock();
    }
    return 0;
}
int mutex_unlock(mutex_t *gate) { assert(!held_locks); gate->unlock(); return 0; }
std::atomic<unsigned> live_allocations{0};
int fail_allocation = -1;
void *checked_malloc(size_t size)
{
    assert(!held_locks);
    if (fail_allocation == 0) return nullptr;
    if (fail_allocation > 0) --fail_allocation;
    void *value = malloc(size);
    if (value) ++live_allocations;
    return value;
}
void checked_free(void *value)
{
    assert(!held_locks);
    if (value) --live_allocations;
    free(value);
}
struct lock_node { void *data; lock_node *next; };
struct lock_queue { lock_node *head = nullptr; };
lock_queue *queue_init() { assert(!held_locks); return new lock_queue; }
void queue_enqueue(lock_queue *queue, void *data)
{
    assert(!held_locks);
    queue->head = new lock_node{data, queue->head};
}
void queue_remove_node(lock_queue *queue, lock_node *node)
{
    assert(!held_locks);
    lock_node **entry = &queue->head;
    while (*entry != node) entry = &(*entry)->next;
    *entry = node->next;
    delete node;
}
void *queue_dequeue(lock_queue *queue)
{
    assert(!held_locks);
    if (!queue->head) return nullptr;
    void *data = queue->head->data;
    queue_remove_node(queue, queue->head);
    return data;
}
void queue_destroy(lock_queue *queue) { assert(!queue->head); delete queue; }
struct socket_ipv4_config_t;
struct socket_netinfo_t;
#include "provider.inc"
struct fd_file_handle { void *impl; const socket_provider_t *provider; uint64_t flags; };
using LinuxNetScope = uint64_t;
LinuxNetScope linux_net_scope_current() { return 0; }
#include "unix_api.inc"
struct Process { int pid; bool linux_abi = true; LinuxPidIdentity *linux_pid_identity = nullptr; } process{37};
struct Task { Process *parent_group; void *linux_credential = nullptr; } task{&process};
using pcb_t = Process *;
using tcb_t = Task *;
Task *get_current_task() { return &task; }
struct UserInfo { uint32_t uid, gid; } user{1000, 1001};
const UserInfo *task_effective_user() { return &user; }
uint32_t user_uid(const UserInfo *owner) { return owner->uid; }
uint32_t user_gid(const UserInfo *owner) { return owner->gid; }
struct Id { uint32_t value; };
struct LinuxLegacyIds { Id uid, gid; };
struct LinuxKernelIds { struct { Id effective, real; } uid, gid; };
struct AbiIds { struct { uint32_t real; } uid, gid; };
bool linux_credential_read(void *, LinuxKernelIds &) { ++credential_reads; return false; }
LinuxLegacyIds permissions_linux_legacy_ids(Process &) { return {{user.uid}, {user.gid}}; }
LinuxLegacyIds linux_legacy_kernel_ids(LinuxLegacyIds value) { return value; }
AbiIds linux_credential_project_abi_ids(void *, LinuxLegacyIds value)
{
    return {{value.uid.value}, {value.gid.value}};
}
int linux_process_pid(pcb_t value, void *) { return value->pid; }
const void *linux_process_scope(pcb_t) { return nullptr; }
int linux_pid_identity_project(LinuxPidIdentity *, const void *, int pid) { return pid; }
bool linux_pid_identity_retain(LinuxPidIdentity *value) { assert(!value); return true; }
void linux_pid_identity_release(LinuxPidIdentity *value) { assert(!value); }

// Directory lookup fixture. The real tmpfs publication and final unlink are
// covered separately by the VFS harness.
enum { file_dir = 2, file_socket = 0x200, IME_FILE_WRITE = 1 };
struct Node
{
    unsigned type;
    uint64_t inode;
    unsigned mode = 0777, owner = 1000, group = 1001;
};
using vfs_node_t = Node *;
Node dirs[2] = {{file_dir, 1}, {file_dir, 2}}, entries[2] = {};
int working_dir;
bool allow_write = true;
bool task_fs_is_restricted(tcb_t) { return false; }
int task_fs_umask(tcb_t) { return 0077; }
struct FsPathSnapshot
{
    int acquire(tcb_t) { assert(!held_locks); return 0; }
    bool restricted() { return false; }
    Node *root() { return dirs; }
    Node *cwd() { return &dirs[working_dir]; }
};
Node *vfs_open_scoped(Node *, Node *cwd, const char *path, bool)
{
    assert(!held_locks);
    if (!strcmp(path, ".")) return cwd;
    if (!strcmp(path, "/tmp/left")) return dirs;
    if (!strcmp(path, "/tmp/left/socket")) cwd = dirs;
    else if (strcmp(path, "socket")) return nullptr;
    Node *entry = &entries[cwd - dirs];
    return entry->inode ? entry : nullptr;
}
int vfs_last_error() { return allow_write ? ENOENT : EACCES; }
bool tmpfs_is_runtime_node(Node *) { return true; }
bool vfs_check_access(Node *, void *, int) { assert(!held_locks); return allow_write; }
void vfs_close(Node *) { assert(!held_locks); }
int vfs_create_tmpfs_socket(Node *parent, const char *name, unsigned mode, unsigned uid, unsigned gid, uint64_t &inode)
{
    assert(!held_locks && !strcmp(name, "socket") && mode == 0700 && uid == user.uid && gid == user.gid);
    Node &entry = entries[parent - dirs];
    if (entry.inode) return -EEXIST;
    if (pause_creation)
    {
        creation_started = true;
        while (pause_creation) scheduler_yield();
    }
    static uint64_t next = 3;
    inode = next++;
    entry = {file_socket, inode, mode, uid, gid};
    return 0;
}
bool signals_pending_quick(Task *) { return false; }
std::atomic<uint32_t> readiness_generation;
uint32_t poll_readiness_snapshot() { return readiness_generation.load(); }
void poll_notify_readiness() { assert(!held_locks); ++readiness_generation; }
void poll_wait_readiness(uint32_t, uint64_t, bool) { scheduler_yield(); }
unsigned files_retired;
std::map<int, fd_file_handle *> fds;
int fail_install = -1, install_count;
int socketfs_alloc_fd_with_provider(void *impl, uint64_t flags, const socket_provider_t *provider)
{
    assert(!held_locks);
    if (install_count++ == fail_install) { provider->close(impl); return -EMFILE; }
    int fd = fds.empty() ? 0 : fds.rbegin()->first + 1;
    fds[fd] = new fd_file_handle{impl, provider, flags};
    return fd;
}
fd_file_handle *fd_detach_descriptor(void *, size_t fd)
{
    auto entry = fds.find(fd);
    if (entry == fds.end()) return nullptr;
    auto *handle = entry->second;
    fds.erase(entry);
    return handle;
}
int fd_retire_handle(fd_file_handle *handle)
{
    assert(!held_locks);
    int result = 0;
    if (handle->provider) result = handle->provider->close(handle->impl);
    else ++files_retired;
    delete handle;
    return result;
}
void close_fd(int fd) { auto *handle = fd_detach_descriptor(nullptr, fd); assert(handle); fd_retire_handle(handle); }
#define malloc checked_malloc
#define free checked_free
#include "unix_production.inc"
#undef malloc
#undef free
using page_directory_t = void;
void *current_user_pagedir() { return nullptr; }
bool fail_copy;
bool copy_to_user_pagedir(void *, void *to, const void *from, size_t size)
{
    assert(!held_locks);
    if (fail_copy) return false;
    memcpy(to, from, size);
    return true;
}
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define sys_(name, ...) uint64_t sys_##name(__VA_ARGS__)
#include "pair_syscall.inc"

static void test_pathname()
{
    auto make_socket = [] {
        void *socket = nullptr;
        assert(!unix_create(AF_UNIX, SOCK_STREAM, 0, &socket));
        return socket;
    };
    sockaddr_un local{AF_UNIX, "socket"}, absolute{AF_UNIX, "/tmp/left/socket"};
    auto bind_name = [](void *socket, sockaddr_un &address) {
        return unix_bind(socket, reinterpret_cast<sockaddr *>(&address), sizeof(address));
    };
    auto connect_name = [](void *socket, sockaddr_un &address) {
        return unix_connect(socket, reinterpret_cast<sockaddr *>(&address), sizeof(address));
    };
    void *left = make_socket(), *right = make_socket(), *client = make_socket(), *accepted = nullptr;
    assert(!bind_name(left, local) && !unix_listen(left, 2));
    assert(bind_name(right, local) == -EADDRINUSE);
    working_dir = 1;
    dirs[1].mode = 0500;
    assert(bind_name(right, local) == -EACCES);
    dirs[1].mode = 0700;
    assert(!bind_name(right, local) && !unix_listen(right, 2));
    assert(entries[0].inode != entries[1].inode);
    allow_write = false;
    assert(connect_name(client, absolute) == -EACCES);
    allow_write = true;
    user.uid = 2000;
    assert(connect_name(client, absolute) == -EACCES);
    user.uid = 1000;
    assert(!connect_name(client, absolute));
    assert(!unix_accept(left, &accepted, nullptr, nullptr));
    entries[0] = {}; // unlink with a listener and established connection
    void *replacement = make_socket(), *second = make_socket(), *peer = nullptr;
    assert(connect_name(second, absolute) == -ENOENT);
    assert(!bind_name(replacement, absolute) && !unix_listen(replacement, 2));
    working_dir = 0;
    assert(!connect_name(second, local));
    assert(!unix_accept(replacement, &peer, nullptr, nullptr));
    char byte;
    assert(unix_write(client, "a", 1, 0) == 1 && unix_read(accepted, &byte, 1, O_NONBLOCK) == 1 && byte == 'a');
    assert(unix_write(peer, "b", 1, 0) == 1 && unix_read(second, &byte, 1, O_NONBLOCK) == 1 && byte == 'b');
    unix_close(replacement);
    void *stale = make_socket();
    assert(connect_name(stale, absolute) == -ECONNREFUSED && bind_name(stale, local) == -EADDRINUSE);
    for (auto socket : {stale, client, accepted, second, peer, left, right}) unix_close(socket);

    // A native listener remains accessible to Linux clients and releases
    // its name on close. An unrelated Linux bind must not shadow it.
    entries[0] = {};
    process.linux_abi = false;
    void *native = make_socket();
    assert(!bind_name(native, absolute) && !unix_listen(native, 1) && !entries[0].inode);
    process.linux_abi = true;
    client = make_socket();
    assert(bind_name(client, absolute) == -EADDRINUSE && !entries[0].inode);
    assert(!connect_name(client, absolute));
    assert(!unix_accept(native, &accepted, nullptr, nullptr));
    for (auto socket : {client, accepted, native}) unix_close(socket);

    // Hold a Linux bind in the gap before the new name is visible. A
    // datagram racing through the old string namespace cannot claim it.
    void *stream = make_socket(), *datagram = nullptr;
    assert(!unix_create(AF_UNIX, SOCK_DGRAM, 0, &datagram));
    pause_creation = true;
    std::thread creator([&] { assert(!bind_name(stream, local)); });
    while (!creation_started) scheduler_yield();
    std::thread competitor([&] { assert(bind_name(datagram, absolute) == -EADDRINUSE); });
    while (!bind_waiting) scheduler_yield();
    pause_creation = false;
    creator.join();
    competitor.join();
    native = make_socket();
    process.linux_abi = false;
    assert(bind_name(native, absolute) == -EADDRINUSE);
    entries[0] = {};
    assert(!bind_name(native, absolute)); // The unlinked stream is still live.
    process.linux_abi = true;
    assert(bind_name(datagram, absolute) == -EADDRINUSE);
    unix_close(native);
    assert(!bind_name(datagram, absolute));
    unix_close(datagram);
    unix_close(stream);

    // Abstract names include all bytes, including embedded zeros.
    sockaddr_un abstract{AF_UNIX, "\0a\0b"};
    auto first = make_socket(), other = make_socket();
    assert(!bind_name(first, abstract));
    assert(bind_name(other, abstract) == -EADDRINUSE);
    abstract.sun_path[3] = 'c';
    assert(!bind_name(other, abstract));
    unix_close(first);
    unix_close(other);
    assert(!g_unix_namespace && !live_allocations);
}

static void test_read_only_poll()
{
    for (int type : {SOCK_STREAM, SOCK_SEQPACKET})
    {
        int pair[2];
        assert(unix_socketpair(type, 0, pair) == 0);
        auto *reader = static_cast<unix_sock *>(fds[pair[0]]->impl);
        auto *writer = static_cast<unix_sock *>(fds[pair[1]]->impl);
        auto local_poll = [&](int events, int expected) {
            unsigned locks = lock_acquisitions, reads = credential_reads;
            assert(unix_poll(reader, events) == expected);
            assert(lock_acquisitions == locks + 1 && outer_lock == &reader->lock && !held_locks);
            assert(credential_reads == reads);
        };
        local_poll(POLLIN, 0);
        assert(unix_write(writer, "x", 1, 0) == 1);
        local_poll(POLLIN, POLLIN);
        assert(unix_poll(reader, POLLIN | POLLOUT) == (POLLIN | POLLOUT));
        assert(unix_shutdown(writer, SHUT_RD) == 0);
        assert(unix_poll(reader, POLLIN | POLLOUT) == POLLIN);
        close_fd(pair[1]);
        local_poll(0, POLLHUP);
        char byte;
        assert(unix_read(reader, &byte, 1, 0) == 1 && byte == 'x');
        local_poll(POLLIN, POLLIN | POLLHUP);
        assert(unix_read(reader, &byte, 1, 0) == 0);
        close_fd(pair[0]);
        assert(fds.empty() && !live_allocations);
    }
}

static UnixRights *make_rights()
{
    auto *rights = static_cast<UnixRights *>(checked_malloc(sizeof(UnixRights)));
    assert(rights);
    *rights = {};
    rights->references = rights->count = 1;
    rights->files[0] = new fd_file_handle{};
    return rights;
}

static void test_stream_ring_wrap()
{
    int pair[2];
    assert(!unix_socketpair(SOCK_STREAM, 0, pair));
    auto *writer = static_cast<unix_sock *>(fds[pair[0]]->impl);
    auto *reader = static_cast<unix_sock *>(fds[pair[1]]->impl);
    constexpr size_t capacity = UNIX_RING_SIZE, prefix = 3, payload = 29, suffix = 9;
    std::vector<uint8_t> sent(capacity + payload + suffix), received(capacity);
    for (size_t i = 0; i < sent.size(); ++i) sent[i] = uint8_t((i * 17) ^ (i >> 8) ^ (i >> 13));

    // A full ring reserves one byte. Leave the writer at the last slot and
    // an unread prefix just before it, then wrap a descriptor-bearing send.
    const uint32_t before_fill = poll_readiness_snapshot();
    assert(unix_write(writer, sent.data(), sent.size(), O_NONBLOCK) == capacity - 1);
    assert(poll_readiness_snapshot() == before_fill + 1);
    assert(!unix_poll(writer, POLLOUT) && unix_write(writer, sent.data(), 1, O_NONBLOCK) == -EAGAIN);
    constexpr size_t drained = capacity - 1 - prefix;
    assert(unix_read(reader, received.data(), drained, O_NONBLOCK) == drained);
    assert(poll_readiness_snapshot() == before_fill + 2);
    assert(!memcmp(sent.data(), received.data(), drained) && unix_poll(writer, POLLOUT) == POLLOUT);
    auto *rights = make_rights();
    assert(unix_send_rights(writer, sent.data() + capacity - 1, payload, O_NONBLOCK, &rights) == payload && !rights);
    assert(unix_write(writer, sent.data() + capacity - 1 + payload, suffix, 0) == suffix);
    assert(reader->write_sequence == capacity - 1 + payload + suffix);

    UnixRights *peeked = nullptr, *consumed = nullptr;
    const unsigned retired = files_retired;
    const uint32_t before_peek = poll_readiness_snapshot();
    assert(unix_receive_rights(reader, received.data(), capacity, O_NONBLOCK, true, &peeked) == prefix + payload);
    assert(peeked && !memcmp(received.data(), sent.data() + drained, prefix + payload));
    assert(reader->read_sequence == drained && reader->in_tail == drained && poll_readiness_snapshot() == before_peek);
    memset(received.data(), 0, received.size());
    assert(unix_receive_rights(reader, received.data(), capacity, O_NONBLOCK, false, &consumed) == prefix + payload);
    assert(consumed == peeked && !memcmp(received.data(), sent.data() + drained, prefix + payload));
    unix_rights_release(peeked);
    assert(files_retired == retired);
    unix_rights_release(consumed);
    assert(files_retired == retired + 1);
    assert(unix_read(reader, received.data(), capacity, O_NONBLOCK) == suffix);
    assert(!memcmp(received.data(), sent.data() + capacity - 1 + payload, suffix));
    assert(reader->in_tail == reader->in_head && reader->read_sequence == reader->write_sequence);
    assert(poll_readiness_snapshot() == before_fill + 2);

    // Ending exactly at the boundary must publish zero for both indices.
    const ssize_t span = ssize_t(capacity - reader->in_head);
    assert(unix_write(writer, sent.data(), span, O_NONBLOCK) == span && !reader->in_head);
    assert(unix_read(reader, received.data(), capacity, O_NONBLOCK) == span && !reader->in_tail);
    assert(poll_readiness_snapshot() == before_fill + 3);
    assert(!memcmp(sent.data(), received.data(), span));
    assert(unix_read(reader, received.data(), 1, O_NONBLOCK) == -EAGAIN);
    close_fd(pair[0]);
    close_fd(pair[1]);
    assert(fds.empty() && !live_allocations);
}

static void test_stream_batch_notifications()
{
    int pair[2];
    assert(!unix_socketpair(SOCK_STREAM, 0, pair));
    auto *writer = static_cast<unix_sock *>(fds[pair[0]]->impl);
    auto *reader = static_cast<unix_sock *>(fds[pair[1]]->impl);
    char byte;

    // SCM_RIGHTS can block even with plenty of byte and credential space.
    // Neither consuming an ordinary prefix nor peeking frees a control slot.
    uint32_t generation = poll_readiness_snapshot();
    assert(unix_write(writer, "p", 1, O_NONBLOCK) == 1);
    for (int i = 0; i < UNIX_RIGHTS_BATCHES_MAX; ++i)
    {
        auto *rights = make_rights();
        assert(unix_send_rights(writer, "r", 1, O_NONBLOCK, &rights) == 1 && !rights);
    }
    auto *pending = make_rights();
    assert(unix_send_rights(writer, "s", 1, O_NONBLOCK, &pending) == -EAGAIN && pending);
    assert(unix_read(reader, &byte, 1, O_NONBLOCK) == 1 && byte == 'p');
    assert(unix_receive_rights(reader, &byte, 1, O_NONBLOCK, true, nullptr) == 1 && byte == 'r');
    assert(poll_readiness_snapshot() == generation + 1);
    assert(unix_read(reader, &byte, 1, O_NONBLOCK) == 1 && byte == 'r');
    assert(poll_readiness_snapshot() == generation + 2);
    assert(unix_send_rights(writer, "s", 1, O_NONBLOCK, &pending) == 1 && !pending);
    close_fd(pair[0]);
    close_fd(pair[1]);
    assert(fds.empty() && !live_allocations);

    // At the credential limit only the tail sender can append. A different
    // sender becomes writable after the first complete batch is drained.
    assert(!unix_socketpair(SOCK_STREAM, 0, pair));
    writer = static_cast<unix_sock *>(fds[pair[0]]->impl);
    reader = static_cast<unix_sock *>(fds[pair[1]]->impl);
    generation = poll_readiness_snapshot();
    const int original_pid = process.pid;
    for (int i = 0; i < UNIX_CREDENTIAL_BATCHES_MAX; ++i)
    {
        process.pid = original_pid + (i & 1);
        assert(unix_write(writer, "ab", 2, O_NONBLOCK) == 2);
    }
    assert(unix_poll(writer, POLLOUT) == POLLOUT && unix_write(writer, "z", 1, O_NONBLOCK) == 1);
    process.pid = original_pid + 2;
    assert(!unix_poll(writer, POLLOUT) && unix_write(writer, "z", 1, O_NONBLOCK) == -EAGAIN);
    assert(unix_read(reader, &byte, 1, O_NONBLOCK) == 1 && byte == 'a');
    assert(!unix_poll(writer, POLLOUT) && poll_readiness_snapshot() == generation + 1);
    assert(unix_read(reader, &byte, 1, O_NONBLOCK) == 1 && byte == 'b');
    assert(unix_poll(writer, POLLOUT) == POLLOUT && poll_readiness_snapshot() == generation + 2);
    assert(unix_write(writer, "z", 1, O_NONBLOCK) == 1);
    process.pid = original_pid;
    close_fd(pair[0]);
    close_fd(pair[1]);
    assert(fds.empty() && !live_allocations);
}

int main()
{
    namespace_lock = &g_unix_ns_lock;
    test_pathname();
    test_read_only_poll();
    void *impl = nullptr;
    fail_allocation = 0;
    assert(unix_create(AF_UNIX, SOCK_STREAM, 0, &impl) == -ENOMEM && live_allocations == 0);
    fail_allocation = 1;
    assert(unix_create(AF_UNIX, SOCK_STREAM, 0, &impl) == -ENOMEM && live_allocations == 0);
    fail_allocation = -1;
    assert(unix_create(AF_UNIX, SOCK_STREAM, 0, &impl) == 0);
    auto *listener = static_cast<unix_sock *>(impl);
    listener->state = UNIX_LISTENING;
    assert(unix_set_flags(listener, O_NONBLOCK) == 0);
    void *accepted = nullptr;
    assert(unix_accept(listener, &accepted, nullptr, nullptr) == -EAGAIN && !accepted);
    assert(unix_close(listener) == 0 && live_allocations == 0);
    for (int failure : {0, 1})
    {
        fail_install = failure; install_count = 0;
        int pair[2];
        assert(unix_socketpair(SOCK_STREAM, 0, pair) == -EMFILE);
        assert(fds.empty() && live_allocations == 0);
    }
    fail_install = -1;
    int flagged[2];
    assert(unix_socketpair(SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, flagged) == 0);
    for (int fd : flagged) assert(fds[fd]->flags == uint64_t(O_RDWR | O_NONBLOCK | O_CLOEXEC));
    close_fd(flagged[0]); close_fd(flagged[1]);
    assert(live_allocations == 0);
    int copied[2];
    assert(sys_socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, copied) == 0);
    for (int fd : copied) assert(fds[fd]->flags == uint64_t(O_RDWR | O_NONBLOCK | O_CLOEXEC));
    close_fd(copied[0]); close_fd(copied[1]);
    assert(fds.empty() && live_allocations == 0);
    int pair[2];
    assert(unix_socketpair(SOCK_STREAM, 0, pair) == 0);
    auto *a = static_cast<unix_sock *>(fds[pair[0]]->impl);
    auto *b = static_cast<unix_sock *>(fds[pair[1]]->impl);
    assert(a->refcount == 2 && b->refcount == 2 && live_allocations == 4);
    assert(unix_poll(a, POLLIN | POLLOUT) == POLLOUT);
    assert(unix_poll(b, POLLIN) == 0);
    char empty;
    assert(unix_read(b, &empty, 1, O_NONBLOCK) == -EAGAIN);
    char data[1024], received[1024]; memset(data, 0x5a, sizeof(data));
    assert(unix_sendto(a, data, sizeof(data), O_NONBLOCK, nullptr, 0) == sizeof(data));
    assert(unix_recvfrom(b, received, sizeof(received), O_NONBLOCK, nullptr, nullptr) == sizeof(received));
    assert(unix_write(a, data, sizeof(data), 0) == sizeof(data));
    assert(unix_poll(b, POLLIN) == POLLIN);
    assert(unix_read(b, received, sizeof(received), 0) == sizeof(received) && !memcmp(data, received, sizeof(data)));
    socket_peercred credentials{};
    socklen_t credential_size = sizeof(credentials);
    assert(unix_getsockopt(b, SOL_SOCKET, SO_PEERCRED, &credentials, &credential_size) == 0);
    assert(credential_size == sizeof(credentials) && credentials.pid == 37 &&
           credentials.uid == 1000 && credentials.gid == 1001);

    auto send_descriptor = [&](char byte) {
        auto *control = make_rights();
        assert(unix_send_rights(a, &byte, 1, O_NONBLOCK, &control) == 1 && !control);
    };
    assert(unix_write(a, "p", 1, 0) == 1);
    send_descriptor('a');
    send_descriptor('b');
    send_descriptor('c');
    assert(unix_write(a, "s", 1, 0) == 1);
    UnixRights *peeked = nullptr, *consumed = nullptr;
    assert(unix_receive_rights(b, received, sizeof(received), 0, true, &peeked) == 2);
    assert(peeked && !memcmp(received, "pa", 2));
    assert(unix_receive_rights(b, received, sizeof(received), 0, false, &consumed) == 2);
    assert(consumed == peeked && !memcmp(received, "pa", 2));
    unix_rights_release(peeked);
    assert(files_retired == 0);
    unix_rights_release(consumed);
    // Each rights-bearing send is a separate stream barrier, also for read().
    assert(unix_read(b, received, sizeof(received), 0) == 1 && received[0] == 'b');
    assert(unix_read(b, received, sizeof(received), 0) == 1 && received[0] == 'c');
    assert(unix_read(b, received, sizeof(received), 0) == 1 && received[0] == 's');
    assert(files_retired == 3);
    std::thread first([&] { for (int i = 0; i < 10000; ++i) assert(unix_poll(a, POLLIN | POLLOUT) == POLLOUT); });
    std::thread second([&] { for (int i = 0; i < 10000; ++i) assert(unix_poll(b, POLLIN | POLLOUT) == POLLOUT); });
    first.join(); second.join();
    std::atomic<bool> started{false};
    std::thread poller([&] {
        started = true;
        for (int i = 0; i < 10000; ++i) (void)unix_poll(a, POLLIN | POLLOUT);
    });
    while (!started.load()) std::this_thread::yield();
    send_descriptor('d'); // Closing the receiver discards the queued reference.
    close_fd(pair[1]);
    poller.join();
    assert(files_retired == 4);
    assert(unix_poll(a, POLLIN) == (POLLIN | POLLHUP));
    assert(unix_read(a, received, sizeof(received), 0) == 0);
    assert(unix_write(a, data, sizeof(data), 0) == -EPIPE);
    close_fd(pair[0]);
    assert(fds.empty() && live_allocations == 0);
    // Both independent provider closes race, as they do when two processes
    // retire opposite endpoints. Each link and original reference is dropped once.
    for (int iteration = 0; iteration < 200; ++iteration)
    {
        assert(unix_socketpair(SOCK_STREAM, 0, pair) == 0);
        auto *left = fd_detach_descriptor(nullptr, pair[0]);
        auto *right = fd_detach_descriptor(nullptr, pair[1]);
        std::thread close_left([&] { fd_retire_handle(left); });
        std::thread close_right([&] { fd_retire_handle(right); });
        close_left.join(); close_right.join();
        assert(fds.empty() && live_allocations == 0);
    }
    test_stream_ring_wrap();
    test_stream_batch_notifications();
    return 0;
}
