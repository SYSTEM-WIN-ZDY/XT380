"""Exercise complete control/pixel publication with the real native widgets."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class PaintControlsTests(unittest.TestCase):
    def test_atomic_controls_focus_edit_races_and_cleanup(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-paint-controls-") as directory:
            tmp = Path(directory)

            def stub(name, source):
                path = tmp / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(source)

            for name in ("xpaint.h", "ime_utf8.h", "xime.h", "xclipboard.h",
                         "graphics/accel2d.h",
                         "graphics/perf.h", "graphics/perf_abi.h",
                         "graphics/window/paint.h", "graphics/window/paint_controls.h",
                         "graphics/components/button.h", "graphics/components/scroll_bar.h",
                         "graphics/components/dropdown.h",
                         "graphics/components/text_input_box.h"):
                stub(name, (ROOT / "include" / name).read_text())
            stub("graphics/window_gpu.h", (ROOT / "include/graphics/window_gpu.h").read_text() + r'''
#include <base.h>
inline int window_gpu_materialize(WINDOWLS *) { assert(!spin_depth); return 0; }
inline int window_gpu_materialize_sheet(SHEET *) { assert(!spin_depth); return 0; }
inline bool window_gpu_snapshot_locked(const SHEET *, WindowGpuLayer *layer)
{ assert(spin_depth); *layer = {}; return false; }
inline GfxRetainedImage *window_gpu_detach_locked(const SHEET *) { assert(spin_depth); return nullptr; }
inline void window_gpu_release_layer(WindowGpuLayer *layer) { assert(!layer->image); *layer = {}; }
inline bool window_gpu_publish_paint_locked(SHEET *, const WindowGpuLayer &, GfxRetainedImage **)
{ assert(false); return false; }
''')
            stub("graphics/retained_image.h", r'''
#pragma once
#include <base.h>
#include <graphics/accel2d.h>
struct GfxRetainedImage;
extern "C" inline G2DStatus gfx_retained_image_from_surface(G2DSurface *, GfxRetainedImage **)
{ assert(false); return G2D_UNSUPPORTED; }
extern "C" inline void gfx_retained_image_release(GfxRetainedImage *image) { assert(!image); }
extern "C" inline G2DSurface *gfx_retained_image_surface(const GfxRetainedImage *) { assert(false); return nullptr; }
extern "C" inline G2DStatus g2d_surface_describe(const G2DSurface *, G2DSurfaceDesc *)
{ assert(false); return G2D_INVALID; }
extern "C" inline void g2d_surface_release(G2DSurface *surface) { assert(!surface); }
''')
            # Widget ownership tests use the CPU path; the queue-backed paint
            # fixture exercises actual GPU batches and device failure recovery.
            stub("graphics/window/paint_batch.h", r'''
#pragma once
#include <base.h>
#include <graphics/accel2d.h>
struct PaintBatch {};
struct PaintBatchCompletion {};
inline bool paint_batch_fills(PaintBatch **, const G2DSurfaceView &, const G2DRect *, uint32_t, G2DColor)
{ return false; }
inline bool paint_batch_image(PaintBatch **, const G2DSurfaceView &, int32_t, int32_t,
                              const G2DSurfaceView &, const G2DRect &, uint32_t, uint32_t) { return false; }
inline bool paint_batch_seed(PaintBatch **, G2DSurface *, const G2DRect &) { assert(false); return false; }
inline bool paint_batch_seed_resized(PaintBatch **, G2DSurface *, const G2DRect &, const G2DRect &)
{ assert(false); return false; }
inline G2DStatus paint_batch_complete_device(PaintBatch *, const G2DSurfaceView &, G2DSurface **out,
                                             const G2DRect * = nullptr, PaintBatchCompletion * = nullptr)
{ assert(!spin_depth); *out = nullptr; return G2D_UNSUPPORTED; }
inline bool paint_batch_failed(const PaintBatch *) { return false; }
inline bool paint_batch_flush(PaintBatch *, const G2DSurfaceView &) { assert(!spin_depth); return true; }
inline void paint_batch_discard(PaintBatch *) { assert(!spin_depth); }
inline void paint_batch_destroy(PaintBatch *) { assert(!spin_depth); }
inline G2DStatus g2d_view_init_packed(G2DSurfaceView *view, void *pixels, uint32_t width, uint32_t height,
                                     uint32_t format, uint32_t access)
{
    *view = {{width, height, uint64_t(width) * 4, format, G2D_ALPHA_STRAIGHT},
              pixels, uint64_t(width) * height * 4, access};
    return G2D_OK;
}
''')
            stub("base.h", r'''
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
constexpr int DEATH = 10, OUT = 11, XWIN_NORMAL = 0;
constexpr int TopSheetType = 4;
struct SHEET_BUFFER { uint8_t r, g, b, a; };
constexpr SHEET_BUFFER WHITE={255,255,255,255}, BGRAY={128,128,128,255}, WIN_BLUE={0,80,220,255},
    BLACK={0,0,0,255}, SKY_BLUE={0,180,255,255};
struct SHEET { void *buffer; uint32_t width, height; int bx, by; uint64_t buffer_generation; SHEET *next; };
using MsgPrcor = void (*)(uint64_t,uint64_t,uint64_t);
struct WINDOWLS {
    WINDOWLS *next; uint64_t ime_user_handle; tcb_t w_task; SHEET *w_sheet;
    uint32_t width, height, type; MsgPrcor WinMPf;
};
using WINDOWLSP = WINDOWLS *;
struct WINDOW_HANDLE {
    WINDOWLS *WindowNodePtr; bool dirty, is_paint_surface;
    int dirty_x1, dirty_y1, dirty_x2, dirty_y2;
};
struct XWM_INFO { WINDOWLS *start; };
struct SHEET_INFO { SHEET *start; unsigned scrx, scry; };
extern XWM_INFO *xwmii;
extern SHEET_INFO *sht_img;
extern unsigned spin_depth;
tcb_t get_current_task();
void window_lifetime_lock();
void window_lifetime_unlock();
void lock_sheet_manager();
void unlock_sheet_manager();
void sheet_manager_note_mutation();
void refresh_part_sheet(SHEET_INFO *, int, int, int, int);
void *test_allocate(size_t);
void *test_callocate(size_t, size_t);
void test_free(void *);
int getBX(SHEET_INFO *, SHEET *);
int getBY(SHEET_INFO *, SHEET *);
SHEET *found_sheet_byid(SHEET_INFO *, SHEET *);
WINDOWLS *sht_found_win(XWM_INFO *, SHEET_INFO *, SHEET *);
void draw_rect(SHEET_INFO *, SHEET *, int,int,int,int,const SHEET_BUFFER &);
void draw_line(SHEET_INFO *, SHEET *, int,int,int,int,const SHEET_BUFFER &);
void do_message(uint64_t,uint64_t,uint64_t,MsgPrcor,tcb_t);
#include <xtext.h>
bool text_measure(const char *, int, bool, XTextMetrics *);
int text_prefix_advance(const char *, size_t, int, bool = false);
bool ttf_text_draw(SHEET *, const XTextRequest *, const char *, XTextMetrics *);
bool text_draw_centered(SHEET *, const char *, SHEET_BUFFER, int, int, int, int, int, bool = false);
SHEET *allocate_sheet(uint32_t, uint32_t, uint32_t);
void publish_sheet(SHEET_INFO *, SHEET *, uint32_t, uint32_t, int16_t, SHEET **);
void delete_sheet(SHEET_INFO *, SHEET *);
uint64_t calc_ttf_length(char *, int);
void print_box_ttfl_deferred(SHEET_INFO *, SHEET *, char *, SHEET_BUFFER, unsigned,unsigned,int,uint32_t *);
bool LoadPicture(SHEET_BUFFER *, int,int,char *);
void LoadPictureOgM(SHEET_BUFFER **, char *);
void copy_buffer_blend_by_id(SHEET_INFO *, SHEET *, SHEET_BUFFER *,int,int,int,int);
void resize_theme_width(SHEET_BUFFER *, SHEET_BUFFER *,uint32_t,uint32_t,uint32_t);
''')
            for name in ("graphics/sheet.h", "graphics/window/window.h", "global_color.h", "ttf.h"):
                stub(name, '#pragma once\n#include <base.h>\n')
            keys = re.search(r"enum special_key_code\s*\{.*?\};",
                             (ROOT / "include/ps2/keyboard.h").read_text(), re.S).group(0)
            stub("proto.hpp", '#pragma once\n#include <base.h>\n' + keys)
            stub("ps2/keyboard.h", '#pragma once\n#include <proto.hpp>\n')
            messages = "\n".join(re.findall(r"^#define\s+MSG_\w+\s+\d+.*$",
                                           (ROOT / "include/syscall/pxapi.h").read_text(), re.M))
            source = (ROOT / "graphics/window/paint.cpp").read_text()
            constants = "\n".join(f"#define {name} {i + 100}" for i, name in
                                  enumerate(sorted(set(re.findall(r"\bXAPI_\w+", source)))))
            stub("syscall/pxapi.h", '#pragma once\n#include <base.h>\n' + messages + '\n' + constants)
            stub("syscall/syscall.h", '#pragma once\n#include <syscall/pxapi.h>\n')
            stub("clipboard.h", '#pragma once\n#include <xclipboard.h>\n'
                 'XClipResult clipboard_set_text(const char *, uint64_t);\n')
            stub("cpu/lock.h", r'''
#pragma once
#include <base.h>
struct spin_t { std::mutex mutex; };
#define SPIN_INIT {}
inline void spin_lock(spin_t *s) { assert(!spin_depth); s->mutex.lock(); ++spin_depth; }
inline void spin_unlock(spin_t *s) { assert(spin_depth == 1); --spin_depth; s->mutex.unlock(); }
''')
            stub("krlibc.h", '#pragma once\n#include <base.h>\n#define malloc test_allocate\n'
                 '#define calloc test_callocate\n#define free test_free\n')
            stub("syscall/xapi_user.h", r'''
#pragma once
#include <base.h>
using page_directory_t = int;
inline page_directory_t *xapi_current_pagedir() { return nullptr; }
inline bool copy_from_user_pagedir(page_directory_t *, void *out, const void *in, size_t n)
{ if (!in) return false; std::memcpy(out,in,n); return true; }
inline bool copy_to_user_pagedir(page_directory_t *, void *out, const void *in, size_t n)
{ if (!out) return false; std::memcpy(out,in,n); return true; }
''')
            stub("xtext.h", (ROOT / "include/xtext.h").read_text())
            stub("graphics/text_layout.h", (ROOT / "include/graphics/text_layout.h").read_text())
            binary = tmp / "paint-controls"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-Wno-write-strings", "-Wno-unused-parameter", "-pthread", "-fno-pie", "-no-pie",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(tmp),
                            str(ROOT / "tests/paint_controls_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=60,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
