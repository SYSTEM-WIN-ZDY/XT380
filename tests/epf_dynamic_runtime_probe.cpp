// SPDX-License-Identifier: Apache-2.0
// Guest coordinator: exercise EPF INTERP, shared libraries, exec and both legacy formats.
#include <libsys.h>
#include <fcntl.h>

using Word = unsigned long long;
static volatile unsigned char zero_fill[6001];
static volatile Word initialized = 0x123456789abcdef0ULL;

#if defined(EPF_DYNAMIC_CXX_TLS)
#define RTLD_DEMO_PROGRAM "/apps/epf-dynamic-demo/epf-cxx-tls-demo.epf"
#elif defined(EPF_DYNAMIC_TLS)
#define RTLD_DEMO_PROGRAM "/apps/epf-dynamic-demo/epf-tls-demo.epf"
#else
#define RTLD_DEMO_PROGRAM "/apps/epf-dynamic-demo/epf-dynamic-demo.epf"
#endif
#define RTLD_DEMO_RESULTS "/apps/epf-dynamic-demo/"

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
    // Persist failure before bounded serial delivery, which may drop records.
    long fd = call(SYS_OPEN, (Word)"/epf-dynamic-result.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0)
    {
        constexpr char prefix[] = "EPF_DYNAMIC_QEMU FAIL ";
        unsigned length = 0;
        while (reason[length]) ++length;
        call(SYS_WRITE, fd, (Word)prefix, sizeof(prefix) - 1);
        call(SYS_WRITE, fd, (Word)reason, length);
        call(SYS_FSYNC, fd);
        call(SYS_CLOSE, fd);
    }
    call(XAPI_OUTPUT_SERIAL, (Word)"EPF_DYNAMIC_QEMU FAIL ");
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
#if defined(EPF_DYNAMIC_CXX_TLS)
    constexpr char expected[] = "EPF_CXX_TLS PASS threads=8 lazy=1 dtors=1 reverse=1 reentrant=1 private=1\n"
                                "EPF_CXX_TLS FINI\n";
#elif defined(EPF_DYNAMIC_TLS)
    constexpr char expected[] =
        "EPF_TLS PASS threads=8 gd=1 ie=1 le=1 init=1 zero=1 isolation=1\nEPF_TLS FINI\n";
#else
    constexpr char expected[] = "EPF_DYNAMIC PASS binding=ok bss=ok private=ok relro=ok\nEPF_DYNAMIC FINI\n";
#endif
    char buffer[sizeof(expected)] = {};
    long fd = call(SYS_OPEN, (Word)path, O_RDONLY);
    if (fd < 0 || call(SYS_READ, fd, (Word)buffer, sizeof(buffer)) != sizeof(expected) - 1 ||
        !equal(buffer, expected) || call(SYS_CLOSE, fd)) fail("relocations, isolation or finalizers");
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
    call(XAPI_OUTPUT_SERIAL, (Word)"EPF_DYNAMIC_QEMU BEGIN\n");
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
    char *execute[] = {(char *)"/epf-dynamic-probe.elf", (char *)"exec", nullptr};
    wait(launch("/epf-dynamic-probe.elf", execute));
    check_result(RTLD_DEMO_RESULTS "rtld-c.txt");
    char *missing[] = {(char *)"/epf-dynamic-missing.epf", nullptr};
    wait(launch("/epf-dynamic-missing.epf", missing), true);
    char *legacy[] = {(char *)"/epf-dynamic-probe.elf", (char *)"static", nullptr};
    wait(launch("/epf-dynamic-probe.elf", legacy));
    legacy[0] = (char *)"/epf-dynamic-probe.epf";
    legacy[1] = (char *)"epf";
    wait(launch("/epf-dynamic-probe.epf", legacy));
    char *native[] = {(char *)"/native-dynamic-demo.elf", nullptr};
    wait(launch("/native-dynamic-demo.elf", native));
    if (call(SYS_EXECVE, (Word)"/epf-dynamic-bad.epf", (Word)a, (Word)envp) != -8 || initialized != 7)
        fail("failed exec preserves old image");
    static const char result[] =
        "EPF_DYNAMIC_QEMU PASS concurrent=2 dynamic_exec=1 missing=127 static_elf=1 static_epf=1 failed_exec=1\n";
    long fd = call(SYS_OPEN, (Word)"/epf-dynamic-result.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || call(SYS_WRITE, fd, (Word)result, sizeof(result) - 1) != sizeof(result) - 1 ||
        call(SYS_FSYNC, fd) || call(SYS_CLOSE, fd)) fail("durable result");
    call(XAPI_OUTPUT_SERIAL, (Word)result);
    call(XAPI_OUTPUT_SERIAL, (Word)"EPF_DYNAMIC_QEMU COMPLETE\n");
    finish(0);
}
