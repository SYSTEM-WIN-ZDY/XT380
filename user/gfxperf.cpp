#include "../include/graphics/perf_abi.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <xguiapi.h>
#include <xtuiapi.h>

namespace {
HDLE                 panel;
unsigned             requested;
bool                 closing;
GraphicsPerfSnapshot last{};
char                 last_case[24] = "尚未运行";
char                 result_path[128];

struct PixelCheck
{
    unsigned    pixels{}, mismatches{};
    unsigned    first_x{}, first_y{};
    uint32_t    expected{}, actual{};
};

struct GpuCheck
{
    unsigned    frames{};
    unsigned    cpu_outside_writes{};
    unsigned    text_ink_pixels{};
    bool        moved{};
    uint64_t    cold_token{};
    const char *step = "setup";
    PixelCheck  cold{}, live{}, paint{};
};

void receive(UINT64 type, UINT64, UINT64 low)
{
    if (type == MSG_CLOSE) __atomic_store_n(&closing, true, __ATOMIC_RELEASE);
    if (type != MSG_CHAR) return;
    unsigned key = unsigned(low & 0xffU);
    if (key >= 'a' && key <= 'z') key -= 'a' - 'A';
    if (key == 'F' || key == 'O' || key == 'M' || key == 'D' || key == 'G')
        __atomic_store_n(&requested, key, __ATOMIC_RELEASE);
}

void text(HDLE window, int x, int y, const char *value, uint32_t color = 0x202b3affU)
{
    xapi_DrawTextTop(window, x, y, const_cast<char *>(value), 13, color);
}

void milliseconds(uint64_t ns, char *buffer, size_t bytes)
{
    snprintf(buffer, bytes, "%llu.%02llu", (unsigned long long)(ns / 1000000), (unsigned long long)(ns / 10000 % 100));
}

void row(const GraphicsPerfSnapshot &snapshot, unsigned i, char *buffer, size_t bytes)
{
    const auto &s = snapshot.stages[i];
    char        average[24], maximum[24], percentile[24];
    milliseconds(s.count ? s.total_ns / s.count : 0, average, sizeof(average));
    milliseconds(s.max_ns, maximum, sizeof(maximum));
    const uint64_t p95 = graphics_perf_p95_ns(&s);
    if (p95 == GRAPHICS_PERF_OVERFLOW_NS)
        strcpy(percentile, ">256");
    else
        milliseconds(p95, percentile, sizeof(percentile));
    snprintf(buffer, bytes, "%-18s %5llu %9s %9s %9s %8llu %3llu/%llu", graphics_perf_stage_name(i),
             (unsigned long long)s.count, average, percentile, maximum, (unsigned long long)(s.bytes / 1024),
             (unsigned long long)s.failures, (unsigned long long)(s.started - s.count));
}

void show(const char *status)
{
    const INT64 paint  = xapi_BeginPaint(panel, 940, 620);
    const HDLE  target = paint >= 0 ? HDLE(paint) : panel;
    xapi_DrawRect(target, 0, 0, 939, 619, 0xf2f5faffU, true);
    text(target, 18, 12, "F 全屏刷新 / O 反复开窗 / M 固定移动 / D 手动拖动 15 秒 / G 混合绘制校验");
    text(target, 18, 38, status, 0x245cb5ffU);
    char buffer[220];
    snprintf(buffer, sizeof(buffer), "%s  屏幕 %ux%u  PCI %04x:%04x  caps=%llx  GPU/CPU 命令=%llu/%llu", last_case,
             last.width, last.height, last.vendor, last.device, (unsigned long long)last.capabilities,
             (unsigned long long)last.device_commands, (unsigned long long)last.cpu_commands);
    text(target, 18, 66, buffer);
    text(target, 18, 96, "阶段                 次数     平均ms   P95上界ms   最大ms    KiB   失败/未完成");
    for (unsigned i = 0; i < GFXPERF_STAGE_COUNT; ++i)
    {
        row(last, i, buffer, sizeof(buffer));
        text(target, 18, 122 + int(i) * 23, buffer);
    }
    text(target, 18, 526, "耗时含调度等待；各阶段有包含关系，不能相加；Fence 完成不等于屏幕扫描完成。");
    text(target, 18, 552, "默认自动运行全屏测试。测试期间不打印逐帧日志，结束后可直接拍下本窗口。");
    text(target, 18, 578,
         result_path[0] ? result_path : "结果同时输出至右下角调试框，日志保存在 /tmp/gfxperf-用例.txt");
    if (paint >= 0)
        xapi_EndPaint(panel, HDLE(paint));
    else
        xapi_RefreshWindow(panel);
}

bool read_snapshot(int fd, GraphicsPerfSnapshot *snapshot)
{
    return read(fd, snapshot, sizeof(*snapshot)) == sizeof(*snapshot) &&
           snapshot->abi_version == GRAPHICS_PERF_ABI_VERSION && snapshot->struct_size == sizeof(*snapshot);
}

void pause(unsigned milliseconds)
{
    for (unsigned waited = 0; waited < milliseconds && !__atomic_load_n(&closing, __ATOMIC_ACQUIRE); waited += 20)
        xapi_Sleep(20);
}

bool paint_pattern(HDLE window, unsigned sequence)
{
    UINT64 width{}, height{};
    xapi_GetWindowSize(window, &width, &height);
    if (!width || !height || width > 8192 || height > 8192) return false;
    const INT64 paint = xapi_BeginPaint(window, width, height);
    if (paint < 0) return false;
    const HDLE     surface = HDLE(paint);
    const uint32_t base    = sequence & 1 ? 0x285c9affU : 0x914329ffU;
    xapi_DrawRect(surface, 0, 0, width - 1, height - 1, base, true);
    for (unsigned i = 0; i < 8; ++i)
    {
        const unsigned left = unsigned(width) * i / 8, right = unsigned(width) * (i + 1) / 8;
        if (right > left)
            xapi_DrawRect(surface, left, height / 3, right - 1, height * 2 / 3,
                          ((i * 31U) << 24) | ((255 - i * 29U) << 16) | (sequence & 1 ? 0x8090U : 0xc0ffU), true);
    }
    text(surface, 32, 32, "全屏刷新诊断：画面应完整切换，无旧像素和残影。请等待测试结束。", 0xffffffffU);
    return xapi_EndPaint(window, surface) == 0;
}

bool settle(int fd, unsigned minimum_ms)
{
    pause(minimum_ms);
    const UINT64 deadline = xapi_GetTimeNano() + 3000000000ULL;
    do
    {
        GraphicsPerfSnapshot snapshot{};
        if (!read_snapshot(fd, &snapshot)) return false;
        bool           pending  = false;
        const unsigned stages[] = {GFXPERF_COMPOSE, GFXPERF_RENDER_FENCE, GFXPERF_PRESENT_FENCE};
        for (unsigned i : stages)
            pending = pending || snapshot.stages[i].started != snapshot.stages[i].count;
        if (!pending) return true;
        pause(20);
    } while (!__atomic_load_n(&closing, __ATOMIC_ACQUIRE) && xapi_GetTimeNano() < deadline);
    return false;
}

bool move(HDLE window, int x, int y, unsigned duration)
{
    XAnimDesc desc{};
    desc.size        = sizeof(desc);
    desc.version     = XANIM_ABI_VERSION;
    desc.target      = XANIM_TARGET_WINDOW_POSITION;
    desc.window      = window;
    desc.flags       = XANIM_FROM_CURRENT;
    desc.duration_ms = duration;
    desc.curve.id    = XANIM_LINEAR;
    desc.value_count = 2;
    desc.to[0]       = x;
    desc.to[1]       = y;
    XAnimHandle handle{};
    if (xapi_AnimationStart(&desc, &handle) < 0) return false;
    const UINT64 deadline = xapi_GetTimeNano() + (UINT64(duration) + 4000) * 1000000ULL;
    bool         done     = false;
    do
    {
        XAnimSnapshot snapshot{};
        snapshot.size    = sizeof(snapshot);
        snapshot.version = XANIM_ABI_VERSION;
        if (xapi_AnimationQuery(handle, &snapshot) < 0) break;
        if (snapshot.state == XANIM_COMPLETED)
        {
            done = true;
            break;
        }
        if (snapshot.state == XANIM_CANCELLED) break;
        pause(20);
    } while (!__atomic_load_n(&closing, __ATOMIC_ACQUIRE) && xapi_GetTimeNano() < deadline);
    if (!done) xapi_AnimationControl(handle, XANIM_CANCEL);
    xapi_AnimationRelease(handle);
    return done;
}

// Uniform 16 x 8 translucent PNG. Using one RGBA color makes pixel
// expectations independent of the decoder's resampling filter.
constexpr uint8_t alpha_png[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x08,
    0x08, 0x06, 0x00, 0x00, 0x00, 0xf0, 0x76, 0x7f, 0x97, 0x00, 0x00, 0x00,
    0x15, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0x63, 0xb8, 0x93, 0xa2, 0xd1,
    0x40, 0x09, 0x66, 0x18, 0x35, 0x60, 0x38, 0x18, 0x00, 0x00, 0x34, 0x90,
    0xf4, 0x01, 0xd8, 0x62, 0x26, 0x90, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
    0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
};

constexpr unsigned check_width = 416, check_height = 240;
XCOLORA live_background[check_width * check_height];
constexpr int text_x = 128, text_y = 80, text_width = 128, text_height = 36;
XCOLORA text_reference[text_width * text_height];
constexpr unsigned crossing_x = 400, crossing_y = 96, crossing_size = 16, crossing_edge = 404;
constexpr unsigned batch_x = 96, batch_y = 210, batch_marks = 136;

XCOLOR bitmap_color(unsigned x, unsigned y)
{
    return {19, uint8_t((y * 12 + x) * 3), 201};
}

void draw_gpu_bitmap_and_blend(HDLE surface, unsigned x, unsigned y, char *png)
{
    XCOLOR bitmap[12 * 8];
    for (unsigned row = 0; row < 8; ++row)
        for (unsigned col = 0; col < 12; ++col)
            bitmap[row * 12 + col] = bitmap_color(col, row);
    xapi_WriteBuffer(surface, x + 16, y + 16, 12, 8, bitmap);
    xapi_DrawPNG(surface, x + 48, y + 16, 16, 8, png);
}

void draw_gpu_pattern(HDLE surface, unsigned x, unsigned y, char *png)
{
    xapi_DrawRect(surface, x, y, x + 191, y + 87, 0x305080ffU, true);
    draw_gpu_bitmap_and_blend(surface, x, y, png);
}

bool verify_live_pixels(HDLE window, PixelCheck &check);
bool paint_first_partial(int stats, bool smoke, char *png, GpuCheck &check);

bool draw_live_text(HDLE window, GpuCheck &check)
{
    XWINDOW desc{176, 100, const_cast<char *>("GFXPERF CPU 字形对照"), XWIN_NORMAL};
    HDLE reference{};
    xapi_CreateWindow(&reference, &desc);
    if (!reference) return false;

    constexpr XTextStyle style{XTEXT_FONT_UI, 18, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_LINE_TOP, XTEXT_REFERENCE_AUTO, 0};
    constexpr uint32_t background = 0x305080ffU, foreground = 0xaae7ffb7U;
    constexpr XTextRect reference_clip{0, 0, text_width, text_height};
    constexpr XTextRect live_clip{text_x, text_y, text_width, text_height};
    // Carriage return places the second glyph over the first. The CPU reference
    // rounds each blend separately, as the live device batch must do.
    constexpr char overlapping[] = "H\rH";
    // This patch is smaller than the minimum size for starting a native layer.
    xapi_DrawRect(reference, 0, 0, text_width - 1, text_height - 1, background, true);
    const bool drawn = xapi_DrawTextEx(reference, 2, 2, overlapping, &style, foreground, &reference_clip) == 0;
    memset(text_reference, 0, sizeof(text_reference));
    if (drawn)
        xapi_ReadBufferA(reference, 0, 0, text_width, text_height, reinterpret_cast<XCOLOR *>(text_reference));
    xapi_CloseWindow(reference);
    if (!drawn) return false;
    for (const auto &pixel : text_reference)
    {
        if (pixel.Alpha != 255) return false;
        if (pixel.Red != 48 || pixel.Green != 80 || pixel.Blue != 128) ++check.text_ink_pixels;
    }
    return check.text_ink_pixels &&
           xapi_DrawTextEx(window, text_x + 2, text_y + 2, overlapping, &style, foreground, &live_clip) == 0;
}

bool paint_gpu_pattern(int stats, bool smoke, HDLE &window, GpuCheck &check)
{
    char png[64];
    snprintf(png, sizeof(png), "/tmp/gfxperf-blend-%ld.png", (long)getpid());
    const int fixture = open(png, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check.step = "png-fixture";
    if (fixture < 0) return false;
    const bool written = write(fixture, alpha_png, sizeof(alpha_png)) == sizeof(alpha_png);
    const bool closed  = close(fixture) == 0;
    if (!written || !closed)
    {
        unlink(png);
        return false;
    }
    check.step = "first-partial-paint";
    if (!paint_first_partial(stats, smoke, png, check))
    {
        unlink(png);
        return false;
    }

    check.step = "window";
    XWINDOW desc{480, 280, const_cast<char *>("GFXPERF GPU 测试画面"), XWIN_NORMAL | XWIN_CLIENT_CLOSE_REQUEST};
    xapi_CreateWindow(&window, &desc);
    UINT64 width{}, height{};
    if (window)
    {
        SetMsgPrcor(window, receive);
        xapi_GetWindowSize(window, &width, &height);
    }
    bool success = width >= check_width && height >= check_height;
    if (success)
    {
        check.step = "live-draw";
        // Each strip is below the live-surface threshold. The first GPU
        // draw must blend with the two distinct colors on the CPU sheet.
        for (unsigned y = 16; y < 224; y += 32)
            xapi_DrawRect(window, 12, y, 323, y + 31 < 224 ? y + 31 : 223, 0x305080ffU, true);
        xapi_DrawRect(window, 292, 208, 299, 215, 0x906020ffU, true);
        xapi_DrawRect(window, 56, 2, 71, 9, 0x305080ffU, true);
        memset(live_background, 0, sizeof(live_background));
        xapi_ReadBufferA(window, 0, 0, check_width, check_height, reinterpret_cast<XCOLOR *>(live_background));
        xapi_DrawPNG(window, 12, 16, 312, 208, png);
        // These CPU writes surround or lie above the retained image.
        xapi_DrawRect(window, 10, 14, 405, 225, 0x713bbfffU, false);
        xapi_DrawRect(window, 2, 2, 9, 9, 0x2b613affU, true);
        XCOLOR outside_rgb[] = {{164, 59, 21}, {193, 90, 68}};
        xapi_WriteBuffer(window, 24, 4, 2, 1, outside_rgb);
        XCOLORA outside_rgba[] = {{62, 20, 144, 0}, {91, 105, 179, 135}};
        xapi_WriteBufferA(window, 40, 4, 2, 1, outside_rgba);
        xapi_DrawPNG(window, 56, 2, 16, 8, png);
        xapi_DrawPoint(window, 100, 4, 0x44bd33ffU);
        check.cpu_outside_writes = 6;
        xapi_DrawRect(window, 324, 16, 403, 223, 0x602530ffU, true);
        xapi_DrawRect(window, 36, 40, 375, 199, 0x305080ffU, true);
        xapi_DrawRect(window, 16, 20, 23, 27, 0x17359bffU, false);
        draw_gpu_bitmap_and_blend(window, 48, 48, png);
        XCOLORA alpha[] = {{77, 31, 204, 0}, {45, 197, 127, 109}};
        xapi_WriteBufferA(window, 92, 72, 2, 1, alpha);
        check.step = "live-text";
        success = draw_live_text(window, check);
        if (success)
        {
            // The bitmap shares its left four columns with the resident
            // image; its remaining columns read a separate CPU backdrop.
            xapi_DrawRect(window, crossing_edge, crossing_y, check_width - 1, crossing_y + crossing_size - 1,
                          0x305080ffU, true);
            xapi_DrawPNG(window, crossing_x, crossing_y, crossing_size, crossing_size, png);
            xapi_RefreshWindow(window);
            success = settle(stats, smoke ? 250 : 500);
        }
        if (success)
        {
            check.step = "live-readback";
            success = verify_live_pixels(window, check.live);
        }
    }
    for (unsigned frame = 0; success && frame < 3; ++frame)
    {
        check.step = "paint";
        const INT64 paint = xapi_BeginPaint(window, width, height);
        if (paint < 0)
        {
            success = false;
            break;
        }
        const HDLE surface = HDLE(paint);
        // The normal window has a server-side frame at client offset (12, 27).
        constexpr unsigned left = 12, top = 27;
        if (frame == 0)
        {
            xapi_DrawRect(surface, 0, 0, width - 1, height - 1, 0x203040ffU, true);
            draw_gpu_pattern(surface, 24, 32, png);
            // More than one device submission. Keep the visible frame private
            // until the last mark has been drawn.
            for (unsigned x = batch_x; x < batch_x + batch_marks; ++x)
                xapi_DrawRect(surface, x, batch_y, x, batch_y, x & 1 ? 0x1f88de73U : 0xf59d27ffU, true);
            xapi_RefreshPartWindow(surface, left, top, left + width, top + height);
        }
        else if (frame == 1)
        {
            // Draw across the damage edges. The committed pixels outside the
            // patch must still match the first frame after the third paint.
            draw_gpu_pattern(surface, 208, 120, png);
            xapi_RefreshPartWindow(surface, left + 224, top + 128, left + 320, top + 192);
        }
        else
        {
            // Two separated writes in the same retained Paint. The gap is
            // checked by the same full-client comparison after the move.
            xapi_DrawRect(surface, 48, 168, 67, 178, 0xdf4632ffU, true);
            xapi_DrawRect(surface, 376, 224, 391, 235, 0x11d255ffU, true);
            xapi_RefreshWindow(surface);
        }
        success = xapi_EndPaint(window, surface) == 0;
        if (success)
        {
            ++check.frames;
            check.step = "frame-completion";
            success = settle(stats, smoke ? 250 : 500);
        }
    }
    unlink(png);
    if (!success) return false;
    check.step  = "move";
    check.moved = move(window, 280, 160, smoke ? 250 : 800);
    return check.moved;
}

XCOLORA expected_pattern(unsigned x, unsigned y)
{
    if (x >= 16 && x < 28 && y >= 16 && y < 24)
    {
        const XCOLOR color = bitmap_color(x - 16, y - 16);
        return {color.Red, color.Green, color.Blue, 255};
    }
    if (x >= 48 && x < 64 && y >= 16 && y < 24)
        // Legacy PNG coverage uses alpha twice before blending onto the opaque fill.
        return {91, 85, 106, 255};
    return {48, 80, 128, 255};
}

uint32_t rgba_word(const XCOLORA &pixel)
{
    return (uint32_t(pixel.Red) << 24) | (uint32_t(pixel.Green) << 16) | (uint32_t(pixel.Blue) << 8) | pixel.Alpha;
}

bool verify_window_pixels(HDLE window, PixelCheck &check, XCOLORA (*reference)(unsigned, unsigned))
{
    static XCOLORA pixels[check_width * check_height];
    memset(pixels, 0, sizeof(pixels));
    xapi_ReadBufferA(window, 0, 0, check_width, check_height, reinterpret_cast<XCOLOR *>(pixels));
    check.pixels = check_width * check_height;
    for (unsigned y = 0; y < check_height; ++y)
        for (unsigned x = 0; x < check_width; ++x)
        {
            const uint32_t actual = rgba_word(pixels[y * check_width + x]);
            const uint32_t wanted = rgba_word(reference(x, y));
            if (actual == wanted) continue;
            if (check.mismatches++ == 0)
            {
                check.first_x  = x;
                check.first_y  = y;
                check.expected = wanted;
                check.actual   = actual;
            }
        }
    return check.mismatches == 0;
}

bool paint_first_partial(int stats, bool smoke, char *png, GpuCheck &check)
{
    XWINDOW desc{480, 280, const_cast<char *>("GFXPERF 首次局部绘制"), XWIN_NORMAL};
    HDLE window{};
    xapi_CreateWindow(&window, &desc);
    if (!window) return false;

    constexpr unsigned x1 = 16, y1 = 24, x2 = 192, y2 = 112;
    constexpr unsigned pattern_x = 24, pattern_y = 32;
    constexpr unsigned left = 12, top = 27;
    UINT64 width{}, height{};
    xapi_GetWindowSize(window, &width, &height);
    bool success = width >= check_width && height >= check_height;
    if (success)
    {
        // This fill stays on the CPU sheet and crosses the publication boundary.
        xapi_DrawRect(window, 12, 20, 44, 47, 0x22476dffU, true);
        memset(live_background, 0, sizeof(live_background));
        xapi_ReadBufferA(window, 0, 0, check_width, check_height, reinterpret_cast<XCOLOR *>(live_background));
        xapi_RefreshWindow(window);
        success = settle(stats, smoke ? 250 : 500);
    }
    const INT64 paint = success ? xapi_BeginPaint(window, width, height) : -1;
    success = paint >= 0;
    if (success)
    {
        const HDLE surface = HDLE(paint);
        check.cold_token = surface;
        draw_gpu_pattern(surface, pattern_x, pattern_y, png);
        xapi_RefreshPartWindow(surface, left + x1, top + y1, left + x2, top + y2);
        success = xapi_EndPaint(window, surface) == 0 && settle(stats, smoke ? 250 : 500);
    }
    if (success)
        success = verify_window_pixels(window, check.cold, [](unsigned x, unsigned y) {
            if (x >= pattern_x && x < x2 && y >= pattern_y && y < y2)
                return expected_pattern(x - pattern_x, y - pattern_y);
            return live_background[y * check_width + x];
        });
    xapi_CloseWindow(window);
    return success;
}

bool verify_live_pixels(HDLE window, PixelCheck &check)
{
    return verify_window_pixels(window, check, [](unsigned x, unsigned y) -> XCOLORA {
        if (x >= crossing_x && x < crossing_x + crossing_size && y >= crossing_y && y < crossing_y + crossing_size)
            return x < crossing_edge ? XCOLORA{127, 53, 46, 255} : XCOLORA{91, 85, 106, 255};
        if (x >= text_x && x < text_x + text_width && y >= text_y && y < text_y + text_height)
            return text_reference[(y - text_y) * text_width + x - text_x];
        if (y == 72 && x == 92) return {77, 31, 204, 0};
        if (y == 72 && x == 93) return {45, 197, 127, 109};
        if (x >= 36 && x <= 375 && y >= 40 && y <= 199)
            return x >= 48 && y >= 48 ? expected_pattern(x - 48, y - 48) : XCOLORA{48, 80, 128, 255};
        if (x >= 16 && x <= 23 && y >= 20 && y <= 27 && (x == 16 || x == 23 || y == 20 || y == 27))
            return {23, 53, 155, 255};
        if (x >= 292 && x <= 299 && y >= 208 && y <= 215) return {163, 97, 34, 255};
        if (x >= 324 && x <= 403 && y >= 16 && y <= 223) return {96, 37, 48, 255};
        if (x >= 12 && x <= 403 && y >= 16 && y <= 223) return {91, 85, 106, 255};
        if (x >= 10 && x <= 405 && y >= 14 && y <= 225 && (x == 10 || x == 405 || y == 14 || y == 225))
            return {113, 59, 191, 255};
        if (x >= 2 && x <= 9 && y >= 2 && y <= 9) return {43, 97, 58, 255};
        if (x >= 56 && x <= 71 && y >= 2 && y <= 9) return {91, 85, 106, 255};
        if (y == 4)
        {
            if (x == 24) return {164, 59, 21, 255};
            if (x == 25) return {193, 90, 68, 255};
            if (x == 40) return {62, 20, 144, 0};
            if (x == 41) return {91, 105, 179, 135};
            if (x == 100) return {68, 189, 51, 255};
        }
        return live_background[y * check_width + x];
    });
}

bool verify_gpu_pixels(HDLE window, GpuCheck &check)
{
    const bool exact = verify_window_pixels(window, check.paint, [](unsigned x, unsigned y) -> XCOLORA {
        if (x >= 24 && x < 216 && y >= 32 && y < 120) return expected_pattern(x - 24, y - 32);
        if (x >= 224 && x < 320 && y >= 128 && y < 192) return expected_pattern(x - 208, y - 120);
        if (x >= batch_x && x < batch_x + batch_marks && y == batch_y)
            return x & 1 ? XCOLORA{31, 136, 222, 115} : XCOLORA{245, 157, 39, 255};
        if (x >= 48 && x < 68 && y >= 168 && y < 179) return {223, 70, 50, 255};
        if (x >= 376 && x < 392 && y >= 224 && y < 236) return {17, 210, 85, 255};
        return {32, 48, 64, 255};
    });
    check.step = exact ? "complete" : "readback";
    return exact;
}

void report(const char *name, bool success, const GpuCheck *gpu)
{
    snprintf(result_path, sizeof(result_path), "/tmp/gfxperf-%s.txt", name);
    const int output = open(result_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    auto      line   = [&](const char *value) {
        xapi_OutputSerial(const_cast<char *>(value));
        if (output >= 0) write(output, value, strlen(value));
        // Collection has stopped. Pace the final report so its records fit
        // the bounded serial queue even on a slow UART or an emulated CPU.
        xapi_Sleep(80);
    };
    char buffer[240];
    snprintf(buffer, sizeof(buffer),
             "GFXPERF case=%s status=%s session=%llu size=%ux%u pci=%04x:%04x caps=%llx device=%llu cpu=%llu\n", name,
             success ? "DONE" : "INCOMPLETE", (unsigned long long)last.session, last.width, last.height, last.vendor,
             last.device, (unsigned long long)last.capabilities, (unsigned long long)last.device_commands,
             (unsigned long long)last.cpu_commands);
    line(buffer);
    if (gpu)
    {
        snprintf(buffer, sizeof(buffer), "GFXPERF COLD_PAINT token=%llu client_pixels=%u mismatches=%u\n",
                 (unsigned long long)gpu->cold_token, gpu->cold.pixels, gpu->cold.mismatches);
        line(buffer);
        if (gpu->cold.mismatches)
        {
            snprintf(buffer, sizeof(buffer), "GFXPERF COLD_PAINT first_mismatch x=%u y=%u expected=%08x actual=%08x\n",
                     gpu->cold.first_x, gpu->cold.first_y, gpu->cold.expected, gpu->cold.actual);
            line(buffer);
        }
        snprintf(buffer, sizeof(buffer),
                 "GFXPERF LIVE client_pixels=%u mismatches=%u cpu_outside_writes=%u text_ink_pixels=%u\n",
                 gpu->live.pixels, gpu->live.mismatches, gpu->cpu_outside_writes, gpu->text_ink_pixels);
        line(buffer);
        if (gpu->live.mismatches)
        {
            snprintf(buffer, sizeof(buffer), "GFXPERF LIVE first_mismatch x=%u y=%u expected=%08x actual=%08x\n",
                     gpu->live.first_x, gpu->live.first_y, gpu->live.expected, gpu->live.actual);
            line(buffer);
        }
        snprintf(buffer, sizeof(buffer), "GFXPERF GPU step=%s frames=%u moved=%u client_pixels=%u mismatches=%u\n",
                 gpu->step, gpu->frames, unsigned(gpu->moved), gpu->paint.pixels, gpu->paint.mismatches);
        line(buffer);
        if (gpu->paint.mismatches)
        {
            snprintf(buffer, sizeof(buffer), "GFXPERF GPU first_mismatch x=%u y=%u expected=%08x actual=%08x\n",
                     gpu->paint.first_x, gpu->paint.first_y, gpu->paint.expected, gpu->paint.actual);
            line(buffer);
        }
    }
    line("stage samples avg_ms p95_upper_ms max_ms KiB failure/unfinished\n");
    for (unsigned i = 0; i < GFXPERF_STAGE_COUNT; ++i)
    {
        row(last, i, buffer, sizeof(buffer) - 2);
        strcat(buffer, "\n");
        line(buffer);
    }
    line("GFXPERF END: nested wall times; histogram P95; completion is not photon latency.\n");
    if (output >= 0)
        close(output);
    else
        snprintf(result_path, sizeof(result_path), "日志文件写入失败；结果仍可在本窗口和调试框查看。");
}

bool run(unsigned scenario, bool smoke)
{
    const char *name = scenario == 'G' ? "gpu" : scenario == 'F' ? "full" : scenario == 'O' ? "open"
                                             : scenario == 'M' ? "move" : "drag";
    strcpy(last_case, name);
    show(scenario == 'D' ? "即将记录手动操作：拖动本窗口，15 秒后自动停止。"
                         : "正在测试，请等待结果；按关闭可提前结束。");
    pause(600);
    const int fd = open("/dev/gfxperf", O_RDWR);
    if (fd < 0 || write(fd, "start\n", 6) != 6)
    {
        if (fd >= 0) close(fd);
        show("无法开始采样：请确认系统已更新，且没有另一个诊断任务。稍后可按 F 重试。");
        return false;
    }
    bool     success    = true;
    HDLE     gpu_window = 0;
    GpuCheck gpu{};
    if (scenario == 'G')
        success = paint_gpu_pattern(fd, smoke, gpu_window, gpu);
    else if (scenario == 'D')
        pause(smoke ? 500 : 15000);
    else
    {
        const unsigned count = smoke ? 2 : scenario == 'O' ? 5 : scenario == 'M' ? 4 : 8;
        HDLE           window{};
        for (unsigned i = 0; i < count && !__atomic_load_n(&closing, __ATOMIC_ACQUIRE); ++i)
        {
            if (!window)
            {
                XWINDOW desc{640, 400, const_cast<char *>("图形刷新测试"),
                             UINT8(scenario == 'F' ? XWIN_FULL_SCR : XWIN_NORMAL | XWIN_CLIENT_CLOSE_REQUEST)};
                xapi_CreateWindow(&window, &desc);
                if (!window)
                {
                    success = false;
                    break;
                }
                SetMsgPrcor(window, receive);
            }
            if (scenario != 'M' || !i) success = paint_pattern(window, i) && success;
            if (scenario == 'M')
                success = move(window, i & 1 ? 280 : 48, i & 1 ? 160 : 64, smoke ? 250 : 800) && success;
            if (!settle(fd, smoke ? 250 : 800)) success = false;
            if (scenario == 'O')
            {
                xapi_CloseWindow(window);
                window = 0;
                pause(smoke ? 150 : 500);
            }
        }
        if (window) xapi_CloseWindow(window);
    }
    const bool settled  = settle(fd, smoke ? 500 : 1000);
    const bool stopped  = write(fd, "stop\n", 5) == 5;
    const bool sampled  = read_snapshot(fd, &last);
    if (!settled || !stopped || !sampled)
    {
        success = false;
        if (scenario == 'G' && gpu.moved) gpu.step = "sampling";
    }
    close(fd);
    if (__atomic_load_n(&closing, __ATOMIC_ACQUIRE)) success = false;
    if (gpu_window)
    {
        if (success) success = verify_gpu_pixels(gpu_window, gpu);
        xapi_CloseWindow(gpu_window);
    }
    report(name, success, scenario == 'G' ? &gpu : nullptr);
    show(success ? "测试完成。可拍下本窗口；按 F/O/M/D/G 运行其他用例。"
                 : "测试未完整结束。请保留结果与调试日志，稍后可重试。");
    return success;
}
} // namespace

extern "C" int main(int argc, char **argv, char **)
{
    bool     smoke    = false;
    unsigned scenario = 'F';
    for (int i = 1; i < argc; ++i)
    {
        if (!strcmp(argv[i], "--smoke"))
            smoke = true;
        else if (!strcmp(argv[i], "--open"))
            scenario = 'O';
        else if (!strcmp(argv[i], "--move"))
            scenario = 'M';
        else if (!strcmp(argv[i], "--drag"))
            scenario = 'D';
        else if (!strcmp(argv[i], "--gpu"))
            scenario = 'G';
    }
    XWINDOW desc{940, 620, const_cast<char *>("图形性能测试 GFXPERF"), XWIN_NORMAL | XWIN_CLIENT_CLOSE_REQUEST};
    xapi_CreateWindow(&panel, &desc);
    if (!panel) return 1;
    SetMsgPrcor(panel, receive);
    const bool success = run(scenario, smoke);
    if (smoke)
    {
        xapi_OutputSerial(const_cast<char *>(success ? "GFXPERF SMOKE PASS\n" : "GFXPERF SMOKE FAIL\n"));
        xapi_CloseWindow(panel);
        return success ? 0 : 1;
    }
    while (!__atomic_load_n(&closing, __ATOMIC_ACQUIRE))
    {
        const unsigned next = __atomic_exchange_n(&requested, 0U, __ATOMIC_ACQ_REL);
        if (next) run(next, false);
        xapi_Sleep(20);
    }
    xapi_CloseWindow(panel);
    return 0;
}
