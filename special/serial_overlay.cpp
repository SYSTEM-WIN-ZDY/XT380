#include "../OpenXJ380/kernel/build_settings.h"
#include <serial_overlay.h>
#include <user/permissions.h>

#include <cpu/lock.h>
#include <openxj380/config.h>
#include <stdint.h>

extern const uint8_t _binary___font_hankaku_bin_start;

namespace
{
constexpr int    kOverlayMargin      = 8;
constexpr int    kOverlayPadding     = 6;
constexpr int    kOverlayCharWidth   = 8;
constexpr int    kOverlayCharHeight  = 16;
constexpr int    kOverlayColumns     = 48;
constexpr int    kOverlayRows        = 10;
constexpr int    kOverlayWidth      = kOverlayColumns * kOverlayCharWidth + 2 * kOverlayPadding;
constexpr int    kOverlayHeight     = kOverlayRows * kOverlayCharHeight + 2 * kOverlayPadding;
constexpr size_t kOverlayLogBytes    = 2048;

struct OverlayBounds
{
    int x1;
    int y1;
    int x2;
    int y2;
    int columns;
    int rows;
};

static const FrameBufferConfig *g_framebuffer = nullptr;
static spin_t                   g_overlay_lock = SPIN_INIT;
static char                     g_log[kOverlayLogBytes] = {};
static size_t                   g_log_head = 0;
static size_t                   g_log_size = 0;
static uint64_t                 g_generation = 0;
static uint64_t                 g_rendered_generation = ~(uint64_t)0;
static uint64_t                 g_present_generation = 0;
static uint8_t                  g_panel_pixels[kOverlayWidth * kOverlayHeight * 4];
static bool                     g_buffered = false;
static bool                     g_rendering = false;
static bool                     g_visible = true;
static unsigned                 g_toggle_pending = 0;

static bool overlay_enabled()
{
#if DEVELOP_MODE_SERIAL_OUTPUT == 1 && BUILD_EDITION == DEBUG_VERSION
    return true;
#else
    return false;
#endif
}

struct OverlayCanvas
{
    const FrameBufferConfig &framebuffer;
    const OverlayBounds &bounds;
    bool buffered;
};

static void put_pixel(const OverlayCanvas &canvas, int x, int y, uint32_t color)
{
    const auto &framebuffer = canvas.framebuffer;
    uint8_t *pixel = canvas.buffered
                         ? g_panel_pixels + ((y - canvas.bounds.y1) * kOverlayWidth + x - canvas.bounds.x1) * 4
                         : framebuffer.frame_buffer + ((uint64_t)y * framebuffer.pixels_per_scan_line + x) * 4;
    uint8_t red   = (uint8_t)((color >> 16) & 0xff);
    uint8_t green = (uint8_t)((color >> 8) & 0xff);
    uint8_t blue  = (uint8_t)(color & 0xff);
    if (framebuffer.pixel_format == PixelFormat::kRGBR)
    {
        pixel[0] = red;
        pixel[1] = green;
        pixel[2] = blue;
    }
    else
    {
        pixel[0] = blue;
        pixel[1] = green;
        pixel[2] = red;
    }
    pixel[3] = 0;
}

static bool overlay_bounds(OverlayBounds *bounds)
{
    const auto *framebuffer = __atomic_load_n(&g_framebuffer, __ATOMIC_ACQUIRE);
    if (framebuffer == nullptr || framebuffer->frame_buffer == nullptr || bounds == nullptr) return false;

    int available_width = (int)framebuffer->horizontal_resolution - kOverlayMargin * 2;
    int available_height = (int)framebuffer->vertical_resolution - kOverlayMargin * 2;
    int columns = (available_width - kOverlayPadding * 2) / kOverlayCharWidth;
    int rows = (available_height - kOverlayPadding * 2) / kOverlayCharHeight;
    if (columns <= 0 || rows <= 0) return false;
    if (columns > kOverlayColumns) columns = kOverlayColumns;
    if (rows > kOverlayRows) rows = kOverlayRows;

    int width = columns * kOverlayCharWidth + kOverlayPadding * 2;
    int height = rows * kOverlayCharHeight + kOverlayPadding * 2;
    if (width > available_width || height > available_height) return false;

    bounds->x1 = (int)framebuffer->horizontal_resolution - kOverlayMargin - width;
    bounds->y1 = (int)framebuffer->vertical_resolution - kOverlayMargin - height;
    bounds->x2 = bounds->x1 + width;
    bounds->y2 = bounds->y1 + height;
    bounds->columns = columns;
    bounds->rows = rows;
    return true;
}

static bool overlay_intersects(const OverlayBounds &bounds, int x1, int y1, int x2, int y2)
{
    return x1 < bounds.x2 && x2 > bounds.x1 && y1 < bounds.y2 && y2 > bounds.y1;
}

static void fill_rect(const OverlayCanvas &canvas, int x1, int y1, int x2, int y2, uint32_t color)
{
    for (int y = y1; y < y2; ++y)
        for (int x = x1; x < x2; ++x) put_pixel(canvas, x, y, color);
}

static void draw_char(const OverlayCanvas &canvas, int x, int y, char ch, uint32_t color)
{
    const uint8_t *glyph = &_binary___font_hankaku_bin_start + (size_t)(uint8_t)ch * kOverlayCharHeight;
    for (int dy = 0; dy < kOverlayCharHeight; ++dy)
        for (int dx = 0; dx < kOverlayCharWidth; ++dx)
            if ((glyph[dy] & (0x80U >> dx)) != 0) put_pixel(canvas, x + dx, y + dy, color);
}

static void clear_line(char *line, int columns)
{
    for (int i = 0; i < columns; ++i) line[i] = ' ';
}

static void advance_line(char lines[kOverlayRows][kOverlayColumns], int rows, int columns, int *line, int *column)
{
    if (*line + 1 < rows)
    {
        ++*line;
    }
    else
    {
        for (int y = 1; y < rows; ++y)
            for (int x = 0; x < columns; ++x) lines[y - 1][x] = lines[y][x];
        clear_line(lines[rows - 1], columns);
    }
    *column = 0;
}

static void append_char(char lines[kOverlayRows][kOverlayColumns], int rows, int columns, int *line, int *column,
                        char ch)
{
    if (ch == '\n')
    {
        advance_line(lines, rows, columns, line, column);
        return;
    }
    if (ch == '\r')
    {
        *column = 0;
        return;
    }
    if (ch == '\t')
    {
        do
        {
            append_char(lines, rows, columns, line, column, ' ');
        } while ((*column & 3) != 0);
        return;
    }
    if ((uint8_t)ch < 32 || (uint8_t)ch >= 127) return;

    lines[*line][*column] = ch;
    ++*column;
    if (*column == columns) advance_line(lines, rows, columns, line, column);
}

static bool redraw_snapshot(const char *log, size_t count, bool buffered)
{
    // The secure approval surface must also outrank this direct framebuffer diagnostic overlay.
    if (!overlay_enabled() || permissions_modal_active()) return false;

    OverlayBounds bounds{};
    if (!overlay_bounds(&bounds)) return false;

    char lines[kOverlayRows][kOverlayColumns] = {};
    for (int y = 0; y < bounds.rows; ++y) clear_line(lines[y], bounds.columns);

    int line = 0;
    int column = 0;
    for (size_t i = 0; i < count; ++i)
        append_char(lines, bounds.rows, bounds.columns, &line, &column,
                    log[i]);

    // Approval publication may change while formatting this private snapshot.
    // The only runtime renderer is the graphics worker, which also paints the
    // trusted permission surface; never paint over an outstanding request.
    if (permissions_modal_active()) return false;
    const OverlayCanvas canvas{*__atomic_load_n(&g_framebuffer, __ATOMIC_ACQUIRE), bounds, buffered};
    fill_rect(canvas, bounds.x1, bounds.y1, bounds.x2, bounds.y2, 0x00121822);
    fill_rect(canvas, bounds.x1, bounds.y1, bounds.x2, bounds.y1 + 1, 0x0066bbd4);
    fill_rect(canvas, bounds.x1, bounds.y2 - 1, bounds.x2, bounds.y2, 0x0066bbd4);
    fill_rect(canvas, bounds.x1, bounds.y1, bounds.x1 + 1, bounds.y2, 0x0066bbd4);
    fill_rect(canvas, bounds.x2 - 1, bounds.y1, bounds.x2, bounds.y2, 0x0066bbd4);

    for (int y = 0; y < bounds.rows; ++y)
        for (int x = 0; x < bounds.columns; ++x)
            draw_char(canvas, bounds.x1 + kOverlayPadding + x * kOverlayCharWidth,
                      bounds.y1 + kOverlayPadding + y * kOverlayCharHeight, lines[y][x], 0x00e8f4fa);
    return true;
}

static bool set_target(const FrameBufferConfig *target, bool buffered)
{
    if (!target || target->frame_buffer == nullptr) return false;
    spin_lock(&g_overlay_lock);
    if (g_rendering)
    {
        spin_unlock(&g_overlay_lock);
        return false;
    }
    __atomic_store_n(&g_framebuffer, target, __ATOMIC_RELEASE);
    g_buffered = buffered;
    g_rendered_generation = ~(uint64_t)0;
    ++g_generation;
    spin_unlock(&g_overlay_lock);
    return true;
}

static bool presented_bounds(SerialOverlayRect *bounds, bool buffered_only)
{
    if (!overlay_enabled() || !bounds || permissions_modal_active()) return false;
    OverlayBounds area{};
    if (!overlay_bounds(&area)) return false;
    spin_lock(&g_overlay_lock);
    const bool visible = g_visible && !g_rendering && g_rendered_generation != ~(uint64_t)0 &&
                         (!buffered_only || g_buffered);
    spin_unlock(&g_overlay_lock);
    if (visible) *bounds = {area.x1, area.y1, area.x2, area.y2};
    return visible;
}
}

extern "C" void serial_overlay_init(const FrameBufferConfig &fbc)
{
    __atomic_store_n(&g_framebuffer, &fbc, __ATOMIC_RELEASE);
    spin_init(&g_overlay_lock);
    g_rendered_generation = ~(uint64_t)0;
    g_buffered = g_rendering = false;
    g_visible = true;
    __atomic_store_n(&g_toggle_pending, 0, __ATOMIC_RELAXED);
    // Boot may still have IRQs/scheduling disabled. The graphics worker paints
    // the retained log after its runtime service point becomes available.
}

extern "C" bool serial_overlay_set_target(const FrameBufferConfig *target)
{
    return set_target(target, false);
}

extern "C" bool serial_overlay_set_buffered_target(const FrameBufferConfig *target)
{
    return set_target(target, true);
}

extern "C" uint64_t serial_overlay_present_generation()
{
    return __atomic_load_n(&g_present_generation, __ATOMIC_ACQUIRE);
}

extern "C" bool serial_overlay_present_bounds(SerialOverlayRect *bounds)
{
    return presented_bounds(bounds, false);
}

extern "C" bool serial_overlay_present_frame(SerialOverlayFrame *frame)
{
    SerialOverlayRect bounds{};
    if (!frame || !presented_bounds(&bounds, true)) return false;
    *frame = {bounds, g_panel_pixels, kOverlayWidth * 4};
    return true;
}

extern "C" void serial_overlay_redraw()
{
    if (!overlay_enabled()) return;
    spin_lock(&g_overlay_lock);
    ++g_generation;
    spin_unlock(&g_overlay_lock);
}

extern "C" void serial_overlay_redraw_part(int x1, int y1, int x2, int y2)
{
    if (!overlay_enabled()) return;
    OverlayBounds bounds{};
    if (!overlay_bounds(&bounds) || !overlay_intersects(bounds, x1, y1, x2, y2)) return;
    spin_lock(&g_overlay_lock);
    // Scene writes can only erase the directly painted panel.
    if (!g_buffered) ++g_generation;
    spin_unlock(&g_overlay_lock);
}

extern "C" bool serial_overlay_request_toggle()
{
    if (!overlay_enabled()) return false;
    // Preserve the parity of rapid presses without touching visibility or
    // pixels in the keyboard interrupt. Only the graphics worker applies it.
    __atomic_fetch_xor(&g_toggle_pending, 1, __ATOMIC_RELEASE);
    return true;
}

extern "C" bool serial_overlay_service_visibility(SerialOverlayRect *restore)
{
    if (!overlay_enabled() || restore == nullptr || !are_interrupts_enabled() || !scheduler_is_enabled() ||
        scheduler_disable_depth() != 0 || !__atomic_load_n(&g_toggle_pending, __ATOMIC_ACQUIRE))
        return false;
    if (permissions_modal_active()) return false;

    OverlayBounds bounds{};
    if (!overlay_bounds(&bounds)) return false;

    spin_lock(&g_overlay_lock);
    // Even an overlapping service call must let an in-flight frame finish
    // before hiding it. Keep its request pending until the next worker pass.
    if (g_rendering || !__atomic_exchange_n(&g_toggle_pending, 0, __ATOMIC_ACQ_REL))
    {
        spin_unlock(&g_overlay_lock);
        return false;
    }
    g_visible = !g_visible;
    const bool restore_direct = !g_visible && !g_buffered;
    ++g_generation;
    spin_unlock(&g_overlay_lock);

    if (restore_direct) *restore = {bounds.x1, bounds.y1, bounds.x2, bounds.y2};
    return restore_direct;
}

extern "C" void serial_overlay_show_now()
{
    // Runtime service belongs to the graphics worker, outside serial/fmt,
    // sheet and overlay metadata locks. An inherited IRQ/preemption scope is
    // a reason to defer, never a reason to paint with those scopes disabled.
    if (!overlay_enabled() || !are_interrupts_enabled() || !scheduler_is_enabled() ||
        scheduler_disable_depth() != 0 || permissions_modal_active())
        return;

    char snapshot[kOverlayLogBytes];
    size_t count;
    uint64_t generation;
    spin_lock(&g_overlay_lock);
    if (!g_visible || g_rendering || g_rendered_generation == g_generation)
    {
        spin_unlock(&g_overlay_lock);
        return;
    }
    g_rendering = true;
    const bool buffered = g_buffered;
    generation = g_generation;
    count = g_log_size;
    size_t start = (g_log_head + kOverlayLogBytes - count) % kOverlayLogBytes;
    size_t first = count < kOverlayLogBytes - start ? count : kOverlayLogBytes - start;
    if (first) memcpy(snapshot, g_log + start, first);
    if (count > first) memcpy(snapshot + first, g_log, count - first);
    spin_unlock(&g_overlay_lock);

    bool painted = redraw_snapshot(snapshot, count, buffered);
    if (painted) __atomic_add_fetch(&g_present_generation, 1ULL, __ATOMIC_RELEASE);

    spin_lock(&g_overlay_lock);
    if (painted) g_rendered_generation = generation;
    // A producer may have advanced g_generation during rendering. Publishing
    // only our captured generation leaves that newer append/damage pending.
    g_rendering = false;
    spin_unlock(&g_overlay_lock);
}

/* Serial contexts append only. In particular the null/end-of-record hook may
 * still run under fmt_lock, so it must never touch the framebuffer. */
extern "C" void serial_output_observer(const char *str)
{
    if (!overlay_enabled() || str == nullptr) return;
    size_t length = strlen(str);
    if (!length) return;

    // Inspect the caller's stable string outside our lock, then copy no more
    // than the fixed ring capacity even for a much larger serial record.
    spin_lock(&g_overlay_lock);
    if (length >= kOverlayLogBytes)
    {
        memcpy(g_log, str + length - kOverlayLogBytes, kOverlayLogBytes);
        g_log_head = 0;
        g_log_size = kOverlayLogBytes;
    }
    else
    {
        size_t first = length < kOverlayLogBytes - g_log_head ? length : kOverlayLogBytes - g_log_head;
        memcpy(g_log + g_log_head, str, first);
        if (length > first) memcpy(g_log, str + first, length - first);
        g_log_head = (g_log_head + length) % kOverlayLogBytes;
        g_log_size = g_log_size + length < kOverlayLogBytes ? g_log_size + length : kOverlayLogBytes;
    }
    ++g_generation;
    spin_unlock(&g_overlay_lock);
}
