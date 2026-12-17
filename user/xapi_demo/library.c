// SPDX-License-Identifier: Apache-2.0
#include "demo.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

static char *constructor_allocation;
static int constructor_ready, output = -1, private_state;

__attribute__((constructor)) static void begin(int argc, char **argv, char **envp)
{
    (void)argc;
    (void)argv;
    constructor_ready = environ == envp && envp != NULL;
    constructor_allocation = (char *)malloc(48);
    if (constructor_allocation) strcpy(constructor_allocation, "shared allocator before main");
    else constructor_ready = 0;
    if (setenv("XAPI_SHARED_CTOR", "ready", 1)) constructor_ready = 0;
}

__attribute__((destructor)) static void end(void)
{
    free(constructor_allocation);
    static const char message[] = "XAPI_DEMO LIB_FINI\n";
    write(1, message, sizeof(message) - 1);
    if (output >= 0)
    {
        write(output, message, sizeof(message) - 1);
        fsync(output);
        close(output);
    }
}

int demo_constructor_ready(void)
{
    return constructor_ready && constructor_allocation &&
           !strcmp(constructor_allocation, "shared allocator before main");
}

void *demo_allocate(size_t size)
{
    return malloc(size);
}

void demo_release(void *memory)
{
    free(memory);
}

int *demo_errno_address(void)
{
    return &errno;
}

char ***demo_environ_address(void)
{
    return &environ;
}

void demo_set_output(int fd)
{
    output = fd;
}

int demo_private_state(int value)
{
    int previous = private_state;
    private_state = value;
    return previous;
}
