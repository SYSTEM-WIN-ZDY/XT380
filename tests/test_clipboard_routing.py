"""Exercise the real GUI shortcut router, including terminal and native controls."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ClipboardRoutingTests(unittest.TestCase):
    def test_terminal_modifier_edges_and_public_key_codes(self):
        compiler = shutil.which("rustc")
        if not compiler:
            self.skipTest("A host Rust compiler is required")
        source = (ROOT / "user/busyterm.rs").read_text()
        public = (ROOT / "user/xapi/include/xguiapi.h").read_text()
        block = public[public.index("enum XAPI_SPECIAL_KEY"):public.index("// 4-5")]
        expected = {name: 128 + i for i, name in enumerate(re.findall(r"\bXKEY_\w+\b", block))}
        constants = re.findall(r"^const (TERM_KEY_\w+): u64 = (\d+);", source, re.M)
        for name, value in constants:
            self.assertEqual(int(value), expected[name.replace("TERM_KEY_", "XKEY_")], name)
        self.assertNotIn("CTRL_RELEASE", source)
        self.assertNotIn("0x9d", (ROOT / "graphics/ime.cpp").read_text())

        def function(name):
            start = source.index("fn " + name + "(")
            brace = source.index("{", start)
            depth = 1
            end = brace + 1
            while depth:
                depth += (source[end] == "{") - (source[end] == "}")
                end += 1
            return source[start:end]

        definitions = "\n".join(re.findall(r"^const (?:TERM_KEY_\w+|MSG_\w+): u64 = \d+;", source, re.M))
        harness = r'''
use std::ffi::{c_char, CStr};
use std::sync::Mutex;
static OUTPUT: Mutex<Vec<u8>> = Mutex::new(Vec::new());
static mut G_CTRL_DOWN: bool = false;
fn send_child(data: *const c_char, bytes: i32) {
    OUTPUT.lock().unwrap().extend_from_slice(unsafe { std::slice::from_raw_parts(data as *const u8, bytes as usize) });
}
fn c_strlen(data: *const c_char) -> usize { unsafe { CStr::from_ptr(data).to_bytes().len() } }
fn queue_terminal_resize(_: i32, _: i32) {}
''' + definitions + function("ctrl_char") + function("send_key_seq") + function("handle_terminal_input") + r'''
fn main() {
    handle_terminal_input(MSG_KEYDOWN, 0, TERM_KEY_CTRL);
    handle_terminal_input(MSG_SPCHAR, 0, TERM_KEY_CTRL);
    handle_terminal_input(MSG_CHAR, 0, b'c' as u64);
    handle_terminal_input(MSG_CHAR, 0, b'a' as u64);
    assert!(unsafe { G_CTRL_DOWN });
    handle_terminal_input(MSG_KEYUP, 0, TERM_KEY_CTRL);
    assert!(!unsafe { G_CTRL_DOWN });
    handle_terminal_input(MSG_CHAR, 0, b'a' as u64);
    handle_terminal_input(MSG_SPCHAR, 0, TERM_KEY_DOWN);
    handle_terminal_input(MSG_SPCHAR, 0, TERM_KEY_F1);
    handle_terminal_input(MSG_SPCHAR, 0, TERM_KEY_HOME);
    assert_eq!(*OUTPUT.lock().unwrap(), b"\x03\x01a\x1b[B\x1bOP\x1b[H");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-terminal-keys-") as directory:
            tmp = Path(directory)
            program, binary = tmp / "keys.rs", tmp / "keys-test"
            program.write_text(harness)
            subprocess.run([compiler, "--edition=2024", "-A", "warnings", str(program), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_key_routes_and_repeat_suppression(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "graphics/clipboard.cpp").read_text()
        begin = source.index("bool graphics_clipboard_key(")
        router = source[begin:source.index("XClipResult graphics_clipboard_syscall(", begin)]
        keyboard = (ROOT / "include/ps2/keyboard.h").read_text()
        keys = re.search(r"enum special_key_code\s*\{.*?\};", keyboard, re.S).group(0)
        with tempfile.TemporaryDirectory(prefix="xj380-clipboard-route-") as directory:
            tmp = Path(directory)
            for name in ("xclipboard.h", "xime.h"):
                (tmp / name).write_text((ROOT / "include" / name).read_text())
            program = tmp / "router.cpp"
            program.write_text(r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <xclipboard.h>
#include <xime.h>
''' + keys + r'''
enum { MSG_KEYUP = 9, MSG_KEYDOWN = 10, XWIN_LOGIN = 5 };
struct User { uint32_t uid; } user {1000}, snapshot {1000}, other {2000};
static uint32_t user_uid(const User *value) { return value ? value->uid : 0; }
static User *current_user = &user;
struct Sheet {} sheets[2];
using SHEET = Sheet;
struct Task { void *parent_group; User *user_info; } task = {&user, &user};
struct WINDOWLS { Sheet *w_sheet; Task *w_task; unsigned type; uint64_t ime_user_handle, ime_control;
                 unsigned ime_context_flags; void *WinMPf; };
struct ImeRawKey { uint64_t type, value, sheet; uint32_t modifiers; };
struct Registration { WINDOWLS *window; uint32_t profile, formats; } registered;
static bool swallowed[256], ready = true;
static SHEET *key_sheet;
static uint64_t native, sent_type, sent_high, sent_low;
static int messages, pastes, native_edits, navigation, resets;
static bool user_session_is_ready() { return ready; }
static uint64_t text_input_box_ime_context(SHEET *, int *, int *) { return native; }
static Registration *registration(WINDOWLS *window) { return registered.window == window ? &registered : nullptr; }
static void ime_reset_input() { ++resets; }
static int paste(WINDOWLS *, uint64_t) { return ++pastes; }
static int text_input_box_edit(SHEET *, unsigned, bool) { return ++native_edits; }
static void process_text_input_box_key_event(SHEET *, uint64_t, uint64_t, uint32_t) { ++navigation; }
static int clipboard_begin_paste(void *, uint64_t window, uint64_t control, uint32_t formats)
{ assert(window == 10 && control == 20 && formats == 0); return 12345; }
static void do_message_unfiltered(uint64_t type, uint64_t high, uint64_t low, void *, Task *)
{ ++messages; sent_type = type; sent_high = high; sent_low = low; }
''' + router + r'''
int main()
{
    WINDOWLS window = {&sheets[0], &task, 0, 10, 20, 0, nullptr};
    registered = {&window, XCLIP_STANDARD, XCLIP_ALL_FORMATS};
    auto key = [&](uint64_t value, unsigned modifiers, bool down = true) {
        return graphics_clipboard_key(&window, {down ? MSG_KEYDOWN : MSG_KEYUP, value, 0, modifiers});
    };
    assert(key('c', XIME_MOD_CTRL));
    assert(messages == 1 && sent_type == MSG_EDIT && sent_high == XCLIP_EDIT_COPY && sent_low == 12345);
    assert(key('c', XIME_MOD_CTRL) && messages == 1);
    assert(key('c', 0, false));
    assert(key('v', XIME_MOD_CTRL) && pastes == 1);
    assert(key('v', XIME_MOD_CTRL) && pastes == 1);
    assert(key('v', 0, false));
    assert(!key('v', XIME_MOD_CTRL | XIME_MOD_ALT));
    assert(!key('v', XIME_MOD_CTRL | XIME_MOD_WIN));
    registered.profile = XCLIP_TERMINAL;
    assert(!key('c', XIME_MOD_CTRL)); // Preserve terminal Ctrl+C/SIGINT.
    assert(key('c', XIME_MOD_CTRL | XIME_MOD_SHIFT));
    assert(messages == 2 && key('c', 0, false));
    assert(key('v', XIME_MOD_CTRL | XIME_MOD_SHIFT) && pastes == 2);
    key('v', 0, false);
    native = 42; // A standard XAPI field always gets native editing behavior.
    assert(key('x', XIME_MOD_CTRL) && native_edits == 1);
    key('x', 0, false);
    assert(key(KEY_INSERT, XIME_MOD_SHIFT) && pastes == 3);
    key(KEY_INSERT, 0, false);
    assert(!key(KEY_LEFT, 0)); // Unmodified navigation remains available to the IME.
    assert(key(KEY_LEFT, XIME_MOD_SHIFT));
    assert(key(KEY_LEFT, XIME_MOD_SHIFT) && navigation == 2); // Selection repeats remain enabled.
    key(KEY_LEFT, 0, false);
    ready = false;
    assert(!key('v', XIME_MOD_CTRL));
    ready = true;
    task.user_info = &other;
    assert(!key('v', XIME_MOD_CTRL));
    task.user_info = nullptr;
    assert(!key('v', XIME_MOD_CTRL));
    task.user_info = &snapshot; // App credentials are copied, with the same UID.
    assert(key('v', XIME_MOD_CTRL) && pastes == 4);
    key('v', 0, false);
    task.user_info = &user;
    window.type = XWIN_LOGIN;
    assert(!key('v', XIME_MOD_CTRL));
    assert(resets == 9);
}
''')
            binary = tmp / "router-test"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(tmp),
                            str(program), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
