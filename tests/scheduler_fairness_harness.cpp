#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "../OpenXJ380/include/apic/irq.h"

enum TaskStatus { CREATE, RUNNING, WAIT, DEATH, START, FUTEX, OUT, ZOMBIE };
constexpr int TASK_KERNEL_LEVEL = 0, TASK_IDLE_LEVEL = 1, TASK_APPLICATION_LEVEL = 2;
struct process_control_block
{
    TaskStatus status;
    process_control_block *parent_task;
    uint64_t cpu_runtime_ns = 0;
};
using pcb_t = process_control_block *;
struct alignas(16) fpu_context_t { uint8_t fxsave_area[512]; };
struct thread_control_block
{
    TaskStatus status;
    int task_level;
    pcb_t parent_group;
    uint64_t eevdf_slice, eevdf_vruntime, eevdf_deadline, eevdf_last_start, wakeup_time;
    uint64_t runtime_ticks, cpu_runtime_ns, fs_base, tid;
    size_t cpu_id;
    const char *name;
    struct { uint64_t rip, vector; } context0;
    fpu_context_t fpu_context;
    bool kernel_exit_pending;
};
using tcb_t = thread_control_block *;
struct spin_t { bool held; };
struct lock_node { tcb_t data; lock_node *next; };
struct lock_queue { spin_t lock; size_t size; lock_node *head; size_t next_index; };
struct PROCESSOR_INFO
{
    uint64_t processor_id, lapic_id;
    tcb_t current_task;
    lock_queue *scheduler_queue;
    uint64_t scheduler_ticks, scheduler_disable_depth;
};
constexpr size_t MAX_CPU_NUM = 2;
constexpr uint64_t TIME_SLICE = 4, EEVDF_BASE_SLICE_NS = 4000000;
constexpr uint64_t EEVDF_MIN_SLICE_NS = 1000000, EEVDF_WAKEUP_CREDIT = 4000000, EEVDF_SLEEPER_CREDIT = 8000000;
static PROCESSOR_INFO cpus[MAX_CPU_NUM];
static lock_queue queues[MAX_CPU_NUM];
static uint64_t scheduler_disabled_diag_count, system_cpu_total_ticks, system_cpu_busy_ticks;
static bool scheduler_boot_ready = true;
static unsigned lock_depth;
static size_t current_cpu;
static uint64_t clock_ns, handoff_cost;
static void spin_lock(spin_t *lock) { assert(!lock->held && !lock_depth); lock->held = true; ++lock_depth; }
static void spin_unlock(spin_t *lock) { assert(lock->held && lock_depth == 1); lock->held = false; --lock_depth; }
static size_t get_cpu_num() { return MAX_CPU_NUM; }
static PROCESSOR_INFO *get_cpu(size_t index) { return index < MAX_CPU_NUM ? &cpus[index] : nullptr; }
static PROCESSOR_INFO *get_current_cpu() { return get_cpu(current_cpu); }
static tcb_t get_current_task() { return get_current_cpu()->current_task; }
static uint64_t nanoTime() { assert(!lock_depth); return clock_ns; }
static uint64_t read_fsbase() { return 0; }
static unsigned eoi_count;
static void send_eoi() { assert(!lock_depth); ++eoi_count; }
static void write_serial_fmt(const char *, ...) { assert(!lock_depth); }
#define likely(value) (value)
struct registers_t { uint64_t vector = 0; };
static bool scheduler_is_enabled()
{
    return scheduler_boot_ready && get_current_cpu()->scheduler_disable_depth == 0;
}
static void signal_deliver_interrupt(registers_t *, const void *) {}

static process_control_block group{RUNNING, nullptr};
pcb_t kernel_group = &group;
bool scheduler_task_referenced(tcb_t);
static void change_proccess(registers_t *frame, tcb_t current, tcb_t next)
{
    assert(!lock_depth && get_current_task() == current);
    assert(scheduler_task_referenced(current) && scheduler_task_referenced(next));
    // Model a full frame replacement. The interrupt being acknowledged still
    // belongs to the outgoing task, regardless of the incoming frame contents.
    frame->vector = next->context0.vector;
    clock_ns += handoff_cost;
}

#include "scheduler_fairness_production.inc"

static thread_control_block tasks[20];
static lock_node nodes[20];

static void reset(size_t count)
{
    assert(!lock_depth && count <= 20);
    std::memset(tasks, 0, sizeof(tasks));
    std::memset(nodes, 0, sizeof(nodes));
    std::memset(queues, 0, sizeof(queues));
    std::memset(scheduler_references, 0, sizeof(scheduler_references));
    std::memset(scheduler_indices, 0, sizeof(scheduler_indices));
    std::memset(scheduler_runtime, 0, sizeof(scheduler_runtime));
    clock_ns = 1000000000;
    handoff_cost = 0;
    current_cpu = 0;
    scheduler_boot_ready = true;
    group.status = RUNNING;
    group.cpu_runtime_ns = 0;
    for (size_t index = 0; index < MAX_CPU_NUM; ++index)
        cpus[index] = {index * 17 + 3, index * 31 + 4, nullptr, &queues[index], 0, 0};
    for (size_t index = 0; index < count; ++index)
    {
        tasks[index].status = START;
        tasks[index].parent_group = &group;
        tasks[index].task_level = TASK_APPLICATION_LEVEL;
        tasks[index].cpu_id = 0;
        tasks[index].tid = index + 1;
        tasks[index].name = "ordinary-task";
        tasks[index].context0.rip = 1;
        scheduler_init_task(&tasks[index]);
        nodes[index] = {&tasks[index], index + 1 < count ? &nodes[index + 1] : nullptr};
    }
    queues[0].head = nodes;
    queues[0].size = queues[0].next_index = count;
    cpus[0].current_task = &tasks[0];
    tasks[0].status = RUNNING;
    begin_eevdf_runtime(&cpus[0], &tasks[0], clock_ns);
}

static void test_actual_elapsed_and_status_publication()
{
    const TaskStatus statuses[] = {RUNNING, START, WAIT, DEATH, OUT};
    for (TaskStatus status : statuses)
    {
        reset(1);
        tasks[0].status = status;
        clock_ns += 87000;
        account_current_eevdf_runtime(&cpus[0], &tasks[0], clock_ns);
        assert(tasks[0].eevdf_vruntime == 87000 && tasks[0].status == status);
        account_current_eevdf_runtime(&cpus[0], &tasks[0], clock_ns);
        assert(tasks[0].eevdf_vruntime == 87000); // Same interval is billed once.
        clock_ns += 13000;
        account_current_eevdf_runtime(&cpus[0], &tasks[0], clock_ns);
        assert(tasks[0].eevdf_vruntime == 100000);
    }
    reset(1);
    tasks[0].task_level = TASK_IDLE_LEVEL;
    clock_ns += 5000000000ULL;
    account_current_eevdf_runtime(&cpus[0], &tasks[0], clock_ns);
    assert(tasks[0].eevdf_vruntime == 0);
    reset(1);
    tasks[0].task_level = TASK_KERNEL_LEVEL;
    clock_ns += 70000;
    account_current_eevdf_runtime(&cpus[0], &tasks[0], clock_ns);
    assert(tasks[0].eevdf_vruntime == 70000);
    puts("PASS: actual sub-tick CPU bursts charged once after WAIT/terminal publication for all nonidle classes");
}

static void test_real_timer_handoff_and_same_current()
{
    reset(2);
    registers_t frame;
    handoff_cost = 50000;
    tasks[0].status = WAIT;
    tasks[0].wakeup_time = clock_ns + 1000000000ULL;
    clock_ns += 400000;
    timer_handle(&frame);
    assert(cpus[0].current_task == &tasks[1]);
    assert(tasks[0].eevdf_vruntime == 450000); // Burst plus actual switch work.
    assert(tasks[1].eevdf_vruntime == 0 && tasks[1].eevdf_last_start == clock_ns);
    clock_ns += 10000;
    timer_handle(&frame);
    assert(tasks[1].eevdf_vruntime == 10000 && tasks[0].eevdf_vruntime == 450000);

    reset(1);
    uint64_t dispatched = tasks[0].eevdf_last_start;
    for (unsigned tick = 0; tick < 12; ++tick)
    {
        clock_ns += 4000000;
        timer_handle(&frame);
    }
    assert(tasks[0].eevdf_vruntime == 48000000 && tasks[0].eevdf_last_start == dispatched);
    assert(cpus[0].current_task == &tasks[0]);
    cpus[0].scheduler_disable_depth = 2;
    clock_ns += 1000000;
    timer_handle(&frame);
    assert(cpus[0].scheduler_disable_depth == 2 && tasks[0].eevdf_vruntime == 48000000);
    cpus[0].scheduler_disable_depth = 0;
    clock_ns += 1000000;
    timer_handle(&frame);
    assert(tasks[0].eevdf_vruntime == 50000000); // Disabled execution is not lost.
    scheduler_boot_ready = false;
    clock_ns += 1000000000;
    timer_handle(&frame);
    assert(!scheduler_boot_ready && tasks[0].eevdf_vruntime == 50000000);
    scheduler_boot_ready = true;
    timer_handle(&frame);
    clock_ns += 100000;
    timer_handle(&frame);
    assert(tasks[0].eevdf_vruntime == 50100000);
    puts("PASS: real timer handoff residual and no-switch intervals counted exactly once; boot/depth gates preserved");
}

static void test_resume_clock_anomaly_and_saturation()
{
    reset(2);
    clock_ns += 300000;
    account_current_eevdf_runtime(&cpus[0], &tasks[0], clock_ns);
    begin_eevdf_runtime(&cpus[0], &tasks[1], clock_ns);
    clock_ns += 9000000000ULL;
    account_current_eevdf_runtime(&cpus[0], &tasks[1], clock_ns);
    begin_eevdf_runtime(&cpus[0], &tasks[0], clock_ns);
    clock_ns += 70000;
    account_current_eevdf_runtime(&cpus[0], &tasks[0], clock_ns);
    assert(tasks[0].eevdf_vruntime == 370000);
    uint64_t anchor = clock_ns;
    account_current_eevdf_runtime(&cpus[0], &tasks[0], anchor - 20000);
    begin_eevdf_runtime(&cpus[0], &tasks[0], anchor - 10000);
    account_current_eevdf_runtime(&cpus[0], &tasks[0], anchor + 10000);
    assert(tasks[0].eevdf_vruntime == 380000);
    tasks[0].eevdf_vruntime = ~0ULL - 4;
    account_current_eevdf_runtime(&cpus[0], &tasks[0], anchor + 20000);
    assert(tasks[0].eevdf_vruntime == ~0ULL && tasks[0].eevdf_deadline == ~0ULL);
    puts("PASS: resume excludes off-CPU sleep; stale clocks never rewind anchors; vruntime/deadlines saturate");
}

static void test_wakeup_credit_and_remote_queue_domain()
{
    reset(4);
    tasks[0].eevdf_vruntime = 40000000;
    tasks[1].eevdf_vruntime = 100000000;
    spin_lock(&queues[0].lock);
    apply_eevdf_wakeup_credit(&tasks[1], tasks[0].eevdf_vruntime);
    assert(tasks[1].eevdf_vruntime == 100000000); // Consumed debt never erased.
    tasks[1].eevdf_vruntime = 1;
    apply_eevdf_wakeup_credit(&tasks[1], tasks[0].eevdf_vruntime);
    assert(tasks[1].eevdf_vruntime == 36000000); // Bound stale sleeper lag.
    spin_unlock(&queues[0].lock);

    tasks[1].status = WAIT;
    tasks[1].wakeup_time = clock_ns + 1000000000;
    tasks[1].eevdf_vruntime = 0;
    tasks[2].eevdf_vruntime = 1000000000000ULL;
    tasks[2].cpu_id = 1;
    cpus[1].current_task = &tasks[2];
    current_cpu = 1;
    scheduler_wake_task(&tasks[1]);
    assert(tasks[1].status == START && tasks[1].eevdf_vruntime == 36000000);
    tasks[1].status = WAIT;
    tasks[1].eevdf_vruntime = 0;
    tasks[0].task_level = TASK_IDLE_LEVEL;
    // Queue membership, rather than the remote current, supplies the fallback.
    tasks[2].status = WAIT;
    tasks[3].eevdf_vruntime = 20000000;
    scheduler_wake_task(&tasks[1]);
    assert(tasks[1].eevdf_vruntime == 16000000);

    // Both serialized orderings when a current task published WAIT but has
    // not handed off: the wake cannot overwrite or erase the elapsed charge.
    current_cpu = 0;
    reset(2);
    tasks[0].status = WAIT;
    tasks[1].eevdf_vruntime = 20000000;
    clock_ns += 100000;
    scheduler_wake_task(&tasks[0]);
    account_current_eevdf_runtime(&cpus[0], &tasks[0], clock_ns);
    assert(tasks[0].eevdf_vruntime == 16100000);
    reset(2);
    tasks[0].status = WAIT;
    tasks[1].eevdf_vruntime = 20000000;
    clock_ns += 100000;
    account_current_eevdf_runtime(&cpus[0], &tasks[0], clock_ns);
    scheduler_wake_task(&tasks[0]);
    assert(tasks[0].eevdf_vruntime == 16000000);
    puts("PASS: max wake placement retains CPU debt, uses target queue domain, and serializes WAIT-current accounting");
}

static uint64_t producer_first_dispatch()
{
    constexpr size_t pollers = 16, producer = pollers, idle = pollers + 1;
    reset(pollers + 2);
    for (size_t index = 0; index < pollers; ++index)
    {
        tasks[index].task_level = TASK_KERNEL_LEVEL;
        tasks[index].eevdf_slice = 1000000;
        tasks[index].eevdf_deadline = 1000000;
    }
    tasks[0].status = START;
    tasks[idle].status = RUNNING;
    tasks[idle].task_level = TASK_IDLE_LEVEL;
    cpus[0].current_task = &tasks[idle];
    begin_eevdf_runtime(&cpus[0], &tasks[idle], clock_ns);
    handoff_cost = 50000;
    registers_t frame;
    uint64_t began = clock_ns;
    cpus[0].scheduler_ticks = TIME_SLICE;
    timer_handle(&frame);
    for (unsigned event = 0; event < 30000; ++event)
    {
        tcb_t current = cpus[0].current_task;
        if (current == &tasks[producer]) return clock_ns - began;
        if (current == &tasks[idle]) clock_ns += 4000000;
        else
        {
            // A native 1ms poll loop finishes before the 4ms hardware tick,
            // publishes WAIT, then voluntarily enters the real timer path.
            clock_ns += 100000;
            current->wakeup_time = clock_ns + 1000000;
            current->status = WAIT;
        }
        cpus[0].scheduler_ticks = TIME_SLICE;
        timer_handle(&frame);
    }
    return 0;
}

enum class IdleResume { Remote, Timer, NewTask };

static void test_queue_progress()
{
    reset(4);
    tasks[0].eevdf_vruntime = 20000000;
    tasks[1].eevdf_vruntime = 8000000;
    tasks[2].status = WAIT;
    tasks[3].task_level = TASK_IDLE_LEVEL;
    // Progress follows the least-served runnable task, excluding idle and
    // sleepers. Account for the final burst even if WAIT precedes the tick.
    assert(select_next_task_safe() == &tasks[1]);
    assert(scheduler_references[0].vruntime_floor == 8000000);
    tasks[0].status = tasks[1].status = WAIT;
    assert(select_next_task_safe() == &tasks[3]);
    assert(scheduler_references[0].vruntime_floor == 20000000);
    assert(scheduler_references[1].vruntime_floor == 0);
}

static uint64_t dispatch_after_idle(IdleResume path, bool discard_progress)
{
    reset(4);
    auto &cpu = cpus[0];
    auto &queue = queues[0];
    auto &foreground = tasks[0];
    auto &idle = tasks[3];
    idle.task_level = TASK_IDLE_LEVEL;
    tasks[1].status = tasks[2].status = WAIT;
    registers_t frame{};
    constexpr uint64_t tick = 4000000, work = 15000000000ULL;
    // Let the real timer account for a lone worker. Its peers have either
    // slept since boot or have yet to be placed in this queue's time domain.
    for (uint64_t elapsed = 0; elapsed < work; elapsed += tick)
    {
        clock_ns += tick;
        timer_handle(&frame);
        assert(cpu.current_task == &foreground);
    }
    assert(foreground.cpu_runtime_ns == work && foreground.eevdf_vruntime == work);
    foreground.status = WAIT;
    timer_handle(&frame);
    assert(cpu.current_task == &idle);
    clock_ns += 10000000000ULL;
    timer_handle(&frame);
    assert(cpu.current_task == &idle && group.cpu_runtime_ns == work);
    assert(scheduler_references[0].vruntime_floor == work);
    // Isolate the old empty-queue behavior by discarding only the target
    // queue's history. The caller's deliberately unrelated clock must never
    // influence placement, even if it is the CPU issuing every explicit wake.
    scheduler_references[1].vruntime_floor = work * 10;
    if (discard_progress) scheduler_references[0].vruntime_floor = 0;

    if (path == IdleResume::Timer)
    {
        tasks[1].wakeup_time = tasks[2].wakeup_time = clock_ns + tick;
    }
    else if (path == IdleResume::Remote)
    {
        current_cpu = 1;
        scheduler_wake_task(&tasks[1]);
        scheduler_wake_task(&tasks[2]);
        current_cpu = 0;
    }
    else
    {
        // The two dormant slots are ineligible until each enqueue. Use the
        // same production queue measurement and placement as add_task_impl.
        for (int index : {1, 2})
        {
            spin_lock(&queue.lock);
            uint64_t base = queue_average_vruntime(&queue, nullptr, clock_ns, nullptr, nullptr,
                                                   scheduler_references[0].vruntime_floor);
            spin_unlock(&queue.lock);
            init_task_eevdf_entity(&tasks[index], base, clock_ns);
            tasks[index].status = START;
        }
    }

    clock_ns += tick;
    timer_handle(&frame);
    assert(cpu.current_task == &tasks[1] || cpu.current_task == &tasks[2]);
    const uint64_t expected = discard_progress ? 0 : work - EEVDF_WAKEUP_CREDIT;
    assert(tasks[1].eevdf_vruntime == expected && tasks[2].eevdf_vruntime == expected);
    assert(scheduler_references[0].vruntime_floor == (discard_progress ? 0 : work));
    current_cpu = 1;
    scheduler_wake_task(&foreground);
    current_cpu = 0;
    assert(foreground.status == START && foreground.eevdf_vruntime >= work);
    const uint64_t requested = clock_ns;
    for (unsigned event = 0; event < 10000; ++event)
    {
        clock_ns += tick;
        timer_handle(&frame);
        if (cpu.current_task == &foreground)
        {
            assert(foreground.cpu_runtime_ns == work && !idle.cpu_runtime_ns);
            assert(group.cpu_runtime_ns == work + clock_ns - requested);
            return clock_ns - requested;
        }
    }
    return 0;
}

int main()
{
#ifndef LEGACY_POLICY
    test_actual_elapsed_and_status_publication();
    test_real_timer_handoff_and_same_current();
    test_resume_clock_anomaly_and_saturation();
    test_wakeup_credit_and_remote_queue_domain();
    test_queue_progress();
    for (IdleResume path : {IdleResume::Remote, IdleResume::Timer, IdleResume::NewTask})
    {
        const uint64_t control = dispatch_after_idle(path, true);
        const uint64_t delay = dispatch_after_idle(path, false);
        const char *name = path == IdleResume::Remote ? "remote wake" : path == IdleResume::Timer ? "expiry" : "enqueue";
        assert(control == 30000000000ULL);
        assert(delay && delay <= 8 * EEVDF_BASE_SLICE_NS);
        printf("PASS: after idle (%s), foreground dispatch in %llu ns, discarded progress control %llu ns\n",
               name, (unsigned long long)delay, (unsigned long long)control);
    }
#endif
    uint64_t wait = producer_first_dispatch();
#ifdef LEGACY_POLICY
    assert(wait == 0);
    puts("CONTROL PASS: old sub-tick accounting/wake policies starve the ordinary producer for 30,000 events");
#else
    assert(wait > 0 && wait < 100000000);
    printf("PASS: ordinary 4ms-slice producer dispatched after %llu ns among sixteen short-sleep pollers\n",
           (unsigned long long)wait);
#endif
    assert(!lock_depth);
}
