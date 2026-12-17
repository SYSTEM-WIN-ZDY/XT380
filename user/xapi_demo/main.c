// SPDX-License-Identifier: Apache-2.0
#include "demo.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <libsys.h>

static int preinit_ready, initial_argc, output = -1;
static char **initial_argv, **initial_envp;
static const char *initial_token;

static void preinit(int argc, char **argv, char **envp)
{
    preinit_ready = environ == envp && envp != NULL;
    initial_argc = argc;
    initial_argv = argv;
    initial_envp = envp;
    initial_token = getenv("XAPI_DEMO_TOKEN");
}

__attribute__((section(".preinit_array"), used)) static void (*const preinit_entry)(int, char **, char **) = preinit;

static void report(const char *message)
{
    size_t size = strlen(message);
    write(1, message, size);
    enter_syscall(XAPI_OUTPUT_SERIAL, (uint64_t)message, 0, 0, 0, 0, 0);
    if (output >= 0) write(output, message, size);
}

__attribute__((destructor)) static void end(void)
{
    report("XAPI_DEMO MAIN_FINI\n");
}

static int check(int condition, const char *message)
{
    if (!condition)
    {
        report("XAPI_DEMO FAIL ");
        report(message);
        report("\n");
        return 0;
    }
    return 1;
}

int main(int argc, char **argv, char **envp)
{
    if (argc > 1 && argv[1][0] != '-')
    {
        output = open(argv[1], O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (output < 0) return 2;
        demo_set_output(output);
        const char payload[] = "XAPI file roundtrip\n";
        char readback[sizeof(payload)] = {0};
        if (write(output, payload, sizeof(payload) - 1) != sizeof(payload) - 1 || lseek(output, 0, SEEK_SET) ||
            read(output, readback, sizeof(payload) - 1) != sizeof(payload) - 1 || strcmp(payload, readback)) return 3;
    }
    report("XAPI_DEMO BEGIN\n");
    if (!check(preinit_ready && initial_argc == argc && initial_argv == argv && initial_envp == envp &&
               argv && argv[argc] == NULL, "initial stack and preinit environment")) return 4;
    if (!check(demo_constructor_ready() && getenv("XAPI_SHARED_CTOR") &&
               !strcmp(getenv("XAPI_SHARED_CTOR"), "ready"), "constructor environment and heap")) return 5;
    const char *token = getenv("XAPI_DEMO_TOKEN");
    if (!check(initial_token ? token && !strcmp(initial_token, token) : token == NULL,
               "inherited environment after constructor setenv")) return 5;
    report("[PASS] argv / envp / preinit / constructor\n");
    if (!check(demo_errno_address() == &errno && demo_environ_address() == &environ,
               "one shared errno and environ")) return 6;
    // A positive unused descriptor has EBADF semantics on both native XJ380
    // and the Linux host used by the interpreter tests.
    if (!check(write(0x7fffffff, "x", 1) == -1 && errno == EBADF && *demo_errno_address() == EBADF,
               "POSIX error translation")) return 7;
    report("[PASS] shared errno / environ / POSIX errors\n");
    char *memory = (char *)demo_allocate(37);
    if (!check(memory != NULL, "library malloc")) return 8;
    strcpy(memory, "same heap across ELF objects");
    memory = (char *)realloc(memory, 8192);
    if (!check(memory && !strcmp(memory, "same heap across ELF objects"), "main realloc")) return 9;
    free(memory);
    memory = (char *)calloc(73, 1);
    if (!check(memory && memory[72] == 0, "main calloc")) return 10;
    demo_release(memory);
    report("[PASS] cross-library malloc / realloc / free\n");
    int pid = getpid();
    if (!check(pid > 0 && demo_private_state(pid) == 0, "initial library state")) return 11;
    errno = pid;
    for (int i = 0; i < 20; ++i) usleep(10000);
    if (!check(demo_private_state(pid + 1) == pid && errno == pid, "private state across scheduling")) return 12;
    char text[128];
    snprintf(text, sizeof(text), "[PASS] process-private runtime pid=%d errno=%p environ=%p\n", pid,
             (void *)&errno, (void *)&environ);
    report(text);
    report("XAPI_DEMO PASS\n");
    if (output >= 0) fsync(output);
    if (argc > 2 && !strcmp(argv[2], "exit")) exit(23);
    if (argc > 2 && !strcmp(argv[2], "raw")) _exit(24);
    return 0;
}
