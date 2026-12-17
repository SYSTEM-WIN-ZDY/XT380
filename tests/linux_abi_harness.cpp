#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>
#include <cerrno>

namespace kernel
{
static constexpr int EOK = 0;
#include "types.inc"

struct page_directory_t { int identity; };
struct spin_t { std::mutex mutex; };
static thread_local unsigned held_locks;
struct KernelOperationScope
{
    KernelOperationScope() { assert(!held_locks); }
    ~KernelOperationScope() { assert(!held_locks); }
};
static void spin_lock(spin_t *lock) { lock->mutex.lock(); ++held_locks; }
static void spin_unlock(spin_t *lock) { --held_locks; lock->mutex.unlock(); }
#define SPIN_INIT {}
#include "pid_identity.inc"
#undef SPIN_INIT

struct lock_node { void *data; lock_node *next; };
struct lock_queue { spin_t lock; lock_node *head = nullptr; };
#define queue_foreach(queue, node) for (lock_node *node = (queue)->head; node; node = node->next)
enum TaskStatus { CREATE, RUNNING, WAIT, DEATH, START, FUTEX, OUT, ZOMBIE };
struct process_control_block
{
    bool linux_abi = true;
    page_directory_t *pagedir;
    lock_queue *thread_queue;
    size_t pid;
    size_t process_group_id = 1, session_id = 1;
    LinuxPidIdentity *linux_pid_identity = nullptr, *linux_group_identity = nullptr;
    uint32_t permission_user = 1000;
    bool linux_rlimit_data_initialized = false;
    uint64_t linux_rlimit_data_current = 0, linux_rlimit_data_max = 0;
    TaskStatus status = RUNNING;
    spin_t linux_signal_lock;
    sigaction_t linux_actions[64] = {};
};
struct thread_control_block
{
    process_control_block *parent_group;
    const char *name = "probe";
    TaskStatus status = RUNNING;
    size_t tid = 1;
    LinuxPidIdentity *linux_tid_identity = nullptr;
    bool restricted = false;
    uint32_t cpu_id = 3;
    uint64_t signal = 0, blocked = 0;
    uint64_t wait_saved_sigmask = 0;
    bool wait_restore_sigmask = false;
    sigaction_t actions[64] = {};
    void *sas_ss_sp = nullptr;
    size_t sas_ss_size = 0;
    int sas_ss_flags = SS_DISABLE;
    std::mutex sleep_lock;
    std::condition_variable ready;
    bool kernel_exit_pending = false;
};
static thread_local tcb_t current;
static tcb_t get_current_task() { return current; }
static bool task_fs_is_restricted(tcb_t task) { return task->restricted; }
static uint32_t user_uid(const uint32_t *uid) { return *uid; }
static pcb_t kernel_group;
static lock_queue *pcb_group_queue;
static tcb_t found_thread(pcb_t process, int tid)
{
    std::lock_guard<std::mutex> lock(process->thread_queue->lock.mutex);
    queue_foreach(process->thread_queue, node)
    {
        auto *thread = static_cast<tcb_t>(node->data);
        if (thread->tid == static_cast<size_t>(tid)) return thread;
    }
    return nullptr;
}
static bool scheduler_is_enabled() { return true; }
static std::atomic<unsigned> parked{0};
static std::function<void()> before_park;
static int scheduler_wake_task_cpu(tcb_t task)
{
    std::lock_guard<std::mutex> lock(task->sleep_lock);
    TaskStatus waiting = WAIT;
    const bool woken =
        __atomic_compare_exchange_n(&task->status, &waiting, START, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    task->ready.notify_all();
    return woken ? static_cast<int>(task->cpu_id) : -1;
}
static void scheduler_wake_task(tcb_t task) { scheduler_wake_task_cpu(task); }
static void scheduler_request_reschedule(unsigned) { assert(!held_locks); }
static void scheduler_wait_event(const uint32_t *event, uint64_t ns)
{
    assert(!held_locks);
    if (before_park) { auto hook = std::move(before_park); before_park = {}; hook(); }
    std::unique_lock<std::mutex> lock(current->sleep_lock);
    ++parked;
    auto ready = [&] { return __atomic_load_n(event, __ATOMIC_ACQUIRE) || signals_pending_quick(current); };
    if (ns == ~0ULL) current->ready.wait(lock, ready);
    else current->ready.wait_for(lock, std::chrono::nanoseconds(ns), ready);
}
static uint64_t bootNanoTime()
{
    assert(!held_locks);
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void scheduler_yield() { assert(!held_locks); std::this_thread::yield(); }
#define open_interrupt do {} while (false)
static void kill_proc(pcb_t, int, bool) { throw std::runtime_error("unexpected fatal signal"); }
static void write_serial_fmt(const char *, ...) { assert(!held_locks); }
static std::recursive_mutex memory_lock;
static void mm_op_lock_acquire() { assert(!held_locks); memory_lock.lock(); }
static void mm_op_lock_release() { memory_lock.unlock(); }
static std::vector<std::pair<uint64_t, size_t>> regions;
static void user_region(void *address, size_t size) { regions.emplace_back((uint64_t)address, size); }
static bool user_range_mapped(page_directory_t *, const void *address, size_t size, bool = false)
{
    assert(!held_locks);
    uint64_t start = (uint64_t)address;
    for (const auto &range : regions)
        if (start >= range.first && start - range.first <= range.second &&
            size <= range.second - (start - range.first)) return true;
    return false;
}
static bool check_user_overflow(uint64_t address, uint64_t size)
{ return address >= 0x800000000000ULL || size > 0x800000000000ULL - address; }
static bool copy_from_user_pagedir(page_directory_t *directory, void *to, const void *from, size_t size)
{
    if (!user_range_mapped(directory, from, size)) return false;
    memcpy(to, from, size);
    return true;
}
static bool copy_to_user_pagedir(page_directory_t *directory, void *to, const void *from, size_t size)
{
    if (!user_range_mapped(directory, to, size)) return false;
    memcpy(to, from, size);
    return true;
}
static uint64_t translate_address(page_directory_t *, uint64_t address) { return address; }
static void *phys_to_virt(uint64_t address) { return (void *)address; }
static std::atomic<int> allocations{0};
static void *calloc(size_t count, size_t size)
{
    assert(!held_locks);
    void *result = ::calloc(count, size);
    if (result) ++allocations;
    return result;
}
static void free(void *pointer)
{
    assert(!held_locks);
    if (pointer) --allocations;
    ::free(pointer);
}
#include "signals.inc"
#include "futex.inc"
struct clone_args
{
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup;
};
static uint64_t clone_stack, clone_flags;
static uint64_t linux_desktop_sandbox_clone(uint64_t flags, uint64_t stack, int *, int *, uint64_t, X64_REGS *)
{ clone_stack = stack; clone_flags = flags; return 99; }
static page_directory_t *current_user_pagedir() { return current->parent_group->pagedir; }
static int process_query_identity(int pid, bool session)
{
    pcb_t process = current->parent_group;
    if (process->pid != size_t(pid)) return -ESRCH;
    return session ? process->session_id : process->process_group_id;
}
static size_t get_cpu_num() { return 4; }
struct utsname { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };
struct rlimit { uint64_t rlim_cur, rlim_max; };
#define KN_NAME "XSK"
#define OS_VERSION "native-test-version"
#define unlikely(value) (value)
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__, [[maybe_unused]] X64_REGS *regs)
#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#include "syscalls.inc"
#undef sys_
#undef SYSCALL_FAULT_
}

static void await(const std::function<bool()> &ready)
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!ready()) { assert(std::chrono::steady_clock::now() < deadline); std::this_thread::yield(); }
}

int main()
{
    using namespace kernel;
    page_directory_t directory{1}, other_directory{2};
    lock_queue threads;
    process_control_block process;
    process.pagedir = &directory; process.thread_queue = &threads; process.pid = 1;
    thread_control_block main_task;
    main_task.parent_group = &process;
    current = &main_task;
    signal_init();
    uint32_t word = 7;
    user_region(&word, sizeof(word));
    assert(futex_wait_user(&directory, &word, 8, true, ~0U, ~0ULL) == -EAGAIN);
    assert(futex_wait_user(&directory, &word, 7, true, 0, ~0ULL) == -EINVAL);
    assert(futex_wait_user(&directory, (uint32_t *)((char *)&word + 1), 7, true, 1, 0) == -EINVAL);
    assert(futex_wait_user(&directory, nullptr, 7, true, 1, 0) == -EFAULT);
    assert(futex_wait_user(&directory, &word, 7, true, 1, bootNanoTime()) == -ETIMEDOUT);
    assert(allocations == 0);

    // The wake happens after queue registration but before WAIT publication.
    before_park = [&] { assert(futex_wake_user(&directory, &word, true, 1, 1) == 1); };
    assert(futex_wait_user(&directory, &word, 7, true, 1, ~0ULL) == 0);
    assert(futex_wake_user(&directory, &word, true, 1, 1) == 0 && allocations == 0);

    std::vector<std::thread> workers;
    thread_control_block tasks[8];
    int results[8] = {};
    unsigned previous = parked;
    for (unsigned i = 0; i < 8; ++i)
    {
        tasks[i].parent_group = &process; tasks[i].tid = i + 2;
        workers.emplace_back([&, i] {
            current = &tasks[i];
            results[i] = futex_wait_user(&directory, &word, 7, true, i < 4 ? 1 : 2, ~0ULL);
        });
    }
    await([&] { return parked >= previous + 8; });
    assert(futex_wake_user(&other_directory, &word, true, 8, ~0U) == 0);
    assert(futex_wake_user(&directory, &word, true, 3, 1) == 3);
    assert(futex_wake_user(&directory, &word, true, 8, 2) == 4);
    assert(futex_wake_user(&directory, &word, true, 8, 1) == 1);
    for (auto &worker : workers) worker.join();
    for (int result : results) assert(result == 0);
    assert(allocations == 0);

    previous = parked;
    std::thread shared([&] {
        current = &tasks[0];
        assert(futex_wait_user(&directory, &word, 7, false, 1, ~0ULL) == 0);
    });
    await([&] { return parked > previous; });
    assert(futex_wake_user(&other_directory, &word, false, 1, 1) == 1);
    shared.join();

    // Simulate a thread killed while blocked: its abandoned registry record
    // is reclaimed only by the quiescent exit hook, outside all spin locks.
    before_park = [] { throw std::runtime_error("terminal"); };
    try { futex_wait_user(&directory, &word, 7, true, 1, ~0ULL); assert(false); }
    catch (const std::runtime_error &) {}
    assert(allocations == 1);
    main_task.status = DEATH;
    assert(futex_wake_user(&directory, &word, true, 1, 1) == 0);
    futex_thread_exit(&main_task);
    main_task.status = RUNNING;
    assert(allocations == 0);

    alignas(16) uint8_t entry[1024] = {};
    X64_REGS *regs = (X64_REGS *)(entry + 512);
    regs->cs = 0x23; regs->ss = 0x1b; regs->rip = 0x401000; regs->rax = 1234; regs->rflags = 0x202;
    constexpr uint64_t rlimit_stack = 3;
    struct rlimit limit = {};
    user_region(&limit, sizeof(limit));
    assert(sys_prlimit64(0, rlimit_stack, nullptr, &limit, regs) == 0);
    assert(limit.rlim_cur == CONFIG_USER_STACK_SIZE && limit.rlim_max == CONFIG_USER_STACK_SIZE);
    constexpr uint64_t rlimit_data = 2;
    struct rlimit requested{4096, 8192};
    user_region(&requested, sizeof(requested));
    assert(sys_prlimit64(0, rlimit_data, &requested, &limit, regs) == 0);
    assert(limit.rlim_cur == UINT64_MAX && limit.rlim_max == UINT64_MAX);
    assert(sys_prlimit64(0, rlimit_data, nullptr, &limit, regs) == 0);
    assert(limit.rlim_cur == requested.rlim_cur && limit.rlim_max == requested.rlim_max);
    utsname identity;
    user_region(&identity, sizeof(identity));
    assert(sys_uname(&identity, regs) == 0);
    unsigned major, minor, patch;
    assert(sscanf(identity.release, "%u.%u.%u", &major, &minor, &patch) == 3);
    assert(major > 3 || (major == 3 && minor >= 2)); // The staged static glibc requires Linux 3.2.
    assert(strcmp(identity.sysname, "Linux") == 0 && strcmp(identity.machine, "x86_64") == 0);
    process.linux_abi = false;
    assert(sys_uname(&identity, regs) == 0);
    assert(strcmp(identity.sysname, KN_NAME) == 0 && strcmp(identity.release, "2.1.0") == 0);
    assert(strcmp(identity.version, OS_VERSION) == 0);
    process.linux_abi = true;
    assert(int64_t(sys_uname(nullptr, regs)) == -EINVAL);
    assert(int64_t(sys_uname((utsname *)1, regs)) == -EFAULT);
    uint8_t user_stack[16384], alternate_stack[8192];
    memset(user_stack, 0xa5, sizeof(user_stack));
    user_region(user_stack, sizeof(user_stack)); user_region(alternate_stack, sizeof(alternate_stack));
    regs->rsp = (uint64_t)(user_stack + sizeof(user_stack));
    uint32_t processor = 77, numa = 77;
    user_region(&processor, sizeof(processor)); user_region(&numa, sizeof(numa));
    assert(sys_getcpu(&processor, &numa, nullptr, regs) == 0 && processor == 3 && numa == 0);
    processor = 77;
    assert(int64_t(sys_getcpu(&processor, (uint32_t *)1, nullptr, regs)) == -EFAULT && processor == 77);
    assert(sys_getcpu(nullptr, nullptr, nullptr, regs) == 0);
    uint64_t affinity = 0;
    user_region(&affinity, sizeof(affinity));
    assert(sys_sched_getaffinity(0, sizeof(affinity), &affinity, regs) == sizeof(affinity) && affinity == 15);
    assert(int64_t(sys_sched_getaffinity(0, 1, &affinity, regs)) == -EINVAL);

    lock_node affinity_thread{&tasks[0], nullptr};
    lock_node affinity_process{&process, nullptr};
    lock_queue affinity_processes;
    affinity_processes.head = &affinity_process;
    pcb_group_queue = &affinity_processes;
    threads.head = &affinity_thread;
    main_task.tid = 31;
    affinity = 0;
    assert(sys_sched_getaffinity(31, sizeof(affinity), &affinity, regs) == sizeof(affinity) && affinity == 15);
    affinity = 0;
    assert(sys_sched_getaffinity(tasks[0].tid, sizeof(affinity), &affinity, regs) == sizeof(affinity) && affinity == 15);
    affinity = 0;
    main_task.restricted = true;
    assert(int64_t(sys_sched_getaffinity(tasks[0].tid, sizeof(affinity), &affinity, regs)) == -ESRCH && !affinity);
    main_task.restricted = false;
    assert(int64_t(sys_sched_getaffinity(32, sizeof(affinity), &affinity, regs)) == -ESRCH && affinity == 0);
    main_task.tid = 1;
    threads.head = nullptr;
    pcb_group_queue = nullptr;
    clone_args clone = {};
    user_region(&clone, sizeof(clone));
    clone.flags = 0x10f00; clone.pidfd = (uint64_t)&processor;
    clone.stack = (uint64_t)user_stack; clone.stack_size = sizeof(user_stack);
    assert(sys_clone3(&clone, sizeof(clone), regs) == 99);
    assert(clone_stack == clone.stack + clone.stack_size && clone_flags == clone.flags);
    assert(int64_t(sys_clone3(&clone, 63, regs)) == -EINVAL);
    clone.stack_size = 0;
    assert(int64_t(sys_clone3(&clone, sizeof(clone), regs)) == -EINVAL);
    clone.stack_size = sizeof(user_stack); clone.flags |= 0x1000;
    assert(int64_t(sys_clone3(&clone, sizeof(clone), regs)) == -ENOSYS);
    ((uint32_t *)entry)[6] = 0x1f80; ((uint32_t *)entry)[7] = 0xffbf;
    entry[160] = 0x7b;
    sigaction_t action = {(sighandler_t)0x402000, 4U | SA_ONSTACK, (void (*)())0x403000, 0};
    user_region(&action, sizeof(action));
    assert(syscall_sig_action(SIGSEGV, &action, nullptr) == 0);
    assert(syscall_sig_action(64, &action, nullptr) == 0);
    assert(handler_for(&tasks[0], SIGSEGV) == action.sa_handler);
    main_task.sas_ss_sp = alternate_stack; main_task.sas_ss_size = sizeof(alternate_stack); main_task.sas_ss_flags = 0;
    main_task.blocked = 1ULL << 62;
    assert(signal_deliver_fault(regs, SIGSEGV, 2, 0x12345000, 14, 7));
    auto *frame = (LinuxSignalFrame *)regs->rsp;
    assert(regs->rdi == SIGSEGV && regs->rsi == (uint64_t)&frame->info && regs->rdx == (uint64_t)&frame->context);
    assert(regs->rsp % 16 == 8 && frame->info.address == 0x12345000 && frame->info.code == 2);
    assert(frame->context.machine.arch.rip == 0x401000 && frame->context.machine.arch.trapno == 14);
    assert(frame->context.mask == (1ULL << 62) && (main_task.sas_ss_flags & SS_ONSTACK));
    auto *fp = (uint8_t *)frame->context.machine.arch.fpstate;
    assert((uint64_t)fp % 64 == 0 && fp[160] == 0x7b);
    for (size_t i = 416; i < 512; ++i) assert(fp[i] == 0);
    frame->context.machine.arch.rip = 0x404000;
    frame->context.machine.arch.eflags = ~0ULL;
    ((uint32_t *)fp)[6] = ~0U;
    regs->rsp += 8; // Handler ret has consumed the restorer address.
    assert(signal_return(regs) == 1234 && regs->rip == 0x404000);
    assert(!(regs->rflags & ((3ULL << 12) | (1ULL << 14) | (1ULL << 17))));
    assert(((uint32_t *)entry)[6] == 0xffbf && main_task.sas_ss_flags == 0);
    assert(main_task.blocked == (1ULL << 62));
    for (uint8_t byte : user_stack) assert(byte == 0xa5);

    lock_node second{&tasks[0], nullptr}, first{&main_task, &second};
    threads.head = &first;
    tasks[0].tid = 55;
    assert(signal_send_thread(&process, 55, SIGUSR2) == 0);
    assert(tasks[0].signal == (1ULL << (SIGUSR2 - 1)) && main_task.signal == 0);
    uint64_t mask = ~0ULL;
    assert(signal_setmask(SIG_SETMASK, &mask, nullptr) == 0);
    assert(!(main_task.blocked & ((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)))));

    // Native XAPI keeps its existing frame and signal-bit convention.
    process.linux_abi = false; main_task.blocked = 0;
    main_task.sas_ss_flags = SS_DISABLE;
    action.sa_flags = 0;
    assert(syscall_sig_action(SIGUSR1, &action, nullptr) == 0);
    regs->rsp = (uint64_t)(user_stack + sizeof(user_stack)); regs->rip = 0x405000;
    main_task.signal = SIGMASK(SIGUSR1);
    assert(signal_deliver_pending(regs) && regs->rdi == SIGUSR1 && regs->rsi == 0 && regs->rdx == 0);
    regs->rsp += 8;
    assert(signal_return(regs) == 1234 && regs->rip == 0x405000);
    puts("PASS: futex queue/wake race, bitsets, private/shared keys, exit; Linux signal/FPU context and native ABI");
}
