"""Execute the real serial overlay renderer with guarded framebuffer memory."""
from pathlib import Path
import os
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


class SerialOverlayTests(unittest.TestCase):
    def test_rendering_is_preemptible_and_concurrent_damage_survives(self):
        source = (ROOT / "special/serial_overlay.cpp").read_text()
        production = source[source.index("namespace\n{"):]
        header = (ROOT / "include/serial_overlay.h").read_text()
        types = ";\n".join(function(header, signature) for signature in
                          ("struct SerialOverlayRect", "struct SerialOverlayFrame")) + ";\n"
        wrapper = function((ROOT / "kmod/graphics/graphics.cpp").read_text(),
                           "void serial_show_screen_overlay_now()")
        harness = r'''
#include <array>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
static thread_local bool irq_enabled = true, fmt_held, serial_held;
static thread_local unsigned spin_depth, preemption_depth;
static bool scheduling_ready;
static std::atomic<bool> modal, displayed;
static std::atomic<unsigned> permission_checks, block_on_permission_check;
static std::atomic<size_t> pixel_writes;
static std::atomic<bool> pause_first_pixel;
static std::mutex pause_mutex;
static std::condition_variable pause_condition;
static bool render_paused, continue_render;
static std::array<uint8_t, 640 * 480 * 4> video{};
static uint8_t font_bytes[256 * 16];
#define _binary___font_hankaku_bin_start font_bytes[0]
#define DEVELOP_MODE_SERIAL_OUTPUT 1
#define DEBUG_VERSION 0
#define BUILD_EDITION 0
struct spin_t { std::mutex mutex; bool saved_irq; };
#define SPIN_INIT {}
static void spin_init(spin_t *) { assert(spin_depth == 0); }
static void spin_lock(spin_t *lock)
{
    bool flags = irq_enabled;
    irq_enabled = false;
    lock->mutex.lock();
    lock->saved_irq = flags;
    ++spin_depth;
}
static void spin_unlock(spin_t *lock)
{
    assert(spin_depth);
    bool flags = lock->saved_irq;
    --spin_depth;
    lock->mutex.unlock();
    irq_enabled = flags;
}
static bool are_interrupts_enabled() { return irq_enabled; }
static bool scheduler_is_enabled() { return scheduling_ready && preemption_depth == 0; }
static uint64_t scheduler_disable_depth() { return preemption_depth; }
static bool permissions_modal_active()
{
    unsigned number = ++permission_checks;
    if (block_on_permission_check && number == block_on_permission_check) modal = true;
    return modal;
}
static bool graphics_permissions_active() { return displayed; }
static void *checked_memcpy(void *to, const void *from, size_t count)
{
    if (spin_depth) assert(count <= 2048); // Metadata only, never image-sized copies.
    return std::memcpy(to, from, count);
}
static void pixel_write(size_t offset)
{
    assert(spin_depth == 0 && irq_enabled && preemption_depth == 0 && scheduling_ready);
    assert(!fmt_held && !serial_held && offset + 4 <= video.size());
    ++pixel_writes;
    if (pause_first_pixel.exchange(false))
    {
        std::unique_lock<std::mutex> lock(pause_mutex);
        render_paused = true;
        pause_condition.notify_all();
        pause_condition.wait(lock, [] { return continue_render; });
    }
}
// Only the pointer arithmetic used immediately before the real four pixel
// stores invokes this hook. Bounds/null checks do not count as rendering.
struct VideoAddress
{
    uint8_t *operator+(size_t offset) const { pixel_write(offset); return video.data() + offset; }
    bool operator==(std::nullptr_t) const { return false; }
};
enum class PixelFormat { kRGBR, kBGRR };
struct FrameBufferConfig
{
    VideoAddress frame_buffer;
    uint32_t pixels_per_scan_line, horizontal_resolution, vertical_resolution;
    PixelFormat pixel_format;
};
using std::strlen;
#define memcpy checked_memcpy
''' + types + production + r'''
#undef memcpy
static bool backing_ready = true;
static unsigned backing_restores, composite_restores, composite_flushes;
static bool retained_gpu_scene;
static unsigned gpu_restores;
static bool graphics_gpu_restore_composed_scene()
{
    if (!retained_gpu_scene) return false;
    ++gpu_restores;
    return true;
}
static std::array<uint8_t, 640 * 480 * 4> background{};
static SerialOverlayRect restored_bounds;
static void *sht_img = reinterpret_cast<void *>(1);
static void restore_pixels(int x1, int y1, int x2, int y2)
{
    assert(!spin_depth && irq_enabled && !preemption_depth && scheduling_ready);
    assert(!fmt_held && !serial_held);
    assert(0 <= x1 && x1 < x2 && x2 <= 640 && 0 <= y1 && y1 < y2 && y2 <= 480);
    restored_bounds = {x1, y1, x2, y2};
    for (int y = y1; y < y2; ++y)
        std::memcpy(video.data() + (y * 640 + x1) * 4, background.data() + (y * 640 + x1) * 4,
                    (size_t)(x2 - x1) * 4);
}
static bool fbdev_ready() { return backing_ready; }
static void fbdev_present_region(uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2)
{
    ++backing_restores;
    restore_pixels(x1, y1, x2, y2);
    serial_overlay_redraw_part(x1, y1, x2, y2);
}
static void refresh_part_sheet(void *sheet, int x1, int y1, int x2, int y2)
{
    assert(sheet == sht_img);
    ++composite_restores;
    restored_bounds = {x1, y1, x2, y2};
}
static void flush_sheet_damage_queue_now(void *sheet)
{
    assert(sheet == sht_img && composite_restores > composite_flushes);
    ++composite_flushes;
    restore_pixels(restored_bounds.x1, restored_bounds.y1, restored_bounds.x2, restored_bounds.y2);
}
static void check_restored()
{
    OverlayBounds bounds{};
    assert(overlay_bounds(&bounds));
    assert(restored_bounds.x1 == bounds.x1 && restored_bounds.y1 == bounds.y1 &&
           restored_bounds.x2 == bounds.x2 && restored_bounds.y2 == bounds.y2);
    assert(video == background); // Includes the border and unchanged pixels outside the overlay.
}
''' + wrapper + r'''
int main()
{
    FrameBufferConfig framebuffer{{}, 640, 640, 480, PixelFormat::kRGBR};
    std::memset(font_bytes, 0xff, sizeof(font_bytes));
    background.fill(0x53);
    video = background;
    irq_enabled = false;
    scheduling_ready = false;
    serial_overlay_init(framebuffer);
    SerialOverlayRect presented{};
    assert(!serial_overlay_present_bounds(&presented));
    assert(!serial_overlay_present_bounds(nullptr));
    if (!overlay_enabled())
    {
        assert(!serial_overlay_request_toggle());
        serial_output_observer("disabled diagnostics\n");
        serial_overlay_redraw();
        serial_overlay_redraw_part(0, 0, 640, 480);
        serial_show_screen_overlay_now();
        irq_enabled = scheduling_ready = true;
        serial_show_screen_overlay_now();
        assert(!pixel_writes && !backing_restores && !composite_restores && !g_log_size && !g_toggle_pending);
        assert(video == background);
        std::puts("Disabled serial overlay neither captures nor consumes toggle requests PASS");
        return 0;
    }
    fmt_held = serial_held = true;
    serial_output_observer("boot retained\n");
    serial_output_observer(nullptr);
    serial_overlay_redraw();
    serial_overlay_redraw_part(0, 0, 640, 480);
    serial_overlay_show_now();
    assert(pixel_writes == 0 && !g_rendering);
    fmt_held = serial_held = false;
    irq_enabled = true;
    serial_overlay_show_now();
    assert(pixel_writes == 0); // Boot scheduler gate still closed.
    scheduling_ready = true;
    preemption_depth = 1;
    serial_overlay_show_now();
    assert(pixel_writes == 0);
    preemption_depth = 0;
    serial_show_screen_overlay_now();
    assert(pixel_writes > 60000 && g_rendered_generation == g_generation && !g_rendering);
    assert(serial_overlay_present_bounds(&presented));
    OverlayBounds painted{};
    assert(overlay_bounds(&painted));
    assert(presented.x1 == painted.x1 && presented.y1 == painted.y1 &&
           presented.x2 == painted.x2 && presented.y2 == painted.y2);
    size_t clean = pixel_writes;
    serial_show_screen_overlay_now();
    assert(pixel_writes == clean);

    modal = true;
    assert(!serial_overlay_present_bounds(&presented));
    serial_output_observer("permission waits\n");
    serial_show_screen_overlay_now();
    assert(pixel_writes == clean && g_rendered_generation != g_generation);
    modal = false; displayed = true;
    serial_show_screen_overlay_now();
    assert(pixel_writes == clean); // Visible trusted UI outlives its request.
    displayed = false;
    serial_show_screen_overlay_now();
    assert(pixel_writes > clean);

    clean = pixel_writes;
    serial_output_observer("approval appeared during snapshot formatting\n");
    permission_checks = 0;
    block_on_permission_check = 3;
    serial_show_screen_overlay_now();
    assert(pixel_writes == clean && modal && !g_rendering && g_rendered_generation != g_generation);
    block_on_permission_check = 0;
    modal = false;
    serial_show_screen_overlay_now();
    assert(pixel_writes > clean);

    serial_output_observer("old frame\n");
    pause_first_pixel = true;
    std::thread renderer([] { serial_show_screen_overlay_now(); });
    {
        std::unique_lock<std::mutex> lock(pause_mutex);
        pause_condition.wait(lock, [] { return render_paused; });
    }
    // The renderer has released its metadata spin lock before writing pixels.
    // Another CPU appends under serial/fmt IRQ scopes without drawing anything.
    clean = pixel_writes;
    irq_enabled = false;
    fmt_held = serial_held = true;
    serial_output_observer("concurrent new record\n");
    serial_output_observer(nullptr);
    serial_overlay_redraw_part(0, 0, 640, 480);
    serial_overlay_redraw();
    assert(pixel_writes == clean);
    fmt_held = serial_held = false;
    irq_enabled = true;
    serial_show_screen_overlay_now();
    assert(pixel_writes == clean); // No second writer while the first is active.
    {
        std::lock_guard<std::mutex> lock(pause_mutex);
        continue_render = true;
    }
    pause_condition.notify_all();
    renderer.join();
    assert(!g_rendering && g_rendered_generation != g_generation);
    clean = pixel_writes;
    serial_show_screen_overlay_now();
    assert(pixel_writes > clean && g_rendered_generation == g_generation);
    clean = pixel_writes;
    serial_show_screen_overlay_now();
    assert(pixel_writes == clean);

    std::string oversized(5000, 'x');
    oversized += "TAIL";
    irq_enabled = false; fmt_held = true;
    serial_output_observer(oversized.c_str());
    serial_output_observer(nullptr);
    assert(pixel_writes == clean && !irq_enabled && spin_depth == 0);
    fmt_held = false; irq_enabled = true;
    assert(g_log_size == kOverlayLogBytes && g_log_head == 0);
    assert(std::memcmp(g_log + kOverlayLogBytes - 4, "TAIL", 4) == 0);
    serial_show_screen_overlay_now();
    assert(g_rendered_generation == g_generation && spin_depth == 0 && irq_enabled);

    clean = pixel_writes;
    irq_enabled = false; fmt_held = serial_held = true;
    assert(serial_overlay_request_toggle());
    serial_show_screen_overlay_now();
    assert(g_visible && g_toggle_pending && pixel_writes == clean && !backing_restores);
    fmt_held = serial_held = false; irq_enabled = true;
    preemption_depth = 1;
    serial_show_screen_overlay_now();
    assert(g_visible && g_toggle_pending && !backing_restores);
    preemption_depth = 0; scheduling_ready = false;
    serial_show_screen_overlay_now();
    assert(g_visible && g_toggle_pending);
    scheduling_ready = true; displayed = true;
    serial_show_screen_overlay_now();
    assert(g_visible && g_toggle_pending);
    displayed = false; modal = true;
    serial_show_screen_overlay_now();
    assert(g_visible && g_toggle_pending);
    modal = false;
    serial_show_screen_overlay_now();
    assert(!g_visible && !g_toggle_pending && backing_restores == 1 && pixel_writes == clean);
    assert(!serial_overlay_present_bounds(&presented));
    check_restored(); // Hiding needs no mouse movement or application redraw to erase the overlay.

    irq_enabled = false; fmt_held = true;
    const char hidden[] = "HIDDEN-LATEST\n";
    serial_output_observer(hidden);
    serial_overlay_redraw_part(0, 0, 640, 480);
    serial_overlay_redraw();
    assert(g_log_size == kOverlayLogBytes && std::memcmp(g_log, hidden, sizeof(hidden) - 1) == 0);
    fmt_held = false; irq_enabled = true;
    serial_show_screen_overlay_now();
    assert(pixel_writes == clean && g_rendered_generation != g_generation);
    assert(serial_overlay_request_toggle());
    serial_show_screen_overlay_now();
    assert(g_visible && pixel_writes > clean && g_rendered_generation == g_generation && backing_restores == 1);

    // Even rapid presses cancel; an odd number still performs one transition.
    clean = pixel_writes;
    assert(serial_overlay_request_toggle() && serial_overlay_request_toggle());
    serial_show_screen_overlay_now();
    assert(g_visible && pixel_writes == clean && backing_restores == 1);
    assert(serial_overlay_request_toggle() && serial_overlay_request_toggle() && serial_overlay_request_toggle());
    serial_show_screen_overlay_now();
    assert(!g_visible && pixel_writes == clean && backing_restores == 2);
    check_restored();
    assert(serial_overlay_request_toggle());
    serial_show_screen_overlay_now(); // Force a new frame even without a new serial record.
    assert(g_visible && pixel_writes > clean && g_rendered_generation == g_generation);

    backing_ready = false;
    clean = pixel_writes;
    assert(serial_overlay_request_toggle());
    serial_show_screen_overlay_now();
    assert(!g_visible && pixel_writes == clean && backing_restores == 2 &&
           composite_restores == 1 && composite_flushes == 1);
    check_restored();
    backing_ready = true;
    assert(serial_overlay_request_toggle());
    serial_show_screen_overlay_now();

    // A toggle arriving while a frame is in flight stays pending until its
    // pixels finish; restoration cannot race that frame and leave a ghost.
    serial_output_observer("in-flight visibility change\n");
    {
        std::lock_guard<std::mutex> lock(pause_mutex);
        render_paused = continue_render = false;
    }
    pause_first_pixel = true;
    std::thread toggled_renderer([] { serial_show_screen_overlay_now(); });
    {
        std::unique_lock<std::mutex> lock(pause_mutex);
        pause_condition.wait(lock, [] { return render_paused; });
    }
    clean = pixel_writes;
    assert(serial_overlay_request_toggle());
    serial_show_screen_overlay_now();
    assert(g_visible && g_toggle_pending && pixel_writes == clean && backing_restores == 2);
    {
        std::lock_guard<std::mutex> lock(pause_mutex);
        continue_render = true;
    }
    pause_condition.notify_all();
    toggled_renderer.join();
    serial_show_screen_overlay_now();
    assert(!g_visible && !g_toggle_pending && backing_restores == 3);
    check_restored();
    assert(serial_overlay_request_toggle());
    serial_show_screen_overlay_now();
    assert(g_visible);
    retained_gpu_scene = true;
    clean = pixel_writes;
    assert(serial_overlay_request_toggle());
    serial_show_screen_overlay_now();
    assert(!g_visible && gpu_restores == 1 && backing_restores == 3 &&
           composite_restores == 1 && pixel_writes == clean);

    // Redirected output borrows a bounded rectangular panel. Its geometry
    // remains in display coordinates, with its own pitch and pixel order.
    FrameBufferConfig small{{}, 80, 64, 72, PixelFormat::kBGRR};
    assert(serial_overlay_set_buffered_target(&small));
    SerialOverlayFrame panel{};
    assert(!serial_overlay_present_frame(&panel));
    video = background;
    assert(serial_overlay_request_toggle());
    serial_show_screen_overlay_now();
    assert(serial_overlay_present_frame(&panel));
    assert(panel.bounds.x1 == 12 && panel.bounds.y1 == 20 && panel.bounds.x2 == 56 && panel.bounds.y2 == 64);
    assert(panel.stride_bytes >= 44 * 4 && video == background && pixel_writes == clean);
    const auto *inside = panel.pixels + panel.stride_bytes + 4;
    assert(inside[0] == 0x22 && inside[1] == 0x18 && inside[2] == 0x12);
    const auto revision = serial_overlay_present_generation();
    serial_overlay_redraw_part(15, 25, 25, 32);
    serial_show_screen_overlay_now();
    assert(serial_overlay_present_generation() == revision); // Scene damage cannot erase the private panel.
    modal = true;
    assert(!serial_overlay_present_frame(&panel));
    modal = false;
    assert(serial_overlay_request_toggle());
    serial_show_screen_overlay_now();
    assert(!serial_overlay_present_frame(&panel) && video == background);
    assert(gpu_restores == 1 && backing_restores == 3);
    assert(serial_overlay_set_target(&framebuffer));
    assert(serial_overlay_request_toggle());
    serial_show_screen_overlay_now();
    assert(!serial_overlay_present_frame(&panel) && pixel_writes > clean);
    std::puts("Overlay visibility, retained logs, restoration, IRQ scopes and concurrent damage PASS");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-serial-overlay-") as temporary:
            work = Path(temporary)
            for enabled, edition in ((1, 0), (0, 0), (1, 1)):
                with self.subTest(enabled=enabled, edition=edition):
                    (work / "overlay.cpp").write_text(
                        harness.replace("#define DEVELOP_MODE_SERIAL_OUTPUT 1",
                                        f"#define DEVELOP_MODE_SERIAL_OUTPUT {enabled}")
                               .replace("#define BUILD_EDITION 0", f"#define BUILD_EDITION {edition}"))
                    binary = work / "overlay"
                    subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                                    "-pthread", "-fno-pie", "-no-pie", "-fsanitize=address,undefined",
                                    "-fno-omit-frame-pointer", str(work / "overlay.cpp"), "-o", str(binary)], check=True)
                    subprocess.run([str(binary)], check=True, timeout=15,
                                   env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                        "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
