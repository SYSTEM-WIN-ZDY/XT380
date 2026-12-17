"""Run the native close action with a bridge window and ordinary app owners."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class WindowCloseTests(unittest.TestCase):
    def test_client_close_request_preserves_service_and_other_windows(self):
        production = function((ROOT / "graphics/window/windowm.cpp").read_text(), "bool close_window_and_task(")
        adapter = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
struct Task { unsigned window_count; };
using tcb_t = Task *;
struct WINDOWLS { Task *w_task; void *WinMPf; bool client_close_request; };
struct XWM_INFO {};
struct SHEET_INFO {};
struct WindowLifetimeGuard {};
constexpr unsigned MSG_CLOSE = 20;
bool valid = true;
unsigned removed, deleted, terminated, messages;
WINDOWLS *published;
bool is_valid_gui_ptr(void *pointer) { return valid && pointer; }
bool window_contains(XWM_INFO *, WINDOWLS *window) { return window == published; }
void show_desktop_remove_window(WINDOWLS *) { ++removed; }
void delete_window(XWM_INFO *, SHEET_INFO *, WINDOWLS *window)
{ ++deleted; --window->w_task->window_count; }
void process_close_window_thread(Task *owner) { assert(owner->window_count == 0); ++terminated; }
void do_message(unsigned type, uint64_t high, uint64_t low, void *callback, Task *owner)
{ assert(type == MSG_CLOSE && !high && !low && callback && owner); ++messages; }
'''
        cases = r'''
int main()
{
    XWM_INFO manager;
    SHEET_INFO sheets;
    Task service{2};
    WINDOWLS first{&service, &manager, true}, second{&service, &manager, true};
    published = &first;
    assert(close_window_and_task(&manager, &sheets, &first));
    assert(close_window_and_task(&manager, &sheets, &first));
    assert(messages == 2 && service.window_count == 2 && !deleted && !terminated && !removed);
    assert(!close_window_and_task(&manager, &sheets, &second));
    assert(!close_window_and_task(&manager, nullptr, &first));
    valid = false;
    assert(!close_window_and_task(&manager, &sheets, &first));
    valid = true;
    Task ordinary{2};
    WINDOWLS legacy{&ordinary, &manager, false};
    published = &legacy;
    assert(close_window_and_task(&manager, &sheets, &legacy));
    assert(deleted == 1 && removed == 1 && ordinary.window_count == 1 && !terminated);
    assert(close_window_and_task(&manager, &sheets, &legacy));
    assert(deleted == 2 && removed == 2 && ordinary.window_count == 0 && terminated == 1);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-window-close-") as temporary:
            source, binary = Path(temporary) / "close.cpp", Path(temporary) / "close"
            source.write_text(adapter + production + cases)
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra",
                            "-Werror", "-Wno-unused-variable", "-fsanitize=address,undefined", str(source),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
