// SPDX-License-Identifier: Apache-2.0
// Disposable-guest coordinator. Fastfetch and Bash remain unchanged.
#include <libsys.h>
#include <fcntl.h>

using Word = unsigned long long;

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
    call(XAPI_OUTPUT_SERIAL, (Word)"FASTFETCH_PROBE FAIL ");
    call(XAPI_OUTPUT_SERIAL, (Word)reason);
    call(XAPI_OUTPUT_SERIAL, (Word)"\n");
    finish(1);
}

static void execute(const char *label, const char *command, const char *output)
{
    call(XAPI_OUTPUT_SERIAL, (Word)label);
    char *arguments[] = {(char *)"bash", (char *)"--noprofile", (char *)"--norc", (char *)"-c", (char *)command, nullptr};
    long pid = call(XAPI_SPAWN_INHERITED, (Word)"/usr/bin/bash", (Word)arguments);
    if (pid <= 0) fail("spawn Bash");
    bool exited = false;
    for (unsigned attempt = 0; attempt < 400; ++attempt)
    {
        int status = -1;
        long result = call(SYS_WAIT4, pid, (Word)&status, 1);
        if (result == pid)
        {
            if (status != 0) fail("Bash/Fastfetch exit status");
            exited = true;
            break;
        }
        if (result < 0) fail("waitpid");
        call(XAPI_SLEEP, 50);
    }
    if (!exited) fail("Fastfetch did not exit");

    long fd = call(SYS_OPEN, (Word)output, O_RDONLY);
    char buffer[16384];
    long length = fd < 0 ? -1 : call(SYS_READ, fd, (Word)buffer, sizeof(buffer) - 1);
    if (length <= 0 || (unsigned long)length >= sizeof(buffer) - 1) fail("result file");
    buffer[length] = 0;
    call(SYS_CLOSE, fd);
    call(XAPI_OUTPUT_SERIAL, (Word)buffer);
    call(XAPI_OUTPUT_SERIAL, (Word)"FASTFETCH_PROBE case-complete\n");
}

extern "C" [[noreturn]] __attribute__((force_align_arg_pointer)) void _start()
{
    struct Clock
    {
        long seconds, nanoseconds;
    } realtime, coarse, resolution;
    call(XAPI_OUTPUT_SERIAL, (Word)"FASTFETCH_PROBE BEGIN\n");
    if (call(SYS_CLOCK_GETTIME, 0, (Word)&realtime) || call(SYS_CLOCK_GETTIME, 5, (Word)&coarse) ||
        coarse.seconds < realtime.seconds || coarse.seconds > realtime.seconds + 1 ||
        coarse.nanoseconds < 0 || coarse.nanoseconds >= 1000000000 ||
        call(SYS_CLOCK_GETRES, 5, (Word)&resolution) || resolution.seconds != 0 || resolution.nanoseconds <= 0)
        fail("CLOCK_REALTIME_COARSE");
    call(XAPI_OUTPUT_SERIAL, (Word)"FASTFETCH_PROBE clock-coarse-ok\n");
    // DHCP and IPv6 router advertisements may arrive after user entry.
    call(XAPI_SLEEP, 2500);
    execute("FASTFETCH_PROBE OS\n",
            "/usr/bin/fastfetch --config none -s OS --format json > /fastfetch-os.json 2>&1",
            "/fastfetch-os.json");
    execute("FASTFETCH_PROBE LocalIP\n",
            "/usr/bin/fastfetch --config none -s LocalIP --format json > /fastfetch-localip.json 2>&1",
            "/fastfetch-localip.json");
    execute("FASTFETCH_PROBE LocalIP-repeat\n",
            "/usr/bin/fastfetch --config none -s LocalIP --format json > /fastfetch-repeat.json 2>&1",
            "/fastfetch-repeat.json");
    execute("FASTFETCH_PROBE LocalIP-v6\n",
            "/usr/bin/fastfetch --config /fastfetch-v6-config.json --format json > /fastfetch-v6.json 2>&1",
            "/fastfetch-v6.json");
    execute("FASTFETCH_PROBE LocalIP-packaged\n",
            "/apps/fastfetch/fastfetch --config none -s LocalIP --format json > /fastfetch-packaged.json 2>&1",
            "/fastfetch-packaged.json");
    execute("FASTFETCH_PROBE default\n", "/usr/bin/fastfetch > /fastfetch-default.txt 2>&1",
            "/fastfetch-default.txt");
    call(XAPI_OUTPUT_SERIAL, (Word)"FASTFETCH_PROBE PASS\n");
    finish(0);
}
