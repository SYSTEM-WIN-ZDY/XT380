// SPDX-License-Identifier: Apache-2.0
// Guest coordinator: exercise real native exec/spawn, plus static ELF and EPF.
#include <libsys.h>
#include <fcntl.h>

using Word = unsigned long long;
static volatile unsigned char zero_fill[6001];
static volatile Word initialized = 0x123456789abcdef0ULL;

#ifdef RTLD_USER_DEMO
#define RTLD_DEMO_PROGRAM "/user/rtld-demo.elf"
#define RTLD_DEMO_RESULTS "/user/"
#else
#if defined(RTLD_CXX_TLS)
#define RTLD_DEMO_PROGRAM "/apps/native-dynamic-demo/native-cxx-tls-demo.elf"
#elif defined(RTLD_TLS)
#define RTLD_DEMO_PROGRAM "/apps/native-dynamic-demo/native-tls-demo.elf"
#else
#define RTLD_DEMO_PROGRAM "/apps/native-dynamic-demo/native-dynamic-demo.elf"
#endif
#define RTLD_DEMO_RESULTS "/apps/native-dynamic-demo/"
#endif

#ifdef RTLD_VERIFY_EPF
#define RTLD_EPF_RESULT "1"
#else
#define RTLD_EPF_RESULT "0"
#endif

static long call(Word number, Word a = 0, Word b = 0, Word c = 0, Word d = 0)
{
    register Word r10 asm("r10") = d;
    asm volatile("syscall" : "+a"(number) : "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return (long)number;
}

static bool equal(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

[[noreturn]] static void finish(int status)
{
    call(SYS_EXIT_GROUP, status);
    for (;;) asm volatile("pause");
}

[[noreturn]] static void fail(const char *reason)
{
    long fd = call(SYS_OPEN, (Word)"/rtld-result.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0)
    {
        constexpr char prefix[] = "RTLD_QEMU FAIL ";
        unsigned length = 0;
        while (reason[length]) ++length;
        call(SYS_WRITE, fd, (Word)prefix, sizeof(prefix) - 1);
        call(SYS_WRITE, fd, (Word)reason, length);
        call(SYS_FSYNC, fd);
        call(SYS_CLOSE, fd);
    }
    call(XAPI_OUTPUT_SERIAL, (Word)"RTLD_QEMU FAIL ");
    call(XAPI_OUTPUT_SERIAL, (Word)reason);
    call(XAPI_OUTPUT_SERIAL, (Word)"\n");
    finish(1);
}

static long launch(const char *path, char **arguments)
{
    long pid = call(XAPI_RUN_ARGS, (Word)path, (Word)arguments);
    if (pid <= 0) fail("spawn");
    return pid;
}

static void wait(long pid, bool failed = false)
{
    int status = -1;
    if (call(SYS_WAIT4, pid, (Word)&status, 0, 0) != pid) fail("waitpid");
    if (failed ? status != 127 * 256 : status != 0)
    {
        char message[] = "child exit status=00000000";
        for (unsigned i = 0; i < 8; ++i)
            message[sizeof(message) - 2 - i] = "0123456789abcdef"[(unsigned(status) >> (i * 4)) & 15];
        fail(message);
    }
}

static void check_result(const char *path)
{
#ifdef RTLD_USER_DEMO
    char buffer[2048];
    long fd = call(SYS_OPEN, (Word)path, O_RDONLY);
    long size = fd >= 0 ? call(SYS_READ, fd, (Word)buffer, sizeof(buffer) - 1) : -1;
    if (size <= 0 || (unsigned long)size >= sizeof(buffer) || call(SYS_CLOSE, fd)) fail("user demo result file");
    buffer[size] = 0;
    auto contains = [&](const char *text)
    {
        for (unsigned i = 0; buffer[i]; ++i)
        {
            unsigned j = 0;
            while (text[j] && buffer[i + j] && text[j] == buffer[i + j]) ++j;
            if (!text[j]) return true;
        }
        return false;
    };
    if (!contains("[PASS] constructor and BSS\n") ||
        !contains("[PASS] RELATIVE / GLOB_DAT / 64 relocations\n") ||
        !contains("[PASS] JUMP_SLOT: demo_add(1) = 56\n") ||
        !contains("[PASS] process-private data across scheduling\n") ||
        !contains("RTLD_USER_DEMO PASS\nRTLD_USER_DEMO FINI\n") || contains("FAIL"))
        fail("user demo diagnostics");
#else
#if defined(RTLD_CXX_TLS)
    constexpr char expected[] = "NATIVE_CXX_TLS PASS threads=8 lazy=1 dtors=1 reverse=1 reentrant=1 private=1\n"
                                "NATIVE_CXX_TLS FINI\n";
#elif defined(RTLD_TLS)
    constexpr char expected[] =
        "NATIVE_TLS PASS threads=8 gd=1 ie=1 le=1 init=1 zero=1 isolation=1\nNATIVE_TLS FINI\n";
#else
    constexpr char expected[] = "RTLD_DEMO PASS initial=41 relocations=ok bss=ok private=ok\nRTLD_DEMO FINI\n";
#endif
    char buffer[sizeof(expected)] = {};
    long fd = call(SYS_OPEN, (Word)path, O_RDONLY);
    if (fd < 0 || call(SYS_READ, fd, (Word)buffer, sizeof(buffer)) != sizeof(expected) - 1 ||
        !equal(buffer, expected) || call(SYS_CLOSE, fd)) fail("relocations, isolation or finalizers");
#endif
}

extern "C" [[noreturn]] __attribute__((force_align_arg_pointer)) void _start(int argc, char **argv, char **envp)
{
    if (initialized != 0x123456789abcdef0ULL) fail("static initialized data");
    for (unsigned i = 0; i < sizeof(zero_fill); ++i) if (zero_fill[i]) fail("static bss");
    initialized = 7;
    if (!envp || !envp[0]) fail("environment");
    const char *program = RTLD_DEMO_PROGRAM;
    if (argc > 1 && equal(argv[1], "exec"))
    {
        char *arguments[] = {(char *)program, (char *)RTLD_DEMO_RESULTS "rtld-c.txt", nullptr};
        call(SYS_EXECVE, (Word)program, (Word)arguments, (Word)envp);
        fail("native exec");
    }
    if (argc > 1 && (equal(argv[1], "static") || equal(argv[1], "epf"))) finish(0);
    call(XAPI_OUTPUT_SERIAL, (Word)"RTLD_QEMU BEGIN\n");
    char *a[] = {(char *)program, (char *)RTLD_DEMO_RESULTS "rtld-a.txt", nullptr};
    char *b[] = {(char *)program, (char *)RTLD_DEMO_RESULTS "rtld-b.txt", nullptr};
    // Both instances run before either wait; their library data must be private.
    long first = launch(program, a), second = launch(program, b);
    wait(first);
    wait(second);
    check_result(RTLD_DEMO_RESULTS "rtld-a.txt");
    check_result(RTLD_DEMO_RESULTS "rtld-b.txt");
    char *empty[] = {nullptr};
    wait(launch(program, empty)); // Native launchers also permit an empty argument vector.
    char *execute[] = {(char *)"/rtld-probe.elf", (char *)"exec", nullptr};
    wait(launch("/rtld-probe.elf", execute));
    check_result(RTLD_DEMO_RESULTS "rtld-c.txt");
    char *missing[] = {(char *)"/rtld-missing.elf", nullptr};
    wait(launch("/rtld-missing.elf", missing), true);
    char *legacy[] = {(char *)"/rtld-probe.elf", (char *)"static", nullptr};
    wait(launch("/rtld-probe.elf", legacy));
#ifdef RTLD_VERIFY_EPF
    legacy[0] = (char *)"/rtld-probe.epf";
    legacy[1] = (char *)"epf";
    wait(launch("/rtld-probe.epf", legacy));
#endif
    if (call(SYS_EXECVE, (Word)"/rtld-bad.elf", (Word)a, (Word)envp) != -8 || initialized != 7)
        fail("failed exec preserves old image");
    static const char result[] =
        "RTLD_QEMU PASS concurrent=2 native_exec=1 missing=127 static_elf=1 epf=" RTLD_EPF_RESULT " failed_exec=1\n";
    long fd = call(SYS_OPEN, (Word)"/rtld-result.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || call(SYS_WRITE, fd, (Word)result, sizeof(result) - 1) != sizeof(result) - 1 ||
        call(SYS_FSYNC, fd) || call(SYS_CLOSE, fd)) fail("durable result");
    call(XAPI_OUTPUT_SERIAL, (Word)result);
    call(XAPI_OUTPUT_SERIAL, (Word)"RTLD_QEMU COMPLETE\n");
    finish(0);
}
