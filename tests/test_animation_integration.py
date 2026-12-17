"""Check animation build/lifetime wiring and execute the real dispatch case blocks."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def section(path, begin, end):
    source = (ROOT / path).read_text()
    offset = source.index(begin)
    return source[offset:source.index(end, offset)]


class AnimationIntegrationTests(unittest.TestCase):
    def test_generated_graph_links_engine_and_user_runtime(self):
        with tempfile.TemporaryDirectory(prefix="xj380-animation-graph-") as directory:
            graph_path = Path(directory) / "build.ninja"
            subprocess.run(
                ["python3", str(ROOT / "tools/gen_ninja.py"), "--out", str(graph_path)],
                cwd=ROOT, check=True, timeout=30, capture_output=True,
            )
            graph = graph_path.read_text()
        module_link = re.search(r"^build out/graphics\.sys:.*$", graph, re.M).group(0)
        for name in ("core", "manager", "notification", "xapi"):
            object_path = f"out/kmod/graphics/graphics/animation/{name}.o"
            self.assertIn(
                f"build {object_path}: graphics_kmod_cxx graphics/animation/{name}.cpp", graph
            )
            self.assertIn(object_path, module_link)
        self.assertIn("build out/xapi/xanimation.cpp.o: xapi_cxx user/xapi/xanimation.cpp", graph)
        self.assertIn('#include "xanimation.h"', (ROOT / "user/xapi/include/xguiapi.h").read_text())

    def test_frame_and_lifetime_hooks_preserve_lock_boundaries(self):
        frame = section("graphics/sheet.cpp", "static void flush_sheet_damage_queue_frame(",
                        "void flush_sheet_damage_queue(")
        self.assertLess(frame.index("graphics_animation_tick(now)"), frame.index("spin_lock(&g_sheet_damage_lock)"))
        self.assertLess(frame.index("graphics_animation_tick(now)"), frame.index("sheet_damage_queue_take_frame_locked"))
        for name, following in (("setBX", "void setBY("), ("setBY", "void delete_sheet(")):
            move = section("graphics/sheet.cpp", f"void {name}(", following)
            self.assertLess(move.index("graphics_animation_cancel_position(csheet)"), move.index("lock_sheet_manager()"))
        deletion = section("graphics/window/windowm.cpp", "void delete_window(", "void delete_process_windows(")
        self.assertLess(deletion.index("begin_window_creation()"), deletion.index("graphics_animation_forget_window(windowls)"))
        self.assertLess(deletion.index("graphics_animation_forget_window(windowls)"), deletion.index("delete_sheet("))
        self.assertLess(deletion.index("graphics_animation_forget_window(windowls)"), deletion.index("free("))
        exiting = section("kmod/graphics/graphics.cpp", "static void graphics_process_exit(", "#if CONFIG_KERNEL_DEBUG")
        self.assertLess(exiting.index("graphics_animation_process_exit(exiting_process)"), exiting.index("delete_process_windows("))

    def test_both_dispatch_paths_preserve_arguments_errors_and_module_absence(self):
        compiler = shutil.which("c++")
        if compiler is None:
            self.skipTest("A host C++ compiler is required")
        module_cases = section("kmod/graphics/graphics.cpp", "    case XAPI_ANIMATION_START:",
                               "    case XAPI_IME_SET_CONTEXT:")
        kernel_cases = section("special/syscall.cpp", "    case XAPI_CREATE_WINDOW:",
                               "    case XAPI_IME_REGISTER:")
        definitions = "\n".join((ROOT / path).read_text() for path in
                                ("include/syscall/pxapi.h", "include/xtext.h", "include/xpaint.h"))
        macros = "\n".join(
            f"#define {key} {value}" for key, value in re.findall(
                r"^#define\s+(XAPI_\w+)\s+(\d+)\b", definitions, re.M
            ) if not key.startswith("XAPI_ANIMATION_")
        )
        source = r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
#include "xanimation.h"
struct X64_REGS { uint64_t rax, rdi, rsi; };
static unsigned called;
static bool module_present = true;
static XAnimResult graphics_animation_start_user(uint64_t address, uint64_t output)
{ assert(address == 0x123456789abcdef0ULL && output == 0xfedcba9876543210ULL); called = 1; return -101; }
static XAnimResult graphics_animation_control_user(uint64_t handle, uint64_t operation)
{ assert(handle == 0x123456789abcdef0ULL && operation == 0xfedcba9876543210ULL); called = 2; return -102; }
static XAnimResult graphics_animation_query_user(uint64_t handle, uint64_t output)
{ assert(handle == 0x123456789abcdef0ULL && output == 0xfedcba9876543210ULL); called = 3; return -103; }
static XAnimResult graphics_animation_release_user(uint64_t handle)
{ assert(handle == 0x123456789abcdef0ULL); called = 4; return -104; }
static bool module_dispatch(uint64_t syscall_number, X64_REGS *regs)
{
    switch (syscall_number) {
MODULE_CASES
    default: return false;
    }
    return true;
}
static bool dispatch_preemptible_graphics(uint64_t number, X64_REGS *regs)
{ return module_present && module_dispatch(number, regs); }
static void kernel_dispatch(uint64_t syscall_number, X64_REGS *regs)
{
    switch (syscall_number) {
KERNEL_CASES
    default: assert(false);
    }
}
int main()
{
    const uint64_t numbers[] = {XAPI_ANIMATION_START, XAPI_ANIMATION_CONTROL,
                                XAPI_ANIMATION_QUERY, XAPI_ANIMATION_RELEASE};
    for (unsigned i = 0; i < 4; ++i) {
        called = 0;
        X64_REGS regs = {0, 0x123456789abcdef0ULL, 0xfedcba9876543210ULL};
        kernel_dispatch(numbers[i], &regs);
        assert(called == i + 1 && (int64_t)regs.rax == -101 - (int)i);
        module_present = false;
        called = 0;
        kernel_dispatch(numbers[i], &regs);
        assert(called == 0 && (int64_t)regs.rax == -ENOSYS);
        module_present = true;
    }
}
""".replace("MODULE_CASES", module_cases).replace("KERNEL_CASES", kernel_cases)
        with tempfile.TemporaryDirectory(prefix="xj380-animation-dispatch-") as directory:
            tmp = Path(directory)
            shutil.copyfile(ROOT / "include/xanimation.h", tmp / "xanimation.h")
            harness = tmp / "test.cpp"
            harness.write_text(macros + "\n" + source)
            binary = tmp / "test"
            subprocess.run(
                [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", str(harness), "-o", str(binary)],
                check=True, timeout=20,
            )
            subprocess.run([str(binary)], check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
