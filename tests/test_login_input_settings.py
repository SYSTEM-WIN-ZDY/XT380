"""Exercise the actual login migration and JSON parser with an in-memory VFS."""

import json
import shutil
import subprocess
import tempfile
import unittest
import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
INPUT_DEFAULTS = [0, 40, 500, 500, 100, 1000]
CUSTOM_INPUT = {
    "keyboard_layout": 1,
    "keyboard_repeat_rate": 25,
    "keyboard_repeat_delay": 750,
    "keyboard_long_press": 900,
    "mouse_pointer_speed": 150,
    "mouse_double_click": 400,
}
COMPLETE_SETTINGS = {
    "background": "/wallpaper.png",
    "ctrlmenu_background": "/login.png",
    "timezone": 8,
    "language": 0,
    **CUSTOM_INPUT,
}

HARNESS_PREFIX = r"""
#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include "OpenXJ380/include/xapi_json.h"
#include "OpenXJ380/include/user/settings.h"
#include "OpenXJ380/lib/xapi_json_impl.inc"

// Only the VFS and input side effects are mocked; migration/serialization
// below are extracted verbatim from special/xtui.cpp.
struct TestNode
{
    unsigned type = 0;
    size_t size = 0;
    std::string data;
};
using vfs_node_t = TestNode *;
static std::map<std::string, TestNode> files;
static bool writable = true;
static constexpr unsigned file_dir = 1;
static constexpr unsigned file_symlink = 2;
static constexpr int EOK = 0;
struct PermissionProfileScope { explicit PermissionProfileScope(const char *) {} };
static constexpr uint64_t KEYBOARD_LAYOUT_US = 0;
static constexpr uint64_t SXAH_SET_INPUT_SETTINGS = 128956723895689213ULL;
struct X64_REGS { uint64_t rdi, rsi, rdx, r10, r8, r9; };
static std::array<uint64_t, 6> applied;
static int keyboard_calls = 0, mouse_calls = 0, graphics_calls = 0;
static int display_session_language = 99;

static vfs_node_t vfs_open_no_follow(const char *path)
{
    auto it = files.find(path);
    return it == files.end() ? nullptr : &it->second;
}
static vfs_node_t vfs_open(const char *path)
{
    vfs_node_t node = vfs_open_no_follow(path);
    return node && (node->type & file_symlink) ? vfs_open_no_follow(node->data.c_str()) : node;
}
static void vfs_close(vfs_node_t) {}
static void vfs_delete(vfs_node_t node)
{
    for (auto it = files.begin(); it != files.end(); ++it)
        if (&it->second == node) { files.erase(it); return; }
}
static size_t vfs_read(vfs_node_t node, void *buffer, size_t offset, size_t count)
{
    count = std::min(count, node->data.size() - offset);
    memcpy(buffer, node->data.data() + offset, count);
    return count;
}
static int vfs_mkfile(const char *path)
{
    if (!writable) return -1;
    files[path] = {};
    return EOK;
}
static void vfs_resize(vfs_node_t node, size_t size)
{
    if (writable) { node->data.resize(size); node->size = size; }
}
static size_t vfs_write(vfs_node_t node, const void *data, size_t offset, size_t count)
{
    if (!writable) return 0;
    node->data.replace(offset, count, static_cast<const char *>(data), count);
    node->size = node->data.size();
    return count;
}
static void set_mouse_wheel_reverse(bool) {}
static void keyboard_set_settings(uint64_t layout, uint64_t rate, uint64_t delay, uint64_t long_press)
{
    applied[0] = layout; applied[1] = rate; applied[2] = delay; applied[3] = long_press;
    ++keyboard_calls;
}
static void mouse_set_settings(uint64_t speed, uint64_t double_click)
{
    applied[4] = speed; applied[5] = double_click;
    ++mouse_calls;
}
static bool OpenXJ380Socket_DispatchSyscall(uint64_t number, X64_REGS *regs)
{
    assert(number == SXAH_SET_INPUT_SETTINGS);
    const std::array<uint64_t, 6> forwarded =
        {regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9};
    assert(forwarded == applied);
    ++graphics_calls;
    return true;
}
"""

HARNESS_MAIN = r"""
int main(int argc, char **argv)
{
    assert(argc == 3);
    // Simulate settings left by a previous user to expose missed resets.
    applied.fill(777);
    writable = strcmp(argv[2], "writable") == 0;
    const char *path = "/users/test/settings.json";
    auto &protected_file = files["/system/protected"];
    protected_file.data = "must remain private";
    protected_file.size = protected_file.data.size();
    if (strcmp(argv[1], "missing") != 0)
    {
        auto &node = files[path];
        node.data = argv[1];
        node.size = node.data.size();
        if (!strcmp(argv[1], "symlink-json"))
        {
            node.type = file_symlink;
            node.data = "/system/protected";
            node.size = node.data.size();
        }
    }
    migrate_user_settings_after_login("test");
    fprintf(stderr, "UI_LANGUAGE %d\n", display_session_language);
    assert(files.count("/system/protected") && files["/system/protected"].data == "must remain private");
    printf("%d %d %d\n", keyboard_calls, mouse_calls, graphics_calls);
    for (uint64_t value : applied) printf("%llu ", (unsigned long long)value);
    printf("\n%s\n", files.count(path) ? files[path].data.c_str() : "null");
}
"""


class LoginInputSettingsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("c++")
        if compiler is None:
            raise unittest.SkipTest("A host C++ compiler is required")
        temporary = tempfile.TemporaryDirectory(prefix="xj380-login-settings-")
        cls.addClassCleanup(temporary.cleanup)
        cls.binary = Path(temporary.name) / "login_settings"
        source = (ROOT / "special/xtui.cpp").read_text(encoding="utf-8")
        start = source.index("static int settings_json_normalize_language(")
        end = source.index("\nvoid do_xapi_FlushTime()", start)
        harness = Path(temporary.name) / "login_settings.cpp"
        publish = re.search(r"static void publish_ui_language\(int language\)\n\{.*?\n\}", source, re.S).group()
        harness.write_text(
            HARNESS_PREFIX + "\n" + publish + "\n" + source[start:end] + "\n" + HARNESS_MAIN,
            encoding="utf-8",
        )
        subprocess.run(
            [compiler, "-std=c++17", "-I", str(ROOT), str(harness), "-o", str(cls.binary)],
            check=True,
            capture_output=True,
            text=True,
        )

    def migrate(self, settings, expected, writable=True):
        text = json.dumps(settings) if isinstance(settings, dict) else settings
        result = subprocess.run(
            [str(self.binary), text, "writable" if writable else "readonly"],
            check=True,
            capture_output=True,
            text=True,
        )
        calls, values, persisted = result.stdout.splitlines()
        self.last_language_snapshot = int(result.stderr.split("UI_LANGUAGE ")[1].strip())
        self.assertEqual([int(value) for value in values.split()], expected)
        self.assertEqual(calls, "1 1 1", "Apply each input state exactly once per login")
        return persisted

    def test_session_language_preserves_all_ids_and_resets_invalid_or_missing_values(self):
        for language in range(7):
            settings = {**COMPLETE_SETTINGS, "language": language}
            self.migrate(settings, list(CUSTOM_INPUT.values()))
            self.assertEqual(self.last_language_snapshot, language)
        for language in (-1, 1.5, 7, "fr", None):
            self.migrate({**COMPLETE_SETTINGS, "language": language}, list(CUSTOM_INPUT.values()))
            self.assertEqual(self.last_language_snapshot, 0)
        self.migrate("missing", INPUT_DEFAULTS)
        self.assertEqual(self.last_language_snapshot, 0)

    def test_complete_settings_keep_custom_input(self):
        for interval in (100, 400, 500, 1000, 2000):
            with self.subTest(double_click_ms=interval):
                settings = {**COMPLETE_SETTINGS, "mouse_double_click": interval}
                expected = [*list(CUSTOM_INPUT.values())[:-1], interval]
                persisted = self.migrate(settings, expected)
                self.assertEqual(json.loads(persisted), settings)

    def test_migrates_resource_paths_without_replacing_user_preferences(self):
        for old, new in (("/system/xj380.png", "/system/resources/xj380.png"),
                         ("/system/foxland/peek.png", "/system/resources/foxland/peek.png"),
                         ("/system/theme/skyglass/top.png", "/system/resources/theme/skyglass/top.png")):
            with self.subTest(path=old):
                settings = {**COMPLETE_SETTINGS, "background": old, "custom": {"preserve": 42}}
                result = json.loads(self.migrate(settings, list(CUSTOM_INPUT.values())))
                self.assertEqual(result, {**settings, "background": new})

    def test_keeps_existing_resource_and_custom_paths(self):
        for path in ("/system/resources/image/background2.png", "/users/test/wallpaper.png",
                     "/system/font-other/test.png"):
            with self.subTest(path=path):
                settings = {**COMPLETE_SETTINGS, "background": path}
                self.assertEqual(json.loads(self.migrate(settings, list(CUSTOM_INPUT.values()))), settings)

    def test_does_not_follow_settings_symlink_during_privileged_migration(self):
        self.assertEqual(self.migrate("symlink-json", INPUT_DEFAULTS), "/system/protected")

    def test_incomplete_metadata_keeps_custom_input(self):
        for missing_key in ("background", "ctrlmenu_background", "timezone", "language"):
            with self.subTest(missing_key=missing_key):
                settings = {key: value for key, value in COMPLETE_SETTINGS.items() if key != missing_key}
                persisted = json.loads(self.migrate(settings, list(CUSTOM_INPUT.values())))
                self.assertIn(missing_key, persisted)
                for key, value in CUSTOM_INPUT.items():
                    self.assertEqual(persisted[key], value)

    def test_missing_input_keys_use_defaults_without_losing_existing_values(self):
        self.migrate({"mouse_pointer_speed": 150}, [0, 40, 500, 500, 150, 1000])

    def test_invalid_input_keys_use_defaults(self):
        self.migrate(
            {"keyboard_repeat_rate": "fast", "mouse_pointer_speed": -1, "mouse_double_click": None},
            INPUT_DEFAULTS,
        )

    def test_missing_or_invalid_document_resets_previous_users_input(self):
        for text in ("missing", "{invalid", "[]", ""):
            with self.subTest(text=text):
                self.migrate(text, INPUT_DEFAULTS)

    def test_write_failure_still_applies_existing_input_once(self):
        persisted = self.migrate(CUSTOM_INPUT, list(CUSTOM_INPUT.values()), writable=False)
        self.assertEqual(json.loads(persisted), CUSTOM_INPUT)

    def test_write_failure_still_resets_missing_or_invalid_input(self):
        for text in ("missing", "{invalid", "[]", ""):
            with self.subTest(text=text):
                self.migrate(text, INPUT_DEFAULTS, writable=False)


if __name__ == "__main__":
    unittest.main()
