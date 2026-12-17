"""Execute the real animation manager and syscall boundary against host OS adapters."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


class AnimationManagerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("g++")
        if compiler is None:
            raise unittest.SkipTest("A host C++ compiler is required")
        cls.directory = tempfile.TemporaryDirectory(prefix="xj380-animation-manager-")
        tmp = Path(cls.directory.name)

        def stub(name, content):
            path = tmp / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)

        for name in (
            "xanimation.h", "graphics/animation.h", "graphics/animation_core.h",
            "graphics/animation_notification.h",
        ):
            stub(name, (ROOT / "include" / name).read_text())
        stub("graphics/window/window.h", r"""
#pragma once
#include <cstddef>
#include <cstdint>
struct page_directory_t {};
struct TestProcess { unsigned pid; page_directory_t *pagedir; };
using pcb_t = TestProcess *;
struct TestTask { pcb_t parent_group; };
using tcb_t = TestTask *;
struct SHEET { int bx, by; uint32_t width, height; bool live; };
struct SHEET_INFO { uint32_t scrx, scry; };
struct WINDOWLS {
    SHEET *w_sheet;
    tcb_t w_task;
    WINDOWLS *next;
    uint64_t type, ime_user_handle;
    bool is_maximized, has_callback;
};
struct XWM_INFO { WINDOWLS *start; };
extern SHEET_INFO *sht_img;
extern XWM_INFO *xwmii;
void window_lifetime_lock();
void window_lifetime_unlock();
void lock_sheet_manager();
void unlock_sheet_manager();
bool sheet_contains(SHEET_INFO *, SHEET *);
void sheet_manager_note_mutation();
void refresh_part_sheet(SHEET_INFO *, int, int, int, int);
uint64_t nanoTime();
tcb_t get_current_task();
#define XWIN_NORMAL 0
#define XWIN_FRAME_OFF 1
#define XWIN_DESKTOP 3
""")
        stub("cpu/lock.h", r"""
#pragma once
#include <cassert>
extern unsigned test_spin_depth;
struct spin_t { bool held; };
#define SPIN_INIT {false}
inline void spin_lock(spin_t *lock) {
    assert(!lock->held); lock->held = true; ++test_spin_depth;
}
inline void spin_unlock(spin_t *lock) {
    assert(lock->held && test_spin_depth); --test_spin_depth; lock->held = false;
}
""")
        stub("krlibc.h", "#pragma once\n#include <cstddef>\n#include <cstring>\n")
        stub("proto.hpp", "#pragma once\n#include <graphics/window/window.h>\n")
        stub("syscall/pxapi.h", "#pragma once\n#include <graphics/window/window.h>\n")
        stub("syscall/xapi_user.h", r"""
#pragma once
#include <graphics/window/window.h>
bool copy_from_user_pagedir(page_directory_t *, void *, const void *, size_t);
bool copy_to_user_pagedir(page_directory_t *, void *, const void *, size_t);
bool user_range_mapped(page_directory_t *, const void *, size_t);
""")
        cls.binary = tmp / "manager-test"
        subprocess.run(
            [compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(tmp),
             str(ROOT / "graphics/animation/core.cpp"),
             str(ROOT / "graphics/animation/manager.cpp"),
             str(ROOT / "graphics/animation/xapi.cpp"),
             str(ROOT / "tests/animation_manager_harness.cpp"), "-o", str(cls.binary)],
            check=True,
            timeout=30,
        )

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def run_scenario(self, scenario):
        subprocess.run(
            [str(self.binary), scenario], check=True, timeout=20,
            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"},
        )

    def test_position_curves_grouped_geometry_and_damage(self):
        self.run_scenario("position")

    def test_delay_pause_resume_cancel_finish_and_terminal_states(self):
        self.run_scenario("controls")

    def test_replacement_remains_ordered_when_slots_are_reused(self):
        self.run_scenario("replacement")

    def test_window_process_and_handle_lifetimes(self):
        self.run_scenario("lifetime")

    def test_capacity_applies_to_animations_and_recovers_after_cleanup(self):
        self.run_scenario("capacity")

    def test_notifications_coalesce_retry_and_preserve_unacknowledged_state(self):
        self.run_scenario("notifications")

    def test_syscall_copies_validate_rollback_and_acknowledge_only_on_success(self):
        self.run_scenario("user_boundary")

    def test_description_validation_rejects_unknown_and_reserved_fields(self):
        self.run_scenario("validation")


if __name__ == "__main__":
    unittest.main()
