"""Execute native close, GUI termination and reaper selection from production."""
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


class GuiCloseLifetimeTests(unittest.TestCase):
    def test_last_real_thread_deferred_collection_and_live_siblings(self):
        pcb = (ROOT / "OpenXJ380/kernel/task/pcb.cpp").read_text()
        windows = (ROOT / "graphics/window/windowm.cpp").read_text()
        reaper = (ROOT / "OpenXJ380/kernel/task/reaper.cpp").read_text()
        production = "\n".join((function(pcb, "bool kill_proc_deferred("), function(pcb, "void kill_thread("),
                                 function(pcb, "bool process_close_window_thread("),
                                 function(windows, "bool close_window_and_task("),
                                 function(reaper, "static pcb_t find_reapable_child(")))
        harness = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
enum TaskStatus { CREATE, RUNNING, WAIT, DEATH, START, FUTEX, OUT, ZOMBIE };
constexpr int TASK_IDLE_LEVEL = 3;
struct Process;
struct Task { Process *parent_group; int task_level; unsigned window_count; TaskStatus status;
              char name[32]; };
using tcb_t = Task *;
using pcb_t = Process *;
struct spin_t { bool held; };
struct lock_node { void *data; lock_node *next, *prev; size_t index; };
struct lock_queue { spin_t lock; lock_node *head, *tail, *rr_cursor; size_t size, next_index; };
struct Process { int pid, ppid, exit_code; TaskStatus status; Process *parent_task; lock_queue *child_pcb,
                 *thread_queue; size_t child_index; Task *wait_owner; int fd_cleanup_state; };
static spin_t create_thread_lock;
static pcb_t kernel_group;
static lock_queue *pcb_group_queue;
static unsigned spin_depth, window_gate_depth, clear_tids, deletions, collection_count;
static unsigned descriptor_closes, pagedir_frees, tcb_frees, pcb_frees, deferred_commits;
static pcb_t scheduler_reference;
// Native GUI tasks in this fixture do not enter a Linux PID namespace.
static void *linux_process_scope(pcb_t) { return nullptr; }
static void *linux_process_init_scope(pcb_t) { return nullptr; }
static void linux_pid_namespace_close(void *scope) { assert(!scope); }
static Task caller{};
static std::vector<spin_t *> held_locks;
static void spin_lock(spin_t *lock)
{
    assert(!lock->held);
    lock->held = true;
    ++spin_depth;
    held_locks.push_back(lock);
}
static void spin_unlock(spin_t *lock)
{
    assert(lock->held && !held_locks.empty() && held_locks.back() == lock);
    held_locks.pop_back();
    lock->held = false;
    --spin_depth;
}
#define queue_foreach(queue, node) for (lock_node *node = (queue)->head; node; node = node->next)
static bool process_list_contains_locked(pcb_t process)
{
    assert(pcb_group_queue->lock.held && create_thread_lock.held);
    ++deferred_commits;
    queue_foreach(pcb_group_queue, node) if (node->data == process) return true;
    return false;
}
static void clear_child_tid_if_requested(tcb_t) { assert(spin_depth == 0); ++clear_tids; }
static void write_serial_fmt(const char *, ...) { assert(spin_depth == 0); }
static bool process_is_current_on_any_cpu(pcb_t process) { return scheduler_reference == process; }
static tcb_t get_current_task() { return &caller; }
struct WindowLifetimeGuard
{
    WindowLifetimeGuard() { assert(spin_depth == 0); ++window_gate_depth; }
    ~WindowLifetimeGuard() { assert(window_gate_depth && spin_depth == 0); --window_gate_depth; }
};
constexpr uint64_t MSG_CLOSE = 1;
struct WINDOWLS { tcb_t w_task; bool present; bool client_close_request = false; void *WinMPf = nullptr; };
static void do_message(uint64_t, uint64_t, uint64_t, void *, tcb_t) { assert(false); }
struct XWM_INFO {};
struct SHEET_INFO {};
static XWM_INFO manager;
static SHEET_INFO sheets;
static bool is_valid_gui_ptr(void *pointer) { return pointer != nullptr; }
static bool window_contains(XWM_INFO *, WINDOWLS *window) { return window && window->present; }
static void show_desktop_remove_window(WINDOWLS *) { assert(window_gate_depth); }
static void delete_window(XWM_INFO *, SHEET_INFO *, WINDOWLS *window)
{
    assert(window_gate_depth && spin_depth == 0 && window->present && window->w_task->window_count);
    window->present = false;
    --window->w_task->window_count;
    ++deletions;
}
// Unprotected-task adapter; protected owners execute production code in test_kernel_operation_exit.py.
static bool process_request_termination(pcb_t process, int code, bool)
{
    process->exit_code = code;
    if (process->thread_queue)
    {
        spin_lock(&process->thread_queue->lock);
        for (lock_node *node = process->thread_queue->head; node; node = node->next)
            if (node->data) static_cast<tcb_t>(node->data)->status = DEATH;
        spin_unlock(&process->thread_queue->lock);
    }
    process->status = DEATH;
    return true;
}
static void task_request_termination(tcb_t task) { task->status = DEATH; }
static void *forbidden_malloc(size_t) { assert(!"allocation during native termination"); return nullptr; }
static void forbidden_free(void *) { assert(!"synchronous free during native termination"); }
#define malloc forbidden_malloc
#define free forbidden_free
''' + production + r'''
#undef malloc
#undef free
static void append(lock_queue &queue, lock_node &node, void *data)
{
    node = {data, nullptr, queue.tail, queue.next_index++};
    if (queue.tail) queue.tail->next = &node;
    else queue.head = &node;
    queue.tail = &node;
    if (!queue.rr_cursor) queue.rr_cursor = &node;
    ++queue.size;
}
struct Fixture
{
    Process kernel{}, parent{}, process{};
    Task main{}, message{}, worker{}, extra{};
    lock_queue global{}, root_children{}, parent_children{}, threads{};
    lock_node global_entry{}, family_entry{}, main_entry{}, message_entry{}, worker_entry{}, extra_entry{};
    Fixture()
    {
        assert(!spin_depth && !window_gate_depth);
        kernel.pid = 1; kernel.status = START; kernel.child_pcb = &root_children;
        parent.pid = 2; parent.status = START; parent.child_pcb = &parent_children;
        process.pid = 3; process.ppid = 2; process.status = START; process.parent_task = &parent;
        process.thread_queue = &threads;
        main = {&process, 2, 1, START, "taskmgr"};
        message = {&process, 2, 0, WAIT, "Window Message Thread"};
        worker = {&process, 2, 0, WAIT, "background"};
        extra = {&process, 2, 0, OUT, "retired"};
        append(global, global_entry, &process);
        append(parent_children, family_entry, &process);
        process.child_index = family_entry.index;
        append(threads, main_entry, &main);
        append(threads, message_entry, &message);
        kernel_group = &kernel;
        pcb_group_queue = &global;
        scheduler_reference = nullptr;
        clear_tids = deletions = collection_count = descriptor_closes = pagedir_frees = tcb_frees = pcb_frees = 0;
        deferred_commits = 0;
    }
    void add_worker() { append(threads, worker_entry, &worker); }
    void collect()
    {
        // Use the actual reaper's eligibility/claim transition. Cleanup is a
        // resource-counting sink after the GUI gate and CPU reference drain.
        assert(window_gate_depth == 0 && spin_depth == 0);
        pcb_t target = find_reapable_child(&kernel);
        if (!target) return;
        assert(target == &process && process.status == WAIT && !scheduler_reference);
        ++collection_count;
        queue_foreach(&threads, node) clear_child_tid_if_requested(static_cast<tcb_t>(node->data));
        descriptor_closes += 2;
        ++pagedir_frees;
        tcb_frees += threads.size;
        ++pcb_frees;
        root_children.head = root_children.tail = root_children.rr_cursor = nullptr;
        root_children.size = 0;
        process.status = OUT;
    }
    void assert_no_collection()
    {
        assert(!collection_count && !descriptor_closes && !pagedir_frees && !tcb_frees && !pcb_frees);
    }
    void assert_collected(unsigned expected_threads)
    {
        assert(collection_count == 1 && descriptor_closes == 2 && pagedir_frees == 1 &&
               tcb_frees == expected_threads && pcb_frees == 1 && clear_tids == expected_threads);
    }
};
int main()
{
    {
        Fixture f;
        WINDOWLS window{&f.main, true};
        scheduler_reference = &f.process;
        assert(close_window_and_task(&manager, &sheets, &window));
        assert(!window.present && f.main.window_count == 0 && deletions == 1 && clear_tids == 0);
        assert(f.main.status == DEATH && f.message.status == DEATH && f.process.status == DEATH);
        assert(f.process.parent_task == &f.kernel && f.parent_children.size == 0 && f.root_children.size == 1);
        assert(deferred_commits == 1 && spin_depth == 0 && window_gate_depth == 0);
        f.assert_no_collection();
        f.collect(); f.assert_no_collection(); // A CPU still retains the main stack.
        scheduler_reference = nullptr;
        f.collect(); f.assert_collected(2);
        f.collect(); f.assert_collected(2); // No duplicate reclamation.
    }
    {
        Fixture f; f.add_worker();
        WINDOWLS window{&f.main, true};
        assert(close_window_and_task(&manager, &sheets, &window));
        assert(f.main.status == DEATH && f.worker.status == WAIT && f.message.status == WAIT);
        assert(f.process.status == START && deferred_commits == 0);
        f.collect(); f.assert_no_collection();
        { WindowLifetimeGuard pin; assert(process_close_window_thread(&f.worker)); }
        assert(f.process.status == DEATH);
        f.collect(); f.assert_collected(3);
    }
    {
        Fixture f;
        f.message.window_count = 1; // A callback thread may own another real window.
        WINDOWLS first{&f.main, true}, second{&f.message, true};
        assert(close_window_and_task(&manager, &sheets, &first));
        assert(f.process.status == START && f.message.status == WAIT && deferred_commits == 0);
        f.collect(); f.assert_no_collection();
        assert(close_window_and_task(&manager, &sheets, &second));
        assert(f.process.status == DEATH && deletions == 2);
        f.collect(); f.assert_collected(2);
    }
    {
        Fixture f; f.main.window_count = 2;
        WINDOWLS first{&f.main, true}, second{&f.main, true};
        assert(close_window_and_task(&manager, &sheets, &first));
        assert(f.main.status == START && f.main.window_count == 1 && clear_tids == 0);
        f.collect(); f.assert_no_collection();
        assert(close_window_and_task(&manager, &sheets, &second));
        assert(f.process.status == DEATH && clear_tids == 0);
        assert(!close_window_and_task(&manager, &sheets, &second));
        assert(deletions == 2 && clear_tids == 0);
        f.collect(); f.assert_collected(2);
    }
    {
        Fixture f; f.add_worker(); f.worker.status = DEATH;
        append(f.threads, f.extra_entry, &f.extra);
        WINDOWLS window{&f.main, true};
        assert(close_window_and_task(&manager, &sheets, &window));
        assert(f.process.status == DEATH && deferred_commits == 1);
        f.collect(); f.assert_collected(4);
    }
    {
        Fixture f;
        assert(!process_close_window_thread(nullptr));
        assert(!process_close_window_thread(&f.main)); // Still owns a window.
        f.main.window_count = 0;
        f.main.task_level = TASK_IDLE_LEVEL;
        assert(!process_close_window_thread(&f.main));
        assert(clear_tids == 0 && f.main.status == START && f.process.status == START);
        f.main.task_level = 1; f.main.parent_group = &f.kernel;
        { WindowLifetimeGuard pin; assert(process_close_window_thread(&f.main)); }
        assert(f.main.status == DEATH && f.kernel.status == START && deferred_commits == 0);
        f.assert_no_collection();
    }
    {
        Fixture f; f.main.window_count = 0; f.process.status = ZOMBIE;
        { WindowLifetimeGuard pin; assert(process_close_window_thread(&f.main)); }
        assert(f.process.status == ZOMBIE && deferred_commits == 0);
        f.assert_no_collection();
    }
    assert(!spin_depth && !window_gate_depth && held_locks.empty());
    (void)forbidden_malloc; (void)forbidden_free;
    std::puts("Native GUI close preserves live threads/windows and defers last-thread collection PASS");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-gui-close-") as temporary:
            work = Path(temporary)
            (work / "close.cpp").write_text(harness)
            executable = work / "close"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fno-pie", "-no-pie", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            str(work / "close.cpp"), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=10,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
