// SPDX-License-Identifier: Apache-2.0
// Native x86_64 FPU state across lazy #PF, syscalls and timer task switches.
#include "x3api.h"
#include "libsys.h"

static constexpr unsigned PAGE_BYTES = 4096;
static constexpr unsigned PAGE_SAMPLES = 16;
static constexpr unsigned STACK_BYTES = 65536;
static constexpr unsigned THREADS = 3;
static constexpr unsigned SYSCALL_SAMPLES = 100;
static constexpr unsigned TIMER_SAMPLES = 4;

struct alignas(16) ProbeState
{
    unsigned char original[512];
    unsigned char expected[512];
    unsigned char observed[512];
};

static bool equal_bytes(const unsigned char *left, const unsigned char *right, unsigned count)
{
    while (count--)
        if (*left++ != *right++) return false;
    return true;
}

static void initialize_probe_state(ProbeState *state, unsigned seed)
{
    alignas(16) unsigned long long pattern[32];
    memset(state, 0, sizeof(*state));
    for (unsigned i = 0; i < 32; ++i)
        pattern[i] = 0x1122334455667788ULL ^ (0x0101010101010101ULL * (i + seed * 37));
    unsigned short control = seed & 1 ? 0x077f : 0x0b7f;
    unsigned mxcsr = seed & 1 ? 0x3f80 : 0x5f80;
    // Construct a valid legacy FPU image, including every XMM register. Each
    // probe restores the original state before returning to compiler code.
    __asm__ __volatile__("fxsave64 (%0)\n\tfninit\n\tfld1\n\tfldcw (%2)\n\tldmxcsr (%3)\n\t"
                         "movdqu 0(%4),%%xmm0\n\tmovdqu 16(%4),%%xmm1\n\t"
                         "movdqu 32(%4),%%xmm2\n\tmovdqu 48(%4),%%xmm3\n\t"
                         "movdqu 64(%4),%%xmm4\n\tmovdqu 80(%4),%%xmm5\n\t"
                         "movdqu 96(%4),%%xmm6\n\tmovdqu 112(%4),%%xmm7\n\t"
                         "movdqu 128(%4),%%xmm8\n\tmovdqu 144(%4),%%xmm9\n\t"
                         "movdqu 160(%4),%%xmm10\n\tmovdqu 176(%4),%%xmm11\n\t"
                         "movdqu 192(%4),%%xmm12\n\tmovdqu 208(%4),%%xmm13\n\t"
                         "movdqu 224(%4),%%xmm14\n\tmovdqu 240(%4),%%xmm15\n\t"
                         "fxsave64 (%1)\n\tfxrstor64 (%0)"
                         :
                         : "r"(state->original), "r"(state->expected), "r"(&control), "r"(&mxcsr), "r"(pattern)
                         : "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
                           "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
}

static bool check_probe_state(const ProbeState *state)
{
    const auto *actual = state->observed;
    const auto *expected = state->expected;
    // Compare defined state only: x87 control/status/tag, MXCSR, live ST0 and
    // XMM0-15. FXSAVE reserved bytes and inactive x87 slots are unspecified.
    return equal_bytes(actual, expected, 5) && equal_bytes(actual + 24, expected + 24, 4) &&
           equal_bytes(actual + 32, expected + 32, 10) && equal_bytes(actual + 160, expected + 160, 256);
}

static void probe_raw_syscall(ProbeState *state, unsigned long long number, unsigned long long argument)
{
    // No C call may sit between restore and capture: SysV permits an ordinary
    // callee to clobber XMM registers, whereas a raw syscall must preserve them.
    __asm__ __volatile__("fxsave64 (%4)\n\tfxrstor64 (%2)\n\tsyscall\n\tfxsave64 (%3)\n\tfxrstor64 (%4)"
                         : "+a"(number), "+D"(argument)
                         : "r"(state->expected), "r"(state->observed), "r"(state->original)
                         : "memory", "rcx", "r11", "rsi", "rdx", "r8", "r9", "r10");
}

static void probe_timer(ProbeState *state)
{
    // A long integer-only loop lets the real timer preempt this task while
    // every XMM register and the x87/MXCSR controls retain a distinct pattern.
    __asm__ __volatile__("fxsave64 (%2)\n\tfxrstor64 (%0)\n\tmov $16000000,%%ecx\n\t"
                         "1: dec %%ecx\n\tjnz 1b\n\tfxsave64 (%1)\n\tfxrstor64 (%2)"
                         :
                         : "r"(state->expected), "r"(state->observed), "r"(state->original)
                         : "memory", "rcx");
}

struct ThreadProbe
{
    unsigned seed;
    unsigned done;
    unsigned getpid_failed;
    unsigned yield_failed;
    unsigned sleep_failed;
    unsigned timer_failed;
};

static void thread_probe(void *argument)
{
    auto *result = static_cast<ThreadProbe *>(argument);
    ProbeState state;
    initialize_probe_state(&state, result->seed);
    for (unsigned i = 0; i < SYSCALL_SAMPLES; ++i)
    {
        probe_raw_syscall(&state, SYS_GETPID, 0);
        if (!check_probe_state(&state)) ++result->getpid_failed;
        // The native XAPI zero sleep is implemented as scheduler_yield().
        // SYS_SCHED_YIELD is declared but not dispatched in this kernel.
        probe_raw_syscall(&state, XAPI_SLEEP, 0);
        if (!check_probe_state(&state)) ++result->yield_failed;
        probe_raw_syscall(&state, XAPI_SLEEP, 1);
        if (!check_probe_state(&state)) ++result->sleep_failed;
    }
    for (unsigned i = 0; i < TIMER_SAMPLES; ++i)
    {
        probe_timer(&state);
        if (!check_probe_state(&state)) ++result->timer_failed;
    }
    __atomic_store_n(&result->done, 1U, __ATOMIC_RELEASE);
}

// Linux-compatible CLONE_VM|FS|FILES|SIGHAND|THREAD. The child starts with two
// stack words (entry, argument), so the call into C has normal SysV alignment.
extern "C" long long fpu_probe_clone_stack(void *);
__asm__(".global fpu_probe_clone_stack\n"
        "fpu_probe_clone_stack:\n"
        "mov %rdi,%rsi\n"
        "mov $0x10f00,%edi\n"
        "xor %edx,%edx\n"
        "xor %r10d,%r10d\n"
        "xor %r8d,%r8d\n"
        "mov $56,%eax\n"
        "syscall\n"
        "test %rax,%rax\n"
        "jnz 1f\n"
        "pop %rax\n"
        "pop %rdi\n"
        "call *%rax\n"
        "xor %edi,%edi\n"
        "mov $60,%eax\n"
        "syscall\n"
        "ud2\n"
        "1: ret\n");

static unsigned run_thread_probes(unsigned long long stack_region)
{
    static ThreadProbe threads[THREADS] = {{1}, {2}, {3}};
    unsigned failures = 0;
    char line[300];
    for (unsigned i = 0; i < THREADS - 1; ++i)
    {
        auto *base = reinterpret_cast<unsigned char *>(stack_region + i * STACK_BYTES);
        memset(base, 0, STACK_BYTES);
        auto **stack = reinterpret_cast<void **>(base + STACK_BYTES);
        *--stack = &threads[i];
        *--stack = reinterpret_cast<void *>(&thread_probe);
        const auto tid = fpu_probe_clone_stack(stack);
        snprintf(line, sizeof(line), "FPU_CONTEXT clone=%u tid=%lld\n", i, tid);
        xapi_OutputSerial(line);
        if (tid <= 0)
        {
            ++failures;
            __atomic_store_n(&threads[i].done, 1U, __ATOMIC_RELEASE);
        }
    }
    thread_probe(&threads[THREADS - 1]);
    for (unsigned wait = 0; wait < 10000; ++wait)
    {
        if (__atomic_load_n(&threads[0].done, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&threads[1].done, __ATOMIC_ACQUIRE))
            break;
        xapi_Sleep(1);
    }
    for (unsigned i = 0; i < THREADS; ++i)
    {
        const auto &result = threads[i];
        // Do not read counters still being written if a child timed out.
        if (!__atomic_load_n(&result.done, __ATOMIC_ACQUIRE))
        {
            ++failures;
            snprintf(line, sizeof(line), "FPU_CONTEXT thread=%u FAIL timeout\n", i);
        }
        else
        {
            failures += result.getpid_failed + result.yield_failed + result.sleep_failed + result.timer_failed;
            snprintf(line, sizeof(line),
                     "FPU_CONTEXT thread=%u done=1 getpid_failed=%u yield_failed=%u sleep_failed=%u timer_failed=%u\n",
                     i, result.getpid_failed, result.yield_failed, result.sleep_failed, result.timer_failed);
        }
        xapi_OutputSerial(line);
    }
    return failures;
}

extern "C" int main(int, char **, char **)
{
    const auto initial = enter_syscall(SYS_BRK, 0, 0, 0, 0, 0, 0);
    const auto first = (initial + PAGE_BYTES - 1) & ~(static_cast<unsigned long long>(PAGE_BYTES) - 1);
    const auto end = first + PAGE_SAMPLES * PAGE_BYTES + (THREADS - 1) * STACK_BYTES;
    const auto actual = enter_syscall(SYS_BRK, end, 0, 0, 0, 0, 0);
    if (actual != end)
    {
        xapi_OutputSerial("FPU_CONTEXT FAIL brk reservation\n");
        return 1;
    }
    xapi_OutputSerial("FPU_CONTEXT BEGIN\n");
    ProbeState state;
    initialize_probe_state(&state, 0);
    unsigned cold_failures = 0;
    unsigned warm_failures = 0;
    char line[200];
    for (unsigned i = 0; i < PAGE_SAMPLES; ++i)
    {
        auto *page = reinterpret_cast<unsigned long long *>(first + i * PAGE_BYTES);
        // The first integer store faults on a fresh lazy page while the full
        // pattern is live; its warm control writes the same resident page.
        __asm__ __volatile__("fxsave64 (%3)\n\tfxrstor64 (%1)\n\tmovq $1,(%2)\n\t"
                             "fxsave64 (%0)\n\tfxrstor64 (%3)"
                             :
                             : "r"(state.observed), "r"(state.expected), "r"(page), "r"(state.original)
                             : "memory");
        const bool cold_ok = check_probe_state(&state);
        __asm__ __volatile__("fxsave64 (%3)\n\tfxrstor64 (%1)\n\tmovq $2,8(%2)\n\t"
                             "fxsave64 (%0)\n\tfxrstor64 (%3)"
                             :
                             : "r"(state.observed), "r"(state.expected), "r"(page), "r"(state.original)
                             : "memory");
        const bool warm_ok = check_probe_state(&state);
        if (!cold_ok) ++cold_failures;
        if (!warm_ok) ++warm_failures;
        snprintf(line, sizeof(line), "FPU_CONTEXT page=%u cold_ok=%u warm_ok=%u\n", i, cold_ok, warm_ok);
        xapi_OutputSerial(line);
    }
    const unsigned thread_failures = run_thread_probes(first + PAGE_SAMPLES * PAGE_BYTES);
    const unsigned failures = cold_failures + warm_failures + thread_failures;
    snprintf(line, sizeof(line),
             "FPU_CONTEXT COMPLETE failures=%u cold=16 warm=16 threads=3 getpid=300 yield=300 sleep=300 timer=12\n",
             failures);
    xapi_OutputSerial(line);
    return failures != 0;
}
