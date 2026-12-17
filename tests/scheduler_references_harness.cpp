// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "../OpenXJ380/include/apic/irq.h"

struct alignas(16) fpu_context_t
{
    uint8_t fxsave_area[512];
};

enum TaskStatus { CREATE, RUNNING, WAIT, DEATH, START, FUTEX, OUT, ZOMBIE };
struct process_control_block
{
    TaskStatus status;
    process_control_block *parent_task;
    uint64_t cpu_runtime_ns = 0;
};
using pcb_t = process_control_block *;
struct thread_control_block
{
    TaskStatus status;
    int task_level;
    pcb_t parent_group;
    uint64_t eevdf_slice, eevdf_vruntime, eevdf_deadline, eevdf_last_start, wakeup_time;
    uint64_t runtime_ticks, cpu_runtime_ns, fs_base;
    const char *name;
    uint64_t tid;
    struct { uint64_t rip; } context0;
    fpu_context_t fpu_context;
    bool kernel_exit_pending;
};
using tcb_t = thread_control_block *;
struct spin_t { bool held; };
static void (*unlock_hook)();
static void spin_lock(spin_t *lock) { assert(!lock->held); lock->held = true; }
static void spin_unlock(spin_t *lock)
{
    assert(lock->held);
    lock->held = false;
    if (unlock_hook != nullptr)
    {
        auto hook = unlock_hook;
        unlock_hook = nullptr;
        hook();
    }
}
struct lock_node { void *data; lock_node *next, *prev; size_t index; };
struct lock_queue { spin_t lock; size_t size; lock_node *head; size_t next_index; lock_node *tail, *rr_cursor; };
#include "queue_mutations.inc"
struct PROCESSOR_INFO
{
    uint64_t processor_id, lapic_id;
    tcb_t current_task;
    lock_queue *scheduler_queue;
    uint64_t scheduler_ticks, scheduler_disable_depth;
};
constexpr size_t MAX_CPU_NUM = 4;
constexpr int TASK_IDLE_LEVEL = 0;
constexpr uint64_t TIME_SLICE = 4, EEVDF_BASE_SLICE_NS = 4000000;
constexpr uint64_t EEVDF_MIN_SLICE_NS = 1000000, EEVDF_WAKEUP_CREDIT = 4000000;
constexpr uint64_t EEVDF_SLEEPER_CREDIT = 8000000;
static PROCESSOR_INFO cpus[MAX_CPU_NUM];
static uint64_t scheduler_disabled_diag_count, system_cpu_total_ticks, system_cpu_busy_ticks;
static bool scheduler_boot_ready = true;
static size_t current_cpu;
static uint64_t now = 100000000;
static uint64_t get_cpu_num() { return MAX_CPU_NUM; }
static PROCESSOR_INFO *get_cpu(uint64_t i) { assert(i < MAX_CPU_NUM); return &cpus[i]; }
static PROCESSOR_INFO *get_current_cpu() { return &cpus[current_cpu]; }
static tcb_t get_current_task() { return get_current_cpu()->current_task; }
static uint64_t nanoTime() { return now; }
static uint64_t read_fsbase() { return 42; }
static void (*eoi_hook)();
static void send_eoi()
{
    assert(!get_current_cpu()->scheduler_queue->lock.held);
    if (eoi_hook != nullptr) eoi_hook();
}
static void write_serial_fmt(const char *, ...) {}
#define likely(value) (value)
struct registers_t { uint64_t vector = 0; };
static bool scheduler_is_enabled()
{
    return scheduler_boot_ready && get_current_cpu()->scheduler_disable_depth == 0;
}
static unsigned signal_deliveries;
static const void *delivered_fpu;
static void signal_deliver_interrupt(registers_t *, const void *image)
{
    assert(!get_current_cpu()->scheduler_queue->lock.held && scheduler_is_enabled());
    ++signal_deliveries;
    delivered_fpu = image;
}

static process_control_block kernel_process{RUNNING, nullptr};
pcb_t kernel_group = &kernel_process;
bool scheduler_task_referenced(tcb_t);
bool scheduler_process_referenced(pcb_t);
static void change_proccess(registers_t *, tcb_t current, tcb_t target)
{
    assert(!get_current_cpu()->scheduler_queue->lock.held);
    assert(get_current_task() == current);
    assert(scheduler_task_referenced(current));
    assert(scheduler_task_referenced(target));
}
#include "scheduler_production.inc"

static process_control_block processes[3];
static thread_control_block tasks[3];
static lock_queue queues[MAX_CPU_NUM];
static lock_node nodes[3];
static void reset()
{
    signal_deliveries = 0;
    delivered_fpu = nullptr;
    unlock_hook = nullptr;
    eoi_hook = nullptr;
    current_cpu = 0;
    scheduler_boot_ready = true;
    for (size_t i = 0; i < MAX_CPU_NUM; i++)
    {
        queues[i] = {};
        cpus[i] = {100 + i * 19, 200 + i * 11, nullptr, &queues[i], TIME_SLICE, 0};
        scheduler_references[i] = {};
        scheduler_indices[i] = {};
        scheduler_runtime[i] = {};
    }
    for (size_t i = 0; i < 3; i++)
    {
        processes[i] = {RUNNING, &kernel_process};
        tasks[i] = {};
        tasks[i].parent_group = &processes[i];
        tasks[i].task_level = 1;
        tasks[i].status = START;
        tasks[i].context0.rip = 1;
        scheduler_init_task(&tasks[i]);
        nodes[i] = {&tasks[i], i < 2 ? &nodes[i + 1] : nullptr, i ? &nodes[i - 1] : nullptr, i};
    }
    tasks[0].status = RUNNING;
    tasks[2].task_level = TASK_IDLE_LEVEL;
    queues[0].head = nodes;
    queues[0].tail = &nodes[2];
    queues[0].size = queues[0].next_index = 3;
    cpus[0].current_task = &tasks[0];
}

static void test_queue_membership()
{
    reset();
    tasks[2].task_level = tasks[1].task_level;
    assert(select_next_task_safe() == &tasks[1]);
    scheduler_publish_task(&cpus[0], &tasks[0], &tasks[0]);

    // Same CPU, size and next_index, but a different queue and first tie winner.
    lock_queue queue{};
    auto *retired = new thread_control_block(tasks[1]);
    cpus[0].scheduler_queue = &queue;
    assert(queue_enqueue_ref(&queue, &tasks[0], nullptr) == 0);
    assert(queue_enqueue_ref(&queue, retired, nullptr) == 1);
    assert(queue_enqueue_ref(&queue, &tasks[2], nullptr) == 2);
    assert(select_next_task_safe() == retired);
    scheduler_publish_task(&cpus[0], &tasks[0], &tasks[0]);
    assert(!scheduler_task_referenced(retired));
    assert(queue_remove_data(&queue, retired) == retired);
    delete retired;

    // Same length again. An old membership read now trips ASan. The newly
    // appended task must lose a deadline tie to the earlier task.
    auto *node = static_cast<lock_node *>(std::malloc(sizeof(lock_node)));
    assert(queue_enqueue_preallocated(&queue, &tasks[1], node, nullptr, nullptr) == 3);
    assert(select_next_task_safe() == &tasks[2]);
    scheduler_publish_task(&cpus[0], &tasks[0], &tasks[0]);
    assert(queue_remove_data(&queue, &tasks[2]) == &tasks[2]);
    assert(select_next_task_safe() == &tasks[1]); // Removal did not increment next_index.
    scheduler_publish_task(&cpus[0], &tasks[0], &tasks[0]);
    assert(queue_remove_data(&queue, &tasks[1]) == &tasks[1]);
    assert(queue_remove_data(&queue, &tasks[0]) == &tasks[0]);
    assert(select_next_task_safe() == nullptr);
    cpus[0].scheduler_queue = &queues[0];
}

static void test_queue_limit_and_live_eligibility()
{
    reset();
    lock_queue queue{};
    cpus[0].scheduler_queue = &queue;
    assert(queue_enqueue_ref(&queue, &tasks[0], nullptr) == 0);
    assert(queue_enqueue_ref(&queue, &tasks[1], nullptr) == 1);
    static thread_control_block sleepers[SCHEDULER_INDEX_CAPACITY - 2];
    for (auto &task : sleepers)
    {
        task = tasks[1];
        task.status = WAIT;
        assert(queue_enqueue_ref(&queue, &task, nullptr) != size_t(-1));
    }
    assert(select_next_task_safe() == &tasks[1]);
    assert(scheduler_indices[0].owner == &queue);

    // An unchanged queue must still wake a sleeper and run the second scan.
    // The 1 ms candidate's earlier deadline loses on eligibility to a 4 ms task.
    tasks[1].eevdf_slice = 1000000;
    tasks[1].eevdf_vruntime = 2000000;
    tasks[1].eevdf_deadline = 3000000;
    sleepers[0].wakeup_time = now;
    assert(select_next_task_safe() == &sleepers[0]);
    assert(sleepers[0].status == START && sleepers[0].wakeup_time == 0);
    sleepers[0].status = WAIT;
    assert(select_next_task_safe() == &tasks[1]);

    // The first entry beyond capacity is eligible. Both scans must cover it.
    tasks[2].task_level = tasks[1].task_level;
    assert(queue_enqueue_ref(&queue, &tasks[2], nullptr) == SCHEDULER_INDEX_CAPACITY);
    assert(select_next_task_safe() == &tasks[2]);
    assert(scheduler_indices[0].owner == nullptr);
    scheduler_publish_task(&cpus[0], &tasks[0], &tasks[0]);
    while (queue.head) assert(queue_remove_data(&queue, queue.head->data));
    cpus[0].scheduler_queue = &queues[0];
}

int main()
{
    test_queue_membership();
    test_queue_limit_and_live_eligibility();
    reset();
    // Paused immediately after selection's queue unlock: collection must wait.
    unlock_hook = [] {
        tasks[1].status = DEATH;
        processes[1].status = DEATH;
        assert(scheduler_task_referenced(&tasks[1]));
        assert(scheduler_process_referenced(&processes[1]));
    };
    assert(select_next_task_safe() == &tasks[1]);
    scheduler_publish_task(&cpus[0], &tasks[0], &tasks[0]);
    assert(!scheduler_task_referenced(&tasks[1]));
    // A dead group must never be selected again, even with a START thread.
    tasks[1].status = START;
    assert(select_next_task_safe() == &tasks[0]);
    scheduler_publish_task(&cpus[0], &tasks[0], &tasks[0]);
    registers_t frame;

    reset();
    assert(timer_handle(&frame) == &frame);
    assert(cpus[0].current_task == &tasks[1]);
    tasks[0].status = DEATH;
    processes[0].status = DEATH;
    // current_task now points elsewhere, but the epilogue still uses old stack.
    assert(scheduler_task_referenced(&tasks[0]));
    assert(scheduler_process_referenced(&processes[0]));
    cpus[0].scheduler_disable_depth = 2;
    assert(timer_handle(&frame) == &frame);
    assert(!scheduler_task_referenced(&tasks[0]));
    assert(!scheduler_process_referenced(&processes[0]));
    assert(cpus[0].scheduler_disable_depth == 2 && scheduler_boot_ready);

    reset();
    unlock_hook = [] { tasks[1].status = DEATH; processes[1].status = DEATH; };
    assert(timer_handle(&frame) == &frame);
    assert(cpus[0].current_task == &tasks[0]);
    assert(!scheduler_task_referenced(&tasks[1]));
    assert(tasks[1].status == DEATH);

    reset();
    tasks[1].context0.rip = 0;
    assert(timer_handle(&frame) == &frame);
    assert(cpus[0].current_task == &tasks[0] && tasks[0].status == RUNNING);
    assert(!scheduler_task_referenced(&tasks[1]));

    reset();
    cpus[2].current_task = &tasks[1];
    tasks[1].status = OUT;
    assert(scheduler_task_referenced(&tasks[1]));
    cpus[2].current_task = nullptr;
    assert(!scheduler_task_referenced(&tasks[1]));
    assert(!scheduler_task_referenced(nullptr) && !scheduler_process_referenced(nullptr));

    reset();
    fpu_context_t entry_fpu;
    memset(&entry_fpu, 0x36, sizeof(entry_fpu));
    memset(&tasks[0].fpu_context, 0xa1, sizeof(entry_fpu));
    memset(&tasks[1].fpu_context, 0xb2, sizeof(entry_fpu));
    assert(timer_handle_fpu(&frame, &entry_fpu) == &frame);
    assert(cpus[0].current_task == &tasks[1]);
    assert(signal_deliveries == 0); // Old stack still belongs to the interrupted task.
    for (uint8_t byte : tasks[0].fpu_context.fxsave_area) assert(byte == 0x36);
    for (uint8_t byte : entry_fpu.fxsave_area) assert(byte == 0xb2);

    reset();
    memset(&entry_fpu, 0x47, sizeof(entry_fpu));
    memset(&tasks[0].fpu_context, 0xc3, sizeof(entry_fpu));
    cpus[0].scheduler_disable_depth = 2;
    // A no-switch epilogue restores its private image even if a helper changes
    // the TCB after entry. It must never reload a stale or overwritten image.
    eoi_hook = [] { memset(&tasks[0].fpu_context, 0xd4, sizeof(fpu_context_t)); };
    assert(timer_handle_fpu(&frame, &entry_fpu) == &frame);
    assert(cpus[0].current_task == &tasks[0] && cpus[0].scheduler_disable_depth == 2);
    for (uint8_t byte : entry_fpu.fxsave_area) assert(byte == 0x47);
    assert(signal_deliveries == 0);

    reset();
    memset(&entry_fpu, 0x58, sizeof(entry_fpu));
    scheduler_boot_ready = false;
    assert(timer_handle_fpu(&frame, &entry_fpu) == &frame);
    for (uint8_t byte : entry_fpu.fxsave_area) assert(byte == 0x58);
    assert(signal_deliveries == 0);
    for (uint8_t byte : tasks[0].fpu_context.fxsave_area) assert(byte == 0x58);

    reset();
    memset(&entry_fpu, 0x69, sizeof(entry_fpu));
    cpus[0].current_task = nullptr;
    assert(timer_handle_fpu(&frame, &entry_fpu) == &frame);
    for (uint8_t byte : entry_fpu.fxsave_area) assert(byte == 0x69);
    assert(signal_deliveries == 0);

    reset();
    cpus[0].scheduler_ticks = 0; // Ordinary user execution before its next switch.
    memset(&entry_fpu, 0x7a, sizeof(entry_fpu));
    eoi_hook = [] { memset(&tasks[0].fpu_context, 0xee, sizeof(fpu_context_t)); };
    assert(timer_handle_fpu(&frame, &entry_fpu) == &frame);
    assert(cpus[0].current_task == &tasks[0]);
    assert(signal_deliveries == 1 && delivered_fpu == &entry_fpu);
    for (uint8_t byte : entry_fpu.fxsave_area) assert(byte == 0x7a);
    puts("Scheduler selected/current/previous stack references passed");
}
