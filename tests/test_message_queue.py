"""Exercise production GUI queues, descriptor tickets and atomic pipe writes."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class MessageQueueTests(unittest.TestCase):
    def test_full_pipe_fifo_fairness_close_reuse_and_producer_exit(self):
        strip = lambda text: '\n'.join(line for line in text.splitlines() if not line.startswith('#include'))
        message = (ROOT / 'OpenXJ380/kernel/syscall/message.cpp').read_text()
        pipe = (ROOT / 'OpenXJ380/driver/fs/vfs/pipefs.cpp').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-message-queue-') as directory:
            work = Path(directory)
            types = (ROOT / 'OpenXJ380/include/fs/vfs/vfs.h').read_text()
            start = types.index('enum {\n    file_none')
            (work / 'vfs_types.inc').write_text(types[start:types.index('};', start) + 2])
            (work / 'fd_api.inc').write_text(strip((ROOT / 'OpenXJ380/include/syscall/fd_lifetime.h').read_text()))
            (work / 'fd.inc').write_text(strip((ROOT / 'OpenXJ380/kernel/syscall/fd_lifetime.cpp').read_text()))
            (work / 'pipe_api.inc').write_text(strip((ROOT / 'OpenXJ380/include/pipe.h').read_text()))
            wake = pipe[pipe.index('// A detached wake list'):pipe.index('void pipefs_open(')]
            (work / 'pipe.inc').write_text(wake + '\n' + '\n'.join(function(pipe, name) for name in (
                'size_t pipefs_read(', 'size_t pipe_write_inner(', 'size_t pipefs_write(', 'bool pipefs_close(')))
            (work / 'message.inc').write_text(message[message.index('namespace {'):message.index('static bool notify_pipe_write_handle_valid(')])
            binary = work / 'messages'
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-O1', '-g', '-pthread',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I', str(work),
                            str(ROOT / 'tests/message_queue_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=40,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1',
                                'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_window_channel_start_allows_input_and_close(self):
        graphics = (ROOT / 'kmod/graphics/graphics.cpp').read_text()
        body = '\n'.join(function(graphics, name) for name in (
            'static bool start_window_message_channel(', 'static bool register_window_message(',
            'int do_xapi_SetMsgProc('))
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
constexpr uint64_t XAPI_MSG_TIMED_POINTER = 1;
using MsgPrcor = void (*)();
struct Process {
    unsigned status = 0, fd_cleanup_state = 0;
    size_t queue_index = 1;
    void *pagedir = nullptr, *thread_queue = nullptr;
};
using pcb_t = Process *;
struct Task {
    int message_pipe_read_fd, message_pipe_write_fd;
    char *str_cwd;
    pcb_t parent_group;
    unsigned status = 0;
    bool kernel_exit_pending = false;
};
using tcb_t = Task *;
struct WINDOWLS {
    uint64_t ime_user_handle; Task *w_task; MsgPrcor WinMPf; WINDOWLS *next;
    bool timed_pointer_input = false;
};
struct Manager { WINDOWLS *start; } manager, *xwmii = &manager;
static Process process;
static int message_registration_lock, window_depth, registrations, starts, closes;
static Task caller{-1, -1, (char *)"/apps", &process};
static bool fail, close_during_start;
static Task *get_current_task() { return &caller; }
static char *task_fs_cwd_path(tcb_t task) { return strdup(task->str_cwd); }
struct WindowLifetimeGuard {
    WindowLifetimeGuard() { ++window_depth; }
    ~WindowLifetimeGuard() { --window_depth; }
};
static int mutex_lock_recoverable(int *) { assert(!window_depth && !registrations); ++registrations; return 0; }
static void mutex_unlock(int *) { assert(!window_depth && registrations == 1); --registrations; }
static bool message_window_channel_valid(Task *t)
{ assert(window_depth); return t->message_pipe_read_fd >= 0 && t->message_pipe_write_fd >= 0; }
static int sys_pipe2(int *fd, int flags, int, int, int, int, void *)
{ assert(flags == O_CLOEXEC); fd[0] = 7; fd[1] = 8; return 0; }
static void sys_close(int, int, int, int, int, int, void *) { ++closes; }
static bool try_write_serial_fmt(const char *, ...) { return true; }
constexpr int XJ380_PRIVATE_MESSAGE_REVERT_ADDRESS = 4096, XPSR_OFFEST = 10;
static size_t create_message_thread(void *, const char *, void *group, char *cwd, uint64_t fd)
{
    assert(!window_depth && registrations == 1 && group == &process && fd == 7);
    assert(caller.message_pipe_read_fd == 7 && caller.message_pipe_write_fd == 8);
    assert(xwmii->start->WinMPf); // Input can enqueue before the reader is scheduled.
    if (close_during_start) {
        WindowLifetimeGuard input;
        delete xwmii->start;
        xwmii->start = nullptr;
    }
    std::free(cwd);
    ++starts;
    return fail ? (size_t)-1 : starts;
}
''' + body + r'''
int main()
{
    xwmii->start = new WINDOWLS{42, &caller, nullptr, nullptr};
    assert(!do_xapi_SetMsgProc(17, 123, 0) && !starts);
    assert(!do_xapi_SetMsgProc(42, 123, 2) && !starts);
    fail = true;
    assert(!do_xapi_SetMsgProc(42, 123, 0) && closes == 2 && !registrations);
    assert(caller.message_pipe_read_fd == -1 && caller.message_pipe_write_fd == -1);
    fail = false; close_during_start = true;
    assert(do_xapi_SetMsgProc(42, 123, 0) && starts == 2 && !xwmii->start);
    xwmii->start = new WINDOWLS{43, &caller, nullptr, nullptr};
    assert(do_xapi_SetMsgProc(43, 456, XAPI_MSG_TIMED_POINTER) && starts == 2 && !registrations && !window_depth);
    assert(xwmii->start->timed_pointer_input);
    assert(do_xapi_SetMsgProc(43, 456, 0) && !xwmii->start->timed_pointer_input && starts == 2);
    delete xwmii->start;
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-callback-start-') as directory:
            work = Path(directory)
            source, binary = work / 'setup.cpp', work / 'setup'
            source.write_text(harness)
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0', 'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_all_gui_producers_share_queue_and_toast_lock_order(self):
        message = (ROOT / 'OpenXJ380/kernel/syscall/message.cpp').read_text()
        self.assertNotIn('vfs_write(', function(message, 'void do_message_unfiltered('))
        notification = (ROOT / 'graphics/animation/notification.cpp').read_text()
        self.assertIn('message_post_window(', notification)
        toast = (ROOT / 'graphics/toast.cpp').read_text()
        self.assertIn('message_post_notification(', function(toast, 'static void toast_dispatch_action('))
        self.assertIn('WindowLifetimeGuard lifetime;', function(toast, 'static bool toast_visible_desktop_ready('))
        for name in ('void toast_manager_flush(', 'bool toast_manager_handle_mouse_click(',
                     'static uint64_t toast_show_request('):
            body = function(toast, name)
            self.assertLess(body.index('toast_visible_desktop_ready()'), body.index('mutex_lock(&g_toast_lock)'))
            self.assertNotIn('toast_visible_desktop_ready()', body[body.index('mutex_lock(&g_toast_lock)'):])
        self.assertIn('sys_pipe2(pipefd, O_CLOEXEC', message)
        graphics = (ROOT / 'kmod/graphics/graphics.cpp').read_text()
        self.assertIn('sys_pipe2(pipefd, O_CLOEXEC', graphics)


if __name__ == '__main__':
    unittest.main()
