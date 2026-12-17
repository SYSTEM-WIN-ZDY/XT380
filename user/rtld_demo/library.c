// SPDX-License-Identifier: Apache-2.0
#include "demo.h"

int demo_counter = 41;
int demo_constructor_ran;
int demo_log_fd = -1;
int *demo_pointer = &demo_counter; // R_X86_64_64: exported data symbol.
unsigned char demo_bss[6001];

static int local_data = 5;
static int *volatile local_pointer = &local_data; // R_X86_64_RELATIVE.

__attribute__((constructor)) static void demo_initialize(void)
{
    for (size_t i = 0; i < sizeof(demo_bss); ++i)
    {
        if (demo_bss[i])
        {
            demo_report("RTLD_USER_DEMO FAIL library BSS\n");
            rtld_exit(90);
        }
    }
    demo_bss[6000] = 9;
    demo_constructor_ran = 1;
    demo_report("RTLD_USER_DEMO CTOR: BSS was zero, library initialized\n");
}

int demo_add(int value)
{
    return *demo_pointer + value + *local_pointer + demo_bss[6000];
}

uintptr_t demo_add_address(void)
{
    return (uintptr_t)&demo_add;
}

__attribute__((destructor)) static void demo_finalize(void)
{
    demo_report("RTLD_USER_DEMO FINI\n");
    if (demo_log_fd >= 0)
    {
        rtld_syscall(74, demo_log_fd, 0, 0, 0, 0, 0);
        rtld_syscall(3, demo_log_fd, 0, 0, 0, 0, 0);
    }
}
