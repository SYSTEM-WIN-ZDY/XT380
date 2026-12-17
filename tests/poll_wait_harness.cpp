#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <poll.h>
#include "fd_types.inc"

static constexpr uint64_t millisecond = 1000000ULL;
static constexpr size_t USER_POLL_MAX = 1024;
static uint64_t now;
static unsigned pins, yields, sleeps, polls, copies, allocations, waits;
static uint32_t wait_mask;
static uint64_t wait_deadline;
static bool irq, pending_signal, pending_exit, ready, valid, spurious, notify, raced;
static int acquisition_error;
enum class Action { None, Ready, Signal, Exit, Close };
static Action after_sleep;
static uint64_t callback_cost;
static void empty() {}
struct Callback { void *poll; };
using vfs_callback_t = Callback *;
static void custom_poll() {}
static Callback callback{reinterpret_cast<void *>(custom_poll)};
vfs_callback_t fs_callbacks[256];
struct Node { unsigned fsid, type; } node{1, file_none}, ordinary{1, file_none};
using vfs_node_t = Node *;
struct fd_file_handle { Node *node; } handle{&node}, other{&ordinary};
struct Task {} task;
static Task *get_current_task() { return &task; }
static bool signals_pending_quick(Task *value) { assert(value == &task); return pending_signal || pending_exit; }
static uint64_t bootNanoTime() { return now; }
int pipefs_id = 1;
static bool eventfd_is_node(Node *value) { return notify && value->type == file_none; }
static bool inotify_is_node(Node *) { return false; }
static bool socket_poll_notifications_supported(Node *) { return false; }
static bool gfx_render_is_file(Node *) { return false; }
static bool gfx_prime_is_file(Node *) { return false; }
static bool scheduler_is_enabled() { return irq; }
#include "poll_state.inc"
static void futex_notify_kernel(uint32_t *word)
{
    assert(word == &readiness_generation);
    ++*word;
}
static void futex_notify_kernel_masked(uint32_t *word, uint32_t mask, bool handoff)
{
    assert(mask == 1U && handoff);
    futex_notify_kernel(word);
}
static int futex_wait_kernel_masked(uint32_t *word, uint32_t observed, uint64_t deadline, uint32_t mask)
{
    assert(!pins && irq && word == &readiness_generation && observed == 37);
    assert(++waits < 20);
    wait_mask = mask;
    wait_deadline = deadline;
    if (raced)
    {
        ++readiness_generation;
        ready = true;
        return -EAGAIN;
    }
    return -ENOMEM;
}
static uint32_t poll_to_epoll_comp(uint32_t value) { return value; }
static uint32_t epoll_to_poll_comp(uint32_t value) { return value; }
static int vfs_poll(Node *value, uint32_t events)
{
    assert((value == &node || value == &ordinary) && pins == 1 && events == POLLIN);
    ++polls;
    now += callback_cost;
    return ready ? POLLIN : 0;
}
static int epoll_poll_node(Node *value, uint32_t events, uint32_t *revents, bool *notifying)
{
    assert(value == &node && (value->type & file_epoll) && notifying);
    *revents = vfs_poll(value, events);
    return 0;
}
class FdOperation
{
    fd_file_handle *acquired = nullptr;
public:
    int acquire(int fd)
    {
        assert(!pins);
        if (acquisition_error) return acquisition_error;
        if ((fd != 7 && fd != 8) || !valid) return -EBADF;
        acquired = fd == 7 ? &handle : &other;
        ++pins;
        return 0;
    }
    fd_file_handle *get() { return acquired; }
    ~FdOperation() { if (acquired) { assert(pins == 1); --pins; } }
};
[[maybe_unused]] static void scheduler_yield()
{
    assert(!pins && irq);
    ++yields;
    now += millisecond;
    assert(yields < 10);
}
[[maybe_unused]] static void scheduler_sleep_ns(uint64_t duration)
{
    assert(!pins && irq && duration && duration <= millisecond);
    ++sleeps;
    if (spurious) spurious = false;
    else now += duration;
    if (after_sleep == Action::Ready) ready = true;
    if (after_sleep == Action::Signal) pending_signal = true;
    if (after_sleep == Action::Exit) pending_exit = true;
    if (after_sleep == Action::Close) valid = false;
    assert(sleeps < 20);
}
#define open_interrupt (irq = true)
#define close_interrupt (irq = false)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define SYSCALL_FAULT_(error) ((uint64_t)-(error))
#include "poll_waiter.inc"
#include "poll_production.inc"

struct page_directory_t {} directory;
static page_directory_t *current_user_pagedir() { return &directory; }
static bool checked_mul_size(size_t first, size_t second, size_t *value)
{
    if (second && first > SIZE_MAX / second) return false;
    *value = first * second;
    return true;
}
static bool copy_from_user_pagedir(page_directory_t *value, void *out, const void *in, size_t size)
{
    assert(value == &directory);
    ++copies;
    memcpy(out, in, size);
    return true;
}
static bool copy_to_user_pagedir(page_directory_t *value, void *out, const void *in, size_t size)
{
    return copy_from_user_pagedir(value, out, in, size);
}
static void *tracked_malloc(size_t size) { ++allocations; return malloc(size); }
#define malloc tracked_malloc
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#include "poll_syscall.inc"
#undef malloc

static void reset()
{
    now = 19 * millisecond;
    pins = yields = sleeps = polls = copies = allocations = waits = 0;
    readiness_generation = 37;
    wait_mask = wait_deadline = 0;
    node.type = file_none;
    irq = valid = notify = true;
    pending_signal = pending_exit = ready = spurious = raced = false;
    after_sleep = Action::None;
    acquisition_error = 0;
    callback_cost = 0;
    callback.poll = reinterpret_cast<void *>(custom_poll);
    fs_callbacks[1] = &callback;
}

int main()
{
    pollfd fd{7, POLLIN, 0};
    reset(); poll_notify_pipe_readiness();
    assert(poll_readiness_snapshot() == 38);
    poll_notify_readiness();
    assert(poll_readiness_snapshot() == 39);
    reset();
    assert(poll_kernel_fds(&fd, 1, 0) == 0);
    assert(!yields && !sleeps && now == 19 * millisecond && !irq && !fd.revents);
    reset(); ready = true;
    assert(poll_kernel_fds(&fd, 1, 20) == 1 && fd.revents == POLLIN);
    assert(!yields && !sleeps && !pins);
    reset();
    assert(poll_kernel_fds(&fd, 1, 3) == 0);
    assert(sleeps == 3 && !yields && now == 22 * millisecond && !pins && !irq);
    assert(waits == 3 && wait_mask == 2U && wait_deadline == 22 * millisecond);
    reset(); notify = false;
    assert(poll_kernel_fds(&fd, 1, 3) == 0 && !waits && sleeps == 3 && now == 22 * millisecond);
    for (unsigned type : {file_none, file_pipe, file_epoll})
    {
        // A subsequent ordinary descriptor must not undo pipe interest.
        reset(); node.type = type; raced = true;
        pollfd mixed[] = {{7, POLLIN, 0}, {8, POLLIN, 0}};
        assert(sys_poll(mixed, 2, 5) == 2 && mixed[0].revents == POLLIN && mixed[1].revents == POLLIN);
        assert(waits == 1 && wait_mask == (type == file_none ? 2U : ~0U) && wait_deadline == 24 * millisecond);
        assert(!sleeps && !pins && !irq && polls == 4);
    }
    reset(); callback_cost = 4 * millisecond;
    assert(poll_kernel_fds(&fd, 1, 3) == 0 && !sleeps && !yields);
    reset(); after_sleep = Action::Ready;
    assert(poll_kernel_fds(&fd, 1, 1) == 1 && sleeps == 1 && fd.revents == POLLIN);
    reset(); after_sleep = Action::Signal;
    assert(int64_t(poll_kernel_fds(&fd, 1, size_t(-1))) == -EINTR && sleeps == 1 && !pins);
    reset(); after_sleep = Action::Exit;
    assert(int64_t(poll_kernel_fds(&fd, 1, size_t(-1))) == -EINTR && sleeps == 1 && !pins);
    reset(); ready = pending_signal = true;
    assert(poll_kernel_fds(&fd, 1, 10) == 1 && !sleeps);
    reset(); spurious = true;
    assert(poll_kernel_fds(&fd, 1, 3) == 0 && sleeps == 4 && now == 22 * millisecond);
    reset(); after_sleep = Action::Close;
    assert(poll_kernel_fds(&fd, 1, 4) == 1 && fd.revents == POLLNVAL && sleeps == 1);
    reset(); callback.poll = reinterpret_cast<void *>(empty);
    assert(poll_kernel_fds(&fd, 1, 4) == 1 && fd.revents == POLLIN && !polls && !sleeps);
    reset(); acquisition_error = -ENOMEM;
    assert(int64_t(poll_kernel_fds(&fd, 1, 4)) == -ENOMEM && !pins && !sleeps);
    reset();
    pollfd ignored{-1, POLLIN, 123};
    assert(poll_kernel_fds(&ignored, 1, 0) == 0 && ignored.revents == 0 && !polls && !sleeps);
    reset();
    assert(sys_poll(nullptr, 0, 3) == 0 && sleeps == 3 && !copies && !allocations);
    assert(waits == 3 && wait_mask == 2U);
    reset(); after_sleep = Action::Signal;
    assert(int64_t(sys_poll(nullptr, 0, size_t(-2))) == -EINTR && sleeps == 1);
    reset();
    assert(sys_poll(nullptr, 1, 3) == uint64_t(-EINVAL));
    reset(); ready = true;
    assert(sys_poll(&fd, 1, 3) == 1 && copies == 2 && allocations == 1 && fd.revents == POLLIN);
    assert(!pins);
    puts("poll: nonblocking return, bounded idle sleeps, deadline readiness, EINTR, FD reuse and zero-FD waits PASS");
}
