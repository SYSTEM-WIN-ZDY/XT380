// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <thread>
#include <cstdio>

struct spin_t { unsigned held; bool saved_irq; };
struct lock_node { void *data; lock_node *next, *prev; size_t index; };
struct lock_queue { lock_node *head, *tail, *rr_cursor; spin_t lock; size_t size, next_index; };
struct process { lock_queue *thread_queue; };
using pcb_t = process *;
struct UserInfo { int value; };
struct vfs_node {};
enum TaskStatus { CREATE, START, DEATH };
constexpr int TASK_KERNEL_LEVEL = 2;
constexpr size_t PAGE_SIZE = 4096, KERNEL_STACK_SIZE = 16384;
constexpr size_t MAX_CPU_NUM = 3;
struct alignas(16) fpu_context_t { uint64_t words[4]; };
struct Context { uint64_t rflags, rip, rsp, cs, ss, ds, es, rdi; };
struct thread_control_block
{
    int message_pipe_read_fd, message_pipe_write_fd, task_level;
    pcb_t parent_group;
    TaskStatus status;
    UserInfo *user_info;
    char name[32];
    uint64_t kernel_stack, fs, main, fs_base;
    Context context0;
    const char *str_cwd;
    vfs_node *cwd;
    fpu_context_t fpu_context;
    size_t tid, group_index, queue_index, cpu_id;
    lock_node *sched_node;
};
using tcb_t = thread_control_block *;
struct PROCESSOR_INFO { lock_queue *scheduler_queue; unsigned lapic_id; };
#define SPIN_INIT spin_t{0, false}
#define EXPORT_SYMBOL(name)
extern pcb_t kernel_group;
extern vfs_node *rootdir;
extern UserInfo root_user;
extern size_t now_tid;
void spin_lock(spin_t *);
void spin_unlock(spin_t *);
void *worker_malloc(size_t);
void *worker_aligned_alloc(size_t, size_t);
void worker_free(void *);
uint64_t alloc_frames(size_t);
void free_frames(uint64_t, size_t);
void *phys_to_virt(uint64_t);
void save_fpu_context(fpu_context_t *);
void process_exit();
uint64_t scheduler_disable_depth();
PROCESSOR_INFO *get_current_cpu();
size_t get_cpu_num();
PROCESSOR_INFO *get_cpu(size_t);
uint64_t get_bsp();
size_t scheduler_cpu_index(PROCESSOR_INFO *);
size_t scheduler_queue_size(lock_queue *);
uint64_t nanoTime();
uint64_t queue_average_vruntime(lock_queue *, void *, uint64_t, void *, void *, uint64_t &);
void init_task_eevdf_entity(tcb_t, uint64_t, uint64_t);
void write_serial_fmt(const char *, ...);
size_t queue_enqueue_ref(lock_queue *, void *, lock_node **);
size_t queue_enqueue_preallocated(lock_queue *, void *, lock_node *, lock_node **, size_t *);
bool queue_detach_preallocated(lock_queue *, lock_node *);
size_t create_kernel_worker(void *, void *, const char *);
size_t create_kernel_worker_prefer_ap(void *, void *, const char *);
#define malloc worker_malloc
#define aligned_alloc worker_aligned_alloc
#define free worker_free
// HOST_IMPLEMENTATION
#undef malloc
#undef aligned_alloc
#undef free
static thread_local unsigned lock_depth;
static thread_local bool irq_enabled = true;
static spin_t scheduler_lock;
static lock_queue group_queue, ready_queue;
static process group{&group_queue};
pcb_t kernel_group = &group;
static vfs_node root;
vfs_node *rootdir = &root;
UserInfo root_user{1};
size_t now_tid;
static PROCESSOR_INFO cpu{&ready_queue, 0};
static PROCESSOR_INFO *cpu_slots[MAX_CPU_NUM];
static size_t cpu_count, creator_cpu;
static bool have_cpu = true, consume_on_unlock;
static unsigned preemption_depth, allocation_index, fail_allocation, consumed;
static uint64_t expected_argument = 0x123456;
static std::map<void *, size_t> live;
void *worker_malloc(size_t bytes)
{
    assert(!lock_depth && !preemption_depth);
    if (++allocation_index == fail_allocation) return nullptr;
    void *p = std::malloc(bytes); assert(p); live[p] = bytes; return p;
}
void *worker_aligned_alloc(size_t alignment, size_t bytes)
{
    assert(!lock_depth && !preemption_depth && alignment == 16);
    if (++allocation_index == fail_allocation) return nullptr;
    void *p = std::aligned_alloc(alignment, bytes); assert(p); live[p] = bytes; return p;
}
void worker_free(void *p)
{
    assert(!lock_depth && !preemption_depth);
    if (p) { assert(live.erase(p) == 1); std::free(p); }
}
void spin_lock(spin_t *p)
{
    assert(!p->held);
    p->saved_irq = irq_enabled;
    irq_enabled = false;
    p->held = 1;
    ++lock_depth;
}
static void consume();
void spin_unlock(spin_t *p)
{
    assert(p->held && lock_depth);
    bool flags = p->saved_irq;
    p->held = 0;
    --lock_depth;
    irq_enabled = flags;
    if (p == &scheduler_lock && consume_on_unlock && ready_queue.head)
    {
        consume_on_unlock = false;
        // Another CPU can collect a completed worker immediately after the
        // publisher unlocks. Neither scheduler nor caller may then read TCB.
        std::thread collector(consume); collector.join();
    }
}
uint64_t alloc_frames(size_t pages) { assert(pages == 4); return reinterpret_cast<uintptr_t>(worker_malloc(pages * PAGE_SIZE)); }
void free_frames(uint64_t p, size_t pages) { assert(pages == 4); worker_free(reinterpret_cast<void *>(p)); }
void *phys_to_virt(uint64_t p) { return reinterpret_cast<void *>(p); }
void save_fpu_context(fpu_context_t *p) { assert(!(reinterpret_cast<uintptr_t>(p) & 15)); p->words[0] = 42; }
void process_exit() {}
uint64_t scheduler_disable_depth() { return preemption_depth; }
PROCESSOR_INFO *get_current_cpu() { return get_cpu(creator_cpu); }
size_t get_cpu_num() { return have_cpu ? cpu_count : 0; }
PROCESSOR_INFO *get_cpu(size_t i) { return i < get_cpu_num() ? cpu_slots[i] : nullptr; }
uint64_t get_bsp() { return cpu.lapic_id; }
size_t scheduler_cpu_index(PROCESSOR_INFO *p)
{
    if (p)
        for (size_t i = 0; i < get_cpu_num(); ++i)
            if (get_cpu(i) == p) return i;
    return size_t(-1);
}
size_t scheduler_queue_size(lock_queue *q) { return q->size; }
uint64_t nanoTime() { return 500; }
static struct { uint64_t vruntime_floor; } scheduler_references[MAX_CPU_NUM];
uint64_t queue_average_vruntime(lock_queue *queue, void *, uint64_t, void *, void *, uint64_t &floor)
{
    for (size_t index = 0; index < MAX_CPU_NUM; ++index)
        if (cpu_slots[index] && cpu_slots[index]->scheduler_queue == queue)
        {
            assert(&floor == &scheduler_references[index].vruntime_floor);
            return 7;
        }
    assert(false);
    return 0;
}
void init_task_eevdf_entity(tcb_t p, uint64_t base, uint64_t now) { assert(p && base == 7 && now == 500); }
void write_serial_fmt(const char *, ...) {}
size_t queue_enqueue_ref(lock_queue *, void *, lock_node **) { std::abort(); }
#include "queue.inc"
#include "scheduler.inc"
static void consume_from(lock_queue &queue)
{
    auto *schedule = queue.head;
    assert(schedule);
    auto *task = static_cast<tcb_t>(schedule->data);
    assert(task->queue_index == schedule->index && task->sched_node == schedule);
    assert(task->group_index == group_queue.head->index && task->parent_group == kernel_group);
    assert(task->user_info == &root_user && task->task_level == TASK_KERNEL_LEVEL && task->status == START);
    assert(task->message_pipe_read_fd == -1 && task->message_pipe_write_fd == -1);
    assert(task->cwd == rootdir && task->context0.rdi == expected_argument && task->context0.rflags == 0x202);
    assert(*reinterpret_cast<uint64_t *>(task->context0.rsp) == reinterpret_cast<uintptr_t>(process_exit));
    uint64_t stack = task->kernel_stack - KERNEL_STACK_SIZE;
    auto *group_node = group_queue.head;
    assert(queue_detach_preallocated(&queue, schedule));
    assert(queue_detach_preallocated(&group_queue, group_node));
    free_frames(stack, 4); worker_free(schedule); worker_free(group_node); worker_free(task); ++consumed;
}

static void consume() { consume_from(ready_queue); }

static void reset()
{
    assert(live.empty() && !lock_depth && !group_queue.head && !ready_queue.head);
    group_queue = {}; ready_queue = {}; scheduler_lock = {};
    have_cpu = true; now_tid = 0; allocation_index = fail_allocation = preemption_depth = 0;
    cpu = {&ready_queue, 42};
    cpu_slots[0] = &cpu;
    cpu_count = 1;
    creator_cpu = 0;
    irq_enabled = true;
    expected_argument = 0x123456;
}

static void preferred_worker_placement()
{
    reset();
    auto start = reinterpret_cast<void *>(1);
    auto argument = reinterpret_cast<void *>(0x123456);
    PROCESSOR_INFO unavailable{nullptr, 71};
    cpu_slots[1] = &unavailable;
    cpu_count = 2;
    assert(create_kernel_worker_prefer_ap(start, argument, "graphics2d") == 0);
    assert(static_cast<tcb_t>(ready_queue.head->data)->cpu_id == 0);
    consume();

    reset();
    lock_queue busy_queue{}, less_busy_queue{};
    PROCESSOR_INFO busy_ap{&busy_queue, 7}, less_busy_ap{&less_busy_queue, 99};
    lock_node idle_slot{}, pending_slot{};
    int idle_task{}, pending_task{};
    assert(queue_enqueue_preallocated(&busy_queue, &idle_task, &idle_slot, nullptr, nullptr) == 0);
    assert(queue_enqueue_preallocated(&less_busy_queue, &pending_task, &pending_slot, nullptr, nullptr) == 0);
    lock_node extra_slot{};
    assert(queue_enqueue_preallocated(&busy_queue, &pending_task, &extra_slot, nullptr, nullptr) == 1);
    cpu_slots[0] = &busy_ap;
    cpu_slots[1] = &cpu;
    cpu_slots[2] = &less_busy_ap;
    cpu_count = 3;
    creator_cpu = 1;
    assert(create_kernel_worker(start, argument, "normal") == 0);
    assert(static_cast<tcb_t>(ready_queue.head->data)->cpu_id == 1);
    consume();

    assert(create_kernel_worker_prefer_ap(start, argument, "graphics2d") == 1);
    assert(queue_detach_preallocated(&less_busy_queue, &pending_slot));
    assert(static_cast<tcb_t>(less_busy_queue.head->data)->cpu_id == 2);
    consume_from(less_busy_queue);
    assert(queue_detach_preallocated(&busy_queue, &idle_slot));
    assert(queue_detach_preallocated(&busy_queue, &extra_slot));
    assert(live.empty() && !group_queue.head && !lock_depth);
}

static bool icon_worker_started;
static void task_dock_icon_worker(void *) { std::abort(); }
#include "dock_startup.inc"

static void dock_startup()
{
    for (unsigned failure = 1; failure <= 4; ++failure)
    {
        reset();
        icon_worker_started = false;
        fail_allocation = failure;
        task_dock_service_init();
        assert(!icon_worker_started && live.empty() && !ready_queue.head && !group_queue.head);
        assert(irq_enabled && !preemption_depth && !lock_depth);

        // Retry after a failed allocation. TID zero is a successful worker;
        // repeated service initialization must not publish another one.
        fail_allocation = 0;
        expected_argument = 0;
        task_dock_service_init();
        assert(icon_worker_started && irq_enabled && !preemption_depth && !lock_depth);
        assert(ready_queue.size == 1 && group_queue.size == 1);
        auto *task = static_cast<tcb_t>(ready_queue.head->data);
        assert(task->tid == 0 && !std::strcmp(task->name, "dock-icons"));
        assert(task->context0.rip == reinterpret_cast<uintptr_t>(task_dock_icon_worker));
        unsigned allocations = allocation_index;
        task_dock_service_init();
        assert(allocation_index == allocations && ready_queue.size == 1 && group_queue.size == 1);
        assert(irq_enabled && !preemption_depth && !lock_depth);
        consume();
    }
}
int main()
{
    reset(); assert(int64_t(create_kernel_worker(nullptr, nullptr, "x")) == -EINVAL && !allocation_index);
    preemption_depth = 1;
    assert(int64_t(create_kernel_worker(reinterpret_cast<void *>(1), nullptr, "x")) == -EWOULDBLOCK);
    preemption_depth = 0;
    for (unsigned failure = 1; failure <= 4; ++failure)
    {
        reset(); fail_allocation = failure;
        assert(int64_t(create_kernel_worker(reinterpret_cast<void *>(1), nullptr, "x")) == -ENOMEM);
        assert(live.empty() && !group_queue.head && !ready_queue.head);
    }
    reset(); now_tid = size_t(-1);
    assert(int64_t(create_kernel_worker(reinterpret_cast<void *>(1), nullptr, "x")) == -EOVERFLOW);
    reset(); group_queue.next_index = size_t(-1);
    assert(int64_t(create_kernel_worker(reinterpret_cast<void *>(1), nullptr, "x")) == -EOVERFLOW);
    reset(); ready_queue.next_index = size_t(-1);
    assert(int64_t(create_kernel_worker(reinterpret_cast<void *>(1), nullptr, "x")) == -EAGAIN);
    reset(); have_cpu = false;
    assert(int64_t(create_kernel_worker(reinterpret_cast<void *>(1), nullptr, "x")) == -EAGAIN);
    for (unsigned i = 0; i < 200; ++i)
    {
        reset(); consume_on_unlock = true;
        assert(create_kernel_worker(reinterpret_cast<void *>(1), reinterpret_cast<void *>(0x123456), "worker") == 0);
        assert(consumed == i + 1 && live.empty());
    }
    dock_startup();
    preferred_worker_placement();
    reset(); std::puts("prepared kernel worker scenarios passed; dock startup preserves IRQ/preemption state");
}
