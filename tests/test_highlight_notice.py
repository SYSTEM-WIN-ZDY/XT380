"""Run the production notice service, animation and Dock painter with host adapters."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


class HighlightNoticeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("g++")
        if not compiler:
            raise unittest.SkipTest("A host C++ compiler is required")
        cls.directory = tempfile.TemporaryDirectory(prefix="xj380-highlight-")
        tmp = Path(cls.directory.name)

        def stub(name, content):
            path = tmp / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)

        for name in ("xhighlight.h", "highlight_notice.h", "ime_utf8.h", "xanimation.h",
                     "graphics/highlight.h", "graphics/highlight_timeline.h", "graphics/animation_core.h",
                     "syscall/xapi_user.h"):
            stub(name, (ROOT / "include" / name).read_text())
        stub("test_platform.h", r"""
#pragma once
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
enum UserType { XUT_Root, XUT_System, XUT_Admin, XUT_Visitor, XUT_Custom };
struct UserInfo { UserType user_type; };
struct page_directory_t {};
struct TestProcess { page_directory_t *pagedir; };
struct TestTask { TestProcess *parent_group; UserInfo *user_info; };
using tcb_t = TestTask *;
using Rune = int;
extern thread_local unsigned test_spin_depth;
void *test_allocate(size_t);
void test_free(void *);
tcb_t get_current_task();
bool copy_from_user_pagedir(page_directory_t *, void *, const void *, size_t);
int chartorune(Rune *, const char *);
""")
        stub("cpu/lock.h", r"""
#pragma once
#include <test_platform.h>
struct spin_t { std::mutex lock; };
#define SPIN_INIT {}
inline void spin_lock(spin_t *lock) {
    assert(test_spin_depth == 0); lock->lock.lock(); ++test_spin_depth;
}
inline void spin_unlock(spin_t *lock) {
    assert(test_spin_depth == 1); --test_spin_depth; lock->lock.unlock();
}
""")
        stub("krlibc.h", "#pragma once\n#include <test_platform.h>\n"
             "#define malloc test_allocate\n#define free test_free\n")
        stub("task/pcb.h", "#pragma once\n#include <test_platform.h>\n")
        stub("user/user.h", "#pragma once\n#include <test_platform.h>\nbool user_session_is_ready();\n")
        stub("mm/uaccess.h", "#pragma once\n#include <test_platform.h>\n")
        stub("graphics/sheet.h", r"""
#pragma once
#include <test_platform.h>
struct SHEET_BUFFER { uint8_t r, g, b, a; };
struct SHEET { void *buffer; uint32_t width, height; };
struct SHEET_INFO { uint32_t scrx, scry; };
struct XWM_INFO {};
struct WINDOWLS {};
void window_lifetime_lock();
void window_lifetime_unlock();
WINDOWLS *find_window_by_exe_path(XWM_INFO *, const char *);
void refresh_part_sheet(SHEET_INFO *, int, int, int, int);
""")
        stub("proto.hpp", "#pragma once\n#include <krlibc.h>\n#include <graphics/sheet.h>\n"
             "#define MIN(a,b) ((a)<(b)?(a):(b))\n#define MAX(a,b) ((a)>(b)?(a):(b))\n")
        stub("ttf.h", "#pragma once\n#include <test_platform.h>\n#include <graphics/sheet.h>\n"
             "#include <xtext.h>\n"
             "bool text_measure(const char *, int, bool, XTextMetrics *);\n"
             "bool ttf_text_draw(SHEET *, const XTextRequest *, const char *, XTextMetrics *);\n"
             "void TTF_Measure(int *, unsigned *, unsigned *, int);\n"
             "unsigned char *TTF_Print(int *, unsigned *, unsigned *, int);\n")
        stub("xtext.h", (ROOT / "include/xtext.h").read_text())
        stub("graphics/text_layout.h", (ROOT / "include/graphics/text_layout.h").read_text())
        source = (ROOT / "special/syscall.cpp").read_text()
        start = source.index("    case XAPI_HIGHLIGHT_NOTICE:")
        cases = source[start:source.index("    case XAPI_CREATE_WINDOW:", start)]
        stub("dispatch.cpp", '#include <highlight_notice.h>\n'
             'struct Registers { uint64_t rax, rdi, rsi; };\n'
             'int test_dispatch(uint64_t style, uint64_t text) {\n'
             'Registers saved = {0, style, text}; Registers *regs = &saved;\n'
             'switch (XAPI_HIGHLIGHT_NOTICE) {\n' + cases + '}\nreturn (int)regs->rax;\n}\n')
        cls.binary = tmp / "highlight-test"
        subprocess.run(
            [compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pthread",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(tmp),
             str(ROOT / "kernel/highlight_notice.cpp"), str(ROOT / "graphics/animation/core.cpp"),
             str(ROOT / "graphics/highlight_timeline.cpp"), str(ROOT / "graphics/highlight.cpp"),
             str(tmp / "dispatch.cpp"), str(ROOT / "tests/highlight_notice_harness.cpp"), "-o", str(cls.binary)],
            check=True, timeout=45,
        )

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def scenario(self, name):
        subprocess.run([str(self.binary), name], check=True, timeout=20,
                       # The sandbox uses ptrace, which LeakSanitizer cannot run
                       # under. The harness separately checks every owned allocation.
                       env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})

    def test_exact_user_type_permissions_and_user_memory_boundary(self):
        self.scenario("permissions")

    def test_priority_fifo_and_interrupted_request_sequence(self):
        self.scenario("priority")

    def test_bounded_queue_emergency_reserve_and_full_requeue(self):
        self.scenario("capacity")

    def test_session_invalidation_and_backend_cleanup(self):
        self.scenario("sessions")

    def test_concurrent_producers_publish_a_total_order(self):
        self.scenario("concurrency")

    def test_timing_curves_fades_and_reversed_exit(self):
        self.scenario("timeline")

    def test_centering_text_fade_damage_and_raster_cache(self):
        self.scenario("render")

    def test_signed_ink_overhangs_preserve_logical_center_and_reference_baseline(self):
        self.scenario("bearings")

    def test_warning_preemption_full_replay_and_warning_fifo(self):
        self.scenario("replay")

    def test_warning_at_every_animation_phase_and_completion(self):
        for stage in (0, 250, 625, 1000, 5800, 6200, 6500):
            with self.subTest(stage=stage):
                self.scenario(f"interrupt-{stage}")

    def test_shared_dock_snapshot_clipping_and_redraw(self):
        self.scenario("dock")

    def test_visibility_session_resize_ellipsis_and_allocation_retry(self):
        self.scenario("lifecycle")

    def test_warning_bypasses_a_failed_font_preparation_retry(self):
        self.scenario("urgent_retry")

    def test_standalone_c_and_cpp_abi_and_real_wrapper(self):
        header = (ROOT / "include/xhighlight.h").read_bytes()
        self.assertEqual(header, (ROOT / "user/xapi/include/xhighlight.h").read_bytes())
        tmp = Path(self.directory.name)
        (tmp / "include").mkdir(exist_ok=True)
        (tmp / "include/xhighlight.h").write_bytes(header)
        (tmp / "include/libsys.h").write_text(
            '#include <stdint.h>\nextern "C" uint64_t enter_syscall(uint64_t, uint64_t, uint64_t, '
            'uint64_t, uint64_t, uint64_t, uint64_t);\n')
        (tmp / "wrapper.cpp").write_bytes((ROOT / "user/xapi/xhighlight.cpp").read_bytes())
        (tmp / "abi.c").write_text(
            '#include "xhighlight.h"\n'
            '_Static_assert(sizeof(XHighlightResult) == 4, "result width");\n'
            '_Static_assert(sizeof(XHighlightStyle) == 4, "style width");\n'
            'int call_from_c(void) { return xapi_HighlightNotice(XHIGHLIGHT_WARNING, "notice"); }\n')
        (tmp / "abi.cpp").write_text(r"""
#include <cassert>
#include <cstring>
#include <cstdint>
#include "xhighlight.h"
extern "C" int call_from_c();
extern "C" uint64_t enter_syscall(uint64_t nr, uint64_t style, uint64_t text,
                                 uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    assert(nr == XAPI_HIGHLIGHT_NOTICE && style == XHIGHLIGHT_WARNING);
    assert(strcmp((const char *)text, "notice") == 0 && !(a | b | c | d));
    return (uint64_t)-17;
}
int main() { assert(call_from_c() == -17); }
""")
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(tmp),
                        "-c", str(tmp / "abi.c"), "-o", str(tmp / "abi.o")], check=True, timeout=20)
        subprocess.run(["g++", "-std=c++11", "-Wall", "-Wextra", "-Werror", "-I", str(tmp),
                        str(tmp / "wrapper.cpp"), str(tmp / "abi.cpp"), str(tmp / "abi.o"),
                        "-o", str(tmp / "abi")], check=True, timeout=20)
        subprocess.run([str(tmp / "abi")], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
