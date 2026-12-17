#include <atomic>
#include <thread>
#include <vector>
#include <xtext.h>
#include <graphics/accel2d_device_frame.h>
#include <graphics/accel2d_image.h>
#include <graphics/gpu_platform.h>
#define main queue_regression_main
#define g2d_platform_sleep queue_test_platform_sleep
#include "accel2d_queue_harness.cpp"
#undef g2d_platform_sleep
#undef main
static bool pump_paint_worker;

// Hold the executor with an accepted external job while the paint task queues
// its frame. Release after the producer first waits for the frame fence.
struct PaintAdmissionCompetitor
{
    std::atomic<bool> entered{false}, released{false}, finished{false}, retired{false};
    G2DFence *fence{};
    std::thread thread;

    static G2DStatus hold(void *context)
    {
        auto &self = *static_cast<PaintAdmissionCompetitor *>(context);
        self.entered.store(true);
        while (!self.released.load()) std::this_thread::yield();
        return G2D_OK;
    }

    static void retire(void *context)
    {
        auto &self = *static_cast<PaintAdmissionCompetitor *>(context);
        assert(self.finished.load());
        self.retired.store(true);
    }

    PaintAdmissionCompetitor()
    {
        assert(g2d_submit_external(hold, this, retire, &fence) == G2D_OK);
        thread = std::thread([this] {
            assert(g2d_service_step(nullptr) == G2D_PENDING);
            finished.store(true);
        });
        while (!entered.load()) std::this_thread::yield();
    }

    void unblock()
    {
        released.store(true);
        while (!finished.load()) std::this_thread::yield();
    }

    ~PaintAdmissionCompetitor()
    {
        unblock();
        thread.join();
        assert(g2d_fence_poll(fence) == G2D_OK);
        g2d_fence_release(fence);
        assert(retired.load());
    }
};

static PaintAdmissionCompetitor *release_competitor_on_sleep;
static void (*paint_wait_hook)();

void g2d_platform_sleep(uint64_t duration)
{
    if (paint_wait_hook)
    {
        auto callback = paint_wait_hook;
        paint_wait_hook = nullptr;
        callback();
    }
    if (release_competitor_on_sleep)
    {
        auto *competitor = release_competitor_on_sleep;
        release_competitor_on_sleep = nullptr;
        competitor->unblock();
    }
    queue_test_platform_sleep(duration);
    if (pump_paint_worker)
    {
        const bool previous = worker_context;
        worker_context = true;
        g2d_service();
        worker_context = previous;
    }
}

uint64_t gpu_now_ns() { return g2d_platform_now(); }
void gpu_sleep_ns(uint64_t duration) { g2d_platform_sleep(duration); }

#include <syscall/xapi_user.h>

// Observe actual production snapshot copies. Counting source-byte overlap also
// catches a single whole-window memcpy that hides inside a retained BeginPaint.
static const uint8_t *snapshot_source;
static size_t snapshot_stride, snapshot_left, snapshot_top, snapshot_width, snapshot_height;
static size_t snapshot_client_bytes, snapshot_total_bytes;

static void *paint_snapshot_copy(void *out, const void *in, size_t bytes)
{
    if (snapshot_source)
    {
        const uintptr_t first = reinterpret_cast<uintptr_t>(in);
        const uintptr_t last = first + bytes;
        const uintptr_t start = reinterpret_cast<uintptr_t>(snapshot_source);
        for (size_t y = 0; y < snapshot_height; ++y)
        {
            const uintptr_t left = start + (snapshot_top + y) * snapshot_stride + snapshot_left * 4;
            const uintptr_t right = left + snapshot_width * 4;
            const uintptr_t begin = first > left ? first : left;
            const uintptr_t end = last < right ? last : right;
            if (begin < end) snapshot_client_bytes += end - begin;
        }
        snapshot_total_bytes += bytes;
    }
    return std::memcpy(out, in, bytes);
}

#define memcpy paint_snapshot_copy
#include "../graphics/window/paint.cpp"
#undef memcpy
#undef malloc
#undef calloc
#undef free

thread_local unsigned spin_depth;
static bool capture_paint;
static bool nvidia_paint_enabled;
static bool live_paint_enabled;
static unsigned paint_publications;
static PaintBatchCompletion published_paint{};

bool graphics_gpu_nvidia_paint_enabled()
{
    return nvidia_paint_enabled;
}

bool graphics_gpu_live_paint_enabled()
{
    return live_paint_enabled;
}

uint64_t graphics_perf_paint_session(uint64_t pid)
{
    assert(!spin_depth && pid == 73);
    return capture_paint ? 17 : 0;
}

void graphics_perf_paint_published(uint64_t session, const PaintBatchCompletion *native)
{
    assert(!spin_depth);
    if (!session) return;
    assert(capture_paint && session == 17);
    ++paint_publications;
    published_paint = native ? *native : PaintBatchCompletion{};
}

static Process process{0}, other_process{0};
static Task main_task{&process, 0};
static thread_local Task *current_task = &main_task;
static std::mutex sheet_mutex;
static std::recursive_mutex lifetime_mutex;
static thread_local unsigned lifetime_depth;
static std::atomic<unsigned> allocations{0}, outstanding{0}, allocation_barrier{0};
static bool fail_allocation;
static std::atomic<bool> synchronize_allocations{false};
static unsigned refreshes, mutations;
uintptr_t rejected_user_begin, rejected_user_end;
static XWM_INFO manager{};
XWM_INFO *xwmii = &manager;
static SHEET_INFO screen;
SHEET_INFO *sht_img = &screen;

int write_serial_fmt(const char *, ...) { assert(!spin_depth); return 0; }
bool try_write_serial_fmt(const char *, ...) { assert(!spin_depth); return true; }
void graphics_diagnostics_printf(const char *, ...) { assert(!spin_depth); }

tcb_t get_current_task() { return current_task; }
void *test_allocate(size_t bytes)
{
    assert(!spin_depth);
    if (fail_allocation) return nullptr;
    void *result = std::malloc(bytes);
    if (result) { ++allocations; ++outstanding; }
    return result;
}
void *test_callocate(size_t count, size_t bytes)
{
    void *result = test_allocate(count * bytes);
    if (result) std::memset(result, 0, count * bytes);
    if (synchronize_allocations)
    {
        ++allocation_barrier;
        while (allocation_barrier.load() < 2) std::this_thread::yield();
    }
    return result;
}
void test_free(void *ptr)
{
    assert(!spin_depth);
    if (ptr) --outstanding;
    std::free(ptr);
}
void window_lifetime_lock() { assert(!spin_depth); lifetime_mutex.lock(); ++lifetime_depth; }
void window_lifetime_unlock() { assert(lifetime_depth); --lifetime_depth; lifetime_mutex.unlock(); }
bool window_lifetime_pause()
{
    if (lifetime_depth != 1) return false;
    window_lifetime_unlock();
    return true;
}
bool window_contains(XWM_INFO *manager, WINDOWLS *window)
{
    assert(lifetime_depth && !spin_depth);
    return manager->start == window;
}
void lock_sheet_manager() { assert(!spin_depth); sheet_mutex.lock(); ++spin_depth; }
void unlock_sheet_manager() { assert(spin_depth == 1); --spin_depth; sheet_mutex.unlock(); }
void sheet_manager_note_mutation() { assert(spin_depth); ++mutations; }
void refresh_part_sheet(SHEET_INFO *sht, int x1, int y1, int x2, int y2)
{
    assert(!spin_depth && sht == sht_img && x1 < x2 && y1 < y2);
    ++refreshes;
}

static G2DDamage refresh_writes;
static uint64_t refresh_session, refresh_token;
void refresh_sheet_regions(SHEET_INFO *sht, const G2DRect *regions, uint32_t count, int origin_x, int origin_y,
                           uint64_t session, uint64_t token)
{
    assert(!spin_depth && sht == sht_img && regions && count && count <= G2DDamage::capacity);
    refresh_writes.count = count;
    refresh_session = session;
    refresh_token = token;
    for (uint32_t i = 0; i < count; ++i)
    {
        refresh_writes.regions[i] = regions[i];
        refresh_writes.regions[i].x += origin_x;
        refresh_writes.regions[i].y += origin_y;
    }
    ++refreshes;
}

#define calloc test_callocate
#define free test_free
bool g2d_surface_can_recycle(const G2DSurface *surface);
#include <retained_image_production.inc>
#undef free
#undef calloc
#define malloc test_allocate
#define free test_free
#include <window_gpu_paint.inc>
#undef free
#undef malloc

// Exercise the production text compositor and legacy adapter on a private sheet.
static int getBX(SHEET_INFO *, SHEET *sheet) { return sheet->bx; }
static int getBY(SHEET_INFO *, SHEET *sheet) { return sheet->by; }
static bool ttf_text_draw(SHEET *, const XTextRequest *, const char *, XTextMetrics *);
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define malloc test_allocate
#define free test_free
#include <paint_text.inc>
#undef malloc
#undef free

static bool ttf_text_draw(SHEET *target, const XTextRequest *request, const char *text, XTextMetrics *metrics)
{
    assert(!spin_depth && std::strcmp(text, "A") == 0 && request->style.size == 10);
    assert(request->style.anchor == XTEXT_ANCHOR_LINE_TOP && request->flags == XTEXT_INK_LEFT);
    unsigned char bitmap[4] = {255, 255, 255, 255};
    SHEET_BUFFER color = {(uint8_t)(request->color >> 16), (uint8_t)(request->color >> 8),
                          (uint8_t)request->color, (uint8_t)(request->color >> 24)};
    put_bitmap(&screen, target, bitmap, request->x, request->y, 2, 2, 2, color);
    *metrics = {};
    metrics->advance_x = 2;
    metrics->ink_right = metrics->ink_bottom = 2;
    return true;
}

static constexpr uint64_t window_id = 0xffff800001234000ULL;
static constexpr unsigned width = 64, height = 48, sw = width + 24, sh = height + 47;
static SHEET source{};
static WINDOWLS window{};
static WINDOW_HANDLE live_window{};
static int64_t begin(uint64_t id = window_id, unsigned w = width, unsigned h = height)
{
    return window_paint_control(XPAINT_BEGIN, id, w, h);
}
static int64_t finish(uint64_t token, bool commit = true)
{
    // These existing cases inspect CPU pixels and exercise checkpoint/replay
    // failures. Make that CPU boundary explicit before EndPaint. Separate
    // resident cases below commit directly and never request private pixels.
    if (commit) window_paint_resolve(token);
    return window_paint_control(commit ? XPAINT_COMMIT : XPAINT_CANCEL, window_id, token, 0);
}

static void free_window_pixels()
{
    lock_sheet_manager();
    GfxRetainedImage *image = window_gpu_detach_locked(&source);
    unlock_sheet_manager();
    gfx_retained_image_release(image);
    test_free(source.buffer);
}
static void fill(uint64_t token, unsigned char value)
{
    WindowPaintCall call(XAPI_DRAW_RECT_FILL, token);
    assert(call.valid);
    WINDOW_HANDLE *handle = window_paint_resolve(token);
    assert(handle && handle->is_paint_surface);
    std::memset(handle->WindowNodePtr->w_sheet->buffer, value, sw * sh * sizeof(SHEET_BUFFER));
    // Deliberately include the frame: commit must clip to the client area.
    window_paint_refresh(handle, 0, 0, sw, sh);
}
static void assert_pixels(unsigned char client, unsigned char border)
{
    lock_sheet_manager();
    auto *pixels = (SHEET_BUFFER *)source.buffer;
    for (unsigned y = 0; y < sh; ++y)
        for (unsigned x = 0; x < sw; ++x)
            assert(pixels[y * sw + x].r ==
                   ((x >= 12 && x < 12 + width && y >= 27 && y < 27 + height) ? client : border));
    unlock_sheet_manager();
}
static void reset_window(unsigned client_width = width, unsigned client_height = height)
{
    static uint64_t next_lifetime;
    source = {};
    source.width = client_width + 24; source.height = client_height + 47; source.buffer_generation = 1;
    const size_t bytes = size_t(source.width) * source.height * sizeof(SHEET_BUFFER);
    source.buffer = test_allocate(bytes);
    screen.start = &source;
    std::memset(source.buffer, 3, bytes);
    window = {};
    window.width = client_width; window.height = client_height; window.type = XWIN_NORMAL;
    window.lifetime_id = ++next_lifetime;
    window.w_sheet = &source; window.w_task = &main_task; window.ime_user_handle = window_id;
    manager.start = &window;
    live_window = {};
    live_window.WindowNodePtr = &window;
}

static WINDOW_HANDLE *xapi_get_window_handle(uint64_t token)
{
    return token == window_id && manager.start == &window ? &live_window : window_paint_resolve(token);
}
static SHEET *found_sheet_byid(SHEET_INFO *info, SHEET *sheet)
{
    return info->start == sheet ? sheet : nullptr;
}
#include <paint_target.inc>
static void draw_rect(SHEET_INFO *, SHEET *sheet, int x1, int y1, int x2, int y2, const SHEET_BUFFER &color)
{
    assert(!spin_depth);
    G2DSurfaceView target{};
    assert(g2d_view_init_packed(&target, sheet->buffer, sheet->width, sheet->height, G2D_RGBA8888,
                                G2D_ACCESS_WRITE) == G2D_OK);
    const G2DRect area{x1, y1, uint32_t(x2 - x1 + 1), uint32_t(y2 - y1 + 1)};
    assert(g2d_fill_rect(&target, &area, {color.r, color.g, color.b, color.a}) == G2D_OK);
}
static bool can_access_sheet_buffer(SHEET *sheet)
{
    assert(!spin_depth);
    return sheet && sheet->buffer;
}
#include <paint_legacy_line.inc>
#include <paint_fill.inc>

// Real glyph rasterization and overlay equivalence are checked by test_text_layout.
struct TTFFontFace;
using TTFTextComposite = bool (*)(SHEET *, int, int, int, int, SHEET_BUFFER *const *, unsigned, void *);
static bool ttf_text_draw(SHEET *sheet, const XTextRequest *request, const char *text, XTextMetrics *metrics,
                          const TTFFontFace *, TTFTextComposite composite = nullptr, void *context = nullptr,
                          unsigned layer_limit = 1)
{
    const unsigned count = std::strcmp(text, "H") == 0 ? 1U : 2U;
    assert(!spin_depth && (lifetime_depth == 1 || window_paint_is_handle(request->handle)));
    assert(count == 1 || std::strcmp(text, "H\rH") == 0);
    assert((request->flags & XTEXT_CLIP) && request->clip_x <= request->x && request->clip_y <= request->y);
    assert(request->x + 2 <= request->clip_x + request->clip_width);
    assert(request->y + 2 <= request->clip_y + request->clip_height);
    SHEET_BUFFER pixels[2][4] = {
        {{191, 74, 141, 113}, {}, {}, {191, 74, 141, 113}},
        {{191, 74, 141,  73}, {191, 74, 141, 91}, {}, {}},
    };
    SHEET_BUFFER *layers[]{pixels[0], pixels[1]};
    metrics->advance_x = metrics->ink_right = metrics->ink_bottom = 2;
    if (composite) return count <= layer_limit && composite(sheet, request->x, request->y, 2, 2, layers, count, context);

    G2DSurfaceView target_view{};
    assert(g2d_view_init_packed(&target_view, sheet->buffer, sheet->width, sheet->height,
                                G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    const G2DRect area{0, 0, 2, 2};
    for (unsigned i = 0; i < count; ++i)
    {
        G2DSurfaceView source_view{};
        assert(g2d_view_init_packed(&source_view, layers[i], 2, 2, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
        assert(g2d_composite(&target_view, request->x, request->y, &source_view, &area, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    }
    return true;
}
#include <paint_text_request.inc>

static void *get_sheet_buffer(SHEET_INFO *, SHEET *sheet) { return sheet->buffer; }
static bool xapi_checked_mul_size(size_t a, size_t b, size_t *result)
{
    if (b && a > SIZE_MAX / b) return false;
    *result = a * b;
    return true;
}
#define malloc test_allocate
#define free test_free
#include <paint_image.inc>
#undef malloc
#undef free

static std::vector<SHEET_BUFFER> decoded_picture;
static void (*during_decode)();

static char *xapi_build_gui_path(uint64_t path)
{
    if (!path) return nullptr;
    auto *copy = static_cast<char *>(test_allocate(10));
    std::memcpy(copy, "photo.png", 10);
    return copy;
}

static uint8_t *decode_picture_blend(char *path, int width, int height)
{
    assert(!lifetime_depth && !spin_depth && std::strcmp(path, "photo.png") == 0);
    assert(decoded_picture.size() == size_t(width) * height);
    const auto bytes = decoded_picture.size() * sizeof(SHEET_BUFFER);
    auto *pixels = static_cast<uint8_t *>(test_allocate(bytes));
    std::memcpy(pixels, decoded_picture.data(), bytes);
    if (during_decode)
    {
        auto callback = during_decode;
        during_decode = nullptr;
        callback();
    }
    return pixels;
}

#define free test_free
#include <paint_picture.inc>
#undef free

static int getXsize(SHEET_INFO *, SHEET *sheet) { return sheet->width; }
static int getYsize(SHEET_INFO *, SHEET *sheet) { return sheet->height; }
static void flush_task_dock() { assert(false); }
struct ReadTestTextInput
{
    SHEET *obj_sheet;
    ReadTestTextInput *next;
};
static ReadTestTextInput *first_text_input_box;
static unsigned input_redraws;
static void redraw_text_input_box(ReadTestTextInput *box, bool refresh)
{
    assert(!refresh && lifetime_depth);
    lock_sheet_manager();
    assert(!window_gpu_layer_locked(box->obj_sheet));
    unlock_sheet_manager();
    ++input_redraws;
}
#include <paint_input_refresh.inc>
#include <paint_refresh.inc>

static void gpu_fills(uint64_t token, unsigned count, uint32_t color)
{
    for (unsigned i = 0; i < count; ++i)
    {
        WindowPaintCall call(XAPI_DRAW_RECT_FILL, token);
        assert(call.valid);
        // Reversed and overflowing coordinates still use the production
        // clipping and inclusive XAPI endpoints before reaching the recorder.
        assert(do_xapi_DrawRect_fill(token, width + 5, height + 7, 0, 0, color));
    }
}

static WindowGpuLayer retained_layer()
{
    WindowGpuLayer layer{};
    lock_sheet_manager();
    assert(window_gpu_snapshot_locked(&source, &layer));
    unlock_sheet_manager();
    return layer;
}

static int64_t finish_device(uint64_t token)
{
    return window_paint_control(XPAINT_COMMIT, window_id, token, 0);
}

static void test_first_paint_patch(bool nvidia_uploads)
{
    reset_window();
    worker_context = false;
    pump_paint_worker = true;
    nvidia_paint_enabled = nvidia_uploads;
    live_paint_enabled = true;
    FakeDevice device;
    device.install_native();
    const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
    assert(g2d_register_display(&device, &display) == G2D_OK);
    constexpr G2DRect patch{18, 34, 28, 29};
    constexpr unsigned fills = 2 * G2D_MAX_COMMANDS + 13;

    auto token = begin();
    for (unsigned i = 0; i < fills; ++i)
        assert(do_xapi_DrawRect_fill(token, 0, 0, 20, height - 1, 0x3456789a));
    const G2DRect bitmap_area{1, 1, 6, 5};
    const G2DRect icon_area{2, 2, 5, 5};
    uint8_t bitmap_bytes[36 * 8]{};
    const G2DSurfaceDesc bitmap_desc{8, 8, 36, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    G2DSurfaceView bitmap{};
    assert(g2d_surface_wrap(&bitmap, &bitmap_desc, bitmap_bytes, sizeof(bitmap_bytes), G2D_ACCESS_READ_WRITE) == G2D_OK);
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x)
        {
            const G2DRect point{x, y, 1, 1};
            assert(g2d_fill_rect(&bitmap, &point, {uint8_t(6 + x * 9), uint8_t(13 + y * 5), 156, 128}) == G2D_OK);
        }
    WINDOW_HANDLE *drawing = window_paint_resolve_deferred(token);
    assert(window_paint_image(drawing->WindowNodePtr->w_sheet, 16, 33, bitmap, bitmap_area,
                              G2D_OP_BLIT, G2D_COPY_RGBA));
    assert(window_paint_image(drawing->WindowNodePtr->w_sheet, 35, 38, bitmap, bitmap_area,
                              G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER));
    assert(window_paint_image(drawing->WindowNodePtr->w_sheet, 31, 42, bitmap, icon_area,
                              G2D_OP_BLIT, G2D_COPY_RGBA));
    assert(!device.native_submits && !device.downloads);
    assert(do_xapi_RefreshPartWindow(token, patch.x, patch.y, patch.x + patch.width, patch.y + patch.height));
    // This live CPU update lands outside the private publication, after BeginPaint.
    static_cast<SHEET_BUFFER *>(source.buffer)[(patch.y - 1) * sw + patch.x] = {7, 8, 9, 10};
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    const unsigned publications = paint_publications;
    capture_paint = true;
    assert(!finish_device(token));
    capture_paint = false;
    assert(paint_publications == publications + 1);
    paint_publications = publications;
    assert(published_paint.partial && !published_paint.seeded && published_paint.device_commands == fills + 3);
    assert(refresh_session == 17 && refresh_token == uint64_t(token) && refresh_writes.count == 1);
    const G2DRect &damage = refresh_writes.regions[0];
    assert(damage.x == source.bx + patch.x && damage.y == source.by + patch.y &&
           damage.width == patch.width && damage.height == patch.height);
    assert(g2d_device_stats(&after) == G2D_OK);
    if (after.native_batches == before.native_batches)
        std::fprintf(stderr, "first partial Paint produced no native batch (nvidia_uploads=%d)\n", nvidia_uploads);
    assert(after.native_batches == before.native_batches + 3);
    WindowGpuLayer first = retained_layer();
    assert(first.x == patch.x && first.y == patch.y && first.source.x == 0 && first.source.y == 0 &&
           first.source.width == patch.width && first.source.height == patch.height &&
           first.preserve_alpha && first.recover_on_loss);
    assert(after.upload_bytes - before.upload_bytes == (patch.width * patch.height + 2 * 6 * 5 + 5 * 5) * 4 &&
           after.native_commands == before.native_commands + fills + 3 &&
           after.downloads == before.downloads);
    assert(after.uploads - before.uploads == (nvidia_uploads ? 3U : 4U));
    assert(g2d_present_surface(gfx_retained_image_surface(first.image)) == G2D_OK);
    std::vector<uint8_t> expected(patch.width * patch.height * 4, 3);
    G2DSurfaceView reference{};
    assert(g2d_view_init_packed(&reference, expected.data(), patch.width, patch.height, G2D_RGBA8888,
                                G2D_ACCESS_READ_WRITE) == G2D_OK);
    const G2DRect left{0, 0, 15, patch.height};
    assert(g2d_fill_rect(&reference, &left, {0x34, 0x56, 0x78, 0x9a}) == G2D_OK);
    assert(g2d_blit(&reference, -2, -1, &bitmap, &bitmap_area, G2D_COPY_RGBA, 0) == G2D_OK);
    assert(g2d_composite(&reference, 17, 4, &bitmap, &bitmap_area, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    assert(g2d_blit(&reference, 13, 8, &bitmap, &icon_area, G2D_COPY_RGBA, 0) == G2D_OK);
    assert(device.scanout == expected);
    for (uint32_t y = 0; y < patch.height; ++y)
        for (uint32_t x = 0; x < patch.width; ++x)
            assert(static_cast<SHEET_BUFFER *>(source.buffer)[(patch.y + y) * sw + patch.x + x].r == 3);

    // Shrinking removes the bottom and right of the crop without moving it.
    lock_sheet_manager();
    uint64_t previous = source.buffer_generation++;
    assert(!window_gpu_resize_locked(&source, previous, 25, 18, 12, 27));
    previous = source.buffer_generation++;
    assert(!window_gpu_resize_locked(&source, previous, width, height, 12, 27));
    unlock_sheet_manager();
    WindowGpuLayer clipped = retained_layer();
    assert(clipped.image == first.image && clipped.x == patch.x && clipped.y == patch.y &&
           clipped.source.width == 19 && clipped.source.height == 11);
    window_gpu_release_layer(&clipped);

    // The next paint uses the old crop at its true offset and brings in the
    // live CPU pixels around it. No readback is needed to make a full image.
    token = begin();
    assert(do_xapi_DrawRect_fill(token, 1, 2, 2, 3, 0x21436587));
    assert(!finish_device(token));
    WindowGpuLayer next = retained_layer();
    assert(next.x == 12 && next.y == 27 && next.source.width == width && next.source.height == height);
    assert(g2d_present_surface(gfx_retained_image_surface(next.image)) == G2D_OK);
    assert(!device.downloads);
    const auto *pixels = reinterpret_cast<const SHEET_BUFFER *>(device.scanout.data());
    assert(pixels[(patch.y - 1) * sw + patch.x].r == 7);
    for (uint32_t y = 0; y < patch.height; ++y)
        for (uint32_t x = 0; x < patch.width; ++x)
        {
            const auto &pixel = pixels[(patch.y + y) * sw + patch.x + x];
            const auto *painted = expected.data() + (y * patch.width + x) * 4;
            assert(x < 19 && y < 11 ? !memcmp(&pixel, painted, 4) : pixel.r == 3 && pixel.a == 3);
        }
    assert(pixels[29 * sw + 13].r == 0x21 && pixels[29 * sw + 13].a == 0x87);
    assert(pixels[27 * sw + 12].r == 3);

    // A private CPU read consumes the batch seed while the live window still
    // owns its full device image. A crop here would expose stale live pixels.
    token = begin();
    assert(window_paint_resolve(token));
    gpu_fills(token, 8, 0x11335577);
    assert(do_xapi_RefreshPartWindow(token, 28, 40, 32, 44));
    assert(!finish_device(token));
    lock_sheet_manager();
    assert(!window_gpu_layer_locked(&source));
    unlock_sheet_manager();
    pixels = static_cast<SHEET_BUFFER *>(source.buffer);
    assert(pixels[29 * sw + 13].r == 0x21 && pixels[40 * sw + 28].r == 0x11);

    window_gpu_release_layer(&next);
    window_gpu_release_layer(&first);
    window_paint_process_exit(&process);
    free_window_pixels();
    device.remove();
    assert(!outstanding && !live_allocations && !capture_bytes && !capture_count);
    live_paint_enabled = nvidia_paint_enabled = false;
    pump_paint_worker = false;
    worker_context = true;
    std::printf("PASS first partial Paint nvidia_uploads=%d pixels=%u commands=%u batches=3 "
                "cropped_upload=1 resize_overlap=1 mismatches=0\n", nvidia_uploads, patch.width * patch.height,
                fills + 3);
}

static void test_split_paint_with_retained_seed()
{
    worker_context = false;
    pump_paint_worker = true;
    nvidia_paint_enabled = true;
    for (const bool reject_tail : {false, true})
    {
        reset_window();
        FakeDevice device;
        device.install_native();
        const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
        assert(g2d_register_display(&device, &display) == G2D_OK);

        auto token = begin();
        gpu_fills(token, 8, 0x18394bce);
        assert(!finish_device(token));
        auto seed = retained_layer();
        auto *visible = gfx_retained_image_surface(seed.image);
        assert(g2d_present_surface(visible) == G2D_OK);
        const auto original = device.scanout;
        const auto submissions = device.native_submits;

        token = begin();
        gpu_fills(token, G2D_MAX_COMMANDS + 7, 0x02143182);
        assert(!window_paint_control(XPAINT_CANCEL, window_id, token, 0));
        assert(device.native_submits == submissions && device.downloads == 0);

        token = begin();
        // The seed copy and 127 fills occupy the first submission. The
        // following alpha blend reads the color written by that submission.
        for (unsigned i = 0; i < G2D_MAX_COMMANDS - 1; ++i)
            assert(do_xapi_DrawRect_fill(token, 7, 8, 12, 11, 0x456a87d0));
        uint32_t color = 0x914713de, copied_color = 0xc5715231;
        G2DSurfaceView source_view{};
        G2DSurfaceView copied_view{};
        const G2DRect pixel{0, 0, 1, 1};
        assert(g2d_view_init_packed(&source_view, &color, 1, 1, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
        assert(g2d_view_init_packed(&copied_view, &copied_color, 1, 1, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
        WINDOW_HANDLE *drawing = window_paint_resolve_deferred(token);
        assert(window_paint_image(drawing->WindowNodePtr->w_sheet, 21, 36, source_view, pixel,
                                  G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_SHEET));
        assert(window_paint_image(drawing->WindowNodePtr->w_sheet, 23, 37, copied_view, pixel,
                                  G2D_OP_BLIT, G2D_COPY_RGBA));
        for (unsigned i = 0; i < 3; ++i)
            assert(do_xapi_DrawRect_fill(token, 0, 0, 1, 2, 0x0044aa00));
        assert(do_xapi_RefreshPartWindow(token, 20, 36, 25, 40));
        assert(device.native_submits == submissions && device.downloads == 0);
        assert(g2d_present_surface(visible) == G2D_OK && device.scanout == original);

        auto expected = original;
        G2DSurfaceView reference{};
        const G2DRect clipped{20, 36, 5, 3};
        assert(g2d_view_init_packed(&reference, expected.data(), sw, sh, G2D_RGBA8888,
                                    G2D_ACCESS_READ_WRITE) == G2D_OK);
        assert(g2d_fill_rect(&reference, &clipped, {0x45, 0x6a, 0x87, 0xd0}) == G2D_OK);
        assert(g2d_composite(&reference, 21, 36, &source_view, &pixel, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(g2d_blit(&reference, 23, 37, &copied_view, &pixel, G2D_COPY_RGBA, 0) == G2D_OK);
        const unsigned uploads_before_paint = device.uploads;
        device.reject_legacy = reject_tail;
        const unsigned publications = paint_publications;
        capture_paint = true;
        assert(!finish_device(token));
        capture_paint = false;
        assert(paint_publications == publications + 1);
        if (reject_tail)
        {
            assert(device.native_submits == submissions + 1 && device.downloads == 1);
            assert(published_paint.device_commands == 0);
            lock_sheet_manager();
            assert(!window_gpu_layer_locked(&source));
            assert(!memcmp(source.buffer, expected.data(), expected.size()));
            unlock_sheet_manager();
        }
        else
        {
            assert(device.native_submits == submissions + 2 && device.downloads == 0);
            assert(device.uploads == uploads_before_paint + 1);
            assert(published_paint.device_commands == G2D_MAX_COMMANDS + 2 && published_paint.seeded &&
                   published_paint.partial && published_paint.fills == G2D_MAX_COMMANDS - 1 &&
                   published_paint.composites == 1 && published_paint.blits == 1);
            auto result = retained_layer();
            assert(g2d_present_surface(gfx_retained_image_surface(result.image)) == G2D_OK &&
                   device.scanout == expected);
            window_gpu_release_layer(&result);
        }
        assert(g2d_present_surface(visible) == G2D_OK && device.scanout == original);
        window_gpu_release_layer(&seed);
        window_paint_process_exit(&process);
        free_window_pixels();
        device.remove();
        assert(!outstanding && !live_allocations && !capture_bytes && !capture_count);
    }
    nvidia_paint_enabled = false;
    pump_paint_worker = false;
    worker_context = true;
    puts("PASS split resident paint: clipped blend ordering, cancellation and exact replay after late rejection");
}

static void test_full_paint_initialization()
{
    constexpr unsigned w = 193, h = 97;
    const G2DRect full{0, 0, w, h};
    live_paint_enabled = pump_paint_worker = true;
    worker_context = false;
    for (const bool reject_tail : {false, true})
    {
        reset_window(w, h);
        FakeDevice device;
        device.install_native();
        {
            WindowLifetimeGuard lifetime;
            assert(do_xapi_DrawRect_fill(window_id, 0, 0, w - 1, h - 1, 0x14bc56e1));
        }
        auto original = retained_layer();
        assert(original.image && original.source.width == w && original.source.x == 0);
        const auto before = device.native_submits;
        const auto token = begin(window_id, w, h);
        assert(token > 0);
        assert(do_xapi_DrawRect_fill(token, 0, 0, w - 1, h - 1, 0x713758e5));
        for (unsigned i = 0; i < G2D_MAX_COMMANDS + 1; ++i)
            assert(do_xapi_DrawRect_fill(token, i, 5, i, 5, 0x65237dff));
        SHEET_BUFFER source_pixel{140, 21, 196, 119};
        G2DSurfaceView foreground{};
        const G2DRect pixel{0, 0, 1, 1};
        assert(g2d_view_init_packed(&foreground, &source_pixel, 1, 1, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
        auto *drawing = window_paint_resolve_deferred(token);
        assert(window_paint_image(drawing->WindowNodePtr->w_sheet, 30, 42, foreground, pixel,
                                  G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_SHEET));
        assert(do_xapi_RefreshPartWindow(token, 12, 27, 12 + w, 27 + h));
        assert(device.native_submits == before && !device.downloads);
        const unsigned publications = paint_publications;
        device.reject_legacy = reject_tail;
        capture_paint = true;
        assert(!finish_device(token));
        capture_paint = false;
        assert(paint_publications == publications + 1);
        if (reject_tail)
        {
            assert(device.native_submits == before + 1 && device.downloads > 0);
            assert(published_paint.device_commands == 0);
            lock_sheet_manager();
            assert(!window_gpu_layer_locked(&source));
            unlock_sheet_manager();
        }
        else
        {
            assert(device.native_submits == before + 2 && !device.downloads);
            assert(published_paint.submissions == 2 && published_paint.overwritten_pixels == w * h &&
                   published_paint.initialized_pixels == (w + 24) * (h + 47) - w * h && !published_paint.seeded);
        }
        std::vector<SHEET_BUFFER> expected(w * h), received(w * h);
        G2DSurfaceView reference{};
        assert(g2d_view_init_packed(&reference, expected.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
        assert(g2d_fill_rect(&reference, &full, {113, 55, 88, 229}) == G2D_OK);
        const G2DRect marks{0, 5, G2D_MAX_COMMANDS + 1, 1};
        assert(g2d_fill_rect(&reference, &marks, {101, 35, 125, 255}) == G2D_OK);
        assert(g2d_composite(&reference, 18, 15, &foreground, &pixel, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(received.data()));
        assert(!std::memcmp(received.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)));
        window_gpu_release_layer(&original);
        window_paint_process_exit(&process);
        free_window_pixels();
        device.remove();
        assert(!outstanding && !live_allocations && !capture_bytes && !capture_count);
    }
    live_paint_enabled = pump_paint_worker = false;
    worker_context = true;
    puts("PASS full product Paint skips overwritten pixels, crosses device submissions and recovers late rejection");
}

static void test_partial_paint_rotates_retired_surfaces()
{
    constexpr unsigned w = 193, h = 97;
    const G2DRect full{0, 0, w, h}, first_patch{5, 7, 17, 9}, second_patch{15, 12, 11, 5};
    live_paint_enabled = pump_paint_worker = true;
    worker_context = false;
    enum class Case { Repair, ReaderPinned, LateFailure };
    for (Case test : {Case::Repair, Case::ReaderPinned, Case::LateFailure})
    {
        reset_window(w, h);
        FakeDevice device;
        device.install_native();
        const auto draw = [](uint64_t surface, const G2DRect &area, uint32_t color) {
            assert(do_xapi_DrawRect_fill(surface, area.x, area.y, area.x + area.width - 1, area.y + area.height - 1,
                                        color));
        };
        auto token = begin(window_id, w, h);
        draw(token, full, 0x314f73b7);
        assert(!finish_device(token));
        auto original = retained_layer();
        auto *original_surface = gfx_retained_image_surface(original.image);

        token = begin(window_id, w, h);
        draw(token, first_patch, 0x915543a3);
        assert(!finish_device(token) && paint_spare_count == 1);
        if (test != Case::ReaderPinned) window_gpu_release_layer(&original);
        auto front = retained_layer();
        auto *front_surface = gfx_retained_image_surface(front.image);
        assert(front_surface != original_surface);
        const auto before = device.native_submits;

        token = begin(window_id, w, h);
        draw(token, second_patch, 0x278ac3e1);
        SHEET_BUFFER ink{223, 49, 117, 165};
        const G2DRect pixel{0, 0, 1, 1};
        G2DSurfaceView source_view{};
        assert(g2d_view_init_packed(&source_view, &ink, 1, 1, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
        if (test == Case::LateFailure)
        {
            // Repair and fills retire in the first submission, before the
            // driver rejects the blend in the second. The old front survives.
            for (unsigned i = 1; i < G2D_MAX_COMMANDS - 1; ++i)
                draw(token, second_patch, 0x278ac3e1);
            WINDOW_HANDLE *drawing = window_paint_resolve_deferred(token);
            assert(window_paint_image(drawing->WindowNodePtr->w_sheet, 27, 39, source_view, pixel,
                                      G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_SHEET));
            device.reject_legacy = true;
        }
        capture_paint = true;
        assert(!finish_device(token));
        capture_paint = false;
        if (test == Case::LateFailure)
        {
            assert(device.native_submits == before + 1 && device.downloads > 0);
            assert(published_paint.device_commands == 0 && paint_spare_count == 0 && paint_spare_bytes == 0);
        }
        else
        {
            assert(device.native_submits == before + 1 && device.downloads == 0 && paint_spare_count == 1);
            const bool repaired = test == Case::Repair;
            assert(published_paint.reused == repaired && published_paint.device_commands == 2);
            assert(published_paint.seed_pixels == (repaired ? 17 * 9 : (w + 24) * (h + 47)));
            auto current = retained_layer();
            assert((gfx_retained_image_surface(current.image) == original_surface) == repaired);
            window_gpu_release_layer(&current);
        }

        std::vector<SHEET_BUFFER> expected(w * h), received(w * h);
        G2DSurfaceView reference{};
        assert(g2d_view_init_packed(&reference, expected.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
        assert(g2d_fill_rect(&reference, &full, {49, 79, 115, 183}) == G2D_OK);
        assert(g2d_fill_rect(&reference, &first_patch, {145, 85, 67, 163}) == G2D_OK);
        assert(g2d_fill_rect(&reference, &second_patch, {39, 138, 195, 225}) == G2D_OK);
        if (test == Case::LateFailure)
            assert(g2d_composite(&reference, 15, 12, &source_view, &pixel, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(received.data()));
        assert(!std::memcmp(received.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)));

        window_gpu_release_layer(&front);
        window_gpu_release_layer(&original);
        {
            WindowLifetimeGuard lifetime;
            window_paint_forget_window(&window);
        }
        free_window_pixels();
        device.remove();
        assert(!paint_spare_count && !paint_spare_bytes && !outstanding && !capture_bytes && !capture_count);
    }
    live_paint_enabled = pump_paint_worker = false;
    worker_context = true;
    puts("PASS product partial Paint reuse, snapshot pin exclusion, exact late-failure replay and close cleanup");
}

static void test_separated_paint_damage(bool desktop)
{
    const unsigned w = desktop ? 640U : 480U, h = desktop ? 480U : 280U;
    reset_window(w, h);
    if (desktop)
    {
        window.type = XWIN_DESKTOP;
        source.width = w;
        source.height = h;
    }
    const int client_x = desktop ? 0 : 12, client_y = desktop ? 0 : 27;
    source.bx = 5;
    source.by = -3;
    live_paint_enabled = pump_paint_worker = true;
    worker_context = false;
    FakeDevice device;
    device.install_native();
    const auto draw = [](uint64_t token, const G2DRect &rect, uint32_t color) {
        assert(do_xapi_DrawRect_fill(token, rect.x, rect.y, rect.x + rect.width - 1, rect.y + rect.height - 1, color));
    };
    const G2DRect full{0, 0, w, h};
    const G2DRect left = desktop ? G2DRect{8, 11, 13, 9} : G2DRect{48, 168, 20, 11};
    const G2DRect right = desktop ? G2DRect{560, 410, 15, 7} : G2DRect{376, 224, 16, 12};
    const auto bounding = g2d_damage_bounds(left, right);
    const uint64_t repair_pixels = g2d_damage_pixels(left) + g2d_damage_pixels(right);
    auto token = begin(window_id, w, h);
    draw(token, full, 0x203040ff);
    assert(finish_device(token) == 0);
    auto initial = retained_layer();
    auto *initial_surface = gfx_retained_image_surface(initial.image);
    window_gpu_release_layer(&initial);

    token = begin(window_id, w, h);
    draw(token, desktop ? G2DRect{4, 7, 17, 13} : left, 0x905543ff);
    draw(token, right, 0x1e96caff);
    if (desktop)
    {
        draw(token, {600, 20, 3, 2}, 0xffffffff); // Fully outside the explicit publication.
        const auto refresh = [&](const G2DRect &rect) {
            assert(do_xapi_RefreshPartWindow(token, rect.x, rect.y, rect.x + rect.width, rect.y + rect.height));
        };
        refresh(left);
        refresh(right);
    }
    const auto refresh_before = refreshes;
    refresh_writes = {};
    capture_paint = true;
    assert(finish_device(token) == 0);
    capture_paint = false;
    assert(published_paint.writes.count == 2 &&
           published_paint.seed_pixels == uint64_t(source.width) * source.height && paint_spare_count == 1);
    assert(refresh_writes.count == 2 && refreshes == refresh_before + 1);
    assert(refresh_session == 17 && refresh_token == uint64_t(token));
    assert(refresh_writes.regions[0].x == left.x + 5 + client_x && refresh_writes.regions[0].y == left.y - 3 + client_y &&
           g2d_damage_pixels(refresh_writes.regions[0]) == g2d_damage_pixels(left));
    assert(refresh_writes.regions[1].x == right.x + 5 + client_x && refresh_writes.regions[1].y == right.y - 3 + client_y &&
           g2d_damage_pixels(refresh_writes.regions[1]) == g2d_damage_pixels(right));

    token = begin(window_id, w, h);
    const SHEET_BUFFER ink{199, 76, 51, 165};
    const XPaintBitmap blend{sizeof(blend), 0, left.x, left.y, 1, 1, uint64_t(&ink)};
    assert(window_paint_control(XPAINT_BITMAP_OVER, window_id, token, uint64_t(&blend)) == 0);
    const auto downloads = device.downloads, submissions = device.native_submits;
    capture_paint = true;
    assert(finish_device(token) == 0);
    capture_paint = false;
    assert(published_paint.reused && published_paint.seed_pixels == repair_pixels &&
           published_paint.writes.count == 1 && published_paint.device_commands == 3 &&
           device.native_submits == submissions + 1 && device.downloads == downloads);
    auto current = retained_layer();
    assert(gfx_retained_image_surface(current.image) == initial_surface);
    window_gpu_release_layer(&current);

    std::vector<SHEET_BUFFER> expected(w * h), received(w * h);
    G2DSurfaceView reference{}, mask{};
    assert(g2d_view_init_packed(&reference, expected.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_view_init_packed(&mask, const_cast<SHEET_BUFFER *>(&ink), 1, 1, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    assert(g2d_fill_rect(&reference, &full, {32, 48, 64, 255}) == G2D_OK);
    assert(g2d_fill_rect(&reference, &left, {144, 85, 67, 255}) == G2D_OK);
    assert(g2d_fill_rect(&reference, &right, {30, 150, 202, 255}) == G2D_OK);
    const G2DRect pixel{0, 0, 1, 1};
    assert(g2d_composite(&reference, left.x, left.y, &mask, &pixel, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(received.data()));
    assert(std::memcmp(received.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)) == 0);
    window_paint_forget_window(&window);
    free_window_pixels();
    device.remove();
    assert(!paint_spare_count && !paint_spare_bytes && !outstanding && !live_allocations);
    live_paint_enabled = pump_paint_worker = false;
    worker_context = true;
    printf("PASS %s sparse Paint: queued=2 bounds_pixels=%llu repair_pixels=%llu no_downloads exact_pixels=%u\n",
           desktop ? "desktop" : "normal-window", (unsigned long long)g2d_damage_pixels(bounding),
           (unsigned long long)repair_pixels, w * h);
}

static void test_desktop_paint_checkpoint()
{
    constexpr unsigned w = 193, h = 97;
    reset_window(w, h);
    live_paint_enabled = pump_paint_worker = true;
    worker_context = false;
    FakeDevice device;
    device.install_native();

    const auto save = [](uint64_t token) {
        return window_paint_control(XPAINT_SAVE_CHECKPOINT, window_id, token, 0);
    };
    const auto restore = [](uint64_t token, const XPaintCheckpointRect &rect) {
        return window_paint_control(XPAINT_RESTORE_CHECKPOINT, window_id, token, uint64_t(&rect));
    };
    const XPaintCheckpointRect cell{13, 8, 9, 5};
    auto token = begin(window_id, w, h);
    assert(restore(token, cell) == -ENODATA);
    assert(do_xapi_DrawRect_fill(token, 0, 0, w - 1, h - 1, 0x203040ff));
    assert(save(token) == 0 && save(token) == -EBUSY);
    assert(restore(token, cell) == -ENODATA); // Save is private until a full commit.
    assert(do_xapi_DrawRect_fill(token, 13, 8, 21, 12, 0xf0f0f0ff));
    assert(finish_device(token) == 0);
    assert(checkpoint_bytes[PAINT_CHECKPOINT_SCENE] == size_t(source.width) * source.height * sizeof(SHEET_BUFFER));

    token = begin(window_id, w, h);
    assert(do_xapi_DrawRect_fill(token, 0, 0, w - 1, h - 1, 0x01fe02ff));
    assert(save(token) == 0 && finish(token, false) == 0);
    assert(checkpoint_bytes[PAINT_CHECKPOINT_SCENE] == size_t(source.width) * source.height * sizeof(SHEET_BUFFER));

    token = begin(window_id, w, h);
    assert(restore(token, {-1, 8, 9, 5}) == -ERANGE);
    assert(restore(token, {13, 8, w, 5}) == -ERANGE);
    assert(restore(token, cell) == 0);
    SHEET_BUFFER pixel{213, 78, 57, 96};
    const XPaintBitmap blend{sizeof(blend), 0, cell.x + 1, cell.y + 1, 1, 1, uint64_t(&pixel)};
    assert(window_paint_control(XPAINT_BITMAP_OVER, window_id, token, uint64_t(&blend)) == 0);
    pixel = {}; // The queued compositor owns its input snapshot.
    const auto before = device.downloads;
    capture_paint = true;
    assert(finish_device(token) == 0);
    capture_paint = false;
    assert(published_paint.checkpoint_blits == 1 && published_paint.composites == 1 &&
           published_paint.partial && device.downloads == before);
    assert(!window_gpu_materialize_sheet(&source));
    const auto *pixels = static_cast<const SHEET_BUFFER *>(source.buffer);
    const size_t offset = size_t(cell.y + 27) * source.width + cell.x + 12;
    assert(pixels[offset].r == 32 && pixels[offset].g == 48 && pixels[offset].b == 64 && pixels[offset].a == 255);
    const auto &blended = pixels[offset + source.width + 1];
    assert(blended.r == (213 * 96 + 32 * 159 + 127) / 255 &&
           blended.g == (78 * 96 + 48 * 159 + 127) / 255 &&
           blended.b == (57 * 96 + 64 * 159 + 127) / 255 && blended.a == 255);

    token = begin(window_id, w, h);
    assert(save(token) == 0);
    assert(restore(token, cell) == 0 && finish_device(token) == -EINVAL); // A partial commit keeps the old snapshot.
    assert(checkpoint_bytes[PAINT_CHECKPOINT_SCENE] == size_t(source.width) * source.height * sizeof(SHEET_BUFFER));
    window_paint_forget_window(&window);
    free_window_pixels();
    device.remove();
    assert(!checkpoint_bytes[PAINT_CHECKPOINT_SCENE] && !outstanding);
    live_paint_enabled = pump_paint_worker = false;
    worker_context = true;
    puts("PASS desktop checkpoint transaction: canceled or partial saves, clipped restore, copied source-over, no download");
}

static void test_desktop_wallpaper_checkpoint()
{
    constexpr unsigned w = 193, h = 97;
    reset_window(w, h);
    live_paint_enabled = pump_paint_worker = true;
    worker_context = false;
    FakeDevice device;
    device.install_native();

    const auto save = [](uint64_t token, uint32_t operation) {
        return window_paint_control(operation, window_id, token, 0);
    };
    const auto restore = [](uint64_t token, uint32_t operation, const XPaintCheckpointRect &rect) {
        return window_paint_control(operation, window_id, token, uint64_t(&rect));
    };
    auto token = begin(window_id, w, h);
    assert(save(token, XPAINT_SAVE_WALLPAPER) == -EOPNOTSUPP); // Reserved for the desktop.
    assert(finish(token, false) == 0);
    window_paint_forget_window(&window);
    window.type = XWIN_DESKTOP;
    source.width = w;
    source.height = h;
    token = begin(window_id, w, h);
    assert(save(token, XPAINT_SAVE_WALLPAPER) == -EOPNOTSUPP); // Copy-alpha mode unavailable.
    assert(finish(token, false) == 0);
    device.remove();
    device.install_native(false, false, G2D_CAP_PEEK_MASK);

    const XPaintCheckpointRect icon{4, 6, 4, 3}, selected{10, 11, 6, 7}, raw{20, 11, 5, 5};
    const auto fill_area = [](uint64_t paint, const XPaintCheckpointRect &rect, uint32_t color) {
        assert(do_xapi_DrawRect_fill(paint, rect.x, rect.y, rect.x + rect.width - 1, rect.y + rect.height - 1, color));
    };
    const XPaintCheckpointRect full{0, 0, w, h};
    token = begin(window_id, w, h);
    assert(restore(token, XPAINT_RESTORE_WALLPAPER, raw) == -ENODATA);
    fill_area(token, full, 0x20304061);
    assert(save(token, XPAINT_SAVE_WALLPAPER) == 0);
    fill_area(token, icon, 0xb09070ff);
    assert(save(token, XPAINT_SAVE_CHECKPOINT) == 0);
    assert(restore(token, XPAINT_RESTORE_OPAQUE_WALLPAPER, selected) == 0); // Current private wallpaper.
    assert(finish_device(token) == 0);
    const uint64_t bytes = w * h * sizeof(SHEET_BUFFER);
    assert(checkpoint_bytes[PAINT_CHECKPOINT_SCENE] == bytes && checkpoint_bytes[PAINT_CHECKPOINT_WALLPAPER] == bytes);

    // A canceled wallpaper change cannot change either committed source.
    token = begin(window_id, w, h);
    fill_area(token, full, 0xc01020ff);
    assert(save(token, XPAINT_SAVE_WALLPAPER) == 0 && save(token, XPAINT_SAVE_CHECKPOINT) == 0);
    assert(finish(token, false) == 0);
    assert(checkpoint_bytes[PAINT_CHECKPOINT_SCENE] == bytes && checkpoint_bytes[PAINT_CHECKPOINT_WALLPAPER] == bytes);

    token = begin(window_id, w, h);
    assert(restore(token, XPAINT_RESTORE_CHECKPOINT, icon) == 0);
    assert(restore(token, XPAINT_RESTORE_WALLPAPER, raw) == 0);
    assert(restore(token, XPAINT_RESTORE_OPAQUE_WALLPAPER, selected) == 0);
    const SHEET_BUFFER ink{213, 78, 57, 96};
    const XPaintBitmap blend{sizeof(blend), 0, selected.x, selected.y, 1, 1, uint64_t(&ink)};
    assert(window_paint_control(XPAINT_BITMAP_OVER, window_id, token, uint64_t(&blend)) == 0);
    const auto before = device.downloads;
    capture_paint = true;
    assert(finish_device(token) == 0);
    capture_paint = false;
    assert(published_paint.checkpoint_blits == 1 && published_paint.wallpaper_blits == 2 &&
           published_paint.opaque_wallpaper_blits == 1 && published_paint.composites == 1);
    assert(published_paint.partial && device.downloads == before);
    assert(!window_gpu_materialize_sheet(&source));
    const auto *pixels = static_cast<const SHEET_BUFFER *>(source.buffer);
    auto sample = [&](const XPaintCheckpointRect &rect) { return pixels[rect.y * w + rect.x]; };
    assert(sample(icon).r == 0xb0 && sample(icon).a == 255);
    assert(sample(raw).r == 0x20 && sample(raw).a == 0x61);
    const auto tinted = sample(selected);
    assert(tinted.r == (213 * 96 + 32 * 159 + 127) / 255 &&
           tinted.g == (78 * 96 + 48 * 159 + 127) / 255 &&
           tinted.b == (57 * 96 + 64 * 159 + 127) / 255 && tinted.a == 255);

    // A requested CPU barrier can materialize both immutable sources.
    token = begin(window_id, w, h);
    assert(restore(token, XPAINT_RESTORE_CHECKPOINT, icon) == 0);
    assert(restore(token, XPAINT_RESTORE_WALLPAPER, selected) == 0);
    const unsigned downloads = device.downloads;
    assert(window_paint_resolve(token) && device.downloads == downloads + 2);
    assert(finish_device(token) == 0);
    assert(sample(icon).r == 0xb0 && sample(selected).a == 0x61);
    window_paint_forget_window(&window);
    free_window_pixels();
    device.remove();
    assert(!checkpoint_bytes[PAINT_CHECKPOINT_SCENE] && !checkpoint_bytes[PAINT_CHECKPOINT_WALLPAPER] &&
           !outstanding);
    live_paint_enabled = pump_paint_worker = false;
    worker_context = true;
    puts("PASS wallpaper and scene transactions: distinct committed layers, cancellation, exact tint and CPU barrier");
}

static void test_desktop_bitmap_reuse()
{
    constexpr unsigned w = 193, h = 97;
    reset_window(w, h);
    window.type = XWIN_DESKTOP;
    source.width = w;
    source.height = h;
    live_paint_enabled = nvidia_paint_enabled = pump_paint_worker = true;
    worker_context = false;
    FakeDevice device;
    device.install_native();

    const G2DRect full{0, 0, w, h}, area{0, 0, 2, 2};
    const G2DColor base{32, 48, 64, 255};
    auto token = begin(window_id, w, h);
    assert(do_xapi_DrawRect_fill(token, 0, 0, w - 1, h - 1, 0x203040ff) && finish_device(token) == 0);
    std::vector<SHEET_BUFFER> expected(w * h);
    G2DSurfaceView reference{};
    assert(g2d_view_init_packed(&reference, expected.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_fill_rect(&reference, &full, base) == G2D_OK);

    decoded_picture = {{91, 129, 14, 194}, {19, 143, 141, 51}, {35, 89, 191, 0}, {14, 67, 96, 255}};
    SHEET_BUFFER tint[] = {{213, 78, 57, 96}, {58, 141, 232, 51}, {159, 210, 255, 255}, {58, 141, 232, 22}};
    G2DSurfaceView png{}, mask{};
    assert(g2d_view_init_packed(&png, decoded_picture.data(), 2, 2, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    assert(g2d_view_init_packed(&mask, tint, 2, 2, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    for (unsigned i = 0; i < 4; ++i)
    {
        const int x = 8 + int(i) * 8, y = 15;
        token = begin(window_id, w, h);
        if (i == 2) tint[0].b = 177; // Same address and layout with different pixels.
        const XPaintBitmap input{sizeof(input), 0, x, y, 2, 2, uint64_t(tint)};
        G2DDeviceStats before{}, after{};
        assert(g2d_device_stats(&before) == G2D_OK);
        assert(window_paint_control(XPAINT_BITMAP_OVER, window_id, token, uint64_t(&input)) == 0);
        do_xapi_DrawPNG(token, x + 3, y, 2, 2, 1);
        assert(g2d_composite(&reference, x, y, &mask, &area, G2D_BLEND_SOURCE_OVER) == G2D_OK);
        assert(g2d_composite(&reference, x + 3, y, &png, &area, G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);
        const auto saved = tint[0];
        tint[0] = {}; // Mutation after the syscall cannot affect the private frame.
        assert(finish_device(token) == 0);
        tint[0] = saved;
        assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
               after.download_bytes == before.download_bytes);
        const size_t uploads = i == 0 ? 2 * sizeof(tint) : i == 2 ? sizeof(tint) : 0;
        assert(after.upload_bytes == before.upload_bytes + uploads);
    }
    assert(!window_gpu_materialize_sheet(&source));
    assert(std::memcmp(expected.data(), source.buffer, expected.size() * sizeof(SHEET_BUFFER)) == 0);
    window_paint_forget_window(&window);
    free_window_pixels();
    device.remove();
    assert(outstanding == 0 && live_allocations == 0);
    live_paint_enabled = nvidia_paint_enabled = pump_paint_worker = false;
    worker_context = true;
    puts("PASS desktop XAPI bitmap reuse: exact icon and tint, no warm uploads, new pixels replace the old snapshot");
}

static void test_paint_spare_budget()
{
    // Four 1080p framed windows exceed the shared limit. Each can use the
    // spare pool on its own, and the oldest retires first.
    constexpr uint32_t w = 1944, h = 1127;
    const G2DSurfaceDesc desc{w, h, w * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    SHEET sheets[4]{};
    WindowLifetimeGuard lifetime;
    for (unsigned i = 0; i < 4; ++i)
    {
        G2DSurface *surface{};
        GfxRetainedImage *image{};
        assert(g2d_surface_create_device_target(&desc, &surface) == G2D_OK);
        assert(gfx_retained_image_from_surface(surface, &image) == G2D_OK);
        g2d_surface_release(surface);
        assert(remember_paint_spare({&sheets[i], i + 1, 42, image, {{{0, 0, 8, 8}}, 1}, 0}));
    }
    const uint64_t generation = 42, obsolete = 41;
    assert(paint_spare_count == 3 && paint_spare_bytes == 3 * w * h * 4);
    assert(!take_paint_spare(&sheets[0]).image && !take_paint_spare(&sheets[1], 2, &obsolete).image &&
           !take_paint_spare(&sheets[1], 1, &generation).image);
    for (unsigned i = 1; i < 4; ++i)
    {
        auto spare = take_paint_spare(&sheets[i], i + 1, &generation);
        assert(spare.image);
        gfx_retained_image_release(spare.image);
    }
    assert(!paint_spare_count && !paint_spare_bytes && !outstanding && !capture_bytes && !capture_count);
    puts("PASS shared Paint spare budget admits framed 1080p, evicts oldest and matches window generations");
}

static void test_retained_snapshot_boundaries()
{
    worker_context = false;
    pump_paint_worker = true;
    for (bool framed : {true, false})
    {
        reset_window();
        if (!framed)
        {
            window.width = sw;
            window.height = sh;
            window.type = XWIN_DOCK;
        }
        const unsigned left = framed ? 12 : 0, top = framed ? 27 : 0;
        const unsigned client_width = window.width, client_height = window.height;
        const size_t client_bytes = size_t(client_width) * client_height * 4;
        const size_t frame_bytes = size_t(sw) * sh * 4 - client_bytes;
        FakeDevice device;
        device.install_native();
        const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
        assert(g2d_register_display(&device, &display) == G2D_OK);
        for (unsigned frame = 0; frame < 3; ++frame)
        {
            snapshot_source = static_cast<const uint8_t *>(source.buffer);
            snapshot_stride = sw * 4;
            snapshot_left = left; snapshot_top = top;
            snapshot_width = client_width; snapshot_height = client_height;
            snapshot_client_bytes = snapshot_total_bytes = 0;
            const int64_t token = begin(window_id, client_width, client_height);
            snapshot_source = nullptr;
            assert(token > 0);
            assert(snapshot_client_bytes == (frame ? 0 : client_bytes));
            assert(snapshot_total_bytes == (frame ? frame_bytes : size_t(sw) * sh * 4));
            for (unsigned repeat = 0; repeat < 8; ++repeat)
                assert(do_xapi_DrawRect_fill(token, 0, 0, client_width - 1, client_height - 1, 0x27456381 + frame));
            device.fail_download = true;
            assert(!finish_device(token));
            device.fail_download = false;
        }

        // A CPU consumer must replace every stale private client byte from the
        // authoritative seed before exposing the target, while preserving its
        // separately snapshotted frame. New queued drawing still comes last.
        const int64_t token = begin(window_id, client_width, client_height);
        WINDOW_HANDLE *drawing = window_paint_resolve_deferred(token);
        assert(drawing);
        auto *private_pixels = static_cast<SHEET_BUFFER *>(drawing->WindowNodePtr->w_sheet->buffer);
        for (unsigned y = 0; y < client_height; ++y)
            std::memset(private_pixels + (top + y) * sw + left, 0xee, client_width * 4);
        assert(do_xapi_DrawRect_fill(token, 1, 1, 2, 2, 0xaabbccdd));
        assert(window_paint_resolve(token));
        for (unsigned y = 0; y < sh; ++y)
            for (unsigned x = 0; x < sw; ++x)
            {
                const bool client = x >= left && x < left + client_width && y >= top && y < top + client_height;
                const bool changed = client && x >= left + 1 && x <= left + 2 && y >= top + 1 && y <= top + 2;
                const auto &pixel = private_pixels[y * sw + x];
                const SHEET_BUFFER expected = changed ? SHEET_BUFFER{0xaa, 0xbb, 0xcc, 0xdd}
                                                     : client ? SHEET_BUFFER{0x27, 0x45, 0x63, 0x83}
                                                              : SHEET_BUFFER{3, 3, 3, 3};
                assert(std::memcmp(&pixel, &expected, sizeof(expected)) == 0);
            }
        assert(device.downloads == 1);
        assert(!finish(token, false));
        window_paint_process_exit(&process);
        free_window_pixels();
        device.remove();
        assert(!outstanding && !live_allocations && !capture_bytes && !capture_count);
    }
    pump_paint_worker = false;
    worker_context = true;
    puts("PASS retained BeginPaint: zero CPU client snapshot bytes, exact frame copies and CPU barriers");
}

static void test_resident_transactions()
{
    // Readback is a task-side external request. Model the executor running
    // when this task sleeps; never impersonate that worker at the API entry.
    worker_context = false;
    pump_paint_worker = true;
    reset_window();
    FakeDevice device;
    device.install_native();
    const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
    assert(g2d_register_display(&device, &display) == G2D_OK);
    device.fail_download = true;
    WindowGpuLayer frames[4]{};
    G2DQueueStats before{}, after{};
    assert(g2d_queue_stats(&before) == G2D_OK);
    capture_paint = true;
    for (unsigned frame = 0; frame < 4; ++frame)
    {
        const int64_t token = begin();
        const unsigned uploads = device.uploads;
        gpu_fills(token, 8, 0x11223340 + frame);
        const unsigned submits = device.native_submits;
        // Execute both real XAPI refresh entries. They publish metadata only;
        // flushing here would turn EndPaint into a CPU checkpoint silently.
        assert(do_xapi_RefreshWindow(token));
        assert(do_xapi_RefreshPartWindow(token, 12, 27, 12 + width, 27 + height));
        assert(device.native_submits == submits && device.uploads == uploads && !device.downloads);
        if (frame == 0 || frame == 2)
        {
            PaintAdmissionCompetitor competitor;
            release_competitor_on_sleep = &competitor;
            assert(finish_device(token) == 0);
            assert(!release_competitor_on_sleep);
        }
        else assert(finish_device(token) == 0);
        assert(paint_publications == frame + 1 && published_paint.fills == 8);
        assert(published_paint.seeded == (frame > 0) && !published_paint.partial);
        assert(published_paint.device_commands == 8U + (frame > 0));
        frames[frame] = retained_layer();
        assert(frames[frame].preserve_alpha && frames[frame].source.x == 12 && frames[frame].source.y == 27);
        assert(!device.downloads && device.uploads == uploads + (frame ? 0 : 1));
        // A published frame remains immutable even while later transactions
        // are prepared and committed. Present both old and current surfaces.
        for (unsigned old = 0; old <= frame; ++old)
        {
            assert(g2d_present_surface(gfx_retained_image_surface(frames[old].image)) == G2D_OK);
            const auto *pixels = reinterpret_cast<const SHEET_BUFFER *>(device.scanout.data());
            assert(pixels[27 * sw + 12].r == 0x11 && pixels[27 * sw + 12].a == 0x40 + old);
            assert(pixels[0].r == 3 && pixels[0].a == 3);
        }
        assert_pixels(3, 3); // The live CPU seed deliberately stays stale.
    }
    assert(g2d_queue_stats(&after) == G2D_OK && after.cpu_commands == before.cpu_commands);
    assert(after.device_commands - before.device_commands == 8 * 4 + 3);
    for (auto &frame : frames) window_gpu_release_layer(&frame);

    // A full FIFO cannot make EndPaint wait forever. No commands have been
    // accepted at this deadline, so the same recording remains retryable.
    {
        const int64_t token = begin();
        gpu_fills(token, 8, 0xaabbccdd);
        PaintState *state = acquire_surface(token);
        assert(state);
        G2DSurface *completed = nullptr;
        const unsigned uploads = device.uploads;
        unsigned completed_noops = 0;
        {
            PaintAdmissionCompetitor competitor;
            for (unsigned i = 1; i < G2D_MAX_QUEUED_BATCHES; ++i)
            {
                G2DFence *queued = nullptr;
                assert(g2d_submit_external([](void *) { return G2D_OK; }, &completed_noops,
                                           [](void *p) { ++*static_cast<unsigned *>(p); }, &queued) == G2D_OK);
                g2d_fence_release(queued);
            }
            const uint64_t started = gpu_now_ns();
            assert(paint_batch_complete_device(state->fill_batch, paint_view(state), &completed) == G2D_BUSY);
            assert(!completed && gpu_now_ns() - started == G2D_DEVICE_TIMEOUT_NS);
            assert(!device.downloads && device.uploads == uploads);
        }
        worker_context = true;
        for (unsigned i = 1; i < G2D_MAX_QUEUED_BATCHES; ++i) assert(g2d_service() == G2D_PENDING);
        worker_context = false;
        assert(completed_noops == G2D_MAX_QUEUED_BATCHES - 1);
        assert(paint_batch_complete_device(state->fill_batch, paint_view(state), &completed) == G2D_OK);
        assert(completed && !device.downloads && device.uploads == uploads);
        assert(g2d_present_surface(completed) == G2D_OK);
        const auto *pixels = reinterpret_cast<const SHEET_BUFFER *>(device.scanout.data());
        assert(pixels[27 * sw + 12].r == 0xaa && pixels[27 * sw + 12].a == 0xdd);
        g2d_surface_release(completed);
        release_state(state);
        assert(!finish(token, false));
    }

    // Cancellation needs no seed readback or device work.
    int64_t token = begin();
    gpu_fills(token, 8, 0xaabbccdd);
    const unsigned submits = device.native_submits;
    assert(!finish(token, false) && device.native_submits == submits && !device.downloads);

    // Allocation failure after completion cannot expose stale CPU pixels or
    // replace the old image. The completed, unpublished frame is retired.
    WindowGpuLayer old = retained_layer();
    token = begin();
    gpu_fills(token, 8, 0xaabbccdd);
    fail_allocation = true;
    assert(finish_device(token) == -ENOMEM);
    fail_allocation = false;
    WindowGpuLayer current = retained_layer();
    assert(current.image == old.image && !device.downloads);
    window_gpu_release_layer(&current);
    window_gpu_release_layer(&old);

    // Explicit CPU recovery preserves the published RGBA pixels, including
    // alpha. Faulted-device recovery is tested with a separate driver below.
    device.fail_download = false;
    assert(!window_gpu_materialize(&window));
    auto *pixels = static_cast<SHEET_BUFFER *>(source.buffer);
    assert(pixels[27 * sw + 12].r == 0x11 && pixels[27 * sw + 12].a == 0x43);

    token = begin();
    gpu_fills(token, 8, 0x77889951);
    assert(!finish_device(token));
    // Partial explicit damage must preserve the previous image outside the
    // selected rectangle, even if this private transaction drew everywhere.
    old                          = retained_layer();
    const unsigned patch_uploads = device.uploads, patch_downloads = device.downloads;
    device.fail_download = true;
    token = begin();
    gpu_fills(token, 8, 0xccddee91);
    WINDOW_HANDLE *drawing = window_paint_resolve_deferred(token);
    window_paint_refresh(drawing, 13, 28, 15, 30);
    assert(!finish_device(token));
    current = retained_layer();
    assert(current.image != old.image && device.uploads == patch_uploads && device.downloads == patch_downloads);
    assert(g2d_present_surface(gfx_retained_image_surface(current.image)) == G2D_OK);
    const auto *patched = reinterpret_cast<const SHEET_BUFFER *>(device.scanout.data());
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x)
        {
            const auto &pixel  = patched[(27 + y) * sw + 12 + x];
            const bool  inside = x >= 1 && x < 3 && y >= 1 && y < 3;
            assert(pixel.r == (inside ? 0xcc : 0x77) && pixel.a == (inside ? 0x91 : 0x51));
        }
    assert(g2d_present_surface(gfx_retained_image_surface(old.image)) == G2D_OK);
    patched = reinterpret_cast<const SHEET_BUFFER *>(device.scanout.data());
    assert(patched[28 * sw + 13].r == 0x77 && patched[28 * sw + 13].a == 0x51);
    window_gpu_release_layer(&current);
    window_gpu_release_layer(&old);

    // An ordinary RefreshWindow selects a tiny modified region. A seed already
    // lives on the device, so the first-frame upload threshold cannot justify
    // downloading it or discarding the resident layer.
    token = begin();
    assert(do_xapi_DrawRect_fill(token, 4, 4, 5, 5, 0x12345678));
    assert(do_xapi_RefreshWindow(token));
    assert(!finish_device(token));
    current = retained_layer();
    assert(device.uploads == patch_uploads && device.downloads == patch_downloads);
    assert(g2d_present_surface(gfx_retained_image_surface(current.image)) == G2D_OK);
    patched = reinterpret_cast<const SHEET_BUFFER *>(device.scanout.data());
    assert(patched[31 * sw + 16].r == 0x12 && patched[31 * sw + 16].a == 0x78);
    assert(patched[31 * sw + 15].r == 0x77 && patched[33 * sw + 16].a == 0x51);
    window_gpu_release_layer(&current);

    // Compare full immutable device images, not only the declared patch. The
    // private fill changes every client pixel; the bitmap crosses both top and
    // left publication edges. Its copied source has a nonzero origin and row
    // padding. All copy modes and four alpha rules must retain exact results.
    for (unsigned format = 0; format < 2; ++format)
        for (unsigned operation = 0; operation < 7; ++operation)
        {
            old = retained_layer();
            assert(g2d_present_surface(gfx_retained_image_surface(old.image)) == G2D_OK);
            const auto     previous = device.scanout;
            auto           expected = previous, private_pixels = previous;
            G2DSurfaceView reference{}, bitmap{};
            assert(g2d_view_init_packed(&reference, private_pixels.data(), sw, sh, G2D_RGBA8888,
                                        G2D_ACCESS_READ_WRITE) == G2D_OK);
            std::vector<uint8_t> data(80 * 12, 0xc5);
            for (unsigned y = 0; y < 12; ++y)
                for (unsigned x = 0; x < 16; ++x)
                {
                    auto *p           = data.data() + y * 80 + x * 4;
                    p[format ? 2 : 0] = uint8_t(17 + x * 7);
                    p[1]              = uint8_t(29 + y * 13);
                    p[format ? 0 : 2] = uint8_t(113 + x + y);
                    p[3]              = uint8_t((x + y) % 4 ? 255 - x * 13 : 0);
                }
            const G2DSurfaceDesc desc{16, 12, 80, format ? G2D_BGRA8888 : G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
            assert(g2d_surface_wrap(&bitmap, &desc, data.data(), data.size(), G2D_ACCESS_READ) == G2D_OK);
            const uint32_t type = operation < 3 ? G2D_OP_BLIT : G2D_OP_COMPOSITE;
            const uint32_t mode = operation < 3 ? operation : operation - 3;
            const G2DRect  client{12, 27, width, height}, area{2, 1, 10, 8}, damage{16, 31, 7, 5};
            const G2DColor color{0x41, 0x62, 0x83, 0x94};
            assert(g2d_fill_rect(&reference, &client, color) == G2D_OK);
            G2DOperation cpu{type, mode, &reference, &bitmap, area, 14, 29, {}, 0};
            assert(g2d_execute(&cpu) == G2D_OK);
            for (unsigned row = 0; row < damage.height; ++row)
            {
                const size_t offset = ((damage.y + row) * sw + damage.x) * 4;
                memcpy(expected.data() + offset, private_pixels.data() + offset, damage.width * 4);
            }
            token = begin();
            gpu_fills(token, 1, 0x41628394);
            drawing = window_paint_resolve_deferred(token);
            assert(window_paint_image(drawing->WindowNodePtr->w_sheet, 14, 29, bitmap, area, type, mode));
            memset(data.data(), 0, data.size()); // Deferred work owns its source.
            assert(window_paint_refresh(drawing, 16, 31, 23, 36));
            const unsigned uploads = device.uploads, downloads = device.downloads;
            assert(!finish_device(token));
            current = retained_layer();
            assert(device.uploads == uploads + 1 && device.downloads == downloads);
            assert(g2d_present_surface(gfx_retained_image_surface(current.image)) == G2D_OK);
            assert(device.scanout == expected);
            assert(g2d_present_surface(gfx_retained_image_surface(old.image)) == G2D_OK);
            assert(device.scanout == previous);
            window_gpu_release_layer(&current);
            window_gpu_release_layer(&old);
        }

    // A nonempty explicit publication can exclude every private write. Only
    // the old immutable seed is copied; the excluded fill must not leak out.
    old = retained_layer();
    assert(g2d_present_surface(gfx_retained_image_surface(old.image)) == G2D_OK);
    const auto unchanged = device.scanout;
    token                = begin();
    assert(do_xapi_DrawRect_fill(token, 30, 20, 31, 21, 0xaabbccdd));
    drawing = window_paint_resolve_deferred(token);
    assert(window_paint_refresh(drawing, 13, 28, 15, 30));
    assert(!finish_device(token));
    current = retained_layer();
    assert(g2d_present_surface(gfx_retained_image_surface(current.image)) == G2D_OK);
    assert(device.scanout == unchanged && device.downloads == patch_downloads);
    assert(published_paint.seeded && published_paint.partial && !published_paint.fills);
    assert(published_paint.device_commands == 1);
    window_gpu_release_layer(&current);
    window_gpu_release_layer(&old);
    device.fail_download = false;

    // Device loss after a seed became GPU-authoritative must never replay
    // from the stale sheet checkpoint. The old image stays owned until close.
    token = begin();
    gpu_fills(token, 8, 0x33557799);
    assert(!finish_device(token));
    old = retained_layer();
    token = begin();
    gpu_fills(token, 8, 0xabcdef01);
    device.fail_poll = device.mutate_early = true;
    const unsigned publications_before_failure = paint_publications;
    assert(finish_device(token) == -EIO && !device.active && device.quiesces);
    assert(paint_publications == publications_before_failure);
    capture_paint = false;
    current = retained_layer();
    assert(current.image == old.image);
    window_gpu_release_layer(&current);
    window_gpu_release_layer(&old);
    window_paint_process_exit(&process);
    free_window_pixels();
    device.remove();
    assert(!outstanding && !live_allocations && !capture_bytes && !capture_count);

    reset_window();
    FakeDevice readback_device;
    readback_device.install_native();
    token = begin();
    gpu_fills(token, 8, 0x11223343);
    assert(!finish_device(token));
    old = retained_layer();
    token = begin();
    readback_device.fail_download = true;
    assert(!window_paint_resolve(token));
    assert(finish_device(token) == -EIO);
    current = retained_layer();
    assert(current.image == old.image && readback_device.downloads);
    assert(window_gpu_materialize(&window) == -EIO);
    assert_pixels(3, 3);
    // The failed transfer never committed staging bytes. A later successful
    // explicit read can still recover this unchanged device-owned image.
    readback_device.fail_download = false;
    assert(!window_gpu_materialize(&window));
    assert(static_cast<SHEET_BUFFER *>(source.buffer)[27 * sw + 12].a == 0x43);
    window_gpu_release_layer(&current);
    window_gpu_release_layer(&old);
    window_paint_process_exit(&process);
    free_window_pixels();
    readback_device.remove();
    assert(!outstanding && !live_allocations && !capture_bytes && !capture_count);
    pump_paint_worker = false;
    worker_context = true;
    puts("PASS resident native paint: immutable frames, zero warm uploads/downloads, busy admission retry/deadline, "
         "alpha, partial damage, OOM, cancel and lost-seed rejection");
}

static void test_resident_strokes()
{
    worker_context = false;
    pump_paint_worker = true;
    reset_window();
    FakeDevice device;
    device.install_native();
    const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
    assert(g2d_register_display(&device, &display) == G2D_OK);
    device.fail_download = true;
    uint64_t token = begin();
    gpu_fills(token, 8, 0x112233ff);
    assert(!finish_device(token));
    const unsigned uploads = device.uploads, submits = device.native_submits;
    G2DQueueStats before{}, after{};
    assert(g2d_queue_stats(&before) == G2D_OK);
    token = begin();
    {
        WindowPaintCall call(XAPI_DRAW_RECT, token);
        assert(call.valid);
        assert(do_xapi_DrawRect_fill(token, 2, 2, 51, 37, 0x729347ff));
        assert(do_xapi_DrawRect(token, width + 7, 20, 4, 2, 0x9246397f)); // Reversed and clipped.
        assert(do_xapi_DrawLine(token, 51, 10, 6, 10, 0x85a71200));
        assert(do_xapi_DrawLine(token, 30, 36, 30, 3, 0x116e91b1));
        assert(do_xapi_DrawRect(token, 18, 23, 18, 23, 0xd13e95ff)); // One pixel.
        assert(do_xapi_DrawRect(token, 17, 26, 24, 27, 0xe08f5f40)); // No interior rows.
        assert(!do_xapi_DrawRect(token, width, 1, width + 3, 3, 0xbead4fff));
    }
    assert(device.native_submits == submits && !device.downloads);

    // EndPaint clips the recorded strips against the patch, without changing
    // the unpublished pixels directly outside the requested damage.
    assert(do_xapi_RefreshPartWindow(token, 12 + 5, 27 + 1, 12 + 55, 27 + 40));
    assert(!finish_device(token));
    assert(device.native_submits == submits + 1 && device.uploads == uploads && !device.downloads);
    assert(g2d_queue_stats(&after) == G2D_OK && after.cpu_commands == before.cpu_commands);
    assert(after.device_commands - before.device_commands == 9); // Seed, eight visible fills.

    WindowGpuLayer frame = retained_layer();
    assert(g2d_present_surface(gfx_retained_image_surface(frame.image)) == G2D_OK);
    std::vector<SHEET_BUFFER> expected(sw * sh, {3, 3, 3, 3});
    SHEET oracle = source;
    oracle.buffer = expected.data();
    const SHEET_BUFFER base{0x11, 0x22, 0x33, 0xff};
    draw_rect(sht_img, &oracle, 12, 27, 12 + width - 1, 27 + height - 1, base);
    draw_rect(sht_img, &oracle, 12 + 2, 27 + 2, 12 + 51, 27 + 37, {0x72, 0x93, 0x47, 0xff});
    const SHEET_BUFFER border{0x92, 0x46, 0x39, 0x7f};
    draw_line(sht_img, &oracle, 12 + 4, 27 + 2, 12 + width - 1, 27 + 2, border);
    draw_line(sht_img, &oracle, 12 + 4, 27 + 20, 12 + width - 1, 27 + 20, border);
    draw_line(sht_img, &oracle, 12 + 4, 27 + 2, 12 + 4, 27 + 20, border);
    draw_line(sht_img, &oracle, 12 + width - 1, 27 + 2, 12 + width - 1, 27 + 20, border);
    draw_line(sht_img, &oracle, 12 + 51, 27 + 10, 12 + 6, 27 + 10, {0x85, 0xa7, 0x12, 0});
    draw_line(sht_img, &oracle, 12 + 30, 27 + 36, 12 + 30, 27 + 3, {0x11, 0x6e, 0x91, 0xb1});
    draw_line(sht_img, &oracle, 12 + 18, 27 + 23, 12 + 18, 27 + 23, {0xd1, 0x3e, 0x95, 0xff});
    draw_line(sht_img, &oracle, 12 + 17, 27 + 26, 12 + 24, 27 + 26, {0xe0, 0x8f, 0x5f, 0x40});
    draw_line(sht_img, &oracle, 12 + 17, 27 + 27, 12 + 24, 27 + 27, {0xe0, 0x8f, 0x5f, 0x40});
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x)
            if (x < 5 || x >= 55 || y < 1 || y >= 40) expected[(y + 27) * sw + x + 12] = base;
    assert(!std::memcmp(expected.data(), device.scanout.data(), expected.size() * 4));

    // A group that does not fit needs a barrier before any edge can be
    // recorded. A failed seed readback must leave the published frame intact.
    token = begin();
    gpu_fills(token, G2D_MAX_COMMANDS - 3, 0x334455ff);
    assert(!do_xapi_DrawRect(token, 3, 4, 14, 15, 0xff2f3fff));
    assert(finish_device(token) == -EIO && device.downloads);
    WindowGpuLayer current = retained_layer();
    assert(current.image == frame.image);
    window_gpu_release_layer(&current);
    window_gpu_release_layer(&frame);
    device.fail_download = false;

    window_paint_process_exit(&process);
    free_window_pixels();
    device.remove();
    pump_paint_worker = false;
    worker_context = true;
    puts("PASS resident rectangle edges and axial lines with exact clipping, RGBA, order and barrier failure");
}

static void test_retained_resize()
{
    worker_context = false;
    pump_paint_worker = true;
    reset_window();
    FakeDevice device;
    device.install_native();
    const int64_t token = begin();
    gpu_fills(token, 8, 0x33445592);
    assert(!finish_device(token));
    WindowGpuLayer original = retained_layer();

    // The resize transaction installs a new CPU sheet and clips the retained
    // image to the surviving client. Enlarging again must not revive old pixels.
    const auto resize = [](unsigned w, unsigned h) {
        const unsigned pitch = w + 24, rows = h + 47;
        auto *replacement = static_cast<SHEET_BUFFER *>(test_allocate(size_t(pitch) * rows * 4));
        std::memset(replacement, 0x7b, size_t(pitch) * rows * 4);
        window_lifetime_lock();
        lock_sheet_manager();
        void *old = source.buffer;
        source.buffer = replacement;
        source.width = pitch; source.height = rows;
        window.width = w; window.height = h;
        const uint64_t previous = source.buffer_generation++;
        GfxRetainedImage *retired = window_gpu_resize_locked(&source, previous, w, h, 12, 27);
        sheet_manager_note_mutation();
        unlock_sheet_manager();
        window_lifetime_unlock();
        gfx_retained_image_release(retired);
        test_free(old);
    };
    resize(width / 2, height / 2);
    resize(width + 8, height + 8);
    WindowGpuLayer clipped = retained_layer();
    assert(clipped.image == original.image && clipped.source.width == width / 2 && clipped.source.height == height / 2);
    assert(!device.downloads && original.source.width == width && original.source.height == height);

    assert(!window_gpu_materialize_sheet(&source) && device.downloads == 1);
    auto *pixels = static_cast<SHEET_BUFFER *>(source.buffer);
    for (unsigned y = 0; y < source.height; ++y)
        for (unsigned x = 0; x < source.width; ++x)
        {
            const bool overlap = x >= 12 && x < 12 + width / 2 && y >= 27 && y < 27 + height / 2;
            const SHEET_BUFFER expected = overlap ? SHEET_BUFFER{0x33, 0x44, 0x55, 0x92}
                                                  : SHEET_BUFFER{0x7b, 0x7b, 0x7b, 0x7b};
            assert(std::memcmp(&pixels[size_t(y) * source.width + x], &expected, sizeof(expected)) == 0);
        }
    window_gpu_release_layer(&clipped);
    window_gpu_release_layer(&original);
    window_paint_process_exit(&process);
    free_window_pixels();
    device.remove();
    assert(!outstanding && !live_allocations && !capture_bytes && !capture_count);
    pump_paint_worker = false;
    worker_context = true;
    puts("PASS resident resize: preserved clipped alpha without readback until explicit CPU access");
}

static void test_gpu_transactions()
{
    for (unsigned scenario = 0; scenario < 6; ++scenario)
    {
        reset_window();
        FakeDevice device;
        device.install_native();
        if (scenario == 1) device.reject = true;
        if (scenario == 2) device.fail_download = true;
        if (scenario == 3) device.fail_create = true;
        if (scenario == 4) device.fail_poll = device.mutate_early = true;
        if (scenario == 5) device.hang = device.mutate_early = true;
        G2DQueueStats before{};
        assert(g2d_queue_stats(&before) == G2D_OK);
        int64_t token = begin();
        gpu_fills(token, 8, 0x1f3f7fff);
        assert_pixels(3, 3); // Deferred commands never touch the live sheet.
        assert(finish(token) == 0);
        assert_pixels(31, 3);
        const auto *pixels = static_cast<SHEET_BUFFER *>(source.buffer);
        const auto &pixel = pixels[27 * sw + 12];
        assert(pixel.r == 31 && pixel.g == 63 && pixel.b == 127 && pixel.a == 255);
        G2DQueueStats after{};
        assert(g2d_queue_stats(&after) == G2D_OK && !after.queued_batches);
        if (!scenario)
        {
            assert(device.native_submits == 1 && after.device_commands - before.device_commands == 8);
            assert(after.cpu_commands == before.cpu_commands);
        }
        else
            assert(after.cpu_commands - before.cpu_commands == 8);
        // Surface destruction and driver teardown must occur after quiesce,
        // including a partially executed command and a real queue timeout.
        window_paint_process_exit(&process);
        free_window_pixels();
        assert(outstanding == 0);
        device.remove();
        assert(live_allocations == 0);
    }

    reset_window();
    FakeDevice device;
    device.install_native();
    int64_t token = begin();
    gpu_fills(token, 8, 0x11223380);
    // A CPU consumer materializes prior GPU drawing before it reads/writes
    // pixels. New rectangles must see those CPU changes as their checkpoint.
    WINDOW_HANDLE *drawing = window_paint_resolve(token);
    auto *target = static_cast<SHEET_BUFFER *>(drawing->WindowNodePtr->w_sheet->buffer);
    assert(target[27 * sw + 12].r == 0x11 && target[27 * sw + 12].a == 0x80);
    target[28 * sw + 13] = {177, 188, 199, 77};
    for (unsigned i = 0; i < 8; ++i)
    {
        WindowPaintCall call(XAPI_DRAW_RECT_FILL, token);
        assert(do_xapi_DrawRect_fill(token, 4, 0, width - 1, height - 1, 0x44556600));
    }
    assert(finish(token) == 0 && device.native_submits == 2 && device.live == 1);
    auto *published = static_cast<SHEET_BUFFER *>(source.buffer);
    assert(published[28 * sw + 13].r == 177 && published[28 * sw + 13].a == 77);
    assert(published[27 * sw + 16].r == 0x44 && published[27 * sw + 16].a == 0);
    // Reuse the private managed surface, but cancelling never submits even a
    // full window of queued work and cannot leak fills into the next frame.
    token = begin();
    gpu_fills(token, 8, 0xdeadbeef);
    assert(finish(token, false) == 0 && device.native_submits == 2);
    token = begin();
    gpu_fills(token, G2D_MAX_COMMANDS + 1, 0xabcdef12);
    assert(device.native_submits == 3); // The recorder leaves one slot for a GPU seed copy.
    assert(finish(token) == 0 && device.native_submits == 3); // The two-command tail stays CPU.
    assert_pixels(0xab, 3);
    window_paint_process_exit(&process);
    free_window_pixels();
    device.remove();
    assert(outstanding == 0 && live_allocations == 0);

    // Allocation can fail in surface preparation, queue publication or device
    // staging. Every failure must preserve the same full frame, with no leaked
    // command sources or visible half-clears. Inject across all allocations.
    for (int failure = 0; failure < 24; ++failure)
    {
        reset_window();
        FakeDevice oom_device;
        oom_device.install_native();
        token = begin();
        gpu_fills(token, 8, 0x61718191);
        fail_after = failure;
        assert(finish(token) == 0);
        fail_after = -1;
        assert_pixels(0x61, 3);
        window_paint_process_exit(&process);
        free_window_pixels();
        oom_device.remove();
        assert(outstanding == 0 && live_allocations == 0);
    }

    reset_window();
    FakeDevice retired_device;
    retired_device.install_native();
    retired_device.hang = true;
    token = begin();
    gpu_fills(token, 8, 0xa1b2c3d4);
    std::atomic<bool> finished{false};
    std::thread painter([&] {
        current_task = &main_task;
        worker_context = false;
        assert(finish_device(token) == -EAGAIN);
        finished.store(true, std::memory_order_release);
    });
    while (!retired_device.active && !finished.load(std::memory_order_acquire))
    {
        g2d_service();
        std::this_thread::yield();
    }
    assert(retired_device.active);
    // Retire the registry reference while the caller still owns the private
    // command recorder and its queued surface. Finish must reject publication.
    window_paint_process_exit(&process);
    assert_pixels(3, 3);
    retired_device.hang = false;
    while (!finished.load(std::memory_order_acquire))
    {
        g2d_service();
        std::this_thread::yield();
    }
    painter.join();
    assert_pixels(3, 3);
    free_window_pixels();
    retired_device.remove();
    assert(outstanding == 0 && live_allocations == 0);
    puts("PASS production XAPI GPU paint batches, ordering, cancellation, bounds and device recovery");
}

static void test_read_and_refresh_keep_resident_image()
{
    for (uint32_t format : {G2D_RGBA8888, G2D_BGRA8888})
    {
        reset_window();
        FakeDevice device;
        device.install_native();
        pump_paint_worker = true;
        worker_context = false;
        const G2DSurfaceDesc desc{16, 12, 72, format, G2D_ALPHA_STRAIGHT};
        G2DSurface *surface = nullptr;
        assert(g2d_surface_create(&desc, &surface) == G2D_OK);
        const G2DCommand fills[] = {
            {sizeof(G2DCommand), G2D_OP_FILL, 0, surface, nullptr, {0, 0, 16, 12}, 0, 0, {13, 55, 149, 111}, 0},
            {sizeof(G2DCommand), G2D_OP_FILL, 0, surface, nullptr, {4, 4, 2, 3}, 0, 0, {203, 77, 61, 0}, 0},
        };
        G2DFence *done = nullptr;
        assert(g2d_submit_device_frame(fills, std::size(fills), nullptr, 0, &done) == G2D_OK);
        assert(g2d_fence_wait(done, G2D_DEVICE_TIMEOUT_NS) == G2D_OK);
        g2d_fence_release(done);
        GfxRetainedImage *image = nullptr, *retired = nullptr;
        assert(gfx_retained_image_from_surface(surface, &image) == G2D_OK);
        {
            WindowLifetimeGuard lifetime;
            lock_sheet_manager();
            assert(window_gpu_publish_paint_locked(&source, {image, {2, 3, 10, 5}, 20, 34, true}, &retired));
            unlock_sheet_manager();
        }
        assert(!retired);
        gfx_retained_image_release(image);
        const auto generation = source.buffer_generation;
        const unsigned downloads = device.downloads, refresh_before = refreshes;
        {
            WindowLifetimeGuard lifetime;
            assert(do_xapi_RefreshPartWindow(window_id, 13, 28, 23, 30));
            assert(do_xapi_RefreshWindow(window_id));
        }
        assert(device.downloads == downloads && refreshes == refresh_before + 2);

        // CPU-backed pixels outside the GPU patch need neither a staging
        // allocation nor a device wait. The RGB API clips to the client.
        SHEET_BUFFER_WOA edge[2] = {{0, 0, 0}, {71, 72, 73}};
        fail_allocation = true;
        do_xapi_ReadBuffer(window_id, width - 1, height - 1, UINT32_MAX, UINT32_MAX, uint64_t(edge));
        fail_allocation = false;
        assert(edge[0].r == 3 && edge[0].b == 3 && edge[1].r == 71 && device.downloads == downloads);

        const auto pixel = [](unsigned x, unsigned y, bool edited = false) -> SHEET_BUFFER {
            if (x == 0 || y == 0) return {3, 3, 3, 3};
            if (edited && x >= 2 && x <= 3 && y >= 2) return {38, 141, 249, 253};
            if ((x == 3 || x == 4) && y >= 2) return {203, 77, 61, 0};
            return {13, 55, 149, 111};
        };
        constexpr unsigned w = 6, h = 4, bytes = 5 * 3 * 4;
        SHEET_BUFFER rgba[w * h]{};
        SHEET_BUFFER_WOA rgb[w * h]{};
        G2DDeviceStats before{}, after{};
        assert(g2d_device_stats(&before) == G2D_OK);
        do_xapi_ReadBufferA(window_id, 7, 6, w, h, uint64_t(rgba));
        do_xapi_ReadBuffer(window_id, 7, 6, w, h, uint64_t(rgb));
        assert(g2d_device_stats(&after) == G2D_OK && after.downloads == before.downloads + 2 &&
               after.download_bytes == before.download_bytes + 2 * bytes);
        for (unsigned y = 0; y < h; ++y)
            for (unsigned x = 0; x < w; ++x)
            {
                const auto want = pixel(x, y);
                assert(std::memcmp(&want, &rgba[y * w + x], sizeof(want)) == 0);
                assert(std::memcmp(&want, &rgb[y * w + x], sizeof(SHEET_BUFFER_WOA)) == 0);
            }
        assert(source.buffer_generation == generation);
        assert_pixels(3, 3);
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(surface, G2D_ACCESS_READ, &map) == G2D_BUSY);
        g2d_surface_release(surface);

        // Reject the ROI transfer before copying any bytes back to the app.
        std::memset(rgba, 0xb1, sizeof(rgba));
        Task stranger{&other_process, 0};
        current_task = &stranger;
        do_xapi_ReadBufferA(window_id, 7, 6, w, h, uint64_t(rgba));
        current_task = &main_task;
        do_xapi_ReadBufferA(window_id, 7, 6, w, h, UINT64_MAX - 5);
        assert(device.downloads == downloads + 2);
        device.fail_download = true;
        do_xapi_ReadBufferA(window_id, 7, 6, w, h, uint64_t(rgba));
        device.fail_download = false;
        for (const auto &value : rgba) assert(value.r == 0xb1 && value.a == 0xb1);
        assert(device.downloads == downloads + 3 && source.buffer_generation == generation);

        // Production Paint publishes RGBA. The BGRA fixture covers channel
        // conversion by the independent reader, with no new Paint publication.
        const bool repaint = format == G2D_RGBA8888;
        if (repaint)
        {
            const auto token = begin();
            assert(token > 0);
            {
                WindowPaintCall call(XAPI_DRAW_RECT_FILL, token);
                assert(call.valid && do_xapi_DrawRect_fill(token, 9, 8, 10, 9, 0x268df9fd));
            }
            assert(finish_device(token) == 0);
            assert(device.downloads == downloads + 3);
            assert_pixels(3, 3);
        }

        // The independent read holds no window lock during the device wait.
        // Closing at that point retires the live backing and the registry slot.
        paint_wait_hook = [] {
            assert(!lifetime_depth && !spin_depth);
            WindowLifetimeGuard lifetime;
            window_paint_forget_window(&window);
            free_window_pixels();
            manager.start = nullptr;
            screen.start = nullptr;
            window.w_sheet = nullptr;
        };
        do_xapi_ReadBufferA(window_id, 7, 6, w, h, uint64_t(rgba));
        assert(!paint_wait_hook && !manager.start && !window.w_sheet);
        for (unsigned y = 0; y < h; ++y)
            for (unsigned x = 0; x < w; ++x)
            {
                const auto want = pixel(x, y, repaint);
                assert(std::memcmp(&want, &rgba[y * w + x], sizeof(want)) == 0);
            }
        worker_context = true;
        pump_paint_worker = false;
        device.remove();
        assert(outstanding == 0 && live_allocations == 0);
        printf("PASS retained window reads format=%u: refresh_downloads=0 bytes_per_mixed_read=%u "
               "gpu_repaint=%u close_during_read=1\n", format, bytes, unsigned(repaint));
    }

    // An actual CPU text control still draws on the authoritative backing.
    reset_window();
    FakeDevice device;
    device.install_native();
    worker_context = false;
    pump_paint_worker = true;
    const auto token = begin();
    gpu_fills(token, 8, 0x27486a8b);
    assert(finish_device(token) == 0);
    const unsigned downloads = device.downloads, before_redraw = input_redraws;
    ReadTestTextInput control{&source, nullptr};
    first_text_input_box = &control;
    {
        WindowLifetimeGuard lifetime;
        assert(do_xapi_RefreshWindow(window_id));
    }
    first_text_input_box = nullptr;
    assert(device.downloads == downloads + 1 && input_redraws == before_redraw + 1);
    assert_pixels(39, 3);
    worker_context = true;
    pump_paint_worker = false;
    window_paint_process_exit(&process);
    free_window_pixels();
    device.remove();
    assert(outstanding == 0 && live_allocations == 0);
}

static void test_live_window_draws()
{
    constexpr unsigned w = 193, h = 97;
    reset_window(w, h);
    FakeDevice device;
    device.install_native();
    const G2DDisplayOps output{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present, nullptr};
    assert(g2d_register_display(&device, &output) == G2D_OK);
    live_paint_enabled = pump_paint_worker = true;
    worker_context = false;
    const auto stats = [] {
        G2DDeviceStats value{};
        assert(g2d_device_stats(&value) == G2D_OK);
        return value;
    };

    std::vector<SHEET_BUFFER> expect(w * h), received(w * h);
    G2DSurfaceView reference{};
    assert(g2d_view_init_packed(&reference, expect.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    const G2DRect full{0, 0, w, h};
    const auto baseline = stats();
    {
        WindowLifetimeGuard lifetime;
        paint_wait_hook = [] { assert(!lifetime_depth && !spin_depth); };
        assert(do_xapi_DrawRect_fill(window_id, 0, 0, w - 1, h - 1, 0x1e4f6b91));
    }
    assert(!paint_wait_hook && source.buffer_generation == 2);
    assert(g2d_fill_rect(&reference, &full, {0x1e, 0x4f, 0x6b, 0x91}) == G2D_OK);
    const auto first = stats();
    assert(first.native_commands == baseline.native_commands + 1 && first.uploads == baseline.uploads);
    auto original = retained_layer();
    assert(g2d_present_surface(gfx_retained_image_surface(original.image)) == G2D_OK);
    const auto visible = device.scanout;

    const G2DRect edges[] = {{2, 4, 10, 1}, {2, 12, 10, 1}, {2, 5, 1, 7}, {11, 5, 1, 7}};
    {
        WindowLifetimeGuard lifetime;
        assert(do_xapi_DrawRect(window_id, 11, 12, 2, 4, 0x4182d1f7));
    }
    for (const auto &rect : edges) assert(g2d_fill_rect(&reference, &rect, {65, 130, 209, 247}) == G2D_OK);
    const auto outlined = stats();
    assert(outlined.native_batches == first.native_batches + 1 && outlined.native_commands == first.native_commands + 5);
    assert(outlined.uploads == first.uploads && outlined.downloads == first.downloads);
    auto outline = retained_layer();
    auto *outline_surface = gfx_retained_image_surface(outline.image);
    window_gpu_release_layer(&outline);

    SHEET_BUFFER_WOA rgb[] = {{101, 207, 34}, {88, 9, 123}, {176, 53, 25}, {90, 50, 10}};
    SHEET_BUFFER rgba[] = {{112, 39, 20, 0}, {35, 71, 73, 137}, {88, 91, 90, 1}, {150, 20, 30, 255}};
    {
        WindowLifetimeGuard lifetime;
        do_xapi_WriteBuffer(window_id, 7, 5, 2, 2, uint64_t(rgb));
        // The initial surface is pinned both as a snapshot and scanout.
        assert(device.first_batch_copy.width == w && device.first_batch_copy.height == h);
        do_xapi_WriteBufferA(window_id, 8, 6, 2, 2, uint64_t(rgba));
        // Keep one 2x2 copy on the private outline surface. Splitting the
        // copy around the overlapping RGBA pixel would add a device command.
        assert(device.first_batch_copy.x == 7 && device.first_batch_copy.y == 5 &&
               device.first_batch_copy.width == 2 && device.first_batch_copy.height == 2);
        auto patched = retained_layer();
        assert(gfx_retained_image_surface(patched.image) == outline_surface);
        window_gpu_release_layer(&patched);
        assert(do_xapi_RefreshWindow(window_id));
        assert(do_xapi_RefreshPartWindow(window_id, 17, 31, 23, 35));
    }
    for (unsigned i = 0; i < 4; ++i)
        expect[(5 + i / 2) * w + 7 + i % 2] = {rgb[i].r, rgb[i].g, rgb[i].b, 255};
    for (unsigned i = 0; i < 4; ++i)
        expect[(6 + i / 2) * w + 8 + i % 2] = rgba[i];
    decoded_picture = {{23, 65, 11, 0}, {200, 19, 228, 85}, {248, 65, 183, 171}, {16, 95, 119, 255}};
    do_xapi_DrawPNG(window_id, 8, 7, 2, 2, 1);
    assert(device.first_batch_copy.x == 8 && device.first_batch_copy.y == 6 &&
           device.first_batch_copy.width == 2 && device.first_batch_copy.height == 2);
    G2DSurfaceView picture{};
    assert(g2d_view_init_packed(&picture, decoded_picture.data(), 2, 2, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    const G2DRect two{0, 0, 2, 2};
    assert(g2d_composite(&reference, 8, 7, &picture, &two, G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);
    const auto composed = stats();
    assert(composed.native_batches == baseline.native_batches + 5 &&
           composed.native_commands == baseline.native_commands + 12);
    assert(composed.downloads == baseline.downloads && composed.upload_bytes == baseline.upload_bytes + 3 * 16);
    assert(source.buffer_generation == 6);
    const auto *backing = static_cast<const uint8_t *>(source.buffer);
    for (size_t i = 0; i < size_t(source.width) * source.height * 4; ++i) assert(backing[i] == 3);
    assert(g2d_present_surface(gfx_retained_image_surface(original.image)) == G2D_OK && device.scanout == visible);
    window_gpu_release_layer(&original);
    do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(received.data()));
    assert(std::memcmp(received.data(), expect.data(), w * h * sizeof(SHEET_BUFFER)) == 0);

    // Reject an admitted update after the app changes its source while the
    // lifetime gate is released. CPU fallback must keep the accepted bytes.
    static SHEET_BUFFER replacement;
    replacement = {149, 100, 91, 37};
    device.reject = true;
    paint_wait_hook = [] {
        assert(!lifetime_depth && !spin_depth);
        replacement = {224, 33, 99, 114};
    };
    {
        WindowLifetimeGuard lifetime;
        do_xapi_WriteBufferA(window_id, 6, 12, 1, 1, uint64_t(&replacement));
    }
    assert(!paint_wait_hook);
    device.reject = false;
    expect[12 * w + 6] = {149, 100, 91, 37};
    do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(received.data()));
    assert(std::memcmp(received.data(), expect.data(), w * h * sizeof(SHEET_BUFFER)) == 0);
    const auto recovered = stats();
    assert(recovered.downloads == composed.downloads + 2);
    assert(window.automatic_paint == WindowPaintAdmission::NeedsFullOverwrite);
    {
        WindowLifetimeGuard lifetime;
        // This partial draw is large enough for initial admission, but would
        // immediately migrate the same pixels after the CPU barrier.
        assert(do_xapi_DrawRect_fill(window_id, 0, 0, w - 2, h - 1, 0x2b613acc));
        assert(stats().native_batches == recovered.native_batches);
        assert(window.automatic_paint == WindowPaintAdmission::NeedsFullOverwrite);
        assert(do_xapi_DrawRect_fill(window_id, 0, 0, w - 1, h - 1, 0x831adc45));
    }
    const auto repainted = stats();
    assert(repainted.native_batches == recovered.native_batches + 1 &&
           repainted.native_commands == recovered.native_commands + 1 &&
           repainted.upload_bytes == recovered.upload_bytes && repainted.downloads == recovered.downloads);
    assert(window.automatic_paint == WindowPaintAdmission::Attempted);
    auto replacement_layer = retained_layer();
    assert(g2d_present_surface(gfx_retained_image_surface(replacement_layer.image)) == G2D_OK);
    window_gpu_release_layer(&replacement_layer);
    assert(g2d_fill_rect(&reference, &full, {131, 26, 220, 69}) == G2D_OK);
    assert(device.scanout.size() == expect.size() * sizeof(SHEET_BUFFER));
    assert(std::memcmp(device.scanout.data(), expect.data(), device.scanout.size()) == 0);
    std::puts("PASS whole-client fill readmits GPU after CPU fallback with no seed upload or download");

    // A new window reusing the same addresses must not receive an older
    // native publication or a decoded image that was still in flight.
    const auto recreate = [] {
        assert(!lifetime_depth && !spin_depth);
        WindowLifetimeGuard lifetime;
        window_paint_forget_window(&window);
        free_window_pixels();
        reset_window(w, h);
    };
    recreate();
    paint_wait_hook = recreate;
    {
        WindowLifetimeGuard lifetime;
        assert(!do_xapi_DrawRect_fill(window_id, 0, 0, w - 1, h - 1, 0xabcdef11));
    }
    assert(!paint_wait_hook && source.buffer_generation == 1 && !live_window.dirty);
    const auto recycled = stats();
    during_decode = recreate;
    do_xapi_DrawPNG(window_id, 0, 0, 2, 2, 1);
    assert(!during_decode && stats().native_batches == recycled.native_batches && !live_window.dirty);
    auto *first_pixel = static_cast<SHEET_BUFFER *>(source.buffer) + 27 * source.width + 12;
    assert(first_pixel->r == 3 && first_pixel->a == 3);
    live_paint_enabled = pump_paint_worker = false;
    worker_context = true;
    window_paint_process_exit(&process);
    free_window_pixels();
    device.remove();
    assert(outstanding == 0 && live_allocations == 0);
    puts("PASS live XAPI, retired surface reuse, immutable scanout, CPU replay and stale window rejection");
}

static void test_live_window_text()
{
    constexpr unsigned w = 211, h = 113;
    const G2DRect patch{8, 9, 172, 96};
    reset_window(w, h);
    FakeDevice device;
    device.install_native();
    live_paint_enabled = pump_paint_worker = true;
    worker_context = false;
    {
        WindowLifetimeGuard lifetime;
        assert(do_xapi_DrawRect_fill(window_id, 8, 9, 179, 104, 0x305080f1));
    }
    const auto draw = [](int x, int y, const char *text = "H", uint64_t handle = window_id) {
        XTextRequest request{};
        request.handle = handle;
        request.x = x;
        request.y = y;
        XTextMetrics metrics{};
        return xapi_draw_text_request(&request, text, &metrics);
    };
    const auto stats = [] {
        G2DDeviceStats value{};
        assert(g2d_device_stats(&value) == G2D_OK);
        return value;
    };
    const auto before = stats();
    paint_wait_hook = [] { assert(!lifetime_depth && !spin_depth); };
    assert(draw(14, 23) == 0 && !paint_wait_hook);
    const auto single = stats();
    assert(single.native_batches == before.native_batches + 1 &&
           single.native_commands == before.native_commands + 2 && single.downloads == before.downloads);
    assert(draw(14, 23, "H\rH") == 0);
    const auto inside = stats();
    assert(inside.native_batches == single.native_batches + 1 &&
           inside.native_commands == single.native_commands + 3 && inside.downloads == single.downloads);

    auto layer = retained_layer();
    assert(layer.image && layer.preserve_alpha);
    assert(draw(1, 1, "H\rH") == 0);
    auto after_outside = retained_layer();
    assert(after_outside.image == layer.image && stats().downloads == inside.downloads &&
           stats().native_batches == inside.native_batches);
    window_gpu_release_layer(&after_outside);
    window_gpu_release_layer(&layer);
    assert(draw(179, 23, "H\rH") == 0);
    const auto crossing = stats();
    assert(crossing.native_batches == inside.native_batches + 1 &&
           crossing.native_commands == inside.native_commands + 4 && crossing.downloads == inside.downloads);

    std::vector<SHEET_BUFFER> expected(w * h, {3, 3, 3, 3}), received(w * h);
    G2DSurfaceView reference{}, glyph{};
    assert(g2d_view_init_packed(&reference, expected.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_fill_rect(&reference, &patch, {48, 80, 128, 241}) == G2D_OK);
    SHEET_BUFFER pixels[] = {{191, 74, 141, 113}, {}, {}, {191, 74, 141, 113}};
    assert(g2d_view_init_packed(&glyph, pixels, 2, 2, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    const G2DRect glyph_rect{0, 0, 2, 2};
    assert(g2d_composite(&reference, 14, 23, &glyph, &glyph_rect, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    SHEET_BUFFER second_pixels[] = {{191, 74, 141, 73}, {191, 74, 141, 91}, {}, {}};
    G2DSurfaceView second{};
    assert(g2d_view_init_packed(&second, second_pixels, 2, 2, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    const auto draw_reference = [&](int x, int y) {
        assert(g2d_composite(&reference, x, y, &glyph, &glyph_rect, G2D_BLEND_SOURCE_OVER) == G2D_OK);
        assert(g2d_composite(&reference, x, y, &second, &glyph_rect, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    };
    draw_reference(14, 23);
    draw_reference(1, 1);
    draw_reference(179, 23);
    do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(received.data()));
    assert(std::memcmp(received.data(), expected.data(), w * h * sizeof(SHEET_BUFFER)) == 0);

    paint_wait_hook = [] {
        assert(!lifetime_depth && !spin_depth);
        WindowLifetimeGuard lifetime;
        window_paint_forget_window(&window);
        free_window_pixels();
        reset_window(w, h);
    };
    assert(draw(16, 24) == -EAGAIN && !paint_wait_hook);
    assert(source.buffer_generation == 1 && !live_window.dirty);
    const auto *backing = static_cast<const uint8_t *>(source.buffer);
    for (size_t i = 0; i < size_t(source.width) * source.height * 4; ++i) assert(backing[i] == 3);

    const auto deferred_before = stats();
    const uint64_t token = begin(window_id, w, h);
    {
        WindowPaintCall call(XAPI_DRAW_RECT_FILL, token);
        assert(call.valid && do_xapi_DrawRect_fill(token, 0, 0, w - 1, h - 1, 0x305080f1));
        auto *target = window_paint_resolve_deferred(token)->WindowNodePtr->w_sheet;
        const G2DSurfaceView pending_layers[]{glyph, second};
        const auto live = live_allocations.load();
        fail_after = 2; // The first snapshot succeeded, the second allocation fails.
        assert(!window_paint_composite_layers(target, 12 + 14, 27 + 23, pending_layers, 2));
        fail_after = -1;
        assert(live_allocations == live);
    }
    assert(draw(14, 23, "H\rH", token) == 0 && stats().native_batches == deferred_before.native_batches);
    const auto publications = paint_publications;
    capture_paint = true;
    assert(!finish_device(token));
    capture_paint = false;
    assert(paint_publications == publications + 1);
    paint_publications = publications;
    const auto deferred_after = stats();
    assert(published_paint.fills == 1 && published_paint.composites == 2 && published_paint.submissions == 1);
    assert(published_paint.device_commands == 7); // Four frame strips, the client fill and two blends.
    assert(deferred_after.native_batches == deferred_before.native_batches + 1 &&
           deferred_after.native_commands == deferred_before.native_commands + published_paint.device_commands &&
           deferred_after.downloads == deferred_before.downloads);
    const G2DRect client{0, 0, w, h};
    assert(g2d_fill_rect(&reference, &client, {48, 80, 128, 241}) == G2D_OK);
    draw_reference(14, 23);
    do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(received.data()));
    assert(std::memcmp(received.data(), expected.data(), w * h * sizeof(SHEET_BUFFER)) == 0);
    live_paint_enabled = pump_paint_worker = false;
    worker_context = true;
    window_paint_process_exit(&process);
    free_window_pixels();
    device.remove();
    assert(outstanding == 0 && live_allocations == 0);
    puts("PASS live overlapping text: ordered GPU composites, cross-boundary backing, no premature readback and stale rejection");
}

static void test_first_partial_window_draws()
{
    enum class Draw { Fill, Bitmap, Outline };
    constexpr unsigned w = 211, h = 113;
    const G2DRect patch{8, 9, 172, 96};
    const G2DRect witness{1, 1, 4, 4};
    const G2DColor fill_color{16, 132, 99, 193}, witness_color{73, 139, 197, 255};
    for (const auto draw : {Draw::Fill, Draw::Bitmap, Draw::Outline})
    {
        reset_window(w, h);
        FakeDevice device;
        device.install_native();
        live_paint_enabled = pump_paint_worker = true;
        worker_context = false;

        std::vector<SHEET_BUFFER> expected(w * h, {3, 3, 3, 3}), received(w * h);
        G2DSurfaceView reference{};
        assert(g2d_view_init_packed(&reference, expected.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
        assert(g2d_fill_rect(&reference, &witness, witness_color) == G2D_OK);
        G2DDeviceStats before{}, first{}, after{};
        assert(g2d_device_stats(&before) == G2D_OK);
        {
            WindowLifetimeGuard lifetime;
            assert(do_xapi_DrawRect_fill(window_id, 1, 1, 4, 4, 0x498bc5ff));
            assert(window.automatic_paint == WindowPaintAdmission::Initial && source.buffer_generation == 1);
            if (draw == Draw::Bitmap)
            {
                std::vector<SHEET_BUFFER_WOA> pixels(patch.width * patch.height);
                for (uint32_t y = 0; y < patch.height; ++y)
                    for (uint32_t x = 0; x < patch.width; ++x)
                    {
                        const SHEET_BUFFER_WOA pixel{uint8_t(x), uint8_t(y), uint8_t(x + y)};
                        pixels[y * patch.width + x] = pixel;
                        expected[(patch.y + y) * w + patch.x + x] = {pixel.r, pixel.g, pixel.b, 255};
                    }
                do_xapi_WriteBuffer(window_id, patch.x, patch.y, patch.width, patch.height, uint64_t(pixels.data()));
            }
            else if (draw == Draw::Fill)
            {
                assert(do_xapi_DrawRect_fill(window_id, patch.x, patch.y, patch.x + patch.width - 1,
                                            patch.y + patch.height - 1, 0x108463c1));
                assert(g2d_fill_rect(&reference, &patch, fill_color) == G2D_OK);
            }
            else
            {
                assert(do_xapi_DrawRect(window_id, 8, 9, 179, 104, 0x108463c1));
                const G2DRect edges[] = {{8, 9, 172, 1}, {8, 104, 172, 1}, {8, 10, 1, 94}, {179, 10, 1, 94}};
                for (const auto &edge : edges) assert(g2d_fill_rect(&reference, &edge, fill_color) == G2D_OK);
            }
        }
        auto retained = retained_layer();
        assert(retained.preserve_alpha && retained.x == patch.x + 12 && retained.y == patch.y + 27 &&
               retained.source.x == 0 && retained.source.y == 0 &&
               retained.source.width == patch.width && retained.source.height == patch.height);
        window_gpu_release_layer(&retained);
        assert(g2d_device_stats(&first) == G2D_OK && first.native_batches == before.native_batches + 1 &&
               first.native_commands == before.native_commands + (draw == Draw::Outline ? 5 : 1) &&
               first.download_bytes == before.download_bytes &&
               first.upload_bytes == before.upload_bytes + (draw == Draw::Fill ? 0 : uint64_t(patch.width) * patch.height * 4));

        // An ordinary blend inside the crop still sees the resident fill or
        // bitmap, and a read across the crop also sees the CPU witness.
        decoded_picture = {{43, 89, 106, 39}, {201, 23, 76, 171}, {3, 91, 74, 0}, {89, 60, 99, 255}};
        G2DSurfaceView png{};
        assert(g2d_view_init_packed(&png, decoded_picture.data(), 2, 2, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
        const G2DRect image{0, 0, 2, 2};
        assert(g2d_composite(&reference, 11, 12, &png, &image, G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);
        do_xapi_DrawPNG(window_id, 11, 12, 2, 2, 1);
        assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == first.native_batches + 1 &&
               after.native_commands == first.native_commands + 2 &&
               after.download_bytes == first.download_bytes && after.upload_bytes == first.upload_bytes + 16);
        do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(received.data()));
        assert(std::memcmp(received.data(), expected.data(), w * h * sizeof(SHEET_BUFFER)) == 0);
        {
            WindowLifetimeGuard lifetime;
            window_paint_forget_window(&window);
        }
        live_paint_enabled = pump_paint_worker = false;
        worker_context = true;
        free_window_pixels();
        device.remove();
        assert(outstanding == 0 && live_allocations == 0);
    }
    puts("PASS first partial XAPI fill, outline and RGB bitmap with resident PNG blend and no pre-readback downloads");
}

static void test_first_window_blend_with_cpu_backing()
{
    constexpr unsigned w = 211, h = 113;
    const G2DRect area{8, 9, 172, 96};
    const G2DRect image{0, 0, area.width, area.height};
    const G2DColor changed_color{95, 29, 181, 241};
    enum class Change { None, Outside, Inside };
    for (const auto change : {Change::None, Change::Outside, Change::Inside})
    {
        reset_window(w, h);
        FakeDevice device;
        device.install_native();
        live_paint_enabled = pump_paint_worker = true;
        worker_context = false;

        std::vector<SHEET_BUFFER> expected(w * h), received(w * h);
        auto *backing = static_cast<SHEET_BUFFER *>(source.buffer);
        for (unsigned y = 0; y < h; ++y)
            for (unsigned x = 0; x < w; ++x)
            {
                const SHEET_BUFFER color{uint8_t(x * 23), uint8_t(y * 11), uint8_t(x + y * 5), uint8_t(x + y * 3)};
                expected[y * w + x] = backing[(27 + y) * source.width + 12 + x] = color;
            }
        G2DSurfaceView reference{};
        assert(g2d_view_init_packed(&reference, expected.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
        if (change == Change::Outside)
        {
            paint_wait_hook = [] {
                assert(!lifetime_depth && !spin_depth);
                WindowLifetimeGuard lifetime;
                assert(do_xapi_DrawRect_fill(window_id, 2, 3, 5, 5, 0x5f1db5f1));
            };
            const G2DRect changed{2, 3, 4, 3};
            assert(g2d_fill_rect(&reference, &changed, changed_color) == G2D_OK);
        }
        if (change == Change::Inside)
        {
            paint_wait_hook = [] {
                assert(!lifetime_depth && !spin_depth);
                WindowLifetimeGuard lifetime;
                assert(do_xapi_DrawRect_fill(window_id, 10, 14, 13, 16, 0x5f1db5f1));
            };
            const G2DRect changed{10, 14, 4, 3};
            assert(g2d_fill_rect(&reference, &changed, changed_color) == G2D_OK);
        }
        decoded_picture.resize(size_t(area.width) * area.height);
        for (unsigned i = 0; i < decoded_picture.size(); ++i)
            decoded_picture[i] = {uint8_t(i * 17), uint8_t(i * 19), uint8_t(i * 31), uint8_t(i * 23)};
        G2DSurfaceView picture{};
        assert(g2d_view_init_packed(&picture, decoded_picture.data(), area.width, area.height,
                                    G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
        assert(g2d_composite(&reference, area.x, area.y, &picture, &image, G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);

        G2DDeviceStats before{}, after{};
        assert(g2d_device_stats(&before) == G2D_OK);
        do_xapi_DrawPNG(window_id, area.x, area.y, area.width, area.height, 1);
        assert(!paint_wait_hook && window.automatic_paint == WindowPaintAdmission::Attempted);
        assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
               after.native_commands == before.native_commands + 2 && after.download_bytes == before.download_bytes &&
               after.upload_bytes == before.upload_bytes + uint64_t(area.width) * area.height * 8);
        lock_sheet_manager();
        const auto *retained = window_gpu_layer_locked(&source);
        const bool published = retained != nullptr;
        if (retained)
            assert(retained->x == area.x + 12 && retained->y == area.y + 27 &&
                   retained->source.width == area.width && retained->source.height == area.height);
        unlock_sheet_manager();
        assert(published == (change != Change::Inside));
        assert(source.buffer_generation == (published ? 2U : 1U));
        do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(received.data()));
        assert(std::memcmp(received.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)) == 0);
        {
            WindowLifetimeGuard lifetime;
            window_paint_forget_window(&window);
        }
        live_paint_enabled = pump_paint_worker = false;
        worker_context = true;
        free_window_pixels();
        device.remove();
        assert(outstanding == 0 && live_allocations == 0);
    }
    puts("PASS first XAPI blend on a CPU background, native crop batch and correct concurrent CPU writes");
}

static void test_disjoint_cpu_writes_and_resident_growth()
{
    constexpr unsigned w = 439, h = 132;
    const G2DRect initial{96, 16, 168, 101}, left{8, 16, 172, 101}, right{256, 16, 167, 101};
    reset_window(w, h);
    FakeDevice device;
    device.install_native();
    live_paint_enabled = pump_paint_worker = true;
    worker_context = false;

    std::vector<SHEET_BUFFER> expected(w * h, {3, 3, 3, 3}), readback(w * h);
    G2DSurfaceView reference{};
    assert(g2d_view_init_packed(&reference, expected.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_fill_rect(&reference, &initial, {23, 39, 74, 133}) == G2D_OK);
    {
        WindowLifetimeGuard lifetime;
        assert(do_xapi_DrawRect_fill(window_id, 96, 16, 263, 116, 0x17274a85));
    }
    auto previous = retained_layer();
    assert(source.buffer_generation == 2);
    G2DDeviceStats first{}, outside{}, filled{}, uploaded{};
    assert(g2d_device_stats(&first) == G2D_OK);
    const G2DRect edges[] = {{3, 12, 268, 1}, {3, 122, 268, 1}, {3, 13, 1, 109}, {270, 13, 1, 109}};
    for (const auto &edge : edges)
        assert(g2d_fill_rect(&reference, &edge, {87, 66, 134, 255}) == G2D_OK);
    const G2DRect small{1, 1, 7, 3};
    assert(g2d_fill_rect(&reference, &small, {171, 51, 62, 177}) == G2D_OK);
    SHEET_BUFFER_WOA rgb[] = {{67, 11, 98}, {129, 45, 201}};
    SHEET_BUFFER rgba[] = {{39, 72, 155, 0}, {199, 120, 41, 101}};
    {
        WindowLifetimeGuard lifetime;
        assert(do_xapi_DrawRect(window_id, 3, 12, 270, 122, 0x574286ff));
        assert(do_xapi_DrawRect_fill(window_id, 1, 1, 7, 3, 0xab333eb1));
        do_xapi_WriteBuffer(window_id, 24, 4, 2, 1, uint64_t(rgb));
        do_xapi_WriteBufferA(window_id, 40, 4, 2, 1, uint64_t(rgba));
        assert(do_xapi_DrawPoint(window_id, 288, 6, 0x6712b8a1));
    }
    expected[4 * w + 24] = {67, 11, 98, 255};
    expected[4 * w + 25] = {129, 45, 201, 255};
    expected[4 * w + 40] = rgba[0];
    expected[4 * w + 41] = rgba[1];
    expected[6 * w + 288] = {103, 18, 184, 161};
    decoded_picture = {{91, 129, 14, 194}, {19, 143, 141, 51}, {35, 89, 191, 0}, {14, 67, 96, 255}};
    G2DSurfaceView png{};
    assert(g2d_view_init_packed(&png, decoded_picture.data(), 2, 2, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    const G2DRect image{0, 0, 2, 2};
    assert(g2d_composite(&reference, 300, 4, &png, &image, G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);
    do_xapi_DrawPNG(window_id, 300, 4, 2, 2, 1);
    auto current = retained_layer();
    assert(current.image == previous.image && source.buffer_generation == 2);
    assert(g2d_device_stats(&outside) == G2D_OK && outside.native_batches == first.native_batches &&
           outside.download_bytes == first.download_bytes && outside.upload_bytes == first.upload_bytes);
    window_gpu_release_layer(&previous);
    window_gpu_release_layer(&current);

    assert(g2d_fill_rect(&reference, &left, {191, 17, 92, 217}) == G2D_OK);
    {
        WindowLifetimeGuard lifetime;
        assert(do_xapi_DrawRect_fill(window_id, 8, 16, 179, 116, 0xbf115cd9));
    }
    current = retained_layer();
    assert(current.x == 20 && current.y == 43 && current.source.width == 256 && current.source.height == 101);
    window_gpu_release_layer(&current);
    assert(device.first_batch_copy.x == 84 && device.first_batch_copy.width == 84 &&
           device.first_batch_copy.height == 101);
    assert(g2d_device_stats(&filled) == G2D_OK && filled.native_batches == outside.native_batches + 1 &&
           filled.native_commands == outside.native_commands + 2 && filled.upload_bytes == outside.upload_bytes &&
           filled.download_bytes == outside.download_bytes);

    std::vector<SHEET_BUFFER_WOA> stripe(size_t(right.width) * right.height);
    for (uint32_t y = 0; y < right.height; ++y)
        for (uint32_t x = 0; x < right.width; ++x)
        {
            const SHEET_BUFFER_WOA pixel{uint8_t(x * 7), uint8_t(y * 3), uint8_t(x + y)};
            stripe[size_t(y) * right.width + x] = pixel;
            expected[size_t(right.y + y) * w + right.x + x] = {pixel.r, pixel.g, pixel.b, 255};
        }
    {
        WindowLifetimeGuard lifetime;
        do_xapi_WriteBuffer(window_id, right.x, right.y, right.width, right.height, uint64_t(stripe.data()));
    }
    current = retained_layer();
    assert(current.x == 20 && current.y == 43 && current.source.width == 415 && current.source.height == 101);
    window_gpu_release_layer(&current);
    assert(g2d_device_stats(&uploaded) == G2D_OK && uploaded.native_batches == filled.native_batches + 1 &&
           uploaded.native_commands == filled.native_commands + 2 && uploaded.download_bytes == filled.download_bytes &&
           uploaded.upload_bytes == filled.upload_bytes + uint64_t(right.width) * right.height * 4);

    SHEET cpu_reference{};
    cpu_reference.buffer = expected.data();
    cpu_reference.width = w;
    cpu_reference.height = h;
    device.fail_download = true;
    {
        WindowLifetimeGuard lifetime;
        // This diagonal stays above the retained client crop even with the
        // fixed-point rasterizer's minor-axis rounding.
        assert(do_xapi_DrawLine(window_id, 75, 13, 122, 8, 0x6a8951fe));
        auto preserved = retained_layer();
        assert(preserved.source.width == 415 && source.buffer_generation == 4);
        window_gpu_release_layer(&preserved);
        assert(do_xapi_DrawPoint(window_id, 8, 16, 0xa9372100));
    }
    draw_line(nullptr, &cpu_reference, 75, 13, 122, 8, {106, 137, 81, 254});
    expected[16 * w + 8] = {169, 55, 33, 0};
    G2DDeviceStats pointed{};
    assert(g2d_device_stats(&pointed) == G2D_OK && pointed.native_batches == uploaded.native_batches + 1 &&
           pointed.native_commands == uploaded.native_commands + 2 &&
           pointed.download_bytes == uploaded.download_bytes && pointed.upload_bytes == uploaded.upload_bytes);
    assert(source.buffer_generation == 5 && !device.downloads);
    device.fail_download = false;

    // The last sample rounds from endpoint x=423 into x=422. Its CPU write
    // must materialize the resident final column even though the endpoints
    // alone appear disjoint.
    {
        WindowLifetimeGuard lifetime;
        assert(do_xapi_DrawLine(window_id, 438, 20, 423, 116, 0x97561b71));
    }
    draw_line(nullptr, &cpu_reference, 438, 20, 423, 116, {151, 86, 27, 113});
    assert(expected[116 * w + 422].r == 151 && expected[116 * w + 422].a == 113);
    assert(source.buffer_generation == 6 && device.downloads == 1 &&
           window.automatic_paint == WindowPaintAdmission::NeedsFullOverwrite);
    lock_sheet_manager();
    assert(!window_gpu_layer_locked(&source));
    unlock_sheet_manager();
    do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(readback.data()));
    assert(std::memcmp(readback.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)) == 0);

    for (unsigned i = 0; i < expected.size(); ++i)
        expected[i] = {uint8_t(i * 7), uint8_t(i * 13), uint8_t(i * 17), uint8_t(i * 31)};
    G2DDeviceStats before_replace{}, replaced{};
    assert(g2d_device_stats(&before_replace) == G2D_OK);
    {
        WindowLifetimeGuard lifetime;
        do_xapi_WriteBufferA(window_id, 0, 0, w, h, uint64_t(expected.data()));
    }
    assert(g2d_device_stats(&replaced) == G2D_OK && replaced.native_batches == before_replace.native_batches + 1 &&
           replaced.native_commands == before_replace.native_commands + 1 &&
           replaced.download_bytes == before_replace.download_bytes &&
           replaced.upload_bytes - before_replace.upload_bytes == expected.size() * sizeof(SHEET_BUFFER));
    assert(source.buffer_generation == 7 && window.automatic_paint == WindowPaintAdmission::Attempted);
    do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(readback.data()));
    assert(std::memcmp(readback.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)) == 0);
    window_paint_process_exit(&process);
    worker_context = true;
    live_paint_enabled = pump_paint_worker = false;
    free_window_pixels();
    device.remove();
    assert(outstanding == 0 && live_allocations == 0);
    puts("PASS resident point preserves alpha without downloads, disjoint line avoids readback, whole bitmap readmits GPU");
}

static void test_live_draw_across_backing()
{
    enum class Draw { Blend, Fill, Bitmap, Outline, ConcurrentBlend };
    constexpr unsigned w = 300, h = 160;
    const G2DRect old{64, 30, 172, 96}, patch{224, 14, 32, 80};
    const G2DColor base{23, 39, 74, 133}, color{191, 17, 92, 217};
    constexpr uint64_t background_pixels = 192 * 16 + 20 * 96;
    for (const auto draw : {Draw::Blend, Draw::Fill, Draw::Bitmap, Draw::Outline, Draw::ConcurrentBlend})
    {
        reset_window(w, h);
        FakeDevice device;
        device.install_native();
        live_paint_enabled = pump_paint_worker = true;
        worker_context = false;
        std::vector<SHEET_BUFFER> expected(w * h, {3, 3, 3, 3}), actual(w * h);
        G2DSurfaceView reference{};
        assert(g2d_view_init_packed(&reference, expected.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
        const G2DRect cpu_background{236, 20, 14, 56};
        assert(g2d_fill_rect(&reference, &cpu_background, {70, 139, 202, 203}) == G2D_OK);
        assert(g2d_fill_rect(&reference, &old, base) == G2D_OK);
        {
            WindowLifetimeGuard lifetime;
            assert(do_xapi_DrawRect_fill(window_id, 236, 20, 249, 75, 0x468bcacb));
            assert(do_xapi_DrawRect_fill(window_id, 64, 30, 235, 125, 0x17274a85));
        }
        auto resident = retained_layer();
        assert(resident.image && source.buffer_generation == 2 && resident.source.width == old.width);
        window_gpu_release_layer(&resident);

        G2DDeviceStats before{}, after{};
        assert(g2d_device_stats(&before) == G2D_OK);
        const bool blend = draw == Draw::Blend || draw == Draw::ConcurrentBlend;
        const bool raster = blend || draw == Draw::Bitmap;
        if (raster)
        {
            decoded_picture.resize(patch.width * patch.height);
            for (unsigned i = 0; i < decoded_picture.size(); ++i)
                decoded_picture[i] = {uint8_t(i * 17), uint8_t(i * 19), uint8_t(i * 31), uint8_t(i * 23)};
            G2DSurfaceView picture{};
            assert(g2d_view_init_packed(&picture, decoded_picture.data(), patch.width, patch.height,
                                        G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
            const G2DRect input{0, 0, patch.width, patch.height};
            if (draw == Draw::ConcurrentBlend)
            {
                paint_wait_hook = [] {
                    assert(!lifetime_depth && !spin_depth && source.buffer_generation == 2);
                    WindowLifetimeGuard lifetime;
                    assert(do_xapi_DrawPoint(window_id, 241, 45, 0x924bd2a4));
                    assert(source.buffer_generation == 2); // Outside the resident layer.
                };
                expected[45 * w + 241] = {146, 75, 210, 164};
            }
            if (blend)
            {
                assert(g2d_composite(&reference, patch.x, patch.y, &picture, &input, G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);
                do_xapi_DrawPNG(window_id, patch.x, patch.y, patch.width, patch.height, 1);
            }
            else
            {
                assert(g2d_blit(&reference, patch.x, patch.y, &picture, &input, G2D_COPY_RGBA, 0) == G2D_OK);
                WindowLifetimeGuard lifetime;
                do_xapi_WriteBufferA(window_id, patch.x, patch.y, patch.width, patch.height,
                                     uint64_t(decoded_picture.data()));
            }
        }
        else
        {
            const G2DRect edges[] = {{224, 14, 32, 1}, {224, 93, 32, 1}, {224, 15, 1, 78}, {255, 15, 1, 78}};
            if (draw == Draw::Outline)
                for (const auto &rect : edges) assert(g2d_fill_rect(&reference, &rect, color) == G2D_OK);
            else
                assert(g2d_fill_rect(&reference, &patch, color) == G2D_OK);
            WindowLifetimeGuard lifetime;
            assert((draw == Draw::Outline ? do_xapi_DrawRect : do_xapi_DrawRect_fill)(window_id,
                   224, 14, 255, 93, 0xbf115cd9));
        }
        assert(!paint_wait_hook && g2d_device_stats(&after) == G2D_OK);
        assert(after.native_batches == before.native_batches + 1 &&
               after.native_commands == before.native_commands + (draw == Draw::Outline ? 7 : 4));
        assert(after.upload_bytes == before.upload_bytes +
               (background_pixels + (raster ? patch.width * patch.height : 0)) * 4);
        WindowGpuLayer result{};
        lock_sheet_manager();
        window_gpu_snapshot_locked(&source, &result);
        unlock_sheet_manager();
        if (draw == Draw::ConcurrentBlend)
        {
            assert(!result.image && after.download_bytes == before.download_bytes + uint64_t(old.width) * old.height * 4);
        }
        else
        {
            assert(result.image && result.x == 76 && result.y == 41 &&
                   result.source.width == 192 && result.source.height == 112);
            assert(after.download_bytes == before.download_bytes);
        }
        window_gpu_release_layer(&result);
        do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(actual.data()));
        assert(std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(SHEET_BUFFER)) == 0);

        window_paint_process_exit(&process);
        worker_context = true;
        live_paint_enabled = pump_paint_worker = false;
        free_window_pixels();
        device.remove();
        assert(outstanding == 0 && live_allocations == 0);
    }
    puts("PASS crossing XAPI fill, outline, bitmap and blend retain GPU pixels; raced CPU backing uses current colors");
}

static void test_separated_live_window_draws()
{
    enum class Draw { Fill, Bitmap, Blend, ConcurrentFill };
    constexpr uint32_t w = 440, h = 440;
    constexpr uint32_t canvas_pixels = 368 * 156;
    for (const auto draw : {Draw::Fill, Draw::Bitmap, Draw::Blend, Draw::ConcurrentFill})
    {
        const bool vertical = draw == Draw::Bitmap;
        const G2DRect first = vertical ? G2DRect{66, 224, 130, 168} : G2DRect{24, 40, 160, 120};
        const G2DRect next = vertical ? G2DRect{40, 24, 120, 160} : G2DRect{224, 66, 168, 130};
        reset_window(w, h);
        FakeDevice device;
        device.install_native();
        device.fail_download = true;
        live_paint_enabled = pump_paint_worker = true;
        worker_context = false;

        std::vector<SHEET_BUFFER> expected(w * h, {3, 3, 3, 3}), actual(w * h);
        G2DSurfaceView reference{};
        assert(g2d_view_init_packed(&reference, expected.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
        const uint32_t gap_x = vertical ? 90 : 206, gap_y = vertical ? 210 : 102;
        {
            WindowLifetimeGuard lifetime;
            assert(do_xapi_DrawPoint(window_id, gap_x, gap_y, 0x781bc7be));
            assert(do_xapi_DrawPoint(window_id, next.x + 1, next.y + 1, 0x418eb8dd));
            assert(do_xapi_DrawRect_fill(window_id, first.x, first.y, first.x + first.width - 1,
                                        first.y + first.height - 1, 0x17274a85));
        }
        expected[gap_y * w + gap_x] = {120, 27, 199, 190};
        expected[(next.y + 1) * w + next.x + 1] = {65, 142, 184, 221};
        assert(g2d_fill_rect(&reference, &first, {23, 39, 74, 133}) == G2D_OK);
        auto previous = retained_layer();
        G2DDeviceStats before{}, after{};
        assert(source.buffer_generation == 2 && g2d_device_stats(&before) == G2D_OK);

        const bool blend = draw == Draw::Blend;
        const bool bitmap = draw == Draw::Bitmap;
        const bool raced = draw == Draw::ConcurrentFill;
        if (blend)
        {
            decoded_picture.resize(next.width * next.height);
            for (uint32_t i = 0; i < decoded_picture.size(); ++i)
                decoded_picture[i] = {uint8_t(i * 17), uint8_t(i * 19), uint8_t(i * 31), uint8_t(i * 23)};
            G2DSurfaceView picture{};
            assert(g2d_view_init_packed(&picture, decoded_picture.data(), next.width, next.height,
                                       G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
            const G2DRect input{0, 0, next.width, next.height};
            assert(g2d_composite(&reference, next.x, next.y, &picture, &input, G2D_BLEND_LEGACY_COVERAGE) == G2D_OK);
            do_xapi_DrawPNG(window_id, next.x, next.y, next.width, next.height, 1);
        }
        else if (bitmap)
        {
            std::vector<SHEET_BUFFER_WOA> rgb(next.width * next.height);
            for (uint32_t y = 0; y < next.height; ++y)
                for (uint32_t x = 0; x < next.width; ++x)
                {
                    const SHEET_BUFFER_WOA pixel{uint8_t(x * 17), uint8_t(y * 19), uint8_t(x + y)};
                    rgb[y * next.width + x] = pixel;
                    expected[(next.y + y) * w + next.x + x] = {pixel.r, pixel.g, pixel.b, 255};
                }
            WindowLifetimeGuard lifetime;
            do_xapi_WriteBuffer(window_id, next.x, next.y, next.width, next.height, uint64_t(rgb.data()));
        }
        else
        {
            if (raced)
            {
                paint_wait_hook = [] {
                    assert(!lifetime_depth && !spin_depth && source.buffer_generation == 2);
                    WindowLifetimeGuard lifetime;
                    assert(do_xapi_DrawPoint(window_id, 206, 102, 0x924bd2a4));
                    assert(source.buffer_generation == 2);
                };
                expected[gap_y * w + gap_x] = {146, 75, 210, 164};
            }
            assert(g2d_fill_rect(&reference, &next, {191, 17, 92, 217}) == G2D_OK);
            WindowLifetimeGuard lifetime;
            assert(do_xapi_DrawRect_fill(window_id, next.x, next.y, next.x + next.width - 1,
                                        next.y + next.height - 1, 0xbf115cd9));
        }
        assert(!paint_wait_hook && g2d_device_stats(&after) == G2D_OK);
        assert(after.native_batches == before.native_batches + 1);
        const uint32_t raster_pixels = next.width * next.height;
        const uint32_t backed_pixels = canvas_pixels - first.width * first.height - (blend ? 0 : raster_pixels);
        const uint32_t expected_upload = backed_pixels + (blend || bitmap ? raster_pixels : 0);
        assert(after.upload_bytes == before.upload_bytes + expected_upload * sizeof(SHEET_BUFFER));
        assert(after.native_commands == before.native_commands + (blend ? 4 : 5));
        assert(after.download_bytes == before.download_bytes && !device.downloads);
        auto current = retained_layer();
        if (raced)
            assert(current.image == previous.image && source.buffer_generation == 2);
        else
            assert(current.image != previous.image && source.buffer_generation == 3 &&
                   current.x == (vertical ? 40 : 24) + 12 && current.y == (vertical ? 24 : 40) + 27 &&
                   current.source.width == (vertical ? 156U : 368U) && current.source.height == (vertical ? 368U : 156U));
        window_gpu_release_layer(&previous);
        window_gpu_release_layer(&current);

        device.fail_download = false;
        do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(actual.data()));
        assert(std::memcmp(actual.data(), expected.data(), expected.size() * sizeof(SHEET_BUFFER)) == 0);
        window_paint_process_exit(&process);
        worker_context = true;
        live_paint_enabled = pump_paint_worker = false;
        free_window_pixels();
        device.remove();
        assert(outstanding == 0 && live_allocations == 0);
    }
    puts("PASS separated XAPI fill, bitmap and blend use one native batch and preserve CPU gap pixels");
}

static void test_window_recovers_after_native_storage_loss()
{
    constexpr unsigned w = 211, h = 113;
    const G2DRect patch{8, 9, 172, 96};
    reset_window(w, h);
    FakeDevice before, restarted;
    before.install_native();
    live_paint_enabled = pump_paint_worker = true;
    worker_context = false;
    {
        WindowLifetimeGuard lifetime;
        assert(do_xapi_DrawRect_fill(window_id, 8, 9, 179, 104, 0x17274aff));
    }
    auto lost = retained_layer();
    assert(lost.recover_on_loss && window.automatic_paint == WindowPaintAdmission::Attempted);
    const uint64_t generation = source.buffer_generation;
    before.fail_download = true;
    assert(window_gpu_materialize(&window) == -EIO);
    auto current = retained_layer();
    assert(current.image == lost.image && source.buffer_generation == generation && window.automatic_paint == WindowPaintAdmission::Attempted);
    window_gpu_release_layer(&current);
    assert_pixels(3, 3);

    before.remove();
    live_paint_enabled = false;
    assert(window_gpu_readback(lost) == G2D_IMAGE_LOST);
    const unsigned before_refresh = refreshes;
    assert(window_gpu_materialize(&window) == 0);
    assert(refreshes == before_refresh + 1 && source.buffer_generation == generation + 1 &&
           window.automatic_paint == WindowPaintAdmission::Initial);
    {
        WindowLifetimeGuard lifetime;
        assert(do_xapi_DrawPoint(window_id, 20, 24, 0x9e5281ff));
    }
    const auto *pixels = static_cast<const SHEET_BUFFER *>(source.buffer);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x)
        {
            const bool inside = x >= unsigned(patch.x) && x < unsigned(patch.x) + patch.width &&
                                y >= unsigned(patch.y) && y < unsigned(patch.y) + patch.height;
            const SHEET_BUFFER expected = x == 20 && y == 24 ? SHEET_BUFFER{158, 82, 129, 255}
                                         : inside ? SHEET_BUFFER{} : SHEET_BUFFER{3, 3, 3, 3};
            assert(std::memcmp(pixels + (y + 27) * source.width + x + 12, &expected, sizeof(expected)) == 0);
        }

    restarted.install_native();
    live_paint_enabled = true;
    {
        WindowLifetimeGuard lifetime;
        assert(do_xapi_DrawRect_fill(window_id, 0, 0, w - 1, h - 1, 0x215389ff));
    }
    current = retained_layer();
    assert(current.image != lost.image && restarted.native_submits == 1 && !restarted.downloads &&
           window.automatic_paint == WindowPaintAdmission::Attempted);
    const auto recovered_generation = source.buffer_generation;
    window_gpu_retire_lost(lost); // A capture from the retired driver cannot clear a newer publication.
    auto after = retained_layer();
    assert(after.image == current.image && recovered_generation == source.buffer_generation &&
           window.automatic_paint == WindowPaintAdmission::Attempted && refreshes == before_refresh + 1);
    window_gpu_release_layer(&lost);
    window_gpu_release_layer(&current);
    window_gpu_release_layer(&after);
    std::vector<SHEET_BUFFER> received(w * h);
    do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(received.data()));
    for (const auto &value : received)
        assert(value.r == 33 && value.g == 83 && value.b == 137 && value.a == 255);
    window_paint_process_exit(&process);
    worker_context = true;
    live_paint_enabled = pump_paint_worker = false;
    free_window_pixels();
    restarted.remove();
    assert(outstanding == 0 && live_allocations == 0);
    puts("PASS lost resident window allows CPU drawing and a new native repaint; transient readback and stale capture are safe");
}

static void test_full_window_storage_reuse()
{
    constexpr unsigned w = 193, h = 97;
    reset_window(w, h);
    FakeDevice device;
    device.install_native();
    live_paint_enabled = pump_paint_worker = true;
    worker_context = false;
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    const uint32_t colors[] = {0x1e4f6b91, 0x42c628d1, 0x7a5f0091, 0xc260ab60};
    G2DSurface *surfaces[4]{};
    for (unsigned i = 0; i < 4; ++i)
    {
        WindowLifetimeGuard lifetime;
        assert(do_xapi_DrawRect_fill(window_id, 0, 0, w - 1, h - 1, colors[i]));
        auto current = retained_layer();
        surfaces[i] = gfx_retained_image_surface(current.image);
        window_gpu_release_layer(&current);
    }
    assert(surfaces[0] != surfaces[1] && surfaces[0] == surfaces[2] && surfaces[1] == surfaces[3]);
    assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 4 &&
           after.native_commands == before.native_commands + 4 && after.cache_misses == before.cache_misses + 2 &&
           after.upload_bytes == before.upload_bytes && after.download_bytes == before.download_bytes);
    std::vector<SHEET_BUFFER> received(w * h);
    do_xapi_ReadBufferA(window_id, 0, 0, w, h, uint64_t(received.data()));
    for (const auto &pixel : received)
        assert(pixel.r == 0xc2 && pixel.g == 0x60 && pixel.b == 0xab && pixel.a == 0x60);
    {
        WindowLifetimeGuard lifetime;
        window_paint_forget_window(&window);
    }
    live_paint_enabled = pump_paint_worker = false;
    worker_context = true;
    free_window_pixels();
    device.remove();
    assert(outstanding == 0 && live_allocations == 0);
    puts("PASS full live XAPI writes use two resident surfaces, four device batches and no transfers");
}

static void test_gpu_images()
{
    for (unsigned scenario = 0; scenario < 6; ++scenario)
    {
        reset_window();
        FakeDevice device;
        device.install_native();
        if (scenario == 1) device.reject = true;
        if (scenario == 2) device.fail_download = true;
        if (scenario == 3) device.fail_create = true;
        if (scenario == 4) device.fail_poll = device.mutate_early = true;
        if (scenario == 5) device.hang = device.mutate_early = true;
        const int64_t token = begin();
        gpu_fills(token, 8, 0x27486a8b);
        std::vector<SHEET_BUFFER> expected(sw * sh, {3, 3, 3, 3});
        for (unsigned y = 27; y < 27 + height; ++y)
            for (unsigned x = 12; x < 12 + width; ++x) expected[y * sw + x] = {39, 72, 106, 139};
        G2DSurfaceView reference{};
        assert(g2d_view_init_packed(&reference, expected.data(), sw, sh, G2D_RGBA8888,
                                    G2D_ACCESS_READ_WRITE) == G2D_OK);
        SHEET_BUFFER rgba[16 * 8];
        SHEET_BUFFER_WOA rgb[8 * 8];
        const uint8_t alphas[]{0, 1, 10, 11, 64, 128, 254, 255};
        for (unsigned i = 0; i < 16 * 8; ++i) rgba[i] = {uint8_t(i), uint8_t(i * 7), 177, alphas[i % 8]};
        for (unsigned i = 0; i < 8 * 8; ++i) rgb[i] = {17, uint8_t(i * 3), 199};
        {
            WindowPaintCall call(XAPI_WRITEBUFFERA, token);
            do_xapi_WriteBufferA(token, 3, 4, 16, 8, uint64_t(rgba));
        }
        {
            WindowPaintCall call(XAPI_WRITEBUFFER, token);
            do_xapi_WriteBuffer(token, 5, 6, 8, 8, uint64_t(rgb));
        }
        for (unsigned y = 0; y < 8; ++y)
            for (unsigned x = 0; x < 16; ++x) expected[(y + 31) * sw + x + 15] = rgba[y * 16 + x];
        for (unsigned y = 0; y < 8; ++y)
            for (unsigned x = 0; x < 8; ++x)
            {
                const auto pixel = rgb[y * 8 + x];
                expected[(y + 33) * sw + x + 17] = {pixel.r, pixel.g, pixel.b, 255};
            }
        // Decoder-like storage has row padding and BGRA order. Each blend
        // mode must match the synchronous CPU reference, including endpoints.
        std::vector<uint8_t> image((16 * 4 + 12) * 8, 0xb7);
        for (unsigned y = 0; y < 8; ++y)
            for (unsigned x = 0; x < 16; ++x)
            {
                auto *pixel = image.data() + y * (16 * 4 + 12) + x * 4;
                pixel[0] = 199; pixel[1] = uint8_t(y * 21); pixel[2] = uint8_t(x * 13); pixel[3] = alphas[x % 8];
            }
        G2DSurfaceDesc desc{16, 8, 16 * 4 + 12, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
        G2DSurfaceView pixels{};
        assert(g2d_surface_wrap(&pixels, &desc, image.data(), image.size(), G2D_ACCESS_READ) == G2D_OK);
        {
            WindowPaintCall call(XAPI_DRAW_PNG, token);
            SHEET *target = window_paint_resolve_deferred(token)->WindowNodePtr->w_sheet;
            for (uint32_t mode = 0; mode <= G2D_BLEND_LEGACY_PEEK; ++mode)
            {
                G2DRect rect{-2, -1, 18, 10};
                const int x = 12 + int(mode) * 12, y = 31 + int(mode) * 6;
                if (!window_paint_image(target, x, y, pixels, rect, G2D_OP_COMPOSITE, mode))
                {
                    G2DSurfaceView output{};
                    assert(g2d_view_init_packed(&output, target->buffer, sw, sh, G2D_RGBA8888,
                                                G2D_ACCESS_READ_WRITE) == G2D_OK);
                    assert(g2d_composite(&output, x, y, &pixels, &rect, mode) == G2D_OK);
                }
                assert(g2d_composite(&reference, x, y, &pixels, &rect, mode) == G2D_OK);
            }
        }
        // Accepted commands own immutable snapshots after each syscall.
        std::memset(rgba, 0xfe, sizeof(rgba));
        std::memset(rgb, 0xfd, sizeof(rgb));
        image.clear(); image.shrink_to_fit();
        assert_pixels(3, 3);
        G2DQueueStats before{}, after{};
        assert(g2d_queue_stats(&before) == G2D_OK);
        assert(finish(token) == 0);
        assert(g2d_queue_stats(&after) == G2D_OK);
        if (!scenario)
        {
            assert(device.native_submits == 1 && after.device_commands - before.device_commands == 14);
            assert(after.cpu_commands == before.cpu_commands);
        }
        assert(!std::memcmp(source.buffer, expected.data(), expected.size() * sizeof(SHEET_BUFFER)));
        window_paint_process_exit(&process);
        free_window_pixels();
        device.remove();
        assert(outstanding == 0 && live_allocations == 0);
    }

    // Failure while snapshotting or submitting an image must flush older
    // fills before the synchronous fallback, never overwrite the image later.
    for (int failure = 0; failure < 28; ++failure)
    {
        reset_window();
        FakeDevice device;
        device.install_native();
        const int64_t token = begin();
        gpu_fills(token, 8, 0x193957ff);
        SHEET_BUFFER input[8 * 8];
        for (auto &pixel : input) pixel = {201, 101, 51, 71};
        fail_after = failure;
        {
            WindowPaintCall call(XAPI_WRITEBUFFERA, token);
            do_xapi_WriteBufferA(token, 4, 5, 8, 8, uint64_t(input));
        }
        assert(finish(token) == 0);
        fail_after = -1;
        const auto *pixels = static_cast<SHEET_BUFFER *>(source.buffer);
        assert(pixels[27 * sw + 12].r == 25);
        assert(!std::memcmp(&pixels[32 * sw + 16], &input[0], sizeof(SHEET_BUFFER)));
        window_paint_process_exit(&process);
        free_window_pixels();
        device.remove();
        assert(outstanding == 0 && live_allocations == 0);
    }

    reset_window();
    FakeDevice device;
    device.install_native();
    int64_t token = begin();
    gpu_fills(token, 8, 0x21436587);
    {
        WindowPaintCall call(XAPI_WRITEBUFFERA, token);
        // An overflowing source address must not wrap into a different page.
        do_xapi_WriteBufferA(token, 0, 0, 16, 8, UINT64_MAX - 2);
    }
    assert(finish(token) == 0);
    assert(static_cast<SHEET_BUFFER *>(source.buffer)[27 * sw + 12].r == 33);
    token = begin();
    gpu_fills(token, 8, 0x31415926);
    {
        WindowPaintCall call(XAPI_WRITEBUFFERA, token);
        SHEET_BUFFER input[8 * 8];
        for (auto &pixel : input) pixel = {99, 99, 99, 99};
        rejected_user_begin = uintptr_t(input + 8);
        rejected_user_end = uintptr_t(input + 16);
        do_xapi_WriteBufferA(token, 0, 0, 8, 8, uint64_t(input));
        rejected_user_begin = rejected_user_end = 0;
    }
    assert(finish(token) == 0);
    assert(static_cast<SHEET_BUFFER *>(source.buffer)[27 * sw + 12].r == 49);
    // A self-copy sees older deferred fills, rather than stale CPU pixels.
    token = begin();
    gpu_fills(token, 8, 0x51617181);
    {
        WindowPaintCall call(XAPI_WRITEBUFFERA, token);
        SHEET *sheet = window_paint_resolve_deferred(token)->WindowNodePtr->w_sheet;
        G2DSurfaceView view{};
        assert(g2d_view_init_packed(&view, sheet->buffer, sw, sh, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
        assert(window_paint_image(sheet, 16, 32, view, {12, 27, 8, 8}, G2D_OP_BLIT, G2D_COPY_RGBA));
    }
    assert(finish(token) == 0);
    assert(static_cast<SHEET_BUFFER *>(source.buffer)[32 * sw + 16].r == 81);
    token = begin();
    {
        WindowPaintCall call(XAPI_WRITEBUFFERA, token);
        SHEET_BUFFER last{133, 155, 177, 199};
        do_xapi_WriteBufferA(token, width - 1, height - 1, UINT32_MAX, UINT32_MAX, uint64_t(&last));
    }
    assert(finish(token) == 0);
    assert(static_cast<SHEET_BUFFER *>(source.buffer)[(27 + height - 1) * sw + 12 + width - 1].r == 133);
    token = begin();
    {
        WindowPaintCall call(XAPI_WRITEBUFFERA, token);
        SHEET_BUFFER input[8 * 8]{};
        do_xapi_WriteBufferA(token, 0, 0, 8, 8, uint64_t(input));
    }
    assert(finish(token, false) == 0);
    assert(static_cast<SHEET_BUFFER *>(source.buffer)[27 * sw + 12].r == 81);
    window_paint_process_exit(&process);
    free_window_pixels();
    device.remove();
    assert(outstanding == 0 && live_allocations == 0);
    puts("PASS GPU paint RGB/RGBA snapshots, padded BGRA blending, order, OOM and cancellation");
}

int main()
{
    reset_window();
    assert(begin(0) == -EINVAL && begin(window_id, 0) == -EINVAL);
    assert(begin(1234) == -EBADF && begin(window_id, width + 1) == -EAGAIN);
    fail_allocation = true;
    assert(begin() == -ENOMEM);
    fail_allocation = false;
    int64_t token = begin();
    assert(token > 0 && window_paint_is_handle(token));
    assert(begin() == -EBUSY);
    fill(token, 7);
    assert_pixels(3, 3); // No intermediate clear/draw is visible to composition.
    {
        WindowPaintCall forbidden(XAPI_CLOSE_WINDOW, token);
        assert(!forbidden.valid);
    }
    std::thread stranger([&] {
        Task task{&process, 0}; current_task = &task;
        WindowPaintCall call(XAPI_DRAW_RECT_FILL, token);
        assert(!call.valid && !window_paint_resolve(token));
        assert(finish(token) == -EBADF);
        task.parent_group = &other_process;
        assert(!window_paint_resolve(token));
    });
    stranger.join();
    assert(finish(token) == 0 && refreshes == 1 && mutations == 1);
    assert_pixels(7, 3);
    assert(finish(token) == -EBADF);
    // The target is absent from screen.start. Text still renders there, with
    // the live sheet unchanged until commit, and refresh remains deferred.
    token = begin();
    {
        WindowPaintCall call(XAPI_DRAW_TEXT, token);
        assert(call.valid);
        SHEET *target = window_paint_resolve(token)->WindowNodePtr->w_sheet;
        assert(screen.start != target);
        char text[] = "A";
        uint32_t text_width = 0;
        unsigned before = refreshes;
        ttf_draw_legacy(&screen, target, text, {201, 90, 30, 255}, 12, 27, 10, false, false, &text_width);
        assert(text_width == 2 && refreshes == before);
        assert(((SHEET_BUFFER *)target->buffer)[27 * sw + 12].r == 201);
        assert_pixels(7, 3);
        assert(window_paint_refresh(window_paint_resolve(token), 12, 27, 14, 29));
    }
    assert(finish(token) == 0);
    assert(((SHEET_BUFFER *)source.buffer)[27 * sw + 12].r == 201);
    token = begin(); fill(token, 7); assert(finish(token) == 0);
    const unsigned warm_allocations = allocations.load();
    for (unsigned i = 0; i < 10; ++i)
    {
        int64_t next = begin(); assert(next > 0 && next != token);
        assert(!window_paint_resolve(token));
        fill(next, 9);
        assert(finish(next, false) == 0);
    }
    assert(allocations == warm_allocations); // Reuse backing storage across frames.
    assert_pixels(7, 3);
    token = begin(); fill(token, 11);
    void *old_buffer = source.buffer;
    void *replacement = test_allocate(sw * sh * sizeof(SHEET_BUFFER));
    std::memcpy(replacement, old_buffer, sw * sh * sizeof(SHEET_BUFFER));
    lock_sheet_manager();
    source.buffer = replacement;
    ++source.buffer_generation;
    unlock_sheet_manager();
    test_free(old_buffer);
    assert(finish(token) == -EAGAIN); // Includes resize away and back to the same dimensions.
    assert_pixels(7, 3);

    // Composition may run concurrently but sees only completed client frames.
    std::atomic<bool> stop{false};
    std::thread compositor([&] {
        while (!stop)
        {
            lock_sheet_manager();
            auto *p = (SHEET_BUFFER *)source.buffer;
            unsigned char first = p[27 * sw + 12].r;
            for (unsigned y = 27; y < 27 + height; ++y)
                for (unsigned x = 12; x < 12 + width; ++x) assert(p[y * sw + x].r == first);
            unlock_sheet_manager();
        }
    });
    for (unsigned i = 0; i < 80; ++i)
    {
        token = begin(); assert(token > 0);
        fill(token, (unsigned char)(20 + i));
        assert(finish(token) == 0);
    }
    stop = true; compositor.join();

    // Closing/exiting detaches the registry; an in-flight graphics call still
    // pins its unpublished buffer until its final read has returned.
    token = begin();
    {
        WindowPaintCall call(XAPI_DRAW_RECT_FILL, token);
        WINDOW_HANDLE *handle = window_paint_resolve(token);
        unsigned before = outstanding.load();
        std::thread closer([] {
            window_lifetime_lock();
            window_paint_forget_window(&window);
            manager.start = nullptr;
            window_lifetime_unlock();
        });
        closer.join();
        assert(outstanding == before);
        std::memset(handle->WindowNodePtr->w_sheet->buffer, 17, sw * sh * sizeof(SHEET_BUFFER));
        assert(!window_paint_resolve(token) && finish(token) == -EBADF);
    }
    assert(outstanding == 1);
    free_window_pixels();

    // Two threads starting a first frame simultaneously must publish a single
    // context for their window; the losing begin reports contention.
    reset_window();
    synchronize_allocations = true;
    int64_t tokens[2] = {};
    std::atomic<unsigned> finished{0};
    auto racer = [&](unsigned i) {
        Task task{&process, 0}; current_task = &task;
        tokens[i] = begin();
        ++finished;
        while (finished.load() != 2) std::this_thread::yield();
        if (tokens[i] > 0) assert(finish(tokens[i], false) == 0);
    };
    std::thread a(racer, 0), b(racer, 1);
    a.join(); b.join(); synchronize_allocations = false;
    assert((tokens[0] > 0 && tokens[1] == -EBUSY) || (tokens[1] > 0 && tokens[0] == -EBUSY));
    window_paint_process_exit(&process);
    free_window_pixels();
    assert(outstanding == 0);

    test_gpu_transactions();
    test_gpu_images();
    test_read_and_refresh_keep_resident_image();
    test_live_window_draws();
    test_live_window_text();
    test_first_partial_window_draws();
    test_first_window_blend_with_cpu_backing();
    test_disjoint_cpu_writes_and_resident_growth();
    test_live_draw_across_backing();
    test_separated_live_window_draws();
    test_window_recovers_after_native_storage_loss();
    test_full_window_storage_reuse();
    test_first_paint_patch(false);
    test_first_paint_patch(true);
    test_resident_transactions();
    test_resident_strokes();
    test_retained_resize();
    test_retained_snapshot_boundaries();
    test_split_paint_with_retained_seed();
    test_full_paint_initialization();
    test_partial_paint_rotates_retired_surfaces();
    test_separated_paint_damage(true);
    test_separated_paint_damage(false);
    test_desktop_paint_checkpoint();
    test_desktop_wallpaper_checkpoint();
    test_desktop_bitmap_reuse();
    test_paint_spare_budget();
}
