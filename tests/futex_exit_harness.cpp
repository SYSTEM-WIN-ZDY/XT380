// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <stdexcept>

enum TaskStatus { RUNNING, START, WAIT, DEATH, OUT };
struct thread_control_block { TaskStatus status; bool kernel_exit_pending; uint64_t signal, blocked; } task, peer;
struct page_directory_t {} directory;
#include <task/futex.h>
static tcb_t active_task = &task;
struct spin_t { bool locked; };
static unsigned spin_depth, allocations, waits, yields, wakes;
static unsigned reschedules;
static bool memory_locked, mapped = true, enabled = true;
static uint64_t now = 100;
static std::function<void(const uint32_t *)> on_wait;
static unsigned protected_operations;
static bool fail_allocation;
struct KernelOperationScope
{
    KernelOperationScope() { assert(!spin_depth); ++protected_operations; }
    ~KernelOperationScope() { assert(!spin_depth); --protected_operations; }
};

void spin_lock(spin_t *lock) { assert(!lock->locked); lock->locked = true; ++spin_depth; }
void spin_unlock(spin_t *lock) { assert(lock->locked); lock->locked = false; --spin_depth; }
void mm_op_lock_acquire() { assert(!memory_locked && !spin_depth); memory_locked = true; }
void mm_op_lock_release() { assert(memory_locked && !spin_depth); memory_locked = false; }
bool user_range_mapped(page_directory_t *, void *, size_t) { assert(memory_locked); return mapped; }
uint64_t translate_address(page_directory_t *, uint64_t address) { assert(memory_locked); return address; }
void *phys_to_virt(uint64_t address) { return reinterpret_cast<void *>(address); }
bool scheduler_is_enabled() { return enabled; }
tcb_t get_current_task() { return active_task; }
using sighandler_t = void (*)(int);
#define SIG_DFL nullptr
#define SIG_IGN reinterpret_cast<sighandler_t>(1)
static constexpr int MINSIG = 1, SIGNAL_INTERNAL_IGN = 1;
static int signal_internal_decisions[2] = {};
static int last_signal(tcb_t) { return 1; }
static uint64_t signal_bit(tcb_t, int) { return 1; }
static sighandler_t handler_for(tcb_t, int) { return SIG_DFL; }
static bool pid_init_ignores_default(tcb_t, int) { return false; }
#include "signal_production.inc"
uint64_t bootNanoTime() { return now; }
void scheduler_yield() { assert(!spin_depth && !memory_locked && !allocations); ++yields; }
int scheduler_wake_task_cpu(tcb_t target)
{
    assert(spin_depth == 1 && target == active_task);
    ++wakes;
    if (target->status != WAIT) return -1;
    target->status = START;
    return 2;
}
void scheduler_wake_task(tcb_t target) { scheduler_wake_task_cpu(target); }
void scheduler_request_reschedule(unsigned cpu) { assert(!spin_depth && cpu == 2); ++reschedules; }
void scheduler_wait_event(const uint32_t *event, uint64_t)
{
    assert(!spin_depth && !memory_locked);
    // A real scheduler declines WAIT publication once group exit marks the
    // task terminal. Bound that immediate return so the old loop fails fast.
    if (++waits > 2) throw std::runtime_error("terminal futex kept waiting");
    on_wait(event);
}
void *tracked_calloc(size_t count, size_t size)
{
    assert(!spin_depth && !memory_locked);
    if (fail_allocation) return nullptr;
    void *result = std::calloc(count, size);
    if (result) ++allocations;
    return result;
}
void tracked_free(void *address)
{
    assert(!spin_depth && !memory_locked && allocations);
    --allocations;
    std::free(address);
}

#define calloc tracked_calloc
#define free tracked_free
#include "FUTEX_PRODUCTION_SOURCE"
#undef calloc
#undef free

static void reset()
{
    assert(!allocations && !spin_depth && !memory_locked && !protected_operations);
    assert(active_task == &task);
    for (auto &bucket : buckets) assert(!bucket.head && !bucket.lock.locked);
    task.status = RUNNING;
    waits = yields = wakes = reschedules = 0;
    mapped = enabled = true;
    fail_allocation = false;
    task.signal = task.blocked = 0;
    task.kernel_exit_pending = false;
    now = 100;
}

static void masked_kernel_waits()
{
    reset();
    uint32_t generation = ~0U;
    assert(futex_wait_kernel_masked(&generation, generation, ~0ULL, 0) == -EINVAL);
    futex_notify_kernel_masked(&generation, 2, true);
    assert(!generation && !wakes && !reschedules);
    // An unrelated notification still invalidates a pre-publication snapshot.
    assert(futex_wait_kernel_masked(&generation, ~0U, ~0ULL, 1) == -EAGAIN && !waits);

    reset();
    // Nest the production waits to keep two distinct tasks published on the
    // same word. Only the second mask overlaps the targeted notification.
    const uint32_t *first_event = nullptr;
    on_wait = [&](const uint32_t *event) {
        assert(!*event);
        if (active_task == &task)
        {
            first_event = event;
            task.status = WAIT;
            active_task = &peer;
            assert(futex_wait_kernel_masked(&generation, 0, ~0ULL, 0xc) == 0);
            active_task = &task;
            assert(protected_operations == 1 && allocations == 1 && !*event && task.status == WAIT);
            futex_notify_kernel(&generation);
            assert(generation == 4 && *event == 1 && task.status == START && wakes == 2 && reschedules == 1);
            return;
        }
        assert(protected_operations == 2 && allocations == 2 && first_event && first_event != event);
        peer.status = WAIT;
        futex_notify_kernel_masked(&generation, 0, true);
        assert(generation == 1 && !*event && !*first_event && !wakes && !reschedules);
        futex_notify_kernel_masked(&generation, 2, true);
        assert(generation == 2 && !*event && !*first_event && !wakes && !reschedules);
        futex_notify_kernel_masked(&generation, 0x14, true);
        assert(generation == 3 && *event == 1 && !*first_event && peer.status == START);
        assert(task.status == WAIT && wakes == 1 && reschedules == 1);
    };
    assert(futex_wait_kernel_masked(&generation, 0, ~0ULL, 0x80000001U) == 0 && waits == 2);

    reset();
    // A spurious return after a nonmatching increment must keep the waiter
    // registered. The legacy wait accepts even the top bit without an IPI.
    on_wait = [&](const uint32_t *event) {
        assert(!*event);
        task.status = WAIT;
        if (waits == 1)
        {
            futex_notify_kernel_masked(&generation, 0, true);
            assert(generation == 5 && !*event && !wakes && !reschedules);
            task.status = RUNNING;
            return;
        }
        futex_notify_kernel_masked(&generation, 0x80000000U, false);
        assert(generation == 6 && *event == 1 && task.status == START && wakes == 1 && !reschedules);
    };
    assert(futex_wait_kernel(&generation, 4, ~0ULL) == 0 && waits == 2);
    reset();
}

int main()
{
    masked_kernel_waits();
    uint32_t value = 0;
    for (TaskStatus terminal : {DEATH, OUT})
    {
        reset();
        on_wait = [&](const uint32_t *) { task.status = terminal; };
        assert(futex_wait_user(&directory, &value, 0, true, ~0U, ~0ULL) == -EINTR);
        assert(waits == 1 && !yields && !allocations);
    }
    reset();
    task.status = DEATH;
    assert(futex_wait_user(&directory, &value, 0, true, ~0U, ~0ULL) == -EINTR);
    assert(!waits && !yields && !allocations);

    reset();
    on_wait = [&](const uint32_t *) {
        assert(futex_wake_user(&directory, &value, true, 1, 2) == 0);
        assert(futex_wake_user(&directory, &value, true, 1, 1) == 1);
    };
    assert(futex_wait_user(&directory, &value, 0, true, 1, ~0ULL) == 0);
    assert(waits == 1 && wakes == 1 && !yields);

    reset();
    on_wait = [&](const uint32_t *) { task.signal = 1; };
    assert(futex_wait_user(&directory, &value, 0, true, ~0U, ~0ULL) == -EINTR);
    reset();
    on_wait = [&](const uint32_t *) { task.kernel_exit_pending = true; };
    assert(futex_wait_user(&directory, &value, 0, true, ~0U, ~0ULL) == -EINTR);
    assert(task.status == RUNNING && waits == 1 && !allocations); // Boundary may now drop the protected pin.
    reset();
    assert(futex_wait_user(&directory, &value, 0, true, ~0U, 99) == -ETIMEDOUT);
    assert(!waits);
    reset();
    assert(futex_wait_user(&directory, &value, 1, true, ~0U, ~0ULL) == -EAGAIN);
    reset();
    mapped = false;
    assert(futex_wait_user(&directory, &value, 0, true, ~0U, ~0ULL) == -EFAULT);
    reset();
    enabled = false;
    assert(futex_wait_user(&directory, &value, 0, true, ~0U, ~0ULL) == -EWOULDBLOCK);
    reset();
    // Notification before registration cannot enter WAIT; wrap preserves the
    // compare contract. A kernel key must not alias the same user-shared word.
    value = ~0U;
    futex_notify_kernel(&value);
    assert(value == 0 && futex_wait_kernel(&value, ~0U, ~0ULL) == -EAGAIN && !waits);
    on_wait = [&](const uint32_t *event) {
        assert(protected_operations == 1 && !*event);
        assert(futex_wake_user(&directory, &value, false, 1, ~0U) == 0);
        futex_notify_kernel(&value); // Published, but scheduler has not yet set WAIT.
        assert(*event == 1);
    };
    assert(futex_wait_kernel(&value, 0, ~0ULL) == 0 && waits == 1 && wakes == 1);
    reset();
    value = 0;
    on_wait = [&](const uint32_t *event) {
        task.status = WAIT;
        futex_notify_kernel_reschedule(&value);
        assert(*event == 1 && task.status == START && reschedules == 1);
    };
    assert(futex_wait_kernel(&value, 0, ~0ULL) == 0 && waits == 1 && wakes == 1);
    reset();
    value = 0;
    on_wait = [&](const uint32_t *event) {
        futex_notify_kernel_reschedule(&value);
        assert(*event == 1 && reschedules == 0);
    };
    assert(futex_wait_kernel(&value, 0, ~0ULL) == 0 && waits == 1 && wakes == 1);
    reset();
    value = 0;
    on_wait = [&](const uint32_t *event) {
        futex_notify_kernel(&value);
        assert(!*event); // The kernel notification cannot wake a user-shared key.
        assert(futex_wake_user(&directory, &value, false, 1, ~0U) == 1);
    };
    assert(futex_wait_user(&directory, &value, 0, false, ~0U, ~0ULL) == 0);
    reset();
    on_wait = [&](const uint32_t *) { task.kernel_exit_pending = true; };
    assert(futex_wait_kernel(&value, value, ~0ULL) == -EINTR && waits == 1);
    reset();
    assert(futex_wait_kernel(&value, value, 99) == -ETIMEDOUT && !waits);
    fail_allocation = true;
    assert(futex_wait_kernel(&value, value, ~0ULL) == -ENOMEM);
    reset();
    auto *orphan = static_cast<Waiter *>(tracked_calloc(1, sizeof(Waiter)));
    orphan->task = &task;
    orphan->key = {nullptr, reinterpret_cast<uint64_t>(&value), true};
    bucket_for(orphan->key).head = orphan;
    task.status = DEATH; // Quiescent thread exit reclaims kernel and user waiters alike.
    futex_thread_exit(&task);
    reset();
}
