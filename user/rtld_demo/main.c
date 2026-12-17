// SPDX-License-Identifier: Apache-2.0
// Deliberately uses the native dynamic CRT rather than the static XAPI CRT.
#include "demo.h"
#include "../../include/user/i18n.h"
#include "../xapi/include/xi18n.h"

extern int demo_missing(void) __attribute__((weak));
static int local_data = 7;
static int *volatile local_pointer = &local_data; // Main-program RELATIVE relocation.

static int fail(const char *reason, int status)
{
    demo_report("RTLD_USER_DEMO FAIL ");
    demo_report(reason);
    demo_report("\n");
    return status;
}

int main(int argc, char **argv, char **envp)
{
    if (argc < 0 || !argv || argv[argc] || !envp) return fail("initial stack", 1);
    if (argc > 2)
    {
        // The probe retains its independent CRT. Pure catalog lookup and one
        // read-only syscall add no XAPI startup or permission side effects.
        long language = rtld_syscall(XJ380_GET_UI_LANGUAGE_SYSCALL, 0, 0, 0, 0, 0, 0);
        demo_report(xj380_translate(language >= 0 && language < XJ380_LANGUAGE_COUNT ? (int)language : 0,
                                    "rtld_demo.usage", "Usage: /user/rtld-demo.elf [result-file]\n"));
        return 1;
    }
    if (argc > 1)
    {
        long fd = rtld_syscall(2, (long)argv[1], 0x241, 0600, 0, 0, 0);
        if (fd < 0) return fail("cannot open result file", 2);
        demo_log_fd = (int)fd;
    }
    demo_report("RTLD_USER_DEMO BEGIN\n");
    int pid = (int)rtld_syscall(39, 0, 0, 0, 0, 0, 0);
    demo_value("pid = ", (uint64_t)pid);
    demo_value("main address = ", (uint64_t)(uintptr_t)&main);
    demo_value("library function = ", (uint64_t)demo_add_address());
    demo_value("library data = ", (uint64_t)(uintptr_t)&demo_counter);
    demo_value("relocated pointer = ", (uint64_t)(uintptr_t)demo_pointer);

    if (!demo_constructor_ran || demo_bss[0] || demo_bss[5999] || demo_bss[6000] != 9)
        return fail("constructor or BSS", 3);
    demo_report("[PASS] constructor and BSS\n");
    if (*local_pointer != 7 || demo_counter != 41 || demo_pointer != &demo_counter)
        return fail("RELATIVE, GLOB_DAT or 64 relocation", 4);
    demo_report("[PASS] RELATIVE / GLOB_DAT / 64 relocations\n");
    if (demo_add(1) != 56) return fail("JUMP_SLOT function call", 5);
    demo_report("[PASS] JUMP_SLOT: demo_add(1) = 56\n");
    if (demo_missing) return fail("undefined weak symbol", 6);
    demo_report("[PASS] undefined weak symbol = NULL\n");

    demo_counter = pid;
    for (unsigned i = 0; i < 30; ++i)
    {
        int64_t delay[2] = {0, 10000000};
        if (rtld_syscall(35, (long)delay, 0, 0, 0, 0, 0) || demo_counter != pid || demo_add(1) != pid + 15)
            return fail("per-process library data", 7);
    }
    demo_report("[PASS] process-private data across scheduling\n");
    demo_report("RTLD_USER_DEMO PASS\n");
    return 0; // The dynamic CRT calls the library finalizer before exit(0).
}
