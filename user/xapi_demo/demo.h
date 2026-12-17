// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

int demo_constructor_ready(void);
void *demo_allocate(size_t size);
void demo_release(void *memory);
int *demo_errno_address(void);
char ***demo_environ_address(void);
void demo_set_output(int fd);
int demo_private_state(int value);
