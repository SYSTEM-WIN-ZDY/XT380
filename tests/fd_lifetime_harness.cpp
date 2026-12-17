// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <cassert>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <linux/close_range.h>
#include <mutex>
#include <new>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <thread>
#include <utility>
#include <vector>
struct spin_t { std::mutex lock; };
#define SPIN_INIT {}
static thread_local unsigned locks;
static void spin_lock(spin_t *lock) { lock->lock.lock(); ++locks; }
static void spin_unlock(spin_t *lock) { assert(locks); --locks; lock->lock.unlock(); }
#include "pid_identity.inc"

static std::atomic<int> allocation_fail{-1}, allocations{0};
static thread_local bool pause_allocation;
static std::atomic<bool> allocation_entered{false}, allocation_continue{false};
static void *checked_malloc(size_t bytes)
{
    assert(!locks);
    if (pause_allocation)
    {
        allocation_entered = true;
        while (!allocation_continue.load()) std::this_thread::yield();
        pause_allocation = false;
    }
    if (allocation_fail.load() >= 0 && allocation_fail.fetch_sub(1) == 0) return nullptr;
    void *result = std::malloc(bytes); if (result) ++allocations; return result;
}
static void checked_free(void *pointer)
{
    assert(!locks); if (pointer) --allocations; std::free(pointer);
}
static void *checked_calloc(size_t count,size_t size)
{
    assert(!size || count<=size_t(-1)/size);
    void *result=checked_malloc(count*size);if(result)memset(result,0,count*size);return result;
}
struct vfs_node
{
    unsigned id, refs = 1;
    uint32_t type = 0;
    uint64_t size = 128;
    void *handle = nullptr;
    uint64_t flags = 0;
    uint64_t dev = 1, inode = id;
    uint16_t fsid = 1;
    vfs_node *root = nullptr;
};
using vfs_node_t = vfs_node *;
struct fd_file_handle { vfs_node_t node; size_t offset, fd; uint64_t flags; };
#include "fd_types.inc"
// Event counters have a separate production concurrency harness. These
// ordinary-file/pipe cases must never enter their specialized user copy.
static bool eventfd_is_node(vfs_node_t) { return false; }
static bool inotify_is_node(vfs_node_t) { return false; }
static int64_t inotify_read_user(fd_file_handle *, void *, size_t) { assert(false); return -EINVAL; }
static int64_t eventfd_read_user(fd_file_handle *, void *, size_t) { assert(false); return -EINVAL; }
struct lock_node { void *data; lock_node *next, *prev; size_t index; };
struct lock_queue { lock_node *head = nullptr, *tail = nullptr, *rr_cursor = nullptr; spin_t lock; size_t size = 0, next_index = 0; bool owned = false; };
#define queue_foreach(queue, node) for (lock_node *node = (queue)->head; node; node = node->next)
#include "poll_types.inc"
enum TaskStatus { RUNNING, DEATH, OUT, ZOMBIE, WAIT };
struct page_directory_t {};
struct process
{
    lock_queue *file_open;
    TaskStatus status = RUNNING;
    bool linux_abi = false;
    page_directory_t *pagedir = nullptr;
    size_t *file_open_shared_refs = nullptr;
    lock_queue *thread_queue = nullptr;
    uint32_t fd_cleanup_state = 0;
    struct task *wait_owner = nullptr;
    process *parent_task = nullptr;
    lock_queue *child_pcb = nullptr;
    size_t pid = 1, ppid = 0, child_index = 0;
    size_t process_group_id = 1;
    LinuxPidIdentity *linux_pid_identity = nullptr;
    bool notify_pcor_registered = false;
    uint64_t notify_pcor_func = 0;
    int notify_pcor_pipe_write_fd = -1;
    int exit_code = 0;
    char name[8] = "process";
};
using pcb_t = process *;
struct task
{
    pcb_t parent_group;
    TaskStatus status = RUNNING;
    size_t tid = 1;
    bool kernel_exit_pending = false;
};
using tcb_t = task *;
// Native handle retirement is exercised separately by test_xnet.py.
static void xnet_process_release(pcb_t) { assert(!locks); }
static void xnet_thread_release(tcb_t) { assert(!locks); }
static thread_local tcb_t current;
static tcb_t get_current_task() { return current; }
struct PROCESSOR_INFO { tcb_t current_task = nullptr; };
static PROCESSOR_INFO cpu;
[[maybe_unused]] static size_t get_cpu_num() { return 1; }
[[maybe_unused]] static PROCESSOR_INFO *get_cpu(size_t) { return &cpu; }
static bool scheduler_task_referenced(tcb_t task) { return cpu.current_task==task; }
static std::atomic<unsigned> block_abandons{0};
static void block_access_abandon_owner(const void *owner, uint64_t tid)
{
    auto *task = static_cast<const struct task *>(owner);
    assert(!locks && task && tid == task->tid && task->status == DEATH && !scheduler_task_referenced((tcb_t)task));
    ++block_abandons;
}
namespace installer
{
static std::atomic<unsigned> job_abandons{0};
static void jobs_abandon_worker(const void *owner, uint64_t tid)
{
    auto *task = static_cast<const struct task *>(owner);
    assert(!locks && task && tid == task->tid && task->status == DEATH &&
           !scheduler_task_referenced((tcb_t)task));
    ++job_abandons;
}
}
// The termination harness exercises protected kernel operations separately.
static bool process_has_kernel_operations(pcb_t) { return false; }
static bool process_has_preparation(pcb_t) { return false; }
static void abandon_process_preparations(tcb_t) {}
static bool scheduler_process_referenced(pcb_t process)
{ return cpu.current_task && cpu.current_task->parent_group==process; }
static unsigned closes[4096];
static int close_error;
static void (*close_hook)();
static std::atomic<bool> pause_close{false}, close_entered{false}, close_continue{false};
static int vfs_close(vfs_node_t node)
{
    assert(!locks && node->refs);
    if (pause_close.load())
    {
        close_entered = true;
        while (!close_continue.load()) std::this_thread::yield();
    }
    ++closes[node->id];
    if (close_hook) { auto hook = close_hook; close_hook = nullptr; hook(); }
    if (!--node->refs) delete node;
    return close_error;
}
static lock_queue processes;
lock_queue *pcb_group_queue = &processes;
static fd_file_handle *fd_dup(fd_file_handle *source);
static std::atomic<bool> pause_duplicate{false}, duplicate_entered{false}, duplicate_continue{false};
static lock_queue *queue_init()
{
    void *memory = checked_malloc(sizeof(lock_queue));
    if (!memory) return nullptr;
    auto *queue = new (memory) lock_queue;
    queue->owned = true;
    return queue;
}
static void queue_destroy(lock_queue *queue);
static std::atomic<bool> pause_scheduler_yield{false}, scheduler_yield_entered{false}, scheduler_yield_continue{false};
static void scheduler_yield()
{
    assert(!locks);
    if (pause_scheduler_yield.load())
    {
        scheduler_yield_entered = true;
        while (!scheduler_yield_continue.load()) std::this_thread::yield();
    }
    std::this_thread::yield();
}

static void scheduler_sleep_ns(uint64_t) { scheduler_yield(); }
static bool signals_pending_quick(tcb_t) { return false; }
void poll_notify_readiness() { assert(!locks); }
uint32_t poll_readiness_snapshot() { return 0; }
static bool poll_ready = true;
static int expected_pipe_subscription = -1;
void poll_wait_readiness(uint32_t observed, uint64_t deadline, bool notifying, bool watch_pipes)
{
    assert(expected_pipe_subscription >= 0 && "zero timeout must not sleep");
    assert(!locks && !poll_ready && observed == 0 && deadline == 3000000ULL && notifying);
    assert(watch_pipes == bool(expected_pipe_subscription));
    expected_pipe_subscription = -1;
    poll_ready = true;
}
static uint64_t bootNanoTime() { return 0; }
static bool poll_node_notifies(vfs_node_t) { return true; }
static void empty() {}
static uint32_t vfs_poll(vfs_node_t node, uint32_t events)
{
    assert(!locks && node->id == 3900);
    return poll_ready ? events & EPOLLIN : 0;
}
struct PollCallbacks { void *poll; };
using vfs_callback_t = PollCallbacks *;
static PollCallbacks callbacks{reinterpret_cast<void *>(vfs_poll)};
vfs_callback_t fs_callbacks[256] = {nullptr, &callbacks};
#define malloc checked_malloc
#define free checked_free
#include "fd_api.inc"
static void linux_id_map_file_close(LinuxIdMapFile *) { assert(false); }
#include "fd_production.inc"
#undef malloc
#undef free
static fd_file_handle *handle(unsigned id, uint32_t kind = 0)
{
    auto *result = static_cast<fd_file_handle *>(checked_malloc(sizeof(fd_file_handle)));
    assert(result); *result = {new vfs_node{id, 1, kind},0,0,O_RDWR}; return result;
}
static fd_file_handle *fd_dup(fd_file_handle *source)
{
    assert(!locks);
    if (pause_duplicate.exchange(false))
    {
        duplicate_entered = true;
        while (!duplicate_continue.load()) std::this_thread::yield();
    }
    auto *copy=static_cast<fd_file_handle *>(checked_malloc(sizeof(fd_file_handle)));
    if (!copy) return nullptr;
    *copy=*source;++copy->node->refs;
    if (fd_share_description(source, copy)) { fd_retire_handle(copy); return nullptr; }
    return copy;
}
static lock_queue table;
static process process_state{&table};
static task owner{&process_state};
static process kernel_process{nullptr};
static pcb_t kernel_group=&kernel_process;
static lock_queue adopted_children;
static bool detach_process_child(pcb_t);
static bool actual_collection;
static bool kill_proc_deferred(pcb_t process,int)
{ assert(!locks && process->fd_cleanup_state==4);process->status=DEATH;return true; }
static unsigned collections;
static void collect_quiesced_process(pcb_t process)
{
    assert(!locks && process->fd_cleanup_state==3);++collections;
    if(actual_collection){assert(detach_process_child(process));delete process;}
}
static void ext4fs_quiescent_exit() { assert(!locks); }
static void ntfsfs_quiescent_exit() { assert(!locks); }
static void iso9660fs_quiescent_exit() { assert(!locks); }
static void fatfs_quiescent_exit() { assert(!locks); }
static spin_t create_thread_lock;
static bool process_termination_requested(pcb_t) { return false; }
static bool process_request_termination(pcb_t, int, bool) { assert(false); return false; }
static void vfork_completion_exit(pcb_t) { assert(!locks); }
static unsigned child_notifications;

static int signal_send_process(pcb_t parent, int sig)
{
    assert(locks && parent->linux_abi && sig == SIGCHLD);
    ++child_notifications;
    return 0;
}

static void queue_destroy(lock_queue *queue)
{
    assert(!locks && !queue->head);
    queue->size = 0;
    if (queue->owned) { queue->~lock_queue(); checked_free(queue); }
}
#define free checked_free
#include "fd_cleanup.inc"
#undef free
static void drain()
{
    while (auto *entry = fd_detach_first(&table)) fd_retire_handle(entry);
    assert(!table.head && !table.size);
}
static int last_error;
static int vfs_last_error() { return last_error; }
constexpr int VFS_STATUS_SUCCESS = 0, VFS_STATUS_FAILED = -1;
constexpr size_t USER_IOV_MAX = 1024;
constexpr size_t SENDFILE_BUF_SIZE = 4096;
struct pipe_info_t { unsigned write_fds; };
struct pipe_specific_t { pipe_info_t *info; };
static bool checked_mul_size(size_t a,size_t b,size_t *out) { if (b && a > size_t(-1)/b) return false; *out=a*b;return true; }
static bool checked_add_size(size_t a,size_t b,size_t *out) { if(a>size_t(-1)-b)return false;*out=a+b;return true; }
static bool trace_stdio, serial_stalled;
static unsigned mirrored_writes;
static bool trace_xbps_task() { return trace_stdio; }
static void mirror_linux_output_to_serial(const char *,const void *,size_t)
{
    assert(!serial_stalled && "ordinary terminal IO waited for the diagnostic UART");
    ++mirrored_writes;
}
static void *current_user_pagedir() { return nullptr; }
static bool user_range_mapped(void *,const void *,size_t) { return true; }
static bool copy_from_user_pagedir(void *,void *out,const void *in,size_t bytes) { assert(!locks); memcpy(out,in,bytes);return true; }
static unsigned next_pipe=1100;
static int pipefs_create_pair(vfs_node_t *input,vfs_node_t *output)
{
    *input=new vfs_node{next_pipe++,1,file_pipe};*output=new vfs_node{next_pipe++,1,file_pipe};return 0;
}
static void *regs=reinterpret_cast<void *>(1);
static bool trace_xbps_wait_task() { return false; }
static void wait4_discard_exit_message(pcb_t,int) {}
static void write_serial_fmt(const char *,...) {}
static std::atomic<bool> pause_copy{false},copy_entered{false},copy_continue{false};
static bool copy_fault,reuse_on_copy;
static bool copy_to_user_pagedir(void *,void *out,const void *in,size_t bytes)
{
    assert(!locks);
    if(reuse_on_copy)
    {
        reuse_on_copy=false;
        int input_fd=static_cast<const int *>(in)[0];
        assert(!fd_retire_handle(fd_detach_descriptor(&process_state,size_t(input_fd))));
        assert(fd_install_handle(&process_state,handle(1200),input_fd,true)==input_fd);
    }
    if(pause_copy.load())
    {copy_entered=true;while(!copy_continue.load())std::this_thread::yield();}
    if(copy_fault)return false;memcpy(out,in,bytes);return true;
}
static void vfs_update(vfs_node_t) { assert(!locks); }
static bool close_in_io, close_both_in_io;
static std::vector<unsigned> observed;
static void observe(fd_file_handle *value)
{
    assert(!locks);
    if (close_in_io)
    {
        close_in_io = false;
        assert(!fd_retire_handle(fd_detach_descriptor(&process_state, 7)));
        assert(!closes[value->node->id]);
        assert(fd_install_handle(&process_state, handle(2000), 7, true) == 7);
        if(close_both_in_io)
        {
            close_both_in_io=false;
            assert(!fd_retire_handle(fd_detach_descriptor(&process_state,8)));
            assert(fd_install_handle(&process_state,handle(2001),8,true)==8);
        }
    }
    observed.push_back(value->node->id);
}
static int64_t read_to_user_buffer(fd_file_handle *value,void *out,size_t bytes,bool,size_t,bool advance)
{
    observe(value); if (bytes) memset(out,value->node->id,bytes); if (advance) value->offset += bytes; return int64_t(bytes);
}
static int64_t pipe_read_to_user_buffer(fd_file_handle *value,void *out,size_t bytes) { return read_to_user_buffer(value,out,bytes,false,0,true); }
static int64_t write_from_user_buffer(fd_file_handle *value,const void *,size_t bytes,bool,
                                      size_t = 0, bool positioned = false)
{ observe(value);if (!positioned) value->offset+=bytes;return int64_t(bytes); }
static int socket_apply_flags(vfs_node_t, uint64_t) { return 0; }
// Ordinary files in this fixture have a fixed size and no namespace restrictions.
static int vfs_check_caller_view(vfs_node_t node) { assert(node && !locks); return 0; }
static bool procfs_file_has_dynamic_size(vfs_node_t) { return false; }
enum class LinuxIdMapFileKind;
static bool procfs_is_linux_id_map_node(vfs_node_t, LinuxIdMapFileKind &) { return false; }
static int write_linux_id_map(const FdOperation &, fd_file_handle *, const uint8_t *, size_t)
{ assert(false); return -EINVAL; }
static bool try_write_serial_fmt(const char *, ...) { assert(false); return false; }
static int socket_check_scope(vfs_node_t) { return 0; }
static bool socket_unix_seqpacket(fd_file_handle *) { return false; }
static int64_t unix_message_send_user(fd_file_handle *, const msghdr &, uint64_t)
{ assert(false); return -EINVAL; }
static int64_t unix_message_receive_user(fd_file_handle *, msghdr &, msghdr *, uint64_t)
{ assert(false); return -EINVAL; }

static int memfile_seals(vfs_node_t, int, uint64_t)
{
    assert(false && "the ordinary FD fixture has no memfile nodes");
    return -EINVAL;
}
static void observe_node(vfs_node_t node)
{
    // A temporary fake handle only routes the simulated concurrent close.
    fd_file_handle temporary{node,0,7,0}; observe(&temporary);
}
static int vfs_resize(vfs_node_t node,uint64_t size) { observe_node(node);node->size=size;return 0; }
static size_t vfs_read(vfs_node_t node,void *out,size_t,size_t bytes)
{ observe_node(node);memset(out,node->id,bytes);return bytes; }
static int writes_before_error = -1;
static size_t vfs_write(vfs_node_t node,void *,size_t,size_t bytes)
{
    observe_node(node);
    if (writes_before_error == 0) { last_error = EIO; return size_t(VFS_STATUS_FAILED); }
    if (writes_before_error > 0) --writes_before_error;
    return bytes;
}
static bool ext4fs_owns_node(vfs_node_t) { return true; }
static int ext4fs_sync(vfs_node_t node) { observe_node(node);return 0; }
static uint64_t fill_stat_from_node(vfs_node_t node,struct stat *out) { observe_node(node); memset(out,0,sizeof(*out));return 0; }
static uint64_t copy_stat_to_user(struct stat *out,const struct stat *in) { memcpy(out,in,sizeof(*out));return 0; }
struct statfs { uint64_t blocks; };
static uint64_t statfs_kernel_node(vfs_node_t node,struct statfs *) { observe_node(node);return 0; }
#define unlikely(x) (x)
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#define malloc checked_malloc
#define calloc checked_calloc
#define free checked_free
#include "fd_handlers.inc"
#undef malloc
#undef calloc
#undef free
static void simple_lifetimes()
{
    for (uint32_t kind : {0U,0x100U,0x800U,0x1000U})
    {
        unsigned id = 10 + kind / 0x100;
        assert(fd_install_handle(&process_state,handle(id,kind),7,true)==7);
        FdOperation first,second;
        assert(!first.acquire(7) && !second.acquire(7));
        auto *original = first.get();
        assert(!fd_retire_handle(fd_detach_descriptor(&process_state,7)) && !closes[id]);
        assert(fd_install_handle(&process_state,handle(id+100),7,true)==7);
        assert(original->node->id==id && second.get()==original);
    }
    drain();
    unsigned before = closes[500];
    assert(fd_install_handle(&process_state,handle(500),7,true)==7);
    allocation_fail=0; int error; assert(!fd_operation_acquire(7,error) && error==-ENOMEM);
    allocation_fail=-1; assert(closes[500]==before);
    close_error=-EIO;
    assert(fd_retire_handle(fd_detach_descriptor(&process_state,7))==-EIO && closes[500]==before+1);
    close_error=0;
    assert(!fd_operation_acquire(99,error) && error==-EBADF);
}
static void watch_alias_lifetime()
{
    const int allocations_before = allocations;
    auto *original = handle(3900);
    auto *alias = fd_dup(original);
    // Put the watched handle in the later bucket. A scan starting at bucket
    // zero would choose the alias even before the watched handle is closed.
    for (unsigned attempt = 0; bucket(original) == bucket(alias); ++attempt)
    {
        assert(attempt < 64);
        auto *next = fd_dup(original);
        assert(!fd_retire_handle(alias));
        alias = next;
    }
    if (bucket(original) < bucket(alias)) std::swap(original, alias);
    const unsigned closed = closes[3900];
    assert(fd_install_handle(&process_state, original, 7, true) == 7);
    assert(fd_install_handle(&process_state, alias, 8, true) == 8);
    FdWatchTarget *watch = nullptr;
    {
        FdOperation source, first;
        assert(!source.acquire(7) && !source.watch(&watch));
        assert(!first.acquire_watch(watch) && first.get() == original);

        // Exercise the real snapshot, operation pin and poll path with one
        // registered watch. Only the backing VFS callback is synthetic.
        epoll_watch_t registration = {};
        registration.fd = 7;
        registration.target = watch;
        registration.event.events = EPOLLIN;
        registration.event.data.u64 = 123;
        lock_node entry{&registration, nullptr, nullptr, 0};
        lock_queue watches;
        watches.head = watches.tail = &entry;
        watches.size = 1;
        epoll_file_t ep{&watches};
        auto *poll_handle = handle(3902, file_epoll);
        poll_handle->node->handle = &ep;
        assert(fd_install_handle(&process_state, poll_handle, 6, true) == 6);
        epoll_event event{};
        assert(sys_epoll_wait(6, &event, 1, 0) == 1 && event.data.u64 == 123);
        assert(!sys_close(7) && closes[3900] == closed);

        // The retired binding stays in the preferred bucket while pinned.
        // Reusing its descriptor number must not redirect the old watch.
        assert(fd_install_handle(&process_state, handle(3901), 7, true) == 7);
        FdWatchTarget *replacement = nullptr;
        FdOperation reused, survivor;
        assert(!reused.acquire(7) && !reused.watch(&replacement));
        assert(!fd_watch_same(watch, replacement));
        event = {};
        assert(sys_epoll_wait(6, &event, 1, 0) == 1 && event.data.u64 == 123 && event.events == EPOLLIN);
        assert(watch->bucket_hint == bucket(alias));
        assert(!survivor.acquire_watch(watch) && survivor.get() == alias);

        // Last logical close wins even while both original handles are pinned.
        assert(!sys_close(8) && closes[3900] == closed);
        assert(sys_epoll_wait(6, &event, 1, 0) == 0);
        assert(!sys_close(6));
        FdOperation missing, live;
        assert(missing.acquire_watch(watch) == -EBADF && !missing.get());
        assert(!live.acquire_watch(replacement) && live.get() == reused.get());
        fd_watch_release(replacement);
    }
    assert(closes[3900] == closed + 2);
    FdOperation missing;
    assert(missing.acquire_watch(watch) == -EBADF);
    fd_watch_release(watch);
    drain();
    assert(closes[3901] == 1 && allocations == allocations_before);
}

// Use real FD watches and recursive epoll snapshots. Only the leaf's readiness
// changes during the simulated wait; a second sleep is always a test failure.
struct TestEpoll
{
    int fd;
    epoll_watch_t watch{};
    lock_node entry{&watch, nullptr, nullptr, 0};
    lock_queue watches;
    epoll_file_t ep{&watches};

    TestEpoll(int descriptor, int target) : fd(descriptor)
    {
        FdOperation source;
        assert(!source.acquire(target) && !source.watch(&watch.target));
        watch.fd = target;
        watch.event.events = EPOLLIN;
        watch.event.data.fd = target;
        watches.head = watches.tail = &entry;
        watches.size = 1;
        auto *poll_handle = handle(3903 + fd, file_epoll);
        poll_handle->node->handle = &ep;
        assert(fd_install_handle(&process_state, poll_handle, fd, true) == fd);
    }

    void expect_wait(bool pipes)
    {
        epoll_event event{};
        poll_ready = false;
        expected_pipe_subscription = pipes;
        assert(sys_epoll_wait(fd, &event, 1, 3) == 1);
        assert(expected_pipe_subscription == -1 && poll_ready);
        assert(event.data.fd == watch.fd && event.events == EPOLLIN && watch.target->references == 1);
    }

    ~TestEpoll()
    {
        assert(!sys_close(fd));
        fd_watch_release(watch.target);
    }
};

static void epoll_wait_subscriptions()
{
    for (uint32_t type : {file_none, file_pipe})
    {
        const int before = allocations;
        assert(fd_install_handle(&process_state, handle(3900, type), 7, true) == 7);
        {
            TestEpoll inner(6, 7);
            inner.expect_wait(type == file_pipe);
            // A nested watch may acquire new pipe children after our scan.
            TestEpoll outer(5, 6);
            outer.expect_wait(true);
        }
        assert(!sys_close(7));
        drain();
        assert(allocations == before && !locks);
    }
}

static void abandoned_owner()
{
    assert(fd_install_handle(&process_state,handle(700),7,true)==7);
    int error; auto *record=fd_operation_acquire(7,error);assert(record && !error);
    assert(!fd_retire_handle(fd_detach_descriptor(&process_state,7)));
    owner.status=DEATH;cpu.current_task=&owner;
    assert(!fd_operation_thread_exit(&owner) && !closes[700]);
    fd_reap_abandoned_operations();assert(!closes[700]);
    cpu.current_task=nullptr;
    fd_reap_abandoned_operations();
    assert(fd_operation_thread_exit(&owner) && closes[700]==1);
    owner.status=RUNNING;
}
static void replacement_and_cloexec()
{
    assert(fd_install_handle(&process_state,handle(970),7,true)==7);
    {
        FdOperation old;assert(!old.acquire(7));
        assert(fd_install_handle(&process_state,handle(971),7,true)==7);
        assert(!closes[970] && old.get()->node->id==970);
        fd_mark_cloexec(&process_state,7,7);
        auto *closed=fd_detach_matching(&process_state,0,size_t(-1),true);
        assert(closed && (closed->flags&O_CLOEXEC) && !fd_retire_handle(closed));
    }
    assert(closes[970]==1 && closes[971]==1);
    assert(fd_install_handle(&process_state,handle(979),7,true)==7);
    close_hook=[] { assert(!fd_retire_handle(fd_detach_descriptor(&process_state,7))); };
    // Physical close of the replaced handle can close the freshly published
    // FD before install returns. The publisher must use its saved result only.
    assert(fd_install_handle(&process_state,handle(980),7,true)==7);
    assert(closes[979]==1 && closes[980]==1 && !table.head);
}
static void handlers()
{
    for (unsigned operation=0;operation<10;++operation)
    {
        unsigned id=1000+operation;
        assert(fd_install_handle(&process_state,handle(id),7,true)==7);
        observed.clear();close_in_io=true;
        uint8_t bytes[8]{};iovec vectors[]={{bytes,2},{bytes+2,2}};struct stat info;
        uint64_t result;
        switch(operation)
        {
        case 0:result=sys_read(7,bytes,4);break;
        case 1:result=sys_write(7,bytes,4);break;
        case 2:result=sys_pread(7,bytes,4,0);break;
        case 3:result=sys_pwrite(7,bytes,4,0);break;
        case 4:result=sys_readv(7,vectors,2);break;
        case 5:result=sys_writev(7,vectors,2);break;
        case 6:result=sys_ftruncate(7,4);break;
        case 7:result=sys_fsync(7);break;
        default:result=sys_fstat(7,&info);break;
        }
        assert(int64_t(result)>=0 && !observed.empty());
        for(unsigned seen:observed)assert(seen==id);
        assert(closes[id]==1);drain();
    }
}
static void concurrent_close()
{
    assert(fd_install_handle(&process_state,handle(800),7,true)==7);
    std::atomic<bool> entered{false},closed{false};
    std::thread operation([&]{current=&owner;FdOperation pin;assert(!pin.acquire(7));entered=true;
        while(!closed.load())assert(pin.get()->node->id==800);assert(pin.get()->node->id==800);});
    while(!entered.load())std::this_thread::yield();
    assert(!fd_retire_handle(fd_detach_descriptor(&process_state,7)) && !closes[800]);
    assert(fd_install_handle(&process_state,handle(801),7,true)==7);closed=true;operation.join();
    assert(closes[800]==1 && !closes[801]);drain();
}
static void table_detachment_before_pin()
{
    auto *temporary = new lock_queue;
    process_state.file_open = temporary;
    assert(fd_install_handle(&process_state,handle(900),7,true)==7);
    allocation_entered=false;allocation_continue=false;
    std::thread operation([&]{current=&owner;pause_allocation=true;FdOperation pin;assert(pin.acquire(7)==-EBADF);});
    while(!allocation_entered.load())std::this_thread::yield();
    assert(fd_detach_process_table(&process_state)==temporary);
    while(auto *value=fd_detach_first(temporary))fd_retire_handle(value);
    delete temporary;allocation_continue=true;operation.join();
    process_state.file_open=&table;
    assert(closes[900]==1);
}
static void quiescent_process_cleanup()
{
    lock_queue threads;
    lock_node thread_entry{&owner,nullptr,nullptr,0};threads.head=&thread_entry;
    process_state.thread_queue=&threads;
    lock_node process_entry{&process_state,nullptr,nullptr,0};processes.head=&process_entry;
    assert(fd_install_handle(&process_state,handle(950),7,true)==7);
    process_state.status=ZOMBIE;owner.status=DEATH;cpu.current_task=&owner;
    unsigned before_abandons = block_abandons;
    unsigned before_jobs = installer::job_abandons;
    reap_quiesced_file_descriptors();assert(process_state.file_open==&table && !closes[950]);
    assert(block_abandons == before_abandons);
    assert(installer::job_abandons == before_jobs);
    assert(claim_process_collection(&process_state)==2);
    assert(process_state.fd_cleanup_state==4 && claim_process_collection(&process_state)==0);
    process_state.fd_cleanup_state=0;
    cpu.current_task=nullptr;pause_close=true;close_entered=false;close_continue=false;
    std::thread reaper([]{reap_quiesced_file_descriptors();});
    while(!close_entered.load())std::this_thread::yield();
    assert(block_abandons == before_abandons + 1);
    assert(installer::job_abandons == before_jobs + 1);
    assert(process_state.fd_cleanup_state==1 && !claim_process_collection(&process_state));
    close_continue=true;reaper.join();pause_close=false;
    assert(process_state.fd_cleanup_state==3 && !process_state.file_open && closes[950]==1 && collections==1);
    assert(claim_process_collection(&process_state)==0);
    process_state.file_open=&table;process_state.fd_cleanup_state=0;
    reap_quiesced_file_descriptors();
    assert(process_state.fd_cleanup_state==2 && !process_state.file_open);
    assert(claim_process_collection(&process_state)==1 && process_state.fd_cleanup_state==3);
    process_state.file_open=&table;process_state.fd_cleanup_state=0;process_state.status=DEATH;
    reap_quiesced_file_descriptors();
    assert(process_state.fd_cleanup_state==3 && collections==2);
    process_state.file_open=&table;process_state.status=RUNNING;owner.status=RUNNING;
    process_state.fd_cleanup_state=0;process_state.thread_queue=nullptr;processes.head=nullptr;
}
static void pipe_creation_unwind()
{
    int fds[2];
    for(int failed=0;failed<6;++failed)
    {
        unsigned first=next_pipe;
        allocation_fail=failed;
        assert(int64_t(sys_pipe2(fds,0))==-ENOMEM);
        allocation_fail=-1;
        assert(!table.head && closes[first]==1 && closes[first+1]==1);
    }
    unsigned first=next_pipe;
    assert(!sys_pipe2(fds,O_CLOEXEC) && table.size==2);
    drain();assert(closes[first]==1 && closes[first+1]==1);
    first=next_pipe;copy_fault=true;reuse_on_copy=true;
    assert(int64_t(sys_pipe2(fds,0))==-EFAULT);
    copy_fault=false;
    assert(closes[first]==1 && closes[first+1]==1 && !closes[1200] && table.size==1);
    drain();assert(closes[1200]==1);
}
static void close_and_duplicate_handlers()
{
    assert(int64_t(sys_close(99))==-EBADF);
    assert(fd_install_handle(&process_state,handle(1300),7,true)==7);
    close_error=-EIO;assert(int64_t(sys_close(7))==-EIO);close_error=0;
    assert(closes[1300]==1);
    assert(fd_install_handle(&process_state,handle(1301),7,true)==7);
    assert(fd_install_handle(&process_state,handle(1302),8,true)==8);
    {
        FdOperation old;assert(!old.acquire(8));
        assert(sys_dup2(7,8)==8 && !closes[1302] && old.get()->node->id==1302);
        assert(sys_dup2(7,7)==7 && int64_t(sys_dup2(99,99))==-EBADF);
    }
    assert(closes[1302]==1);
    assert(sys_dup3(7,9,O_CLOEXEC)==9);
    {
        FdOperation created;assert(!created.acquire(9) && (created.get()->flags&O_CLOEXEC));
    }
    assert(sys_dup(7)==0);
    assert(!sys_close_range(7,9,CLOSE_RANGE_CLOEXEC));
    while(auto *value=fd_detach_matching(&process_state,0,size_t(-1),true))fd_retire_handle(value);
    assert(table.size==1);
    assert(!sys_close_range(0,99,0) && !table.head && closes[1301]==4);
}
static void append_process(lock_queue &queue,pcb_t process,size_t index)
{
    auto *entry=static_cast<lock_node *>(checked_malloc(sizeof(lock_node)));
    *entry={process,nullptr,queue.tail,index};
    if(queue.tail)queue.tail->next=entry;else queue.head=entry;
    queue.tail=entry;if(!queue.rr_cursor)queue.rr_cursor=entry;++queue.size;
}
static void exclusive_waiters_and_abandoned_claims()
{
    lock_queue children;
    process_state.child_pcb=&children;
    auto *child=new process{nullptr};child->pid=222;child->status=ZOMBIE;
    child->parent_task=&process_state;
    append_process(children,child,0);append_process(processes,child,0);
    // The parent can observe a zombie before its descriptors have been drained.
    process_state.linux_abi = true;
    assert(!wait4_find_zombie_child(&process_state, 222) && wait4_has_child(&process_state, 222));
    reap_quiesced_file_descriptors();
    assert(child->fd_cleanup_state == 2 && child_notifications == 1);
    process_state.linux_abi = false;
    task first{&process_state};
    pause_copy=true;copy_fault=true;copy_entered=false;copy_continue=false;
    std::atomic<int64_t> result{0};
    std::thread waiter([&]{current=&first;auto *selected=wait4_find_zombie_child(&process_state,222);
        assert(selected==child);int status;result=int64_t(wait4_reap_child(&process_state,selected,&status));});
    while(!copy_entered.load())std::this_thread::yield();
    assert(!wait4_find_zombie_child(&process_state,222) && wait4_has_child(&process_state,222));
    assert(!detach_process_child(child) && child->wait_owner==&first);
    copy_continue=true;waiter.join();pause_copy=false;copy_fault=false;
    assert(result==-EFAULT && child->status==ZOMBIE && !child->wait_owner);
    auto *abandoned=new task{&process_state};current=abandoned;
    assert(wait4_find_zombie_child(&process_state,222)==child);
    abandoned->status=DEATH;current=&owner;cpu.current_task=abandoned;
    process_reap_wait_claims();assert(child->wait_owner==abandoned && child->status==WAIT);
    cpu.current_task=nullptr;process_reap_wait_claims();
    assert(!child->wait_owner && child->status==ZOMBIE);delete abandoned;
    process_reap_wait_claims(); // No dangling pointer to the freed waiter.
    assert(wait4_find_zombie_child(&process_state,222)==child);
    actual_collection=true;int status;
    assert(wait4_reap_child(&process_state,child,&status)==222);
    actual_collection=false;
    assert(!wait4_has_child(&process_state,222) && !children.head && !processes.head);
    process_state.child_pcb=nullptr;
}
static void collection_reparents_existing_nodes()
{
    lock_queue children,grandchildren;
    process_state.child_pcb=&children;
    auto *child=new process{nullptr};child->pid=333;child->status=ZOMBIE;
    child->parent_task=&process_state;child->child_pcb=&grandchildren;
    auto *grandchild=new process{nullptr};grandchild->pid=334;grandchild->status=ZOMBIE;
    grandchild->parent_task=child;
    append_process(children,child,0);append_process(grandchildren,grandchild,0);
    append_process(processes,child,0);append_process(processes,grandchild,1);
    // Exercise direct collection with an already drained child.
    child->fd_cleanup_state = 2;
    assert(wait4_find_zombie_child(&process_state,333)==child);
    actual_collection=true;int status;
    assert(wait4_reap_child(&process_state,child,&status)==333);
    assert(grandchild->parent_task==kernel_group && grandchild->status==DEATH && adopted_children.size==1);
    assert(!grandchildren.head && processes.head->data==grandchild);
    process_complete_wait(grandchild);actual_collection=false;
    assert(!adopted_children.head && !processes.head && !children.head);
    process_state.child_pcb=nullptr;
}
static void two_file_operations_keep_both_original_handles()
{
    for(unsigned which=0;which<2;++which)
    {
        unsigned source=1400+which*2,destination=source+1;
        assert(fd_install_handle(&process_state,handle(source),7,true)==7);
        assert(fd_install_handle(&process_state,handle(destination),8,true)==8);
        close_in_io=close_both_in_io=true;observed.clear();
        uint64_t result=which?sys_sendfile(8,7,nullptr,4):sys_copy_file_range(7,nullptr,8,nullptr,4,0);
        assert(result==4 && observed.size()==2 && observed[0]==source && observed[1]==destination);
        assert(closes[source]==1 && closes[destination]==1);drain();
    }
    assert(fd_install_handle(&process_state,handle(1410),7,true)==7);
    assert(sys_lseek(7,5,SEEK_SET)==5 && !sys_flock(7,1) && !sys_fadvise64(7,0,0,0));
    close_in_io=true;statfs info;assert(!sys_fstatfs(7,&info) && closes[1410]==1);drain();
}

static void terminal_stderr_does_not_wait_for_serial()
{
    assert(fd_install_handle(&process_state, handle(1500), 1, true) == 1);
    assert(fd_install_handle(&process_state, handle(1501), 2, true) == 2);
    process_state.linux_abi = true;
    serial_stalled = true;
    uint8_t byte = 'x';
    for (unsigned i = 0; i < 1024; ++i)
        assert(sys_write(2, &byte, 1) == 1);
    assert(sys_write(1, &byte, 1) == 1 && mirrored_writes == 0);
    assert(observed.back() == 1500);
    serial_stalled = false;
    trace_stdio = true;
    assert(sys_write(1, &byte, 1) == 1 && sys_write(2, &byte, 1) == 1);
    assert(mirrored_writes == 2); // Package-manager tracing remains available.
    trace_stdio = false;
    process_state.linux_abi = false;
    drain();
    assert(closes[1500] == 1 && closes[1501] == 1);
}
static void shared_positions_and_flags()
{
    static_assert(sizeof(fd_file_handle) == 32 && offsetof(fd_file_handle, flags) == 24, "FD ABI changed");
    auto *original = handle(3000);
    assert(fd_install_handle(&process_state, original, 7, true) == 7);
    uint8_t bytes[8]{};
    assert(sys_write(7, bytes, 2) == 2);
    assert(sys_dup2(7, 8) == 8 && sys_dup3(7, 9, O_CLOEXEC) == 9);
    assert(sys_fcntl(7, F_DUPFD, 12) == 12 && sys_fcntl(7, F_DUPFD_CLOEXEC, 13) == 13);
    assert(sys_write(8, bytes, 3) == 3 && sys_lseek(7, 0, SEEK_CUR) == 5);
    assert(sys_lseek(9, 1, SEEK_SET) == 1 && sys_lseek(12, 0, SEEK_CUR) == 1);
    assert(sys_read(13, bytes, 2) == 2 && sys_lseek(8, 0, SEEK_CUR) == 3);
    iovec vectors[] = {{bytes, 2}, {bytes + 2, 2}};
    assert(sys_writev(12, vectors, 2) == 4 && sys_lseek(7, 0, SEEK_CUR) == 7);
    assert(sys_pread(8, bytes, 2, 30) == 2 && sys_pwrite(9, bytes, 2, 40) == 2);
    assert(sys_lseek(13, 0, SEEK_CUR) == 7);
    assert(!sys_fcntl(8, F_SETFL, O_NONBLOCK));
    assert((sys_fcntl(7, F_GETFL, 0) & (O_NONBLOCK | O_CLOEXEC)) == O_NONBLOCK);
    assert(sys_fcntl(9, F_GETFD, 0) == FD_CLOEXEC && sys_fcntl(7, F_GETFD, 0) == 0);
    assert(!sys_fcntl(8, F_SETFD, FD_CLOEXEC) && sys_fcntl(7, F_GETFD, 0) == 0);
    auto *independent = static_cast<fd_file_handle *>(checked_malloc(sizeof(fd_file_handle)));
    *independent = {original->node, 0, 15, O_RDWR};
    ++independent->node->refs;
    assert(fd_install_handle(&process_state, independent, 15, true) == 15);
    assert(sys_lseek(15, 0, SEEK_CUR) == 0 && !(sys_fcntl(15, F_GETFL, 0) & O_NONBLOCK));
    assert(!sys_close(7) && sys_write(8, bytes, 1) == 1 && sys_lseek(9, 0, SEEK_CUR) == 8);
    drain();
}

static void fork_table_snapshot_and_oom()
{
    assert(fd_install_handle(&process_state, handle(3010), 7, true) == 7);
    assert(sys_dup2(7, 12) == 12);
    assert(fd_install_handle(&process_state, handle(3011), 15, true) == 15);
    assert(sys_fcntl(15, F_GETFL, 0) == O_RDWR);
    assert(!sys_fcntl(12, F_SETFD, FD_CLOEXEC));
    bool copied = false;
    for (int fail = 0; fail < 64 && !copied; ++fail)
    {
        int before = allocations.load();
        lock_queue *copy = nullptr;
        allocation_fail = fail;
        int error = fd_clone_file_table(&process_state, &copy);
        allocation_fail = -1;
        if (error) assert(error == -ENOMEM && !copy);
        else
        {
            copied = true;
            process child{copy}; task child_task{&child};
            current = &child_task;
            uint8_t byte = 'x';
            assert(sys_write(7, &byte, 1) == 1);
            assert(sys_fcntl(12, F_GETFD, 0) == FD_CLOEXEC);
            assert(!sys_fcntl(12, F_SETFD, 0));
            assert(!sys_fcntl(7, F_SETFL, O_NONBLOCK));
            current = &owner;
            assert(sys_lseek(7, 0, SEEK_CUR) == 1 && sys_lseek(12, 0, SEEK_CUR) == 1);
            assert(sys_fcntl(12, F_GETFD, 0) == FD_CLOEXEC);
            assert(sys_fcntl(7, F_GETFL, 0) & O_NONBLOCK);
            assert(sys_lseek(15, 0, SEEK_CUR) == 0);
            fd_discard_file_table(copy);
        }
        assert(allocations == before);
    }
    assert(copied);
    drain();
}

static void concurrent_positions_and_pairs()
{
    assert(fd_install_handle(&process_state, handle(3020), 7, true) == 7);
    assert(sys_dup2(7, 8) == 8);
    observed.clear();
    std::vector<std::thread> workers;
    for (unsigned worker = 0; worker < 4; ++worker)
        workers.emplace_back([worker] {
            task local{&process_state}; current = &local;
            uint8_t byte = 'x';
            for (unsigned index = 0; index < 200; ++index) assert(sys_write(7 + worker % 2, &byte, 1) == 1);
        });
    for (auto &worker : workers) worker.join();
    assert(sys_lseek(7, 0, SEEK_CUR) == 800 && sys_lseek(8, 0, SEEK_CUR) == 800);
    assert(sys_lseek(7, 1, SEEK_SET) == 1);
    uint64_t input = 40, output = 60;
    assert(sys_copy_file_range(7, &input, 8, nullptr, 3, 0) == 3 && input == 43);
    assert(sys_lseek(7, 0, SEEK_CUR) == 4);
    assert(sys_copy_file_range(7, nullptr, 8, &output, 3, 0) == 3 && output == 63);
    assert(sys_lseek(8, 0, SEEK_CUR) == 7);
    assert(fd_install_handle(&process_state, handle(3021), 9, true) == 9);
    { FdOperation pin; assert(!pin.acquire(7)); pin.get()->node->size = 8192; }
    { FdOperation pin; assert(!pin.acquire(9)); pin.get()->node->size = 8192; }
    workers.clear();
    for (unsigned worker = 0; worker < 2; ++worker)
        workers.emplace_back([worker] {
            task local{&process_state}; current = &local;
            for (unsigned index = 0; index < 100; ++index)
                assert(sys_copy_file_range(worker ? 9 : 7, nullptr, worker ? 7 : 9, nullptr, 1, 0) == 1);
        });
    for (auto &worker : workers) worker.join();
    assert(sys_lseek(7, 0, SEEK_CUR) == 207 && sys_lseek(9, 0, SEEK_CUR) == 200);
    assert(sys_lseek(7, 0, SEEK_SET) == 0 && sys_lseek(9, 0, SEEK_SET) == 0);
    writes_before_error = 1;
    assert(sys_copy_file_range(7, nullptr, 9, nullptr, 6000, 0) == SENDFILE_BUF_SIZE);
    writes_before_error = -1;
    assert(sys_lseek(7, 0, SEEK_CUR) == SENDFILE_BUF_SIZE);
    assert(sys_lseek(9, 0, SEEK_CUR) == SENDFILE_BUF_SIZE);
    drain();
}

static void fork_snapshot_survives_close_and_reuse()
{
    assert(fd_install_handle(&process_state, handle(3040), 7, true) == 7 && sys_dup2(7, 8) == 8);
    lock_queue *copy = nullptr;
    duplicate_entered = false; duplicate_continue = false; pause_duplicate = true;
    std::thread forker([&] {
        task local{&process_state}; current = &local;
        assert(!fd_clone_file_table(&process_state, &copy));
    });
    while (!duplicate_entered.load()) std::this_thread::yield();
    assert(!sys_close(7) && fd_install_handle(&process_state, handle(3041), 7, true) == 7);
    duplicate_continue = true;
    forker.join();
    process child{copy}; task child_task{&child}; current = &child_task;
    { FdOperation pin; assert(!pin.acquire(7) && pin.get()->node->id == 3040); }
    uint8_t byte = 'x'; assert(sys_write(7, &byte, 1) == 1);
    current = &owner;
    assert(sys_lseek(8, 0, SEEK_CUR) == 1 && sys_lseek(7, 0, SEEK_CUR) == 0);
    fd_discard_file_table(copy);
    drain();
}

static void abandoned_position_owner()
{
    assert(fd_install_handle(&process_state, handle(3030), 7, true) == 7 && sys_dup2(7, 8) == 8);
    int error;
    FdOperationRecord *record = fd_operation_acquire(7, error);
    assert(record && !error && !fd_position_begin(record, nullptr, true, true));
    fd_operation_handle(record)->offset = 99;
    owner.status = DEATH; cpu.current_task = &owner;
    assert(!fd_operation_thread_exit(&owner));
    cpu.current_task = nullptr;
    assert(fd_operation_thread_exit(&owner));
    owner.status = RUNNING;
    assert(int64_t(sys_lseek(8, 0, SEEK_CUR)) == -EIO);
    drain();
    assert(fd_install_handle(&process_state, handle(3031), 7, true) == 7);
    assert(fd_install_handle(&process_state, handle(3032), 8, true) == 8);
    FdOperationRecord *first = fd_operation_acquire(7, error);
    FdOperationRecord *second = fd_operation_acquire(8, error);
    assert(first && second && !error && !fd_position_begin(first, second, true, true));
    assert(!fd_retire_handle(fd_detach_descriptor(&process_state, 7)));
    assert(!fd_retire_handle(fd_detach_descriptor(&process_state, 8)));
    // Cleanup can reach the second ticket first. Its description must remain
    // alive through the first ticket's pair lease, without reading a freed FD.
    fd_operation_release(second);
    owner.status = DEATH;
    assert(fd_operation_thread_exit(&owner));
    owner.status = RUNNING;
}

static void exiting_waiter_abandons_position_wait()
{
    for (unsigned exit_case = 0; exit_case < 3; ++exit_case)
    {
        assert(fd_install_handle(&process_state, handle(3050 + exit_case), 7, true) == 7);
        assert(sys_dup2(7, 8) == 8);
        FdOperation holder;
        assert(!holder.acquire(7));
        FdPositionScope held_position;
        assert(!held_position.acquire(holder));

        task waiter{&process_state};
        std::atomic<int> result{0};
        pause_scheduler_yield = true;
        scheduler_yield_entered = false;
        scheduler_yield_continue = false;
        std::thread waiting_thread([&] {
            current = &waiter;
            FdOperation operation;
            assert(!operation.acquire(8));
            FdPositionScope position;
            result = position.acquire(operation);
        });

        while (!scheduler_yield_entered.load()) std::this_thread::yield();
        if (exit_case == 0)
            __atomic_store_n(&waiter.status, DEATH, __ATOMIC_RELEASE);
        else if (exit_case == 1)
            __atomic_store_n(&waiter.status, OUT, __ATOMIC_RELEASE);
        else
            __atomic_store_n(&waiter.kernel_exit_pending, true, __ATOMIC_RELEASE);
        scheduler_yield_continue = true;
        waiting_thread.join();
        pause_scheduler_yield = false;
        assert(result == -EINTR);

        current = &owner;
        drain();
    }
}

int main()
{
    kernel_process.child_pcb=&adopted_children;kernel_process.pid=0;
    current=&owner;simple_lifetimes();watch_alias_lifetime();epoll_wait_subscriptions();
    abandoned_owner();replacement_and_cloexec();
    handlers();concurrent_close();
    table_detachment_before_pin();quiescent_process_cleanup();
    pipe_creation_unwind();
    close_and_duplicate_handlers();
    exclusive_waiters_and_abandoned_claims();collection_reparents_existing_nodes();
    two_file_operations_keep_both_original_handles();
    terminal_stderr_does_not_wait_for_serial();
    shared_positions_and_flags();fork_table_snapshot_and_oom();concurrent_positions_and_pairs();
    fork_snapshot_survives_close_and_reuse();abandoned_position_owner();
    exiting_waiter_abandons_position_wait();
    assert(!allocations && !locks);puts("FD operation lifetimes: IO close/reuse, vector identity, endpoint accounting, OOM and quiescent task cleanup passed");
}
