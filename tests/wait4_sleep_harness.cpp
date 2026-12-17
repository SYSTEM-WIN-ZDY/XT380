// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <mutex>
#include <thread>
#include "../OpenXJ380/include/task/exit_status.h"

struct Queue { size_t size = 1; int lock = 0; } children, process_list;
struct Process {
    Queue *child_pcb = &children, *ipc_queue = nullptr;
    const char *name = "parent";
    uint64_t pid = 7, process_group_id = 1;
    bool linux_abi = true;
    void *pagedir = nullptr;
    int32_t linux_ptrace_wait_pid = 0, linux_ptrace_wait_status = 0;
    uint32_t linux_ptrace_wait_pending = 0;
} parent, child;
using pcb_t = Process *;
struct Task { pcb_t parent_group = &parent; } task;
std::atomic<bool> present{true}, zombie{false}, interrupted{false};
std::atomic<unsigned> checks{0}, sleeps{0};
std::mutex gate;
std::condition_variable changed;
bool waiting = false, resume = false, exit_at_sleep = false;
bool fail_user_copy = false;
Queue *pcb_group_queue = &process_list;

static Task *get_current_task() { return &task; }
static bool trace_xbps_wait_task() { return false; }
static void spin_lock(int *) {}
static void spin_unlock(int *) {}
static void *linux_process_scope(pcb_t) { return nullptr; }
static size_t linux_find_global_process_group(void *, int32_t) { return 1; }
static bool copy_to_user_pagedir(void *, int *destination, const int *source, size_t size)
{ if (fail_user_copy) return false; assert(size == sizeof(*destination)); *destination = *source; return true; }
static bool wait4_has_child(pcb_t process, long, size_t = 0)
{ assert(process == &parent); ++checks; return present; }
static pcb_t wait4_find_zombie_child(pcb_t process, long, size_t = 0)
{ assert(process == &parent); ++checks; return zombie ? &child : nullptr; }
static uint64_t wait4_reap_child(pcb_t process, pcb_t selected, int *status)
{ assert(process == &parent && selected == &child); *status = 7 << 8; return 42; }
static bool signals_pending_quick(Task *current) { assert(current == &task); return interrupted; }
template<class... Args> static void write_serial_fmt(const char *, Args...) {}

static void scheduler_sleep_ns(uint64_t duration)
{
    assert(duration && duration <= 1000000ULL);
    ++sleeps;
    if (exit_at_sleep) { zombie = true; return; }
    std::unique_lock<std::mutex> lock(gate);
    waiting = true;
    changed.notify_all();
    changed.wait(lock, [] { return resume; });
}

#define SYSCALL_FAULT_(error) uint64_t(-int64_t(error))
#define sys_(name, ...) static uint64_t sys_##name(__VA_ARGS__)
#include "wait4_production.inc"

static void reset()
{
    present = true; zombie = false; interrupted = false; checks = 0; sleeps = 0;
    waiting = resume = exit_at_sleep = false;
    fail_user_copy = false;
    parent.linux_abi = true;
    parent.linux_ptrace_wait_pid = 0;
    parent.linux_ptrace_wait_status = 0;
    parent.linux_ptrace_wait_pending = 0;
}

int main()
{
    assert(process_linux_wait_status(process_signal_exit(9)) == 9);
    assert(process_native_exit_code(process_signal_exit(9)) == 137);
    assert(process_linux_wait_status(137) == (137 << 8));
    int status = 0;
    reset();
    assert(sys_wait4(42, &status, 1, nullptr) == 0 && sleeps == 0);
    zombie = true;
    assert(sys_wait4(42, &status, 0, nullptr) == 42 && status == (7 << 8) && sleeps == 0);

    for (bool disappear : {false, true})
    {
        reset();
        uint64_t result = 0;
        std::thread waiter([&] { result = sys_wait4(42, &status, 0, nullptr); });
        {
            std::unique_lock<std::mutex> lock(gate);
            changed.wait(lock, [] { return waiting; });
        }
        unsigned before = checks;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(checks == before && sleeps == 1); // A blocked parent consumes no runnable polling turns.
        {
            std::lock_guard<std::mutex> lock(gate);
            if (disappear) present = false;
            else zombie = true;
            resume = true;
        }
        changed.notify_all();
        waiter.join();
        assert(result == (disappear ? uint64_t(-ECHILD) : 42));
    }

    reset();
    exit_at_sleep = true;
    assert(sys_wait4(42, &status, 0, nullptr) == 42 && sleeps == 1);
    reset();
    interrupted = true;
    assert(sys_wait4(42, &status, 0, nullptr) == uint64_t(-EINTR) && sleeps == 0);
    reset();
    assert(sys_wait4(42, &status, 4, nullptr) == uint64_t(-EINVAL) && sleeps == 0);

    constexpr int linux_wall = 0x40000000;
    reset();
    parent.linux_ptrace_wait_pid = 37;
    parent.linux_ptrace_wait_status = (19 << 8) | 0x7f;
    parent.linux_ptrace_wait_pending = 1;
    assert(sys_wait4(37, &status, linux_wall, nullptr) == 37);
    assert(status == ((19 << 8) | 0x7f) && parent.linux_ptrace_wait_pending == 0 && sleeps == 0);

    reset();
    parent.linux_ptrace_wait_pid = 37;
    parent.linux_ptrace_wait_status = (19 << 8) | 0x7f;
    parent.linux_ptrace_wait_pending = 1;
    fail_user_copy = true;
    assert(sys_wait4(37, &status, linux_wall, nullptr) == uint64_t(-EFAULT));
    assert(parent.linux_ptrace_wait_pending == 1);
    fail_user_copy = false;
    assert(sys_wait4(37, &status, linux_wall, nullptr) == 37);
    assert(parent.linux_ptrace_wait_pending == 0);

    reset();
    parent.linux_ptrace_wait_pid = 37;
    parent.linux_ptrace_wait_status = (19 << 8) | 0x7f;
    parent.linux_ptrace_wait_pending = 1;
    present = false;
    assert(sys_wait4(37, &status, 0, nullptr) == uint64_t(-ECHILD));
    assert(parent.linux_ptrace_wait_pending == 1);

    reset();
    parent.linux_abi = false;
    assert(sys_wait4(37, &status, linux_wall, nullptr) == uint64_t(-EINVAL));
}
