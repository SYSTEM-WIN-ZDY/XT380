#pragma once

// The message thread owns publication; only the main thread consumes events and
// changes UI state. The tiny lock protects queue metadata, never rendering or I/O.
struct CmEvent
{
    UINT64 type, high, low, timestamp;
};

struct CmEventQueue
{
    enum { Capacity = 256 };
    CmEvent events[Capacity];
    unsigned head, count, lock;

    void acquire()
    {
        while (__atomic_exchange_n(&lock, 1U, __ATOMIC_ACQUIRE)) xapi_Sleep(1);
    }

    void release()
    {
        __atomic_store_n(&lock, 0U, __ATOMIC_RELEASE);
    }

    bool push(const CmEvent &event)
    {
        acquire();
        if (count != 0)
        {
            CmEvent &last = events[(head + count - 1) % Capacity];
            if (last.type == event.type && (event.type == MSG_MOVE || event.type == MSG_RESIZE))
            {
                last = event;
                release();
                return true;
            }
            // Keep reversals in order: clamping at the end of a list makes
            // a down/up pair observably different from a zero wheel delta.
            if (last.type == MSG_ROLLER && event.type == MSG_ROLLER &&
                (((INT64)last.high >= 0 && (INT64)event.high >= 0) ||
                 ((INT64)last.high <= 0 && (INT64)event.high <= 0)))
            {
                INT64 previous = (INT64)last.high, next = (INT64)event.high;
                if (previous > 1048576) previous = 1048576;
                if (previous < -1048576) previous = -1048576;
                if (next > 1048576) next = 1048576;
                if (next < -1048576) next = -1048576;
                INT64 delta = previous + next;
                if (delta > 1048576) delta = 1048576;
                if (delta < -1048576) delta = -1048576;
                last.high = (UINT64)delta;
                last.timestamp = event.timestamp;
                release();
                return true;
            }
        }
        bool available = count < Capacity;
        if (available) events[(head + count++) % Capacity] = event;
        release();
        return available;
    }

    bool pop(CmEvent *event)
    {
        acquire();
        bool available = count != 0;
        if (available)
        {
            *event = events[head];
            events[head] = {}; // Do not retain consumed input from password dialogs.
            head = (head + 1) % Capacity;
            --count;
        }
        release();
        return available;
    }
};
