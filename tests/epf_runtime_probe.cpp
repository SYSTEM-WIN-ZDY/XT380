// SPDX-License-Identifier: Apache-2.0
// Freestanding QEMU fixture: no runtime libraries or constructors are needed.
#include <libsys.h>
#include <fcntl.h>

using Word = unsigned long long;
static volatile unsigned char zero_fill[6001];
extern "C" {
volatile Word initialized = 0x123456789abcdef0ULL;
volatile unsigned relative32_slot;
}
static volatile Word *volatile initialized_ptr = &initialized;

static long call(Word number, Word a = 0, Word b = 0, Word c = 0, Word d = 0)
{
    register Word r10 asm("r10") = d;
    asm volatile("syscall" : "+a"(number) : "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return (long)number;
}

static void output(const char *text)
{
    call(XAPI_OUTPUT_SERIAL, (Word)text);
}

[[noreturn]] static void finish(int status)
{
    call(SYS_EXIT_GROUP, status);
    for (;;) asm volatile("pause");
}

[[noreturn]] static void fail()
{
    output("EPF_QEMU FAIL\n");
    finish(1);
}

static bool equal(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static void check_data()
{
    if (initialized_ptr != &initialized || *initialized_ptr != 0x123456789abcdef0ULL) fail();
#ifdef EPF_TEST_PIE
    if (relative32_slot != (unsigned)(Word)&initialized) fail();
#endif
    for (unsigned i = 0; i < sizeof(zero_fill); ++i)
    {
        if (zero_fill[i]) fail();
        zero_fill[i] = (unsigned char)(i + 1);
    }
    initialized = 7;
}

static void check_copy_permissions()
{
    static const char read_only[] = "EPF read-only data";
    long fd = call(SYS_OPEN, (Word)"/epf-probe.epf", O_RDONLY, 0);
    if (fd < 0 || call(SYS_READ, fd, (Word)read_only, 1) != -14 ||
        call(SYS_READ, fd, (Word)zero_fill, 1) != 1 || call(SYS_CLOSE, fd) != 0) fail();
}

extern "C" [[noreturn]] __attribute__((force_align_arg_pointer)) void _start(int argc, char **argv, char **envp)
{
    check_data();
    if (argc && equal(argv[0], "epf-child"))
    {
        if (argc != 4 || !equal(argv[1], "arg with spaces") || !equal(argv[2], "") ||
            !equal(argv[3], "quote\"slash\\") || !envp || !envp[0]) fail();
        output("EPF_QEMU CHILD_PASS\n");
        finish(0);
    }
    if (argc && (equal(argv[0], "epf-exec") || equal(argv[0], "elf-exec")))
    {
        if (argc != 2 || !equal(argv[1], "replacement") || !envp || !equal(envp[0], "EPF_TEST=ready") || envp[1])
            fail();
        if (equal(argv[0], "elf-exec"))
        {
            constexpr char result[] = "EPF_QEMU PASS launches=8 pie=4 rela32=1 rela64=1 "
                                      "failed_exec=1 exec=1 env=1 bss=1\n";
            long fd = call(SYS_OPEN, (Word)"/epf-result.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (fd < 0 || call(SYS_WRITE, fd, (Word)result, sizeof(result) - 1) != sizeof(result) - 1 ||
                call(SYS_FSYNC, fd) != 0 || call(SYS_CLOSE, fd) != 0) fail();
            // Let the serial consumer drain the preceding kernel diagnostics.
            // Child launches have no pacing or artificial instance limit.
            call(XAPI_SLEEP, 200);
            output(result);
            output("EPF_QEMU COMPLETE\n");
            call(XAPI_SLEEP, 200);
            finish(0);
        }
        output("EPF_QEMU EXEC_PASS\n");
        argv[0] = (char *)"elf-exec";
        call(SYS_EXECVE, (Word)"/epf-probe.elf", (Word)argv, (Word)envp);
        fail();
    }

    output("EPF_QEMU BEGIN\n");
    check_copy_permissions();
    for (unsigned launch = 0; launch < 8; ++launch)
    {
        char *args[] = {(char *)"epf-child", (char *)"arg with spaces", (char *)"", (char *)"quote\"slash\\", nullptr};
        const char *path = (launch & 1) ? "/epf-pie.epf" : "/epf-probe.epf";
        long pid = call(XAPI_RUN_ARGS, (Word)path, (Word)args);
        int status = -1;
        if (pid <= 0 || call(SYS_WAIT4, pid, (Word)&status, 0, 0) != pid || status != 0) fail();
    }
    char *args[] = {(char *)"epf-exec", (char *)"replacement", nullptr};
    char *environment[] = {(char *)"EPF_TEST=ready", nullptr};
    // A failed exec must leave the caller's existing image and data usable.
    if (call(SYS_EXECVE, (Word)"/epf-bad.epf", (Word)args, (Word)environment) != -95 || initialized != 7)
        fail();
    output("EPF_QEMU FAILED_EXEC_PRESERVED\n");
    call(SYS_EXECVE, (Word)"/epf-pie.epf", (Word)args, (Word)environment);
    fail();
}
