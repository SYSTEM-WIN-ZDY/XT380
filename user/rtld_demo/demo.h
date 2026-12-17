// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "platform.h"

extern int demo_counter;
extern int demo_constructor_ran;
extern int demo_log_fd;
extern int *demo_pointer;
extern unsigned char demo_bss[6001];
int demo_add(int value);
uintptr_t demo_add_address(void);

// stdout is useful from the shell; serial remains visible when launched from
// the desktop. An optional file retains the complete main/finalizer report.
static inline void demo_report(const char *text)
{
    rtld_write(1, text);
    if (demo_log_fd >= 0) rtld_write(demo_log_fd, text);
    rtld_syscall(7427, (long)text, 0, 0, 0, 0, 0);
}

static inline void demo_value(const char *label, uint64_t value)
{
    char line[96];
    size_t length = 0;
    while (label[length] && length < sizeof(line) - 20)
    {
        line[length] = label[length];
        ++length;
    }
    line[length++] = '0';
    line[length++] = 'x';
    for (int shift = 60; shift >= 0; shift -= 4)
    {
        line[length++] = "0123456789abcdef"[(value >> shift) & 15];
    }
    line[length++] = '\n';
    line[length] = 0;
    demo_report(line);
}
