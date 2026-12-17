"""Exercise real window paint transactions with lifetime and allocator adapters."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class WindowPaintTests(unittest.TestCase):
    def test_active_kernel_routes_paint_transactions(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        source = (ROOT / "special/syscall.cpp").read_text()
        begin = source.index("    case XAPI_CREATE_WINDOW:")
        route = source[begin:source.index("    case XAPI_IME_REGISTER:", begin)]
        graphics = (ROOT / "kmod/graphics/graphics.cpp").read_text()
        lifetime = function(graphics, "static bool graphics_window_lifetime_call(")
        graphics_route = function(graphics, "static bool graphics_syscall(")
        begin = graphics_route.index("    case XAPI_WINDOW_PAINT:")
        operation = graphics_route[begin:graphics_route.index("        break;", begin) + len("        break;")]
        prelude = graphics_route[graphics_route.index("    if (regs == NULL)"):
                                 graphics_route.index("    switch (syscall_number)")]
        headers = "\n".join((ROOT / name).read_text() for name in (
            "OpenXJ380/include/syscall/pxapi.h", "include/syscall/pxapi.h", "include/xanimation.h", "include/xtext.h",
            "include/xwindow_control.h", "include/graphics/window_gpu_abi.h"))
        definitions = dict(re.findall(r"^#define\s+(XAPI_\w+)\s+(\d+)[Uu]?\b", headers, re.M))
        constants = "\n".join(f"#define {name} {definitions[name]}" for name in
                              sorted(set(re.findall(r"\bXAPI_\w+", route + lifetime)) - {"XAPI_WINDOW_PAINT"}))
        harness = r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstddef>
#include <xpaint.h>
#include <dock_settings.h>
''' + constants + r'''
struct X64_REGS { uint64_t rax, rdi, rsi, rdx, r10; };
static bool available = true;
static unsigned calls, lifetime_depth, paint_entries;
static bool paint_valid = true, winRD_lock = true;
static constexpr int GFXPERF_APP_CALL = 0;
struct GraphicsPerfScope { explicit GraphicsPerfScope(int) {} };
static constexpr uint64_t surface = XPAINT_HANDLE_TAG | 123;
struct WindowLifetimeGuard
{
    bool enabled;
    explicit WindowLifetimeGuard(bool enabled) : enabled(enabled) { if (enabled) ++lifetime_depth; }
    ~WindowLifetimeGuard() { if (enabled) { assert(lifetime_depth == 1); --lifetime_depth; } }
};
struct WindowPaintCall
{
    bool valid;
    bool state;
    WindowPaintCall(uint64_t, uint64_t handle) : valid(paint_valid), state(paint_valid && handle == surface)
    { assert(lifetime_depth == 0); ++paint_entries; }
    ~WindowPaintCall() { assert(lifetime_depth == 0); }
};
static void scheduler_yield() { assert(false); }
''' + lifetime + r'''
static int64_t window_paint_control(uint64_t op, uint64_t window, uint64_t first, uint64_t second)
{
    ++calls;
    assert(lifetime_depth == 0);
    assert(window == 42 && first == 800 && second == 450);
    return op == XPAINT_BEGIN ? 123 : op == XPAINT_COMMIT ? -EAGAIN : 0;
}
static bool graphics_route(uint64_t syscall_number, X64_REGS *regs)
{
''' + prelude + r'''
    switch (syscall_number) {
''' + operation + r'''
    case XAPI_DRAW_PNG:
        assert(lifetime_depth == 0); // Picture decoding pins its live target in its own short scopes.
        regs->rax = 1;
        break;
    default: return false;
    }
    return true;
}
''' + r'''
static bool dispatch_preemptible_graphics(uint64_t number, X64_REGS *regs)
{
    return available && graphics_route(number, regs);
}
static void dispatch(uint64_t syscall_number, X64_REGS *regs)
{
    switch (syscall_number) {
''' + route + r'''
    default: regs->rax = (uint64_t)-ENOSYS; break;
    }
}
int main()
{
    X64_REGS regs = {0, XPAINT_BEGIN, 42, 800, 450};
    dispatch(XAPI_WINDOW_PAINT, &regs);
    assert(regs.rax == 123 && calls == 1);
    regs.rdi = XPAINT_COMMIT;
    dispatch(XAPI_WINDOW_PAINT, &regs);
    assert((int64_t)regs.rax == -EAGAIN && calls == 2);
    regs.rdi = XPAINT_CANCEL;
    dispatch(XAPI_WINDOW_PAINT, &regs);
    assert(regs.rax == 0 && calls == 3 && lifetime_depth == 0 && paint_entries == 3);
    paint_valid = false;
    dispatch(XAPI_WINDOW_PAINT, &regs);
    assert((int64_t)regs.rax == -EBADF && calls == 3 && lifetime_depth == 0 && paint_entries == 4);
    paint_valid = true;
    regs.rdi = surface;
    dispatch(XAPI_DRAW_PNG, &regs);
    assert(regs.rax == 1 && !lifetime_depth);
    regs.rdi = 42;
    regs.rax = 0;
    dispatch(XAPI_DRAW_PNG, &regs);
    assert(regs.rax == 1 && !lifetime_depth);
    assert(!graphics_window_lifetime_call(XAPI_TEXT_LAYOUT)); // The request carries its target.
    assert(!graphics_window_lifetime_call(XAPI_DRAW_TEXT) && !graphics_window_lifetime_call(XAPI_DRAW_TEXT_L));
    assert(!graphics_window_lifetime_call(XAPI_DRAW_TEXT_SW)); // Legacy text also pins inside the draw helper.
    assert(!graphics_window_lifetime_call(XAPI_READBUFFER) && !graphics_window_lifetime_call(XAPI_READBUFFERA));
    available = false;
    dispatch(XAPI_WINDOW_PAINT, &regs);
    assert((int64_t)regs.rax == -ENOSYS && calls == 3);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-paint-routing-") as directory:
            tmp = Path(directory)
            (tmp / "xpaint.h").write_text((ROOT / "include/xpaint.h").read_text())
            (tmp / "dock_settings.h").write_text((ROOT / "include/user/dock_settings.h").read_text())
            (tmp / "route.cpp").write_text(harness)
            binary = tmp / "route-test"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(tmp),
                            str(tmp / "route.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_transactions_resize_ownership_and_cleanup(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        self.assertEqual((ROOT / "include/xpaint.h").read_bytes(),
                         (ROOT / "user/xapi/include/xpaint.h").read_bytes())
        with tempfile.TemporaryDirectory(prefix="xj380-window-paint-") as directory:
            tmp = Path(directory)

            def stub(name, content):
                path = tmp / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content)

            stub("xpaint.h", (ROOT / "include/xpaint.h").read_text())
            stub("graphics/window/paint.h", (ROOT / "include/graphics/window/paint.h").read_text())
            stub("graphics/window/paint_batch.h", (ROOT / "include/graphics/window/paint_batch.h").read_text())
            stub("graphics/window_gpu.h", (ROOT / "include/graphics/window_gpu.h").read_text())
            stub("graphics/retained_image.h", (ROOT / "include/graphics/retained_image.h").read_text())
            registry = (ROOT / "graphics/window_gpu.cpp").read_text()
            prefix = registry[registry.index('extern "C" G2DStatus g2d_readback_image_region('):
                              registry.index("int image_error(")]
            stub("window_gpu_paint.inc", "#include <graphics/rect_partition.h>\n" +
                 prefix + function(registry, "int image_error(") + "\n" +
                 function(registry, "void copy_window_gpu_row(") + "\n}\n" +
                 "\n\n".join(function(registry, name) for name in (
                     "bool window_gpu_snapshot_locked(", "const WindowGpuLayer *window_gpu_layer_locked(",
                     "GfxRetainedImage *window_gpu_detach_locked(", "void window_gpu_release_layer(",
                     "bool window_gpu_publish_paint_locked(", "GfxRetainedImage *window_gpu_resize_locked(",
                     "G2DStatus window_gpu_readback(", "void window_gpu_retire_lost(",
                     "int window_gpu_materialize(", "int window_gpu_materialize_sheet(",
                     "WindowReadSnapshot::~WindowReadSnapshot(", "bool window_snapshot_gpu_pixels(",
                     "int window_read_pixels(")))
            capture = (ROOT / "kernel/graphics2d/render_device.cpp").read_text()
            wrappers = (ROOT / "kernel/graphics2d/retained_image.cpp").read_text()
            layout = function(capture, "struct GfxCapturedImage\n") + ";"
            quota = capture.index("constexpr uint64_t maximum_capture_bytes")
            quota = capture[quota:capture.index("\n\n", quota)]
            stub("retained_image_production.inc", layout + "\nnamespace {\n" + quota + "\n" +
                 function(capture, "bool reserve_captured_image(") + "\n}\n" +
                 "\n\n".join('extern "C" ' + function(capture, name) for name in (
                     "void gfx_captured_image_retain(", "void gfx_captured_image_release(",
                     "G2DSurface *gfx_captured_image_surface(", "bool gfx_captured_image_can_recycle(",
                     "G2DStatus gfx_captured_image_from_surface(")) + "\n" +
                 wrappers[wrappers.index("G2DStatus gfx_retained_image_from_surface("):])
            stub("graphics/window/paint_controls.h", r'''
#pragma once
#include <syscall/pxapi.h>
#include <xpaint.h>
struct PaintControls { unsigned count; };
inline int prepare_paint_controls(WINDOWLS *, SHEET *, XPaintControl *, unsigned n, PaintControls **out)
{
    *out = (PaintControls *)test_allocate(sizeof(PaintControls));
    (*out)->count = n;
    return 0;
}
inline bool render_paint_controls(PaintControls *, const XPaintControl *, unsigned) { return true; }
inline void publish_paint_controls(SHEET *, PaintControls *) {}
inline void reconcile_dropdown_popup() {}
inline void unregister_dropdowns(SHEET *) {}
inline void destroy_paint_controls(PaintControls *p) { test_free(p); }
''')
            stub("syscall/xapi_user.h", r'''
#pragma once
#include <syscall/pxapi.h>
using page_directory_t = int;
inline page_directory_t *xapi_current_pagedir() { return nullptr; }
extern uintptr_t rejected_user_begin, rejected_user_end;
inline bool copy_from_user_pagedir(page_directory_t *, void *out, const void *in, size_t n)
{
    const uintptr_t start = reinterpret_cast<uintptr_t>(in);
    if (!in || (start < rejected_user_end && start + n > rejected_user_begin)) return false;
    std::memcpy(out, in, n); return true;
}
inline bool copy_to_user_pagedir(page_directory_t *, void *out, const void *in, size_t n)
{ if (!out) return false; std::memcpy(out, in, n); return true; }
''')
            source = (ROOT / "graphics/window/paint.cpp").read_text()
            names = sorted(set(re.findall(r"\bXAPI_\w+", source)))
            constants = "\n".join(f"#define {name} {i + 100}" for i, name in enumerate(names))
            window_header = (ROOT / "include/graphics/window/window.h").read_text()
            paint_admission = function(window_header, "enum class WindowPaintAdmission") + ";"
            stub("syscall/pxapi.h", r'''
#pragma once
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
struct Process { int status; uint64_t pid = 73; };
using pcb_t = Process *;
struct Task { pcb_t parent_group; int status; };
using tcb_t = Task *;
constexpr int DEATH = 10, OUT = 11, XWIN_NORMAL = 0, XWIN_DESKTOP = 3, XWIN_DOCK = 4;
struct SHEET_BUFFER { uint8_t r, g, b, a; };
struct SHEET_BUFFER_WOA { uint8_t r, g, b; };
struct SHEET { void *buffer; uint32_t width, height; int bx, by; uint64_t buffer_generation; SHEET *next; };
''' + paint_admission + r'''
struct WINDOWLS {
    WINDOWLS *next; uint64_t ime_user_handle; tcb_t w_task; SHEET *w_sheet;
    uint32_t width, height, type;
    uint64_t lifetime_id;
    WindowPaintAdmission automatic_paint;
    bool client_decorated;
};
inline bool window_has_server_frame(const WINDOWLS *window)
{ return window && window->type == XWIN_NORMAL && !window->client_decorated; }
struct WINDOW_HANDLE {
    WINDOWLS *WindowNodePtr; bool dirty, is_paint_surface;
    int dirty_x1, dirty_y1, dirty_x2, dirty_y2;
};
struct XWM_INFO { WINDOWLS *start; };
struct SHEET_INFO { SHEET *start; int scry; };
extern XWM_INFO *xwmii;
extern SHEET_INFO *sht_img;
extern thread_local unsigned spin_depth;
tcb_t get_current_task();
void window_lifetime_lock();
void window_lifetime_unlock();
bool window_lifetime_pause();
bool window_contains(XWM_INFO *, WINDOWLS *);
struct WindowLifetimeGuard {
    bool enabled;
    explicit WindowLifetimeGuard(bool enabled = true) : enabled(enabled) { if (enabled) window_lifetime_lock(); }
    ~WindowLifetimeGuard() { if (enabled) window_lifetime_unlock(); }
};
void lock_sheet_manager();
void unlock_sheet_manager();
void sheet_manager_note_mutation();
void refresh_part_sheet(SHEET_INFO *, int, int, int, int);
struct G2DRect;
void refresh_sheet_regions(SHEET_INFO *, const G2DRect *, uint32_t, int, int, uint64_t, uint64_t);
void *test_allocate(size_t);
void *test_callocate(size_t, size_t);
void test_free(void *);
''' + constants + '\n#define XAPI_CLOSE_WINDOW 99999\n')
            stub("cpu/lock.h", r'''
#pragma once
#include <syscall/pxapi.h>
struct spin_t { std::mutex mutex; };
#define SPIN_INIT {}
inline void spin_lock(spin_t *s) { assert(!spin_depth); s->mutex.lock(); ++spin_depth; }
inline void spin_unlock(spin_t *s) { assert(spin_depth == 1); --spin_depth; s->mutex.unlock(); }
''')
            stub("krlibc.h", "#pragma once\n#include <syscall/pxapi.h>\n"
                 "#define malloc test_allocate\n#define calloc test_callocate\n#define free test_free\n")
            stub("mm/alloc/alloc.h", "#pragma once\n#include <krlibc.h>\n")
            stub("proto.hpp", "#pragma once\nint write_serial_fmt(const char *, ...);\n"
                 "bool try_write_serial_fmt(const char *, ...);\n")
            stub("xtext.h", (ROOT / "include/xtext.h").read_text())
            font = (ROOT / "font/ttf/ttf.cpp").read_text()
            stub("paint_text.inc", "\n\n".join(function(font, name) for name in
                 ("void put_bitmap(", "void ttf_draw_legacy(")))
            gui = (ROOT / "kernel/syscall/xapi/xgui.cpp").read_text()
            stub("paint_target.inc", "\n\n".join(function(gui, name) for name in
                 ("static SHEET *xapi_find_window_sheet(", "static SHEET *xapi_get_window_sheet(")))
            sheet = (ROOT / "graphics/draw_sheet.cpp").read_text()
            stub("paint_legacy_line.inc", "\n\n".join(
                function(sheet, name).replace("SHEET_INFO *sht,", "SHEET_INFO *,")
                for name in ("void draw_point(", "void draw_line(")))
            stub("paint_fill.inc", "\n\n".join(function(gui, name) for name in
                 ("static bool xapi_window_content_bounds(", "static uint32_t clamp_window_coord(",
                  "static bool clip_window_rect(", "static bool clip_window_line(", "static void xapi_mark_window_dirty(",
                  "static bool xapi_draw_fills(", "int do_xapi_DrawRect_fill(", "int do_xapi_DrawRect(",
                  "int do_xapi_DrawLine(", "int do_xapi_DrawPoint(")) + "\n")
            stub("paint_text_request.inc", function(gui, "struct TextOverlayTarget\n") + ";\n\n" +
                 "\n\n".join(function(gui, name) for name in
                             ("static bool draw_text_overlay(", "static int xapi_draw_text_request(")))
            stub("paint_image.inc", "\n\n".join(function(gui, name) for name in
                 ("static bool clip_window_region(", "static int xapi_paint_write_buffer(",
                  "static void xapi_copy_window_rows(", "static void xapi_read_window_buffer(",
                  "void do_xapi_ReadBuffer(", "void do_xapi_ReadBufferA(",
                  "void do_xapi_WriteBuffer(", "void do_xapi_WriteBufferA(")) + "\n")
            stub("paint_picture.inc", "\n\n".join(function(gui, name) for name in
                 ("static void xapi_blend_decoded_picture(", "static void xapi_draw_picture(",
                  "void do_xapi_DrawPNG(")) + "\n")
            controls = (ROOT / "graphics/components/text_input_box.cpp").read_text()
            stub("paint_input_refresh.inc", function(controls, "bool redraw_text_input_box_components("))
            stub("paint_refresh.inc", "\n\n".join(function(gui, name) for name in
                 ("static SHEET *xapi_prepare_refresh(", "int do_xapi_RefreshWindow(",
                  "int do_xapi_RefreshPartWindow(")) + "\n")
            binary = tmp / "paint-test"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-pthread", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-fno-pie", "-no-pie", "-I", str(tmp),
                            "-I", str(ROOT / "kernel/graphics2d"), "-idirafter", str(ROOT / "include"),
                            str(ROOT / "tests/window_paint_harness.cpp"),
                            str(ROOT / "graphics/window/paint_batch.cpp"),
                            *[str(ROOT / "kernel/graphics2d" / name)
                              for name in ("surface.cpp", "cpu.cpp", "driver.cpp", "execution.cpp")],
                            "-Wl,--wrap=malloc", "-Wl,--wrap=free", "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=60,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
