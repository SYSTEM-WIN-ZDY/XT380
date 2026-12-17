#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>

enum TaskStatus { CREATE, RUNNING, WAIT, DEATH, START, FUTEX, OUT, ZOMBIE };
constexpr int TASK_IDLE_LEVEL = 1;
constexpr uint64_t EEVDF_BASE_SLICE_NS = 4000000, EEVDF_MIN_SLICE_NS = 1000000;
constexpr uint64_t EEVDF_WAKEUP_CREDIT = EEVDF_BASE_SLICE_NS;
constexpr uint64_t EEVDF_SLEEPER_CREDIT = EEVDF_BASE_SLICE_NS * 2;
struct Process { TaskStatus status = RUNNING; };
static Process process;
struct Task
{
    TaskStatus status = RUNNING;
    uint64_t wakeup_time = 0, eevdf_vruntime = 10000000, eevdf_deadline = 14000000, eevdf_slice = 4000000;
    int task_level = 0;
    size_t cpu_id = 0;
    Process *parent_group = &process;
    bool kernel_exit_pending = false;
};
using tcb_t = Task *;
struct spin_t { std::mutex mutex; };
struct lock_node { tcb_t data; lock_node *next; };
struct lock_queue { spin_t lock; lock_node *head = nullptr; };
struct PROCESSOR_INFO { lock_queue *scheduler_queue; tcb_t current_task = nullptr; };
constexpr size_t MAX_CPU_NUM = 2;
static lock_queue queues[MAX_CPU_NUM];
static PROCESSOR_INFO cpus[MAX_CPU_NUM]{{&queues[0]}, {&queues[1]}};
enum Pause { WakeObservedWait, SleepDeadlineStored, SleepWaitPublished, ExpiredDeadlineCleared, SleepResumeReady,
             EventConditionChecked };
enum Scenario { NormalSleep, DelayedOldWake, SleepKeepsTerminal, ExpiryKeepsTerminal, ResumeKeepsTerminal,
                EventWakeBeforeWait };
enum Role { TargetCPU, RemoteIRQ };
static Scenario scenario;
static thread_local Role role = TargetCPU;
static thread_local tcb_t current;
static thread_local unsigned queue_lock_depth;
static Task target, irq_task;
static uint64_t clock_ns = 100000000;
static bool old_wait_observed, new_deadline_stored, remote_lock_attempted, remote_finished, published_deadline;
static uint32_t notification;
static TaskStatus terminal = DEATH;
static std::mutex handoff;
static std::condition_variable changed;

static size_t get_cpu_num() { return 2; }
static PROCESSOR_INFO *get_cpu(size_t index) { return index < 2 ? &cpus[index] : nullptr; }
static PROCESSOR_INFO *get_current_cpu() { return &cpus[role == TargetCPU ? 0 : 1]; }
static bool scheduler_is_enabled() { return true; }
static bool signals_pending_quick(tcb_t task) { return task->kernel_exit_pending; }
static tcb_t get_current_task() { return current; }
static uint64_t nanoTime() { assert(!queue_lock_depth); return clock_ns; }
static void scheduler_yield();
static void test_hook(Pause point, tcb_t task);
static void spin_lock(spin_t *lock)
{
    assert(!queue_lock_depth); // Expiry may not recursively lock its queue.
    if ((scenario == DelayedOldWake || scenario == EventWakeBeforeWait) && role == RemoteIRQ)
    {
        std::lock_guard<std::mutex> guard(handoff);
        remote_lock_attempted = true;
        changed.notify_all();
    }
    lock->mutex.lock();
    ++queue_lock_depth;
}
static void spin_unlock(spin_t *lock)
{
    assert(queue_lock_depth == 1);
    --queue_lock_depth;
    lock->mutex.unlock();
}

#include "scheduler_production.inc"

static void test_hook(Pause point, tcb_t task)
{
    assert(task == &target);
    if (scenario == DelayedOldWake)
    {
        if (role == RemoteIRQ && point == WakeObservedWait)
        {
            assert(!queue_lock_depth);
            std::unique_lock<std::mutex> guard(handoff);
            old_wait_observed = true;
            changed.notify_all();
            changed.wait(guard, [] { return new_deadline_stored; });
        }
        else if (role == TargetCPU && point == SleepDeadlineStored)
        {
            assert(queue_lock_depth == 1 && target.status == RUNNING);
            assert(target.wakeup_time == clock_ns + 1000000);
            std::unique_lock<std::mutex> guard(handoff);
            new_deadline_stored = true;
            changed.notify_all();
            changed.wait(guard, [] { return remote_lock_attempted; });
            // The old wake is now trying the same queue lock and cannot clear
            // this deadline before the new WAIT publication completes.
            assert(target.wakeup_time == clock_ns + 1000000);
        }
        else if (role == TargetCPU && point == SleepWaitPublished)
        {
            assert(queue_lock_depth == 1);
            published_deadline = target.status == WAIT && target.wakeup_time == clock_ns + 1000000;
        }
    }
    else if (scenario == EventWakeBeforeWait && role == TargetCPU && point == EventConditionChecked)
    {
        assert(queue_lock_depth == 1 && target.status == RUNNING);
        std::unique_lock<std::mutex> guard(handoff);
        new_deadline_stored = true;
        changed.notify_all();
        changed.wait(guard, [] { return remote_lock_attempted || remote_finished; });
        assert(__atomic_load_n(&notification, __ATOMIC_ACQUIRE) == 1);
    }
    else if (scenario == SleepKeepsTerminal && point == SleepDeadlineStored)
    {
        __atomic_store_n(&target.status, terminal, __ATOMIC_RELEASE);
    }
    else if (scenario == SleepKeepsTerminal && point == SleepWaitPublished)
    {
        assert(target.status == terminal);
    }
    else if (scenario == ExpiryKeepsTerminal && point == ExpiredDeadlineCleared)
    {
        assert(queue_lock_depth == 1);
        __atomic_store_n(&target.status, terminal, __ATOMIC_RELEASE);
    }
    else if (scenario == ResumeKeepsTerminal && point == SleepResumeReady)
    {
        __atomic_store_n(&target.status, terminal, __ATOMIC_RELEASE);
    }
}

static void scheduler_yield()
{
    assert(!queue_lock_depth && current == &target && role == TargetCPU);
    if (scenario == EventWakeBeforeWait)
    {
        std::unique_lock<std::mutex> guard(handoff);
        changed.wait(guard, [] { return remote_finished; });
        assert(target.status == START && target.wakeup_time == 0);
    }
    else if (scenario == DelayedOldWake)
    {
        std::unique_lock<std::mutex> guard(handoff);
        changed.wait(guard, [] { return remote_finished; });
        assert(published_deadline && target.status == START && target.wakeup_time == 0);
    }
    else if (scenario == SleepKeepsTerminal)
    {
        assert(target.status == terminal);
    }
    else
    {
        spin_lock(&queues[0].lock);
        assert(wake_sleeping_task(&target, clock_ns + 500000000, irq_task.eevdf_vruntime));
        spin_unlock(&queues[0].lock);
        assert(target.status == START);
    }
}

static void reset(Scenario next)
{
    scenario = next;
    target = Task{};
    irq_task = Task{};
    irq_task.cpu_id = 1;
    current = &target;
    cpus[0].current_task = &target;
    cpus[1].current_task = &irq_task;
    role = TargetCPU;
    old_wait_observed = new_deadline_stored = remote_lock_attempted = remote_finished = published_deadline = false;
    notification = 0;
}

int main()
{
    // Cancellation must release an indefinite protected wait without marking
    // its owner dead before the syscall boundary can release its resources.
    reset(NormalSleep);
    target.status = WAIT;
    target.wakeup_time = ~0ULL;
    spin_lock(&queues[0].lock);
    assert(!wake_sleeping_task(&target, clock_ns, 0));
    target.kernel_exit_pending = true;
    assert(wake_sleeping_task(&target, clock_ns, 0));
    spin_unlock(&queues[0].lock);
    assert(target.status == START && target.wakeup_time == 0);
    target.status = RUNNING;
    scheduler_wait_event(&notification, ~0ULL);
    assert(target.status == RUNNING && target.wakeup_time == 0);

    reset(NormalSleep);
    scheduler_sleep_ns(1000000);
    assert(target.status == RUNNING && target.wakeup_time == 0);

    reset(DelayedOldWake);
    target.status = WAIT;
    target.wakeup_time = clock_ns - 1;
    std::thread remote([] {
        role = RemoteIRQ;
        current = &irq_task;
        scheduler_wake_task(&target); // Pauses after observing the old WAIT.
        assert(target.status == START && target.wakeup_time == 0);
        std::lock_guard<std::mutex> guard(handoff);
        remote_finished = true;
        changed.notify_all();
    });
    {
        std::unique_lock<std::mutex> guard(handoff);
        changed.wait(guard, [] { return old_wait_observed; });
    }
    spin_lock(&queues[0].lock);
    assert(wake_sleeping_task(&target, clock_ns, irq_task.eevdf_vruntime));
    spin_unlock(&queues[0].lock);
    TaskStatus ready = START;
    assert(__atomic_compare_exchange_n(&target.status, &ready, RUNNING, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    scheduler_sleep_ns(1000000);
    remote.join();
    assert(published_deadline && target.status == RUNNING);
    std::puts("PASS: delayed old WAIT wake cannot erase a new sleep deadline before WAIT publication");

    reset(EventWakeBeforeWait);
    std::thread notifier([] {
        role = RemoteIRQ;
        current = &irq_task;
        {
            std::unique_lock<std::mutex> guard(handoff);
            changed.wait(guard, [] { return new_deadline_stored; });
        }
        __atomic_store_n(&notification, 1, __ATOMIC_RELEASE);
        scheduler_wake_task(&target);
        std::lock_guard<std::mutex> guard(handoff);
        remote_finished = true;
        changed.notify_all();
    });
    scheduler_wait_event(&notification, ~0ULL);
    notifier.join();
    assert(target.status == RUNNING && notification == 1);
    std::puts("PASS: notification between event check and WAIT publication cannot be lost");

    const TaskStatus terminal_states[] = {DEATH, OUT};
    for (TaskStatus state : terminal_states)
    {
        terminal = state;
        reset(SleepKeepsTerminal);
        scheduler_sleep_ns(1000000);
        assert(target.status == terminal);

        reset(ExpiryKeepsTerminal);
        target.status = WAIT;
        target.wakeup_time = clock_ns - 1;
        spin_lock(&queues[0].lock);
        assert(!wake_sleeping_task(&target, clock_ns, irq_task.eevdf_vruntime));
        spin_unlock(&queues[0].lock);
        assert(target.status == terminal);

        reset(ResumeKeepsTerminal);
        scheduler_sleep_ns(1000000);
        assert(target.status == terminal);
    }
    std::puts("PASS: sleep publication, expiry and resumed sleep cannot revive DEATH/OUT");
}
