#pragma once

#include <krlibc.h>
#include <proto.hpp>
#include <task/scheduler.h>

extern bool no_interrupt;

// The assembly syscall entry has already saved the user register/FPU image
// onto this thread's stack. Slow GUI and application launch work may now be
// interrupted, including while waiting for an image/render mutex. Preserve an enclosing critical
// section and restore IF before the assembly return path uses per-CPU scratch.
class GraphicsSyscallScope
{
    bool entry_interrupts_enabled;

public:
    GraphicsSyscallScope() : entry_interrupts_enabled(are_interrupts_enabled())
    {
        if (!no_interrupt && scheduler_is_enabled()) enable_intr();
    }

    ~GraphicsSyscallScope()
    {
        if (entry_interrupts_enabled && !no_interrupt) enable_intr();
        else disable_intr();
    }

    GraphicsSyscallScope(const GraphicsSyscallScope &) = delete;
    GraphicsSyscallScope &operator=(const GraphicsSyscallScope &) = delete;
};
