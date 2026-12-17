"""Run shared xHCI/network workers with lock/IRQ-aware scheduler adapters."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class ServiceWorkerSleepTests(unittest.TestCase):
    def test_permanent_workers_block_only_after_returning_from_device_work(self):
        production = []
        for namespace, filename, marker in (
                ("usb", "OpenXJ380/kmod/xhci/xhci.cpp", "static void xhci_service_worker("),
                ("network", "OpenXJ380/kmod/netserver/netserver.cpp", "static void netserver_thread(")):
            production.append("namespace " + namespace + " {\n" + function((ROOT / filename).read_text(), marker) + "\n}")
        program = r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
struct StopWorker {};
struct Hid { bool ready, pending; };
struct xhci_slot_state { bool used; Hid hid; };
struct xhci_controller { uint32_t num_slots; xhci_slot_state *slots; };
struct Device { unsigned char mac[6]; };
static Device device{};
static Device *g_netdev;
static xhci_slot_state slots[3];
static xhci_controller controller{2, slots};
static bool interrupts_enabled = true, registered, initialized, setup_fails;
static unsigned scheduler_depth, spin_depth, core_depth, polls, submits, sleeps, updates, setup_calls, gets;
static unsigned no_device_sleeps, invalid_controller_sleeps, mode, notifications;
static void quiescent()
{
    assert(interrupts_enabled && scheduler_depth == 0 && spin_depth == 0 && core_depth == 0);
}
static bool xhci_is_registered_controller(xhci_controller *value)
{
    quiescent();
    assert(value == &controller);
    return registered;
}
static void xhci_process_events(xhci_controller *value)
{
    quiescent();
    assert(value == &controller && polls == sleeps);
    ++spin_depth;
    ++polls;
    // Model one completed HID transfer per pass; submission follows unlock.
    slots[1].hid.pending = false;
    --spin_depth;
}
static int xhci_submit_hid_transfer(xhci_controller *value, xhci_slot_state *slot)
{
    quiescent();
    assert(value == &controller && slot == &slots[1] && polls == submits + 1 && !slot->hid.pending);
    slot->hid.pending = true;
    ++submits;
    return 0;
}
static Device *get_default_netdev()
{
    quiescent();
    return ++gets == 1 ? nullptr : &device;
}
static void printk(const char *, ...) { quiescent(); }
static int setup_stack()
{
    quiescent();
    assert(gets == 2 && no_device_sleeps == 1 && !initialized);
    ++setup_calls;
    if (setup_fails) return -5;
    ++core_depth;
    initialized = true;
    --core_depth;
    return 0;
}
static int xj380_setup_stack() { return setup_stack(); }
struct pbuf;
struct RxBatch { bool received, exhausted; };
static void xnet_notify_readiness()
{
    quiescent();
    assert(initialized && updates == polls);
    ++notifications;
}
static bool xj380_sync_device() { quiescent(); return false; }
static int netdev_start_rx_irq(Device *dev)
{
    quiescent();
    assert(dev == &device && !polls);
    return -ENODEV; // Exercise the polling fallback without an interrupt controller.
}
static RxBatch xj380_poll_input(pbuf *&)
{
    quiescent();
    assert(initialized && polls == sleeps);
    ++spin_depth;
    ++polls;
    --spin_depth;
    return {polls == 2, false};
}
static void xj380_update_net_state()
{
    quiescent();
    assert(initialized && polls == updates + 1);
    ++core_depth;
    ++updates;
    --core_depth;
}
static void scheduler_sleep_ns(uint64_t nanoseconds)
{
    quiescent();
    if (nanoseconds == 10000000ULL)
    {
        assert(mode == 0 && !registered && !polls && !sleeps);
        ++invalid_controller_sleeps;
        throw StopWorker{};
    }
    if (nanoseconds == 100000000ULL)
    {
        assert(mode == 1 && !initialized && gets == 1 && !polls);
        ++no_device_sleeps;
        return;
    }
    assert(nanoseconds == 1000000ULL && polls == sleeps + 1);
    if (mode == 0) assert(submits == polls && slots[1].hid.pending);
    else assert(initialized && setup_calls == 1 && updates == polls);
    if (++sleeps == 3) throw StopWorker{};
}
static void netdev_wait_rx(Device *dev, bool received)
{
    assert(dev == &device && received == (polls == 2));
    scheduler_sleep_ns(1000000ULL);
}
// These traps distinguish a real blocked interval from returning RUNNABLE.
static void scheduler_yield() { assert(!"outer worker still busy-yields"); }
static void cpu_relax() { assert(!"outer worker still busy-polls"); }
static void delay_ms_hp(uint64_t) { assert(!"outer worker still busy-waits on HPET"); }
''' + "\n".join(production) + r'''
static void reset(unsigned kind)
{
    quiescent();
    mode = kind;
    g_netdev = nullptr;
    slots[0] = {}; slots[1] = {true, {true, false}}; slots[2] = {true, {false, false}};
    registered = true;
    initialized = setup_fails = false;
    notifications = 0;
    polls = submits = sleeps = updates = setup_calls = gets = no_device_sleeps = invalid_controller_sleeps = 0;
}
int main()
{
    void (*usb_workers[])(void *) = {usb::xhci_service_worker};
    for (auto run : usb_workers)
    {
        reset(0);
        try { run(&controller); } catch (const StopWorker &) {}
        assert(polls == 3 && submits == 3 && sleeps == 3);
        reset(0); registered = false;
        try { run(&controller); } catch (const StopWorker &) {}
        assert(polls == 0 && sleeps == 0 && invalid_controller_sleeps == 1);
    }
    void (*network_workers[])(uint64_t) = {network::netserver_thread};
    for (auto run : network_workers)
    {
        reset(1);
        try { run(0); } catch (const StopWorker &) {}
        assert(polls == 3 && sleeps == 3 && setup_calls == 1 && no_device_sleeps == 1 && notifications == 2);
        reset(1); setup_fails = true;
        run(0);
        assert(setup_calls == 1 && !polls && !sleeps && no_device_sleeps == 1 && !notifications);
    }
    quiescent();
    (void)scheduler_yield; (void)cpu_relax; (void)delay_ms_hp;
    std::puts("Shared USB and network workers sleep outside device locks with IRQ/depth restored PASS");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-service-workers-") as temporary:
            work = Path(temporary)
            (work / "workers.cpp").write_text(program)
            binary = work / "workers"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fno-pie", "-no-pie", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            str(work / "workers.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
