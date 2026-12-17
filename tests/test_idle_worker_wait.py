"""Exercise actual reaper and first-party lwIP idle waits with IRQ/lock adapters."""

import os
from pathlib import Path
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


def compile_run(program):
    with tempfile.TemporaryDirectory(prefix="xj380-idle-wait-") as directory:
        source = Path(directory) / "wait.cpp"
        source.write_text(program)
        binary = Path(directory) / "wait"
        subprocess.run(["g++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-function", "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                        str(source), "-o", str(binary)], check=True, timeout=45)
        subprocess.run([str(binary)], check=True, timeout=15,
                       env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


class IdleWorkerWaitTests(unittest.TestCase):
    def test_graphics_worker_startup_and_installer_wait_after_services(self):
        source = (ROOT / "kmod/graphics/graphics.cpp").read_text()
        worker = function(source, "static void graphics_worker(void *argument)")
        wait = function(source, "static void graphics_worker_poll_wait(bool input_batch_full)")
        compile_run(r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cerrno>
#include <string>
#include <vector>
struct Stop {};
struct FrameBufferConfig { uint32_t horizontal_resolution, vertical_resolution; };
struct SHEET {};
struct SHEET_INFO {};
struct XWM_INFO {};
struct User { int user_type; };
enum { XUT_Root, XUT_Custom, FixedSheetType };
enum Phase { Init, Login, Desktop, Dock, Active, Installer };
static FrameBufferConfig frame{1280, 768};
static const FrameBufferConfig *fbc_addr = &frame;
static SHEET_INFO graphics_sheet_info, *sht_img;
static XWM_INFO graphics_window_manager, *xwmii;
static SHEET sheets[5], *desktop_ct_sheet, *dock_ct_sheet, *middle_ct_sheet, *mouse_ct_sheet, *top_ct_sheet;
static SHEET *mouse_ct_sheet_img, *msid;
static bool allow_to_flush, winRD_lock, desktop_done, login_ready, desktop_ready, dock_ready;
static User user{}, *current_user = &user;
static unsigned char installer_graphics_tag;
static Phase phase;
static unsigned created_sheets, spin_depth, gate_depth, scheduler_depth, sleeps, yields, batch_calls[6];
static bool irq_enabled = true;
static std::vector<std::string> services;
static void quiescent() { assert(irq_enabled && !spin_depth && !gate_depth && !scheduler_depth); }
static void service(const char *name)
{
    quiescent();
    // Each service briefly owns its own resources, but releases them on return.
    ++spin_depth; ++gate_depth;
    --gate_depth; --spin_depth;
    if (phase != Init) services.emplace_back(name);
}
static void init_sheet(const FrameBufferConfig &, SHEET_INFO *) { quiescent(); }
static void init_xwm(XWM_INFO *) { quiescent(); }
static void create_sheet(SHEET_INFO *, unsigned, unsigned, unsigned, unsigned, int, int, SHEET **sheet)
{ quiescent(); assert(created_sheets < 5); *sheet = &sheets[created_sheets++]; }
static void init_ttf() {}
static void graphics_ime_initialize() {}
static void graphics_permissions_initialize() {}
static void graphics_highlight_initialize() {}
static void draw_mouse(SHEET_INFO *, SHEET *) {}
static void refresh_sheet(SHEET_INFO *) {}
static void flush_sheet_damage_queue_now(SHEET_INFO *) { service("flush"); }
static void flush_sheet_damage_queue(SHEET_INFO *) { service("flush"); }
static void serial_redraw_screen_overlay() {}
static void user_session_use_root() { user.user_type = XUT_Root; }
static void init_xuls() {}
static void task_dock_service_init() {}
static void toast_manager_flush() { service("toast"); }
static void service_task_dock() { service("dock"); }
static void graphics_process_pending_mouse() { service("mouse"); }
static void serial_show_screen_overlay_now() { service("overlay"); }
static bool graphics_dispatch_input()
{
    service("input");
    return ++batch_calls[phase] == 1; // First pass has queued input backlog.
}
static bool user_session_is_ready() { return login_ready; }
static void ime_enable() { quiescent(); assert(login_ready); }
static void ime_service() { quiescent(); }
static uint64_t nanoTime() { quiescent(); return 1; }
static void try_write_serial_fmt(const char *, ...) { quiescent(); }
static int create_user_process_from_file(char *path, void *, void *)
{
    quiescent();
    assert(services.empty());
    if (std::strstr(path, "login.elf")) phase = Login;
    else if (std::strstr(path, "desktop.elf")) { assert(login_ready); phase = Desktop; }
    else { assert(desktop_ready && std::strstr(path, "dock.elf")); phase = Dock; }
    return 5;
}
static bool graphics_window_present(const char *path)
{
    quiescent();
    if (std::strstr(path, "desktop.elf")) return desktop_ready;
    assert(std::strstr(path, "dock.elf"));
    if (dock_ready) phase = Active;
    return dock_ready;
}
static void check_services()
{
    quiescent();
    if (phase == Desktop || phase == Dock)
        assert((services == std::vector<std::string>{"dock", "flush", "overlay"}));
    else if (phase == Login)
        assert((services == std::vector<std::string>{"input", "dock", "mouse", "flush", "overlay"}));
    else
        assert((services == std::vector<std::string>{"input", "toast", "dock", "mouse", "flush", "overlay"}));
    services.clear();
}
static void scheduler_yield()
{
    check_services();
    assert((phase == Installer || phase == Login || phase == Active) && batch_calls[phase] == 1);
    ++yields;
}
static void scheduler_sleep_ns(uint64_t interval)
{
    check_services();
    assert(interval == 1000000ULL);
    ++sleeps;
    if (phase == Login) { login_ready = true; user.user_type = XUT_Custom; }
    else if (phase == Desktop) desktop_ready = true;
    else if (phase == Dock) dock_ready = true;
    else { assert(batch_calls[phase] == 2); throw Stop{}; }
}
static int launch_installer() { quiescent(); phase = Installer; return 0; }
static int (*installer_boot_launch)() = launch_installer;
''' + wait + worker + r'''
int main()
{
    try { graphics_worker(nullptr); } catch (const Stop &) {}
    assert(created_sheets == 5 && sleeps == 4 && yields == 2 && login_ready && desktop_ready && dock_ready);
    assert(allow_to_flush && winRD_lock && desktop_done && msid == mouse_ct_sheet_img);
    phase = Init;
    created_sheets = sleeps = yields = 0;
    std::memset(batch_calls, 0, sizeof(batch_calls));
    try { graphics_worker(&installer_graphics_tag); } catch (const Stop &) {}
    assert(created_sheets == 5 && sleeps == 1 && yields == 1 && batch_calls[Installer] == 2);
    quiescent();
    puts("graphics worker: normal login/desktop/dock and installer service ordering/backlog/idle PASS");
}
''')

    def test_reaper_sleeps_only_after_an_empty_unlocked_scan(self):
        body = function((ROOT / "OpenXJ380/kernel/task/reaper.cpp").read_text(), "void reaper_thread()")
        compile_run(r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
struct Stop {};
using pcb_t = void *;
static bool no_interrupt, irq_enabled;
static unsigned locks, depth, scans, completed, sleeps, yields, stage;
static pcb_t kernel_group = reinterpret_cast<void *>(1);
#define open_interrupt (irq_enabled = true)
static void quiescent() { assert(irq_enabled && !locks && !depth); }
static void scan(unsigned expected)
{
    quiescent();
    assert(stage++ == expected);
    ++locks;
    --locks;
}
static void block_access_reap_abandoned() { scan(0); }
namespace installer { static void jobs_reap_abandoned() { scan(1); } }
static void process_reap_wait_claims() { scan(2); }
static void reap_quiesced_thread_tids() { scan(3); }
static void reap_quiesced_file_descriptors() { scan(4); }
static void fd_reap_abandoned_operations() { scan(5); }
static void procfs_reap_retired() { scan(6); }
static pcb_t find_reapable_child(pcb_t parent)
{
    assert(parent == kernel_group);
    scan(7);
    return ++scans <= 2 ? reinterpret_cast<void *>(2) : nullptr;
}
static void process_complete_wait(pcb_t target)
{
    quiescent();
    assert(target == reinterpret_cast<void *>(2) && stage == 8 && !sleeps);
    ++locks;
    ++completed;
    --locks;
}
static void scheduler_yield()
{
    quiescent();
    assert(completed == scans && scans <= 2 && stage == 8 && !sleeps);
    ++yields;
    stage = 0;
}
static void scheduler_sleep_ns(uint64_t interval)
{
    quiescent();
    assert(interval == 10000000ULL && scans == 3 && completed == 2 && yields == 2 && stage == 8);
    ++sleeps;
    throw Stop{};
}
''' + body + r'''
int main()
{
    try { reaper_thread(); } catch (const Stop &) {}
    assert(sleeps == 1 && !locks && !depth);
    puts("reaper: ready work drains before unlocked idle sleep PASS");
}
''')

    def test_lwip_waits_preserve_ready_timeout_and_nonblocking_semantics(self):
        shared = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <functional>
using u8_t = uint8_t;
using u32_t = uint32_t;
using err_t = int;
static constexpr err_t ERR_OK = 0, ERR_ARG = -1, ERR_MEM = -2;
static constexpr u32_t SYS_ARCH_TIMEOUT = 0xffffffffU, SYS_MBOX_EMPTY = 0xffffffffU;
static constexpr int TCPIP_MBOX_SIZE = 4;
static unsigned locks, core_depth, scheduler_depth, sleeps;
static bool irq_enabled = true;
static u32_t now_ms;
static std::function<void()> sleep_action;
static void quiescent() { assert(irq_enabled && !locks && !core_depth && !scheduler_depth); }
static u32_t sys_now() { quiescent(); return now_ms; }
static void scheduler_yield() { assert(!"blocking idle wait remained runnable"); }
static void scheduler_sleep_ns(uint64_t interval)
{
    quiescent();
    assert(interval == 1000000ULL);
    ++sleeps;
    ++now_ms;
    assert(sleeps <= 8);
    if (sleep_action) sleep_action();
}
struct spin_t { bool held; };
#define SPIN_INIT spin_t{false}
static void spin_lock(spin_t *lock)
{
    quiescent();
    assert(!lock->held);
    lock->held = true;
    ++locks;
    irq_enabled = false;
}
static void spin_unlock(spin_t *lock)
{
    assert(lock->held && locks == 1 && !irq_enabled);
    lock->held = false;
    --locks;
    irq_enabled = true;
}
static void reset(u32_t now = 0)
{
    quiescent();
    now_ms = now;
    sleeps = 0;
    sleep_action = {};
}
'''
        cases = r'''
static void run_cases()
{
    sys_sem_t sem;
    reset();
    assert(sys_sem_new(&sem, 2) == ERR_OK);
    assert(sys_arch_sem_wait(&sem, 1) == 0 && !sleeps);
    assert(sys_arch_sem_wait(&sem, 0) == 0 && !sleeps);
    assert(sys_arch_sem_wait(&sem, 2) == SYS_ARCH_TIMEOUT && sleeps == 2);
    reset();
    sleep_action = [&] { if (sleeps == 3) sys_sem_signal(&sem); };
    assert(sys_arch_sem_wait(&sem, 0) == 3 && sleeps == 3);
    reset(0xfffffffeU);
    assert(sys_arch_sem_wait(&sem, 3) == SYS_ARCH_TIMEOUT && sleeps == 3 && now_ms == 1);
    sys_sem_free(&sem);
    reset();
    assert(sys_arch_sem_wait(&sem, 0) == SYS_ARCH_TIMEOUT && !sleeps);
    assert(sys_arch_sem_wait(nullptr, 1) == SYS_ARCH_TIMEOUT && !sleeps);

    sys_mbox_t mbox;
    int first = 1, second = 2, third = 3;
    void *message = nullptr;
    assert(sys_mbox_new(&mbox, 2) == ERR_OK);
    assert(sys_mbox_trypost(&mbox, &first) == ERR_OK);
    assert(sys_mbox_trypost(&mbox, &second) == ERR_OK);
    assert(sys_mbox_trypost(&mbox, &third) == ERR_MEM && !sleeps);
    assert(sys_arch_mbox_fetch(&mbox, &message, 0) == 0 && message == &first && !sleeps);
    assert(sys_arch_mbox_tryfetch(&mbox, &message) == ERR_OK && message == &second && !sleeps);
    assert(sys_arch_mbox_tryfetch(&mbox, &message) == SYS_MBOX_EMPTY && !sleeps);
    reset();
    sleep_action = [&] { if (sleeps == 2) assert(sys_mbox_trypost(&mbox, &third) == ERR_OK); };
    assert(sys_arch_mbox_fetch(&mbox, &message, 0) == 2 && message == &third && sleeps == 2);
    reset();
    assert(sys_arch_mbox_fetch(&mbox, &message, 2) == SYS_ARCH_TIMEOUT && sleeps == 2);
    reset(0xfffffffeU);
    assert(sys_arch_mbox_fetch(&mbox, &message, 3) == SYS_ARCH_TIMEOUT && sleeps == 3 && now_ms == 1);
    reset();
    sleep_action = [&] { sys_mbox_free(&mbox); };
    assert(sys_arch_mbox_fetch(&mbox, &message, 0) == SYS_ARCH_TIMEOUT && sleeps == 1);
    reset();
    assert(sys_arch_mbox_fetch(&mbox, &message, 0) == SYS_ARCH_TIMEOUT && !sleeps);
    assert(sys_arch_mbox_tryfetch(&mbox, &message) == SYS_MBOX_EMPTY && !sleeps);
    assert(sys_arch_mbox_tryfetch(nullptr, &message) == SYS_MBOX_EMPTY && !sleeps);
    assert(sys_mbox_trypost_fromisr(&mbox, &first) != ERR_OK && !sleeps);
    quiescent();
}
'''
        namespaces = []
        for name, path, structs, helpers in (
                ("shared_port", "OpenXJ380/kmod/netserver/arch/sys_arch.cpp", r'''
struct sys_sem_t { bool invalid; spin_t lock; u32_t cnt; };
struct sys_mbox_t { bool invalid; spin_t lock; int size; void **msges; u32_t ptrWrite, ptrRead; };
''', ("static inline u32_t sys_elapsed_since(", "static inline bool sys_timeout_expired(",
      "static inline bool sys_mbox_is_empty(", "static inline bool sys_mbox_is_full(",
      "static inline void sys_mbox_post_locked(")),):
            source = (ROOT / path).read_text()
            functions = list(helpers) + [
                "err_t sys_sem_new(", "void sys_sem_signal(",
                "uint32_t sys_arch_sem_wait(",
                "void sys_sem_free(", "err_t sys_mbox_new(", "void sys_mbox_free(",
                "err_t sys_mbox_trypost(", "err_t sys_mbox_trypost_fromisr(",
                "u32_t sys_arch_mbox_fetch(", "u32_t sys_arch_mbox_tryfetch("]
            body = "\n".join(function(source, marker) for marker in functions)
            namespaces.append("namespace " + name + " {\n" + structs + body + cases + "\n}")
        compile_run(shared + "\n".join(namespaces) + r'''
int main()
{
    shared_port::run_cases();
    puts("lwIP shared port: ready/FIFO/forever/timeout/wrap/invalid/nonblocking idle waits PASS");
}
''')


if __name__ == "__main__":
    unittest.main()
