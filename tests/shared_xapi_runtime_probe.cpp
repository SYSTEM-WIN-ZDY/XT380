// SPDX-License-Identifier: Apache-2.0
// Static guest coordinator: all tested application code uses libxapi.so.1.
#include <libsys.h>
#include <fcntl.h>

using Word = unsigned long long;
static volatile Word image_cookie = 0x380380;

static long call(Word number, Word a = 0, Word b = 0, Word c = 0, Word d = 0)
{
    register Word r10 asm("r10") = d;
    asm volatile("syscall" : "+a"(number) : "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return (long)number;
}

[[noreturn]] static void finish(int status)
{
    call(SYS_EXIT_GROUP, status);
    for (;;) asm volatile("pause");
}

[[noreturn]] static void fail(const char *reason)
{
    call(XAPI_OUTPUT_SERIAL, (Word)"XAPI_QEMU FAIL ");
    call(XAPI_OUTPUT_SERIAL, (Word)reason);
    call(XAPI_OUTPUT_SERIAL, (Word)"\n");
    finish(1);
}

static bool contains(const char *text, const char *part)
{
    for (unsigned i = 0; text[i]; ++i)
    {
        unsigned j = 0;
        while (part[j] && text[i + j] && part[j] == text[i + j]) ++j;
        if (!part[j]) return true;
    }
    return false;
}

static long launch(const char *path, char **arguments)
{
    long pid = call(XAPI_RUN_ARGS, (Word)path, (Word)arguments);
    if (pid <= 0) fail("spawn");
    return pid;
}

static void wait(long pid, int code = 0)
{
    int status = -1;
    if (call(SYS_WAIT4, pid, (Word)&status, 0, 0) != pid || status != code * 256) fail("child status");
}

static void report(const char *path, bool finalized = true)
{
    char buffer[2048];
    long fd = call(SYS_OPEN, (Word)path, O_RDONLY);
    long size = fd >= 0 ? call(SYS_READ, fd, (Word)buffer, sizeof(buffer) - 1) : -1;
    if (size <= 0 || call(SYS_CLOSE, fd)) fail("result file");
    buffer[size] = 0;
    if (!contains(buffer, "[PASS] argv / envp / preinit / constructor\n") ||
        !contains(buffer, "[PASS] shared errno / environ / POSIX errors\n") ||
        !contains(buffer, "[PASS] cross-library malloc / realloc / free\n") ||
        !contains(buffer, "[PASS] process-private runtime pid=") || !contains(buffer, "XAPI_DEMO PASS\n") ||
        contains(buffer, "FAIL")) fail("shared runtime checks");
    if (finalized ? !contains(buffer, "XAPI_DEMO MAIN_FINI\nXAPI_DEMO LIB_FINI\n") : contains(buffer, "FINI"))
        fail("finalization order");
}

extern "C" [[noreturn]] __attribute__((force_align_arg_pointer)) void _start(int argc, char **argv, char **envp)
{
    if (argc > 1 && contains(argv[1], "exec"))
    {
        char *arguments[] = {(char *)"xapi-exec", (char *)"/user/xapi-c.txt", nullptr};
        char *environment[] = {(char *)"PATH=/apps/system:/user", (char *)"XAPI_DEMO_TOKEN=milestone2", nullptr};
        call(SYS_EXECVE, (Word)"/user/xapi-demo.elf", (Word)arguments, (Word)environment);
        fail("shared runtime exec");
    }
    call(XAPI_OUTPUT_SERIAL, (Word)"XAPI_QEMU BEGIN\n");
    const char *program = "/user/xapi-demo.elf";
    char *a[] = {(char *)"shared-a", (char *)"/user/xapi-a.txt", nullptr};
    char *b[] = {(char *)"shared-b", (char *)"/user/xapi-b.txt", nullptr};
    long first = launch(program, a), second = launch(program, b);
    wait(first);
    wait(second);
    report("/user/xapi-a.txt");
    report("/user/xapi-b.txt");
    char *empty[] = {nullptr};
    wait(launch(program, empty));
    char *execute[] = {(char *)"/rtld-probe.elf", (char *)"exec", nullptr};
    wait(launch("/rtld-probe.elf", execute));
    report("/user/xapi-c.txt");
    char *explicit_exit[] = {(char *)program, (char *)"/user/xapi-d.txt", (char *)"exit", nullptr};
    wait(launch(program, explicit_exit), 23);
    report("/user/xapi-d.txt");
    char *raw_exit[] = {(char *)program, (char *)"/user/xapi-e.txt", (char *)"raw", nullptr};
    wait(launch(program, raw_exit), 24);
    report("/user/xapi-e.txt", false);
    char *missing[] = {(char *)"/rtld-missing.elf", nullptr};
    wait(launch("/rtld-missing.elf", missing), 127);
    if (call(SYS_EXECVE, (Word)"/rtld-bad.elf", (Word)a, (Word)envp) != -8 || image_cookie != 0x380380)
        fail("failed exec preserves image");
    static const char result[] =
        "XAPI_QEMU PASS concurrent=2 exec=1 exit=23 raw_exit=24 missing=127 failed_exec=1\n";
    long fd = call(SYS_OPEN, (Word)"/rtld-result.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || call(SYS_WRITE, fd, (Word)result, sizeof(result) - 1) != sizeof(result) - 1 ||
        call(SYS_FSYNC, fd) || call(SYS_CLOSE, fd)) fail("durable result");
    call(XAPI_OUTPUT_SERIAL, (Word)result);
    finish(0);
}
