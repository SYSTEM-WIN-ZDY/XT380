#pragma once
// SPDX-License-Identifier: Apache-2.0

// The window notification callback runs on a different TCB from main. It may
// enqueue input only: all native handles, permissions and service calls belong
// to the stable main thread. No allocation, rendering or syscall holds this lock.
namespace installer_ui
{
struct InputEvent
{
    unsigned long long type, first, second, frame;
};

class InputQueue
{
    enum { capacity = 32 };
    unsigned char lock = 0;
    unsigned head = 0, tail = 0, count = 0;
    bool overflow = false;
    InputEvent events[capacity] = {};

    void acquire()
    {
        while (__atomic_test_and_set(&lock, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
    }

    void release() { __atomic_clear(&lock, __ATOMIC_RELEASE); }

public:
    bool push(const InputEvent &event)
    {
        acquire();
        bool room = count != capacity;
        if (room)
        {
            events[tail] = event;
            tail = (tail + 1) % capacity;
            ++count;
        }
        else overflow = true;
        release();
        return room;
    }

    bool pop(InputEvent *event)
    {
        if (!event) return false;
        acquire();
        bool available = count != 0;
        if (available)
        {
            *event = events[head];
            head = (head + 1) % capacity;
            --count;
        }
        release();
        return available;
    }

    bool take_overflow()
    {
        acquire();
        bool value = overflow;
        overflow = false;
        release();
        return value;
    }
};
} // namespace installer_ui
