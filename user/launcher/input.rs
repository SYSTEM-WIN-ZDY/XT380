// SPDX-License-Identifier: Apache-2.0
use core::cell::UnsafeCell;
use core::sync::atomic::{AtomicBool, Ordering};

pub const CAPACITY: usize = 32;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Event {
    pub kind: u64,
    pub first: u64,
    pub second: u64,
}

struct Buffer {
    entries: [Event; CAPACITY],
    head: usize,
    count: usize,
    overflow: bool,
}

pub enum Pending {
    Empty,
    Overflow,
    Event(Event),
}

// Window callbacks run on another TCB. This lock covers bounded copies only;
// allocation, rendering, file I/O and syscalls belong to the main thread.
pub struct Queue {
    locked: AtomicBool,
    buffer: UnsafeCell<Buffer>,
}

// All buffer access is serialized by locked; no reference escapes its scope.
unsafe impl Sync for Queue {}

struct Unlock<'a>(&'a AtomicBool);

impl Drop for Unlock<'_> {
    fn drop(&mut self) {
        self.0.store(false, Ordering::Release);
    }
}

impl Queue {
    pub const fn new() -> Self {
        Self {
            locked: AtomicBool::new(false),
            buffer: UnsafeCell::new(Buffer {
                entries: [Event {
                    kind: 0,
                    first: 0,
                    second: 0,
                }; CAPACITY],
                head: 0,
                count: 0,
                overflow: false,
            }),
        }
    }

    fn with_buffer<T>(&self, operation: impl FnOnce(&mut Buffer) -> T) -> T {
        while self
            .locked
            .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            core::hint::spin_loop();
        }
        let _unlock = Unlock(&self.locked);
        operation(unsafe { &mut *self.buffer.get() })
    }

    pub fn push(&self, event: Event) -> bool {
        self.with_buffer(|buffer| {
            if buffer.overflow || buffer.count == CAPACITY {
                buffer.overflow = true;
                return false;
            }
            let tail = (buffer.head + buffer.count) % CAPACITY;
            buffer.entries[tail] = event;
            buffer.count += 1;
            true
        })
    }

    pub fn next(&self) -> Pending {
        self.with_buffer(|buffer| {
            if buffer.overflow {
                // Lost navigation followed by Enter must never activate a
                // different item. Main cancels this launcher on overflow.
                buffer.head = 0;
                buffer.count = 0;
                buffer.overflow = false;
                return Pending::Overflow;
            }
            if buffer.count == 0 {
                return Pending::Empty;
            }
            let event = buffer.entries[buffer.head];
            buffer.head = (buffer.head + 1) % CAPACITY;
            buffer.count -= 1;
            Pending::Event(event)
        })
    }
}
