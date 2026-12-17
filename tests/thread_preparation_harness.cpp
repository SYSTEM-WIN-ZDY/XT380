// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>
struct spin_t { bool held = false, irq = false; };
#define SPIN_INIT {}
static unsigned locks, depth;
static bool irq = true, no_interrupt;
static void (*before_lock)(spin_t *);
static void (*after_unlock)(spin_t *);
static void spin_lock(spin_t *lock)
{
    if (before_lock) before_lock(lock);
    assert(!lock->held); lock->held = true; lock->irq = irq; irq = false; ++locks;
}
static void spin_unlock(spin_t *lock)
{
    assert(lock->held && locks); --locks; lock->held = false; irq = lock->irq;
    if (after_unlock) after_unlock(lock);
}
static void runtime() { assert(!locks && !depth && irq); }
static std::map<void *, size_t> live;
static unsigned allocation_index, fail_allocation;
static void *checked_malloc(size_t size)
{
    runtime();
    if (++allocation_index == fail_allocation) return nullptr;
    void *result = std::malloc(size); assert(result); live[result] = size; return result;
}
static void *checked_calloc(size_t count, size_t size)
{ void *p = checked_malloc(count * size); if (p) std::memset(p, 0, count * size); return p; }
static void *checked_aligned_alloc(size_t alignment, size_t size)
{ assert(alignment == 16); return checked_malloc(size); }
static void checked_free(void *p)
{ runtime(); if (p) { assert(live.erase(p) == 1); std::free(p); } }
struct lock_node { void *data; lock_node *next, *prev; size_t index; };
struct lock_queue
{
    lock_node *head = nullptr, *tail = nullptr, *rr_cursor = nullptr;
    spin_t lock;
    size_t size = 0, next_index = 0;
};
struct page_directory_t { unsigned identity = 1; };
struct UserInfo { char **envp = nullptr; size_t envc = 0; char name[64] = "Root"; };
struct vfs_node {};
using vfs_node_t = vfs_node *;
enum TaskStatus { RUNNING, START, CREATE, DEATH, OUT, ZOMBIE, WAIT };
struct thread_control_block;
using tcb_t = thread_control_block *;
struct process_control_block;
using process = process_control_block;
struct process_control_block
{
    page_directory_t *pagedir = nullptr;
    lock_queue *thread_queue = nullptr, *child_pcb = nullptr, *file_open = nullptr;
    lock_queue *virt_queue = nullptr, *ipc_queue = nullptr;
    process *parent_task = nullptr;
    TaskStatus status = RUNNING;
    uint32_t fd_cleanup_state = 0;
    tcb_t wait_owner = nullptr;
    UserInfo permission_user;
    size_t pid = 1, ppid = 0, queue_index = 0, child_index = 0, *file_open_shared_refs = nullptr;
    size_t envc = 0;
    char **envp = nullptr, *cmdline = nullptr;
    vfs_node_t tty = nullptr;
    void *xtttp_stc = nullptr;
    uint64_t brk_start = 0, brk_end = 0, brk_current = 0, mmap_start = 0;
    int task_level = 0, notify_pcor_pipe_read_fd = -1, notify_pcor_pipe_write_fd = -1;
    char name[32] = {};
};
using pcb_t = process *;
using xtttp_dtt = uint64_t;
struct Context
{
    uint64_t rflags, rip, rsp, cs, ss, es, ds, rdi, rsi, rdx, rax, rbx, rcx, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
};
using X64_REGS = Context;
struct thread_control_block
{
    pcb_t parent_group;
    TaskStatus status;
    int task_level, message_pipe_read_fd, message_pipe_write_fd;
    size_t tid, group_index, argc;
    char name[32];
    uint64_t kernel_stack, syscall_stack, user_stack, user_stack_top, fs, fs_base, main, eevdf_slice;
    bool owns_user_stack;
    Context context0;
    uint64_t fpu_context, actions[4], blocked, clear_child_tid;
    page_directory_t *tid_directory;
    UserInfo *user_info;
    char *str_cwd, **argv;
    vfs_node_t cwd;
};
static constexpr size_t PAGE_SIZE = 4096, KERNEL_STACK_SIZE = 16384, BIG_USER_STACK = 16384;
static constexpr uint64_t USER_BRK_START = 0x10000, USER_BRK_END = 0x20000, USER_MMAP_START = 0x30000;
static constexpr unsigned TASK_APPLICATION_LEVEL = 3;
enum ProcessCredentialSource { XPCS_SESSION, XPCS_INHERIT };
static UserInfo root_user, *current_user = &root_user;
static lock_queue process_list, initial_threads, initial_children, ready_queue;
static page_directory_t initial_directory;
static process initial;
static pcb_t kernel_group = &initial;
static lock_queue *pcb_group_queue = &process_list;
static spin_t create_thread_lock, scheduler_lock;
static thread_control_block creator{};
static tcb_t current = &creator;
static bool owner_referenced = true;
static tcb_t get_current_task() { return current; }
static tcb_t active_task_reference;
static bool scheduler_task_referenced(tcb_t task)
{
    return task == active_task_reference || (task == &creator && owner_referenced);
}
static bool scheduler_process_referenced(pcb_t process)
{ return owner_referenced && creator.parent_group == process; }
static uint64_t scheduler_disable_depth() { return depth; }
static void scheduler_restore_depth(uint64_t value) { depth = unsigned(value); }
static bool are_interrupts_enabled() { return irq; }
#define open_interrupt do { irq = true; } while (0)
#define close_interrupt do { irq = false; } while (0)
static void scheduler_yield() { runtime(); assert(false && "unexpected busy preparation"); }
static bool process_list_contains_locked(pcb_t process)
{ for (auto *n = process_list.head; n; n = n->next) if (n->data == process) return true; return false; }
static bool kill_proc_deferred(pcb_t process, int) { runtime(); process->status = DEATH; return true; }
static void free_envp(char **values)
{ if (values) { for (unsigned i = 0; values[i]; ++i) checked_free(values[i]); checked_free(values); } }
static size_t next_tid, next_pid;
static size_t alloc_tid() { return next_tid++; }
static size_t alloc_pid() { return ++next_pid; }
static void switch_to_user_mode() {}
static void jump_to_message(uint64_t) {}
static void save_fpu_context(uint64_t *) { runtime(); }
static bool fail_vfs, fail_user_stack, fail_stub;
static vfs_node_t vfs_open(const char *)
{ runtime(); return fail_vfs ? nullptr : static_cast<vfs_node_t>(checked_malloc(sizeof(vfs_node))); }
static int vfs_close(vfs_node_t node) { checked_free(node); return 0; }
static uint64_t alloc_frames(size_t pages) { return uintptr_t(checked_malloc(pages * PAGE_SIZE)); }
static void free_frames(uint64_t address, size_t) { checked_free(reinterpret_cast<void *>(address)); }
static void *phys_to_virt(uint64_t address) { return reinterpret_cast<void *>(address); }
static void *virt_to_phys(uint64_t address) { return reinterpret_cast<void *>(address); }
static uint64_t page_reserve_process_user_range(pcb_t process, uint64_t size)
{ runtime(); if (fail_user_stack) return 0; uint64_t out = process->mmap_start + 0x40000; process->mmap_start += size; return out; }
static void free_user_stack_mapping(tcb_t task) { runtime(); task->owns_user_stack = false; }
static bool ensure_message_entry_stub(page_directory_t *) { runtime(); return !fail_stub; }
static void procfs_on_new_task(pcb_t) { runtime(); }
static lock_queue *queue_init()
{
    auto *queue = static_cast<lock_queue *>(checked_calloc(1, sizeof(lock_queue)));
    return queue;
}
static size_t *alloc_fd_table_ref()
{ auto *ref = static_cast<size_t *>(checked_malloc(sizeof(size_t))); if (ref) *ref = 1; return ref; }
static vfs_node_t alloc_default_tty() { return static_cast<vfs_node_t>(checked_malloc(sizeof(vfs_node))); }
static char **copy_envp(char **source)
{
    (void)source;
    return static_cast<char **>(checked_calloc(1, sizeof(char *)));
}
static size_t envp_length(char **source)
{
    size_t count = 0;
    while (source && source[count]) ++count;
    return count;
}
static char **environment_for_user(const char *, size_t *count)
{
    runtime();
    *count = current_user->envc;
    return copy_envp(current_user->envp);
}
static char *checked_strdup(const char *source)
{ auto *out = static_cast<char *>(checked_malloc(strlen(source) + 1)); if (out) strcpy(out, source); return out; }
static page_directory_t *get_kernel_pagedir() { return &initial_directory; }
static void permissions_process_init(pcb_t process, pcb_t, ProcessCredentialSource)
{ runtime(); process->permission_user = root_user; }
static void free_partial_process(pcb_t process, bool owns_directory)
{
    runtime(); assert(!owns_directory);
    for (auto *queue : {process->thread_queue, process->child_pcb, process->file_open,
                       process->virt_queue, process->ipc_queue})
    { if (queue) { assert(!queue->head); checked_free(queue); } }
    checked_free(process->file_open_shared_refs);
    checked_free(process->tty);
    checked_free(process->cmdline);
    checked_free(process->xtttp_stc);
    free_envp(process->envp);
    checked_free(process);
}
static size_t queue_enqueue_preallocated(lock_queue *, void *, lock_node *, lock_node **, size_t *);
static bool queue_detach_preallocated(lock_queue *, lock_node *);
static bool scheduler_fail;
static size_t add_task_preallocated(tcb_t task, lock_node *node)
{
    spin_lock(&scheduler_lock);
    if (scheduler_fail) { spin_unlock(&scheduler_lock); return size_t(-1); }
    task->status = START;
    size_t index = queue_enqueue_preallocated(&ready_queue, task, node, nullptr, nullptr);
    spin_unlock(&scheduler_lock);
    return index;
}
#define malloc checked_malloc
#define calloc checked_calloc
#define aligned_alloc checked_aligned_alloc
#define free checked_free
#define strdup checked_strdup
#include "queue.inc"
static bool process_termination_requested(pcb_t) { return false; }
static bool process_has_kernel_operations(pcb_t) { return false; }
#include "registry.inc"
static bool fail_tid_copy;
static bool copy_to_user_pagedir(page_directory_t *, void *, const void *, size_t);
static unsigned tid_wakes;
static unsigned futex_exits;
static void futex_thread_exit(tcb_t task)
{
    runtime();
    assert(task && task->status == DEATH && active_task_reference != task);
    ++futex_exits;
}
static int futex_wake_user(page_directory_t *directory, uint32_t *address, bool private_key,
                           uint32_t count, uint32_t bitset)
{
    runtime();
    assert(directory && *address == 0 && !private_key && count == 1 && bitset == ~0U);
    ++tid_wakes;
    return 0;
}
#include "production.inc"
#undef malloc
#undef calloc
#undef aligned_alloc
#undef free
#undef strdup
static bool copy_to_user_pagedir(page_directory_t *directory, void *out, const void *in, size_t size)
{
    runtime();
    assert(directory == initial.pagedir);
    if (fail_tid_copy) return false;
    std::memcpy(out, in, size);
    return true;
}

static void consume_ready()
{
    runtime();
    while (ready_queue.head)
    {
        auto *schedule_node = ready_queue.head;
        auto *task = static_cast<tcb_t>(schedule_node->data);
        assert(queue_detach_preallocated(&ready_queue, schedule_node));
        lock_node *group_node = task->parent_group->thread_queue->head;
        while (group_node && group_node->data != task) group_node = group_node->next;
        assert(group_node && queue_detach_preallocated(task->parent_group->thread_queue, group_node));
        ProcessPreparation temporary{};
        temporary.draft = task;
        temporary.opened_cwd = task->cwd;
        temporary.cwd = task->str_cwd;
        temporary.arguments = task->argv;
        temporary.group_node = group_node;
        temporary.schedule_node = schedule_node;
        cleanup_thread_draft(&temporary);
    }
}
static lock_node root_entry{&initial, nullptr, nullptr, 0};
static char *owned_cwd() { return checked_strdup("/"); }
static char **owned_arguments()
{
    auto **args = static_cast<char **>(checked_calloc(2, sizeof(char *)));
    args[0] = checked_strdup("test");
    return args;
}
static void entry() {}
static void test_threads_and_every_preparation_failure()
{
    unsigned baseline = unsigned(live.size());
    allocation_index = 0;
    assert(int64_t(create_user_thread((void *)entry, owned_arguments(), 1, (char *)"app", &initial, owned_cwd())) >= 0);
    unsigned points = allocation_index;
    assert(ready_queue.head && !process_preparations);
    auto *task = static_cast<tcb_t>(ready_queue.head->data);
    assert(task->fs == 0 && task->fs_base == 0 && task->eevdf_slice == 1000000ULL);
    consume_ready();
    assert(live.size() == baseline);
    // Inputs belong to the caller until after failure injection is armed.
    for (unsigned point = 4; point <= points; ++point)
    {
        char *cwd = owned_cwd(); char **args = owned_arguments();
        allocation_index = 3; fail_allocation = point;
        size_t result = create_user_thread((void *)entry, args, 1, (char *)"failure", &initial, cwd);
        fail_allocation = 0;
        assert(int64_t(result) < 0 && !ready_queue.head && !initial.thread_queue->head);
        assert(!process_preparations && live.size() == baseline);
    }
    for (unsigned phase = 0; phase < 4; ++phase)
    {
        fail_vfs = phase == 0; fail_user_stack = phase == 1; fail_stub = phase == 2; scheduler_fail = phase == 3;
        size_t result = create_message_thread((void *)entry, (char *)"message", &initial, owned_cwd(), 50);
        assert(int64_t(result) < 0 && !process_preparations && !ready_queue.head && !initial.thread_queue->head);
        assert(live.size() == baseline);
    }
    fail_vfs = fail_user_stack = fail_stub = scheduler_fail = false;
    creator.fs = 7; creator.fs_base = 0x12345;
    assert(int64_t(create_message_thread((void *)entry, (char *)"message", &initial, owned_cwd(), 50)) >= 0);
    task = static_cast<tcb_t>(ready_queue.head->data);
    assert(task->fs == 7 && task->fs_base == 0x12345 && !task->eevdf_slice && task->context0.rdi == 50);
    consume_ready();
    // Clone uses the same preemptible allocation and publication transaction,
    // but resumes its supplied stack with a distinct user FS base.
    int parent_tid = -1, child_tid = -1;
    ThreadCloneState clone{};
    clone.registers.rcx = (uint64_t)entry;
    clone.registers.r11 = 0x202;
    clone.registers.rbx = 0xabc;
    clone.flags = CLONE_SETTLS_FLAG | CLONE_PARENT_SETTID_FLAG | CLONE_CHILD_SETTID_FLAG |
                  CLONE_CHILD_CLEARTID_FLAG;
    clone.stack = 0x28000; clone.tls = 0x21000;
    clone.parent_tid = &parent_tid; clone.child_tid = &child_tid;
    size_t cloned = prepare_application_thread((void *)entry, nullptr, 0, (char *)"clone", &initial,
                                                owned_cwd(), false, 0, &clone);
    assert(int64_t(cloned) >= 0 && parent_tid == int(cloned) && child_tid == int(cloned));
    task = static_cast<tcb_t>(ready_queue.head->data);
    assert(task->fs == 0 && task->fs_base == clone.tls && !task->owns_user_stack);
    assert(task->context0.rip == uint64_t(entry) && task->context0.rsp == clone.stack && task->context0.rbx == 0xabc);
    assert(task->clear_child_tid == uint64_t(&child_tid) && task->tid_directory == initial.pagedir);
    task->status = DEATH;
    // A dead worker can still be retained by a CPU. Reaper publication of TID
    // zero must wait, while keeping the live process and all its VMAs pinned.
    active_task_reference = task;
    reap_quiesced_thread_tids();
    assert(child_tid == int(cloned) && task->clear_child_tid && !process_preparations);
    assert(tid_wakes == 0 && futex_exits == 0);
    active_task_reference = nullptr;
    fail_allocation = allocation_index + 1;
    reap_quiesced_thread_tids();
    fail_allocation = 0;
    assert(child_tid == int(cloned) && !process_preparations);
    auto *held_pin = process_preparation_acquire(&initial);
    assert(held_pin);
    reap_quiesced_thread_tids();
    assert(child_tid == int(cloned) && held_pin->depth == 1);
    process_preparation_release(held_pin);
    initial.fd_cleanup_state = 4;
    reap_quiesced_thread_tids();
    assert(child_tid == int(cloned) && !process_preparations);
    initial.fd_cleanup_state = 0;
    reap_quiesced_thread_tids();
    assert(child_tid == 0 && !task->clear_child_tid && !task->tid_directory && !process_preparations);
    assert(tid_wakes == 1 && futex_exits == 1);
    consume_ready();
    assert(live.size() == baseline);
    fail_tid_copy = true;
    assert(int64_t(prepare_application_thread((void *)entry, nullptr, 0, (char *)"clone-copy-fail", &initial,
                                              owned_cwd(), false, 0, &clone)) == -EFAULT);
    fail_tid_copy = false;
    assert(live.size() == baseline && !ready_queue.head && !process_preparations);
    scheduler_fail = true; parent_tid = child_tid = -1;
    assert(int64_t(prepare_application_thread((void *)entry, nullptr, 0, (char *)"clone-publish-fail", &initial,
                                              owned_cwd(), false, 0, &clone)) == -EAGAIN);
    scheduler_fail = false;
    assert(parent_tid == 0 && child_tid == 0 && live.size() == baseline && !process_preparations);
    // Another CPU may finish and reap the new task immediately at publication.
    after_unlock = [](spin_t *lock)
    {
        if (lock == &create_thread_lock && ready_queue.head)
        { after_unlock = nullptr; consume_ready(); }
    };
    assert(int64_t(create_user_thread((void *)entry, nullptr, 0, (char *)"instant", &initial, owned_cwd())) >= 0);
    after_unlock = nullptr;
    assert(live.size() == baseline && !process_preparations);
}
static void dispose_child(pcb_t child)
{
    lock_node *global = process_list.head;
    while (global && global->data != child) global = global->next;
    lock_node *family = initial.child_pcb->head;
    while (family && family->data != child) family = family->next;
    assert(global && family);
    assert(queue_detach_preallocated(&process_list, global));
    assert(queue_detach_preallocated(initial.child_pcb, family));
    checked_free(global); checked_free(family);
    free_partial_process(child, false);
}
static void test_constructor_atomic_publication_and_failures()
{
    unsigned baseline = unsigned(live.size());
    ProcessPreparation *pin = nullptr;
    allocation_index = 0;
    pcb_t child = create_process_group_prepared("child", nullptr, &initial_directory,
                                                (char *)"", XPCS_SESSION, &pin);
    assert(child && pin && process_has_preparation(child) && child->thread_queue && child->file_open);
    unsigned points = allocation_index;
    process_preparation_release(pin);
    dispose_child(child);
    assert(live.size() == baseline);
    for (unsigned point = 1; point <= points; ++point)
    {
        allocation_index = 0; fail_allocation = point;
        child = create_process_group_prepared("oom", nullptr, &initial_directory, (char *)"", XPCS_SESSION, &pin);
        fail_allocation = 0;
        assert(!child && !pin && !process_preparations && process_list.size == 1 && !initial_children.head);
        assert(live.size() == baseline);
    }
    initial_children.next_index = size_t(-1);
    child = create_process_group_prepared("overflow", nullptr, &initial_directory, (char *)"", XPCS_SESSION, &pin);
    assert(!child && !pin && live.size() == baseline && !process_preparations);
    initial_children.next_index = 0;
    process_list.next_index = size_t(-1);
    child = create_process_group_prepared("overflow", nullptr, &initial_directory, (char *)"", XPCS_SESSION, &pin);
    assert(!child && !pin && live.size() == baseline && !process_preparations);
    process_list.next_index = 1;
}
static void test_collection_race_recursion_and_abandoned_owner()
{
    unsigned baseline = unsigned(live.size());
    owner_referenced = false;
    before_lock = [](spin_t *lock)
    {
        if (lock != &preparation_lock) return;
        before_lock = nullptr;
        // Acquisition passed its initial validation, but collection claimed
        // the process before the registry lock could publish a pin.
        assert(claim_process_collection(&initial) == 1);
    };
    assert(!process_preparation_acquire(&initial));
    assert(initial.fd_cleanup_state == 3 && !process_preparations && live.size() == baseline);
    initial.fd_cleanup_state = 0;
    owner_referenced = true;
    auto *outer = process_preparation_acquire(&initial);
    assert(outer && process_preparation_acquire(&initial) == outer && outer->depth == 2);
    process_preparation_release(outer);
    assert(outer->depth == 1 && process_has_preparation(&initial));
    owner_referenced = false;
    assert(claim_process_collection(&initial) == 2); // Registry pin defeats collection.
    initial.fd_cleanup_state = 0;
    owner_referenced = true;
    process_preparation_release(outer);
    ProcessPreparation *pin = nullptr;
    pcb_t child = create_process_group_prepared("abandon", nullptr, &initial_directory, (char *)"", XPCS_SESSION, &pin);
    assert(child && pin);
    pin->draft = alloc_zeroed_tcb();
    pin->draft->parent_group = child;
    pin->draft->kernel_stack = alloc_frames(KERNEL_STACK_SIZE / PAGE_SIZE) + KERNEL_STACK_SIZE;
    pin->cwd = owned_cwd();
    pin->opened_cwd = vfs_open("/");
    pin->arguments = owned_arguments();
    pin->group_node = static_cast<lock_node *>(checked_malloc(sizeof(lock_node)));
    pin->schedule_node = static_cast<lock_node *>(checked_malloc(sizeof(lock_node)));
    creator.status = DEATH;
    abandon_process_preparations(&creator);
    assert(process_has_preparation(child)); // Terminal current/selected stacks remain pinned.
    owner_referenced = false;
    abandon_process_preparations(&creator);
    assert(!process_has_preparation(child) && child->status == DEATH);
    creator.status = RUNNING; owner_referenced = true;
    dispose_child(child);
    assert(live.size() == baseline);
}
static void test_entry_state_restoration_and_nested_rejection()
{
    unsigned baseline = unsigned(live.size());
    char *cwd = owned_cwd(); char **args = owned_arguments();
    depth = 2; irq = false;
    assert(int64_t(create_user_thread((void *)entry, args, 1, (char *)"nested", &initial, cwd)) == -EWOULDBLOCK);
    assert(depth == 2 && !irq);
    depth = 0; irq = true;
    checked_free(cwd); free_envp(args); // Precondition rejection did not take ownership.
    cwd = owned_cwd(); args = owned_arguments(); irq = false;
    assert(int64_t(create_user_thread(nullptr, args, 1, (char *)"invalid", &initial, cwd)) == -EINVAL);
    assert(!irq && !depth);
    irq = true;
    assert(live.size() == baseline && !process_preparations);
}
int main()
{
    initial.pagedir = &initial_directory;
    initial.thread_queue = &initial_threads;
    initial.child_pcb = &initial_children;
    initial.pid = 0;
    creator.parent_group = &initial;
    creator.status = RUNNING;
    creator.tid = 17;
    process_list.head = process_list.tail = process_list.rr_cursor = &root_entry;
    process_list.size = process_list.next_index = 1;
    test_threads_and_every_preparation_failure();
    test_constructor_atomic_publication_and_failures();
    test_collection_race_recursion_and_abandoned_owner();
    test_entry_state_restoration_and_nested_rejection();
    assert(live.empty() && !process_preparations && !locks && !depth && irq);
    puts("prepared user/message threads: IRQ/lock bounds, OOM rollback, immediate exit, PCB pin/collection race passed");
}
