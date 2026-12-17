#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <test_platform.h>
#include <graphics/highlight.h>
#include <graphics/highlight_timeline.h>
#include <highlight_notice.h>
#include <ime_utf8.h>
#include <ttf.h>

thread_local unsigned test_spin_depth;
static thread_local tcb_t caller;
static thread_local const char *readable;
static thread_local size_t readable_size;
static bool reset_during_copy, fail_raster, signed_ink;
static std::atomic<bool> fail_allocation;
static std::atomic<int> allocated;
static page_directory_t directory;
static TestProcess process = {&directory};
static UserInfo identity = {XUT_Admin};
static TestTask task = {&process, &identity};
static SHEET_INFO screen = {640, 480};
static SHEET dock_sheet;
static XWM_INFO windows;
SHEET_INFO *sht_img = &screen;
SHEET *dock_ct_sheet = &dock_sheet;
XWM_INFO *xwmii = &windows;
bool have_full_screen_app;
static bool session_ready = true, dock_exists = true;
static unsigned window_lock_depth, raster_count;
static uint64_t last_tick;
static std::vector<int> rasterized;
struct Rect { int x1, y1, x2, y2; };
static std::vector<Rect> damage;
int test_dispatch(uint64_t style, uint64_t text);

void *test_allocate(size_t bytes)
{
    assert(test_spin_depth == 0);
    if (fail_allocation.exchange(false)) return nullptr;
    void *result = std::malloc(bytes);
    if (result) ++allocated;
    return result;
}

void test_free(void *pointer)
{
    assert(test_spin_depth == 0);
    if (pointer) --allocated;
    std::free(pointer);
}

tcb_t get_current_task() { return caller; }
bool user_session_is_ready() { return session_ready; }

bool copy_from_user_pagedir(page_directory_t *pagedir, void *out, const void *in, size_t bytes)
{
    assert(test_spin_depth == 0 && pagedir == &directory);
    if (reset_during_copy)
    {
        reset_during_copy = false;
        highlight_notice_reset_session();
    }
    uintptr_t offset = (uintptr_t)in - (uintptr_t)readable;
    if (bytes > readable_size || offset > readable_size - bytes) return false;
    memcpy(out, in, bytes);
    return true;
}

int chartorune(Rune *rune, const char *text)
{
    size_t n = ime_utf8_scalar_bytes(text, 4);
    assert(n);
    unsigned value = (unsigned char)text[0] & (n == 1 ? 0x7f : (1U << (7 - n)) - 1);
    for (size_t i = 1; i < n; ++i) value = (value << 6) | ((unsigned char)text[i] & 0x3f);
    *rune = (int)value;
    return (int)n;
}

void TTF_Measure(int *runes, unsigned *width, unsigned *height, int)
{
    assert(test_spin_depth == 0 && window_lock_depth == 0);
    *width = 0;
    for (unsigned i = 0; runes[i]; ++i) *width += runes[i] > 127 ? 12 : 8;
    if (*width > 2560) *width = 2560;
    *height = 12;
}

bool text_measure(const char *text, int size, bool, XTextMetrics *metrics)
{
    int runes[XHIGHLIGHT_TEXT_MAX + 4];
    unsigned i = 0;
    for (const char *p = text; p && *p;) p += chartorune(&runes[i++], p);
    runes[i] = 0;
    unsigned width, height;
    TTF_Measure(runes, &width, &height, size);
    *metrics = {};
    metrics->advance_x = width;
    metrics->reference_top = -10;
    metrics->reference_bottom = 2;
    metrics->ink_left = signed_ink ? -3 : 0;
    metrics->ink_top = signed_ink ? -2 : 0;
    metrics->ink_right = width + (signed_ink ? 3 : 0);
    metrics->ink_bottom = height + (signed_ink ? 2 : 0);
    return true;
}

bool ttf_text_draw(SHEET *target, const XTextRequest *request, const char *text, XTextMetrics *)
{
    assert(!test_spin_depth && !window_lock_depth);
    ++raster_count;
    rasterized.clear();
    for (const char *p = text; *p;)
    {
        Rune rune;
        p += chartorune(&rune, p);
        rasterized.push_back(rune);
    }
    assert(request->style.anchor == XTEXT_ANCHOR_REFERENCE);
    assert(request->x == (signed_ink ? 3 : 0) && request->y == (signed_ink ? 2 : 0));
    if (fail_raster) return false;
    auto *pixels = (SHEET_BUFFER *)target->buffer;
    for (size_t i = 0; i < (size_t)target->width * target->height; ++i) pixels[i] = {255, 255, 255, 255};
    return true;
}

void window_lifetime_lock()
{
    assert(test_spin_depth == 0 && window_lock_depth == 0);
    ++window_lock_depth;
}

void window_lifetime_unlock() { assert(window_lock_depth-- == 1); }

WINDOWLS *find_window_by_exe_path(XWM_INFO *, const char *)
{
    assert(window_lock_depth == 1);
    static WINDOWLS window;
    return dock_exists ? &window : nullptr;
}

void refresh_part_sheet(SHEET_INFO *info, int x1, int y1, int x2, int y2)
{
    assert(test_spin_depth == 0 && window_lock_depth == 0 && info == sht_img);
    assert(x1 < x2 && y1 < y2);
    damage.push_back({x1, y1, x2, y2});
}

static int user_post(unsigned style, const char *text, UserType type = XUT_Admin)
{
    identity.user_type = type;
    caller = &task;
    readable = text;
    readable_size = text ? strlen(text) + 1 : 0;
    return test_dispatch(style, (uintptr_t)text);
}

static HighlightNotice *take(unsigned style, const char *text = nullptr)
{
    HighlightNotice *item = highlight_notice_take();
    assert(item && item->style == style && !item->queued);
    if (text) assert(strcmp(item->text, text) == 0);
    return item;
}

static void release(unsigned style, const char *text = nullptr)
{
    highlight_notice_release(take(style, text));
}

static void tick(uint64_t ns)
{
    last_tick = ns;
    graphics_highlight_tick(ns);
}

static std::vector<SHEET_BUFFER> pixels()
{
    std::vector<SHEET_BUFFER> result(screen.scrx * 100, {9, 8, 7, 33});
    graphics_highlight_compose(result.data(), 0, 0, (int)screen.scrx, 100);
    return result;
}

static bool same(SHEET_BUFFER a, SHEET_BUFFER b)
{
    return memcmp(&a, &b, sizeof(a)) == 0;
}

static Rect bounds(const std::vector<SHEET_BUFFER> &image)
{
    Rect rect = {(int)screen.scrx, 100, 0, 0};
    for (int y = 0; y < 100; ++y)
        for (int x = 0; x < (int)screen.scrx; ++x)
            if (!same(image[y * screen.scrx + x], {9, 8, 7, 33}))
            {
                if (x < rect.x1) rect.x1 = x;
                if (y < rect.y1) rect.y1 = y;
                if (x + 1 > rect.x2) rect.x2 = x + 1;
                if (y + 1 > rect.y2) rect.y2 = y + 1;
            }
    return rect;
}

static void permissions()
{
    assert(highlight_notice_post(XHIGHLIGHT_IMPORTANT, "before graphics") == -ENODEV);
    highlight_notice_set_backend(true);
    for (UserType type : {XUT_Root, XUT_System, XUT_Admin, XUT_Visitor, XUT_Custom})
        for (unsigned style = 1; style <= 5; ++style)
        {
            bool allowed = type <= XUT_System || (style != XHIGHLIGHT_ALERT && style != XHIGHLIGHT_WARNING);
            assert(user_post(style, "copy", type) == (allowed ? 0 : -EPERM));
            if (allowed) release(style, "copy");
        }
    assert(user_post(0, "invalid") == -EINVAL);
    assert(user_post(6, "invalid") == -EINVAL);
    assert(highlight_notice_post_user(0x100000001ULL, 1) == -EINVAL);
    assert(user_post(1, nullptr) == -EFAULT);
    assert(user_post(1, "") == -EINVAL);
    for (const char *bad : {"\x80", "\xc0\xaf", "\xed\xa0\x80", "\xf4\x90\x80\x80"})
        assert(user_post(1, bad) == -EINVAL);
    std::string maximum(1024, 'a'), excessive(1025, 'a');
    assert(user_post(1, maximum.c_str()) == 0);
    release(1, maximum.c_str());
    assert(user_post(1, excessive.c_str()) == -ENAMETOOLONG);
    char mutable_text[] = "owned";
    assert(user_post(1, mutable_text) == 0);
    mutable_text[0] = 'X';
    release(1, "owned");
    assert(user_post(1, "a\nb\tc\x1b") == 0);
    release(1, "a b c ");
    readable = "fault";
    readable_size = 3;
    assert(highlight_notice_post_user(1, (uintptr_t)readable) == -EFAULT);
    fail_allocation = true;
    assert(user_post(1, "oom") == -ENOMEM);
    reset_during_copy = true;
    assert(user_post(1, "changed session") == -EAGAIN);
    caller = nullptr;
    assert(highlight_notice_post_user(1, 1) == -ESRCH);
    caller = &task;
    task.user_info = nullptr;
    assert(highlight_notice_post_user(1, 1) == -ESRCH);
    task.user_info = &identity;
}

static void priority()
{
    highlight_notice_set_backend(true);
    assert(user_post(5, "E-Z") == 0);
    assert(user_post(5, "E-X", XUT_System) == 0);
    assert(user_post(1, "A-Z") == 0);
    assert(user_post(1, "A-X", XUT_Root) == 0);
    assert(user_post(2, "B-Z") == 0);
    assert(user_post(2, "B-X", XUT_System) == 0);
    assert(highlight_notice_post(3, "C") == 0);
    assert(highlight_notice_post(4, "D") == 0);
    for (auto expected : {"D", "C", "B-X", "B-Z", "A-X", "A-Z", "E-Z", "E-X"})
    {
        auto *item = highlight_notice_take();
        assert(item && strcmp(item->text, expected) == 0);
        highlight_notice_release(item);
    }
    assert(user_post(1, "old") == 0);
    auto *active = take(1);
    uint64_t sequence = active->sequence;
    assert(user_post(1, "new") == 0 && highlight_notice_post(4, "urgent") == 0);
    highlight_notice_requeue(active);
    assert(highlight_notice_pending(true));
    release(4);
    active = take(1, "old");
    assert(active->sequence == sequence);
    highlight_notice_release(active);
    release(1, "new");
}

static void capacity()
{
    highlight_notice_set_backend(true);
    assert(highlight_notice_post(5, "active") == 0);
    auto *active = take(5);
    for (unsigned i = 1; i < 112; ++i) assert(highlight_notice_post(5, "normal") == 0);
    assert(highlight_notice_post(1, "full") == -EAGAIN);
    for (unsigned i = 0; i < 16; ++i) assert(highlight_notice_post(4, "reserved") == 0);
    assert(highlight_notice_post(4, "full") == -EAGAIN);
    highlight_notice_requeue(active);
    for (unsigned i = 0; i < 16; ++i) release(4);
    release(5, "active");
    for (unsigned i = 1; i < 112; ++i) release(5);
    assert(!highlight_notice_take());
    assert(highlight_notice_post(1, "recovered") == 0);
    release(1);
}

static void sessions()
{
    highlight_notice_set_backend(true);
    assert(user_post(2, "checked out") == 0);
    auto *active = take(2);
    assert(user_post(1, "old session") == 0 && highlight_notice_post(1, "kernel") == 0);
    highlight_notice_reset_session();
    assert(!highlight_notice_session_valid(active->session));
    highlight_notice_requeue(active);
    release(1, "kernel");
    assert(!highlight_notice_take());
    assert(user_post(5, "new session") == 0);
    release(5);
    assert(highlight_notice_post(4, "checked out kernel") == 0);
    active = take(4);
    for (unsigned style = 1; style <= 5; ++style) assert(highlight_notice_post(style, "cleanup") == 0);
    highlight_notice_set_backend(false);
    assert(!highlight_notice_pending() && !highlight_notice_session_valid(0));
    highlight_notice_requeue(active);
    assert(allocated == 0);
    highlight_notice_set_backend(true);
    capacity();
}

static void concurrency()
{
    highlight_notice_set_backend(true);
    std::vector<std::thread> producers;
    for (unsigned cpu = 0; cpu < 4; ++cpu)
        producers.emplace_back([cpu] {
            for (unsigned i = 0; i < 24; ++i)
            {
                char text[32];
                snprintf(text, sizeof(text), "cpu%u-%u", cpu, i);
                assert(highlight_notice_post(i % 5 + 1, text) == 0);
            }
        });
    for (auto &thread : producers) thread.join();
    uint64_t sequences[7] = {};
    unsigned previous_priority = 0, count = 0;
    while (auto *item = highlight_notice_take())
    {
        assert(item->priority >= previous_priority && item->sequence > sequences[item->priority]);
        previous_priority = item->priority;
        sequences[item->priority] = item->sequence;
        ++count;
        highlight_notice_release(item);
    }
    assert(count == 96);
}

static void timing()
{
    HighlightTimeline value;
    highlight_timeline_start(&value, 0, false);
    auto sample = highlight_timeline_sample(&value, 250000000);
    assert(sample.width == 57344 && sample.alpha == 0 && !sample.finished);
    sample = highlight_timeline_sample(&value, 500000000);
    assert(sample.width == 65536 && sample.alpha == 0);
    assert(highlight_timeline_sample(&value, 625000000).alpha == 32768);
    assert(highlight_timeline_sample(&value, 750000000).alpha == 65536);
    assert(highlight_timeline_sample(&value, 5750000000).alpha == 65536);
    assert(highlight_timeline_sample(&value, 5875000000).alpha == 32768);
    sample = highlight_timeline_sample(&value, 6250000000);
    assert(sample.width == 57344 && sample.alpha == 0);
    assert(!highlight_timeline_sample(&value, 6499999999).finished);
    assert(highlight_timeline_sample(&value, 6500000000).finished);
    highlight_timeline_start(&value, 0, true);
    assert(!highlight_timeline_sample(&value, 11499999999).finished);
    assert(highlight_timeline_sample(&value, 11500000000).finished);
    highlight_timeline_start(&value, 0, false);
    assert(highlight_timeline_interrupt(&value, 625000000));
    assert(!highlight_timeline_interrupt(&value, 625000001));
    assert(highlight_timeline_sample(&value, 625000000).alpha == 32768);
    assert(highlight_timeline_sample(&value, 750000000).alpha == 0);
    assert(highlight_timeline_sample(&value, 1250000000).finished);
    highlight_timeline_start(&value, UINT64_MAX - 249999999, false);
    assert(highlight_timeline_sample(&value, 0).width == 57344);
}

static void rendering()
{
    graphics_highlight_initialize();
    assert(user_post(1, "AAAA") == 0);
    dock_exists = false;
    tick(5000000000);
    assert(raster_count == 0);
    dock_exists = true;
    tick(6000000000);
    auto rect = bounds(pixels());
    assert(rect.x2 - rect.x1 == 6 && rect.x1 + rect.x2 == 640 && rect.y1 == 40 && rect.y2 == 64);
    tick(6500000000);
    auto full = pixels();
    rect = bounds(full);
    assert(rect.x2 - rect.x1 == 62 && rect.x1 + rect.x2 == 640);
    assert(same(full[50 * 640 + rect.x1], {0, 0xa2, 0xe8, 255}));
    assert(same(full[50 * 640 + 320], {0, 0x63, 0x8e, 255}));
    tick(6625000000);
    auto half = pixels()[50 * 640 + 320];
    assert(half.r >= 127 && half.r <= 128 && half.g > 0x63 && half.b > 0x8e);
    tick(6750000000);
    assert(same(pixels()[50 * 640 + 320], {255, 255, 255, 255}));
    size_t count = damage.size();
    tick(8000000000);
    assert(damage.size() == count && raster_count == 1);
    tick(12000000000);
    assert(same(pixels()[50 * 640 + 320], {0, 0x63, 0x8e, 255}));
    tick(12500000000);
    assert(bounds(pixels()).x2 == 0);
}

static void bearing_rendering()
{
    signed_ink = true;
    graphics_highlight_initialize();
    assert(user_post(1, "AAAA") == 0);
    tick(0);
    tick(750000000);
    auto image = pixels();
    auto rect = bounds(image);
    // Logical advance is 32; ink extends 3 px on both sides and 2 px vertically.
    assert(rect.x2 - rect.x1 == 62);
    assert(same(image[44 * 640 + 301], {255, 255, 255, 255}));
    assert(same(image[59 * 640 + 338], {255, 255, 255, 255}));
    assert(!same(image[43 * 640 + 301], {255, 255, 255, 255}));
    assert(!same(image[44 * 640 + 300], {255, 255, 255, 255}));
    assert(raster_count == 1);
}

static std::string last_text()
{
    return std::string(rasterized.begin(), rasterized.end());
}

static void replay()
{
    graphics_highlight_initialize();
    assert(user_post(1, "A-first") == 0);
    tick(0);
    tick(750000000);
    assert(user_post(1, "A-later") == 0 && highlight_notice_post(4, "D-first") == 0);
    tick(1000000000);
    tick(1750000000);
    assert(last_text() == "D-first");
    tick(2500000000);
    assert(highlight_notice_post(4, "D-second") == 0);
    tick(3000000000);
    assert(last_text() == "D-first" && raster_count == 2);
    tick(13250000000);
    assert(last_text() == "D-second");
    tick(24750000000);
    assert(last_text() == "A-first");
    tick(25500000000);
    tick(30499999999);
    assert(same(pixels()[50 * 640 + 320], {255, 255, 255, 255}));
    tick(31250000000);
    assert(last_text() == "A-later");
    tick(37750000000);
    assert(bounds(pixels()).x2 == 0 && !highlight_notice_pending());
}

static void interrupt_stage(unsigned milliseconds)
{
    graphics_highlight_initialize();
    assert(user_post(1, "replay") == 0);
    tick(0);
    uint64_t when = (uint64_t)milliseconds * 1000000;
    assert(highlight_notice_post(4, "warning") == 0);
    tick(when);
    // The outgoing visual finishes within 750ms; complete before that frame
    // is checked for preemption so a finished notice is never replayed.
    tick(when + 750000000);
    assert(last_text() == "warning");
    uint64_t warning_start = milliseconds == 6500 ? when : when + 750000000;
    tick(warning_start + 11500000000ULL);
    if (milliseconds == 6500) assert(bounds(pixels()).x2 == 0);
    else
    {
        assert(last_text() == "replay");
        tick(warning_start + 18000000000ULL);
        assert(bounds(pixels()).x2 == 0);
    }
}

static void dock()
{
    graphics_highlight_initialize();
    assert(user_post(5, "success") == 0);
    tick(0);
    tick(750000000);
    auto whole = pixels();
    std::vector<SHEET_BUFFER> base(640 * 100, {11, 22, 33, 44});
    auto snapshot = base;
    graphics_highlight_compose(snapshot.data(), 0, 0, 640, 100);
    assert(same(base[50 * 640 + 320], {11, 22, 33, 44}));
    assert(same(snapshot[0], base[0]) && !same(snapshot[50 * 640 + 320], base[0]));
    // A completely repainted Dock still receives the current notice, and a
    // clipped dirty snapshot is identical to that part of a full snapshot.
    std::vector<SHEET_BUFFER> clipped(12 * 10 + 2, {9, 8, 7, 33});
    clipped.front() = clipped.back() = {1, 2, 3, 4};
    graphics_highlight_compose(clipped.data() + 1, 315, 45, 12, 10);
    assert(same(clipped.front(), {1, 2, 3, 4}) && same(clipped.back(), {1, 2, 3, 4}));
    for (int y = 0; y < 10; ++y)
        for (int x = 0; x < 12; ++x) assert(same(clipped[1 + y * 12 + x], whole[(45 + y) * 640 + 315 + x]));
    tick(6500000000);
    snapshot = base;
    graphics_highlight_compose(snapshot.data(), 0, 0, 640, 100);
    assert(memcmp(base.data(), snapshot.data(), base.size() * sizeof(SHEET_BUFFER)) == 0);
}

static void lifecycle()
{
    graphics_highlight_initialize();
    std::string long_text;
    for (unsigned i = 0; i < 200; ++i) long_text += "中文";
    long_text.resize(1020); // Whole UTF-8 scalars, within the byte limit.
    assert(user_post(1, long_text.c_str()) == 0);
    fail_raster = true;
    tick(0);
    assert(bounds(pixels()).x2 == 0 && highlight_notice_pending());
    fail_raster = false;
    tick(250000000);
    assert(rasterized.size() > 3 && rasterized.back() == '.' && rasterized[rasterized.size() - 3] == '.');
    tick(1000000000);
    have_full_screen_app = true;
    tick(2000000000);
    assert(bounds(pixels()).x2 == 0 && highlight_notice_pending());
    tick(20000000000);
    have_full_screen_app = false;
    screen.scrx = 641;
    tick(21000000000);
    auto rect = bounds(pixels());
    assert(rect.x2 - rect.x1 == 7 && rect.x1 + rect.x2 == 641);
    tick(21750000000);
    rect = bounds(pixels());
    assert(rect.x1 + rect.x2 == 641 && rect.x1 >= 32 && rect.x2 <= 609);
    highlight_notice_reset_session();
    tick(22000000000);
    assert(bounds(pixels()).x2 == 0);
    assert(highlight_notice_post(3, "kernel survives") == 0);
    tick(23000000000);
    highlight_notice_reset_session();
    tick(23750000000);
    assert(bounds(pixels()).x2 != 0);
    tick(29500000000);

    assert(user_post(1, "old session outgoing") == 0);
    tick(30000000000);
    tick(30750000000);
    assert(highlight_notice_post(4, "kernel warning") == 0);
    tick(31000000000);
    // Reset frees the requeued request while its outgoing glyph cache exists.
    // The painter must validate a copied epoch, never a freed request pointer.
    highlight_notice_reset_session();
    tick(31010000000);
    assert(last_text() == "kernel warning");
    tick(42510000000);
    assert(bounds(pixels()).x2 == 0 && !highlight_notice_pending());
}

static void urgent_retry()
{
    graphics_highlight_initialize();
    assert(user_post(1, "normal retry") == 0);
    fail_raster = true;
    tick(0);
    assert(highlight_notice_pending() && bounds(pixels()).x2 == 0);
    fail_raster = false;
    assert(highlight_notice_post(4, "urgent retry") == 0);
    tick(1000000);
    assert(last_text() == "urgent retry" && bounds(pixels()).x2 != 0);
    tick(11501000000);
    assert(last_text() == "normal retry");
    tick(18001000000);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::string name = argv[1];
    if (name == "permissions") permissions();
    else if (name == "priority") priority();
    else if (name == "capacity") capacity();
    else if (name == "sessions") sessions();
    else if (name == "concurrency") concurrency();
    else if (name == "timeline") timing();
    else if (name == "render") rendering();
    else if (name == "bearings") bearing_rendering();
    else if (name == "replay") replay();
    else if (name == "dock") dock();
    else if (name == "lifecycle") lifecycle();
    else if (name == "urgent_retry") urgent_retry();
    else if (name.find("interrupt-") == 0) interrupt_stage((unsigned)atoi(name.c_str() + 10));
    else assert(false);
    have_full_screen_app = true;
    tick(last_tick + 1);
    highlight_notice_set_backend(false);
    assert(allocated == 0 && test_spin_depth == 0 && window_lock_depth == 0);
}
