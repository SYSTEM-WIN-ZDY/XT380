#include <graphics/task_dock_layout.h>
#include "../include/user/dock_settings.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using TaskDockIcon = uint64_t;
struct SHEET_BUFFER { uint8_t r, g, b, a; };
struct SHEET { void *buffer; int bx, by; uint32_t width, height; };
struct SHEET_INFO { uint32_t scrx, scry; };
struct WINDOWLS { SHEET *w_sheet; bool alive; };
using WINDOWLSP = WINDOWLS *;
using TDB_t = struct TASK_DOCK_BLOCK *;
#include "dock_block.inc"
struct spin_t {};
#define SPIN_INIT {}
static unsigned spin_depth;
static void spin_lock(spin_t *) { ++spin_depth; }
static void spin_unlock(spin_t *) { assert(spin_depth); --spin_depth; }
constexpr int MUTEX_UNLOCKED = 0;
struct mutex_t { spin_t spin; int state; void *head, *tail; uint64_t owner; bool locked; };
static int mutex_lock_recoverable(mutex_t *lock)
{
    assert(!spin_depth && !lock->locked);
    lock->locked = true;
    return 0;
}
static void mutex_unlock(mutex_t *lock) { assert(lock->locked); lock->locked = false; }
using pcb_t = void *;
static bool mutex_abort_for_process(mutex_t *, pcb_t) { return false; }
static void scheduler_sleep_ns(uint64_t) { assert(!spin_depth); }
static uintptr_t create_kernel_worker(void *, void *, const char *) { return (uintptr_t)-1; }
static void lock_sheet_manager() { assert(!spin_depth); ++spin_depth; }
static void unlock_sheet_manager() { assert(spin_depth == 1); --spin_depth; }
static void sheet_manager_note_mutation() { assert(spin_depth == 1); }
static bool invalidate_on_refresh;
void flush_task_dock();
void focus_window_dock(WINDOWLSP);
void reset_task_dock_pointer();
static void refresh_part_sheet(SHEET_INFO *, int, int, int, int)
{
    assert(!spin_depth);
    if (invalidate_on_refresh) { invalidate_on_refresh = false; flush_task_dock(); }
}
static bool text_draw_in_rect(SHEET *, const char *, SHEET_BUFFER, int, int, int, int, int, bool, bool)
{
    assert(!spin_depth);
    return true;
}
static SHEET_INFO screen = {800, 600};
static SHEET_INFO *sht_img = &screen;
static SHEET dock_sheet;
SHEET *dock_ct_sheet = &dock_sheet;
bool have_full_screen_app;
static int wm;
static int *xwmii = &wm;
static WINDOWLSP restored;
static bool window_contains(int *, WINDOWLSP window) { return window && window->alive; }
static bool restore_and_focus_window(int *, SHEET_INFO *, WINDOWLSP window)
{
    assert(!spin_depth && window->alive);
    restored = window;
    focus_window_dock(window);
    return true;
}
#define DOCK_COL SHEET_BUFFER{255, 255, 255, 125}
#define WIN_BLUE SHEET_BUFFER{58, 141, 232, 255}
#define BGRAY SHEET_BUFFER{128, 128, 128, 255}
#define BLACK SHEET_BUFFER{0, 0, 0, 255}
static int icon_refs;
static TaskDockIcon prepare_task_dock_icon(const char *) { assert(!spin_depth); ++icon_refs; return 1; }
static void retain_task_dock_icon(TaskDockIcon icon) { if (icon) ++icon_refs; }
static void release_task_dock_icon(TaskDockIcon icon) { assert(!spin_depth); if (icon) --icon_refs; }
static const SHEET_BUFFER *task_dock_icon_pixels(TaskDockIcon)
{
    assert(!spin_depth);
    return nullptr;
}
static bool process_task_dock_icon() { assert(!spin_depth); return false; }
static int fail_allocation;
static void *checked_malloc(size_t bytes)
{
    assert(!spin_depth);
    if (fail_allocation && --fail_allocation == 0) return nullptr;
    return std::malloc(bytes);
}
static void *checked_calloc(size_t count, size_t bytes)
{
    assert(!spin_depth);
    return std::calloc(count, bytes);
}
static void checked_free(void *pointer) { assert(!spin_depth); std::free(pointer); }
#define malloc checked_malloc
#define calloc checked_calloc
#define free checked_free
#include "dock.inc"
#undef malloc
#undef calloc
#undef free

static void geometry()
{
    // Five icons end at exactly x=516; one pixel less requires folding.
    assert(task_dock_layout(688, 600, 5).hidden == 0);
    auto edge = task_dock_layout(687, 600, 5);
    assert(edge.capacity == 4 && edge.visible == 3 && edge.hidden == 2);
    for (int width = 160; width <= 4096; ++width)
    {
        for (int count = 0; count < 129; ++count)
        {
            auto layout = task_dock_layout(width, 768, count);
            assert(layout.visible + layout.hidden == count);
            for (int index = 0; index < layout.visible; ++index)
                assert(132 + index * 80 + 64 <= layout.right);
            if (!layout.hidden) continue;
            assert(layout.overflow.x >= 0 && layout.overflow.width > 0);
            assert(layout.overflow.x + layout.overflow.width <= layout.right);
            if (layout.capacity) assert(layout.visible == layout.capacity - 1);
            auto panel = task_dock_panel(layout, width, 10000);
            if (!panel.pages) continue;
            assert(panel.rect.x >= 8 && panel.rect.x + panel.rect.width <= width - 8);
            assert(panel.rect.y >= 32 && panel.rect.y + panel.rect.height <= layout.top - 8);
            assert(panel.page == panel.pages - 1 && panel.count > 0);
            for (int index = 0; index < panel.count; ++index)
            {
                int x = panel.rect.x + 12 + index % panel.columns * 80 + 32;
                int y = panel.rect.y + 12 + index / panel.columns * 80 + 32;
                auto hit = task_dock_hit(layout, panel, true, x, y);
                assert(hit.type == TaskDockHitType::Icon && hit.index == panel.first + index);
            }
        }
    }
}

static void click(int x, int y, unsigned button = 1, WINDOWLSP *target = nullptr)
{
    assert(task_dock_pointer(x, y, button, true, nullptr));
    assert(task_dock_pointer(x, y, button, false, target));
    service_task_dock();
}

static void open_panel()
{
    service_task_dock();
    auto button = shown_dock_layout.overflow;
    assert(shown_dock_layout.hidden && button.width);
    click(button.x + button.width / 2, button.y + 32);
    assert(dock_panel_open && shown_dock_panel.count > 0);
}

static void panel_icon_position(int index, int &x, int &y)
{
    const auto &panel = shown_dock_panel;
    x = panel.rect.x + 12 + index % panel.columns * 80 + 32;
    y = panel.rect.y + 12 + index / panel.columns * 80 + 32;
}

static void check_border()
{
    auto *pixels = (SHEET_BUFFER *)dock_sheet.buffer;
    for (int y = (int)screen.scry - 87; y < (int)screen.scry - 48; ++y)
        for (int x = (int)screen.scrx * 3 / 4; x < (int)screen.scrx; ++x)
            assert(pixels[y * screen.scrx + x].a == 0);
}

int main()
{
    geometry();
    dock_sheet.width = screen.scrx;
    dock_sheet.height = screen.scry;
    dock_sheet.buffer = std::calloc(screen.scrx * screen.scry, sizeof(SHEET_BUFFER));
    SHEET window_sheets[150] = {};
    WINDOWLS windows[150] = {};
    for (int index = 0; index < 150; ++index) windows[index] = {&window_sheets[index], true};
    for (int index = 0; index < 6; ++index) register_task_dock(&windows[index], prepare_task_dock_entry());
    service_task_dock();
    assert(shown_dock_layout.visible == 6 && !shown_dock_layout.hidden);
    register_task_dock(&windows[6], prepare_task_dock_entry());
    focus_window_dock(&windows[6]);
    service_task_dock();
    assert(shown_dock_layout.visible == 5 && shown_dock_layout.hidden == 2);
    auto button = shown_dock_layout.overflow;
    auto *pixels = (SHEET_BUFFER *)dock_sheet.buffer;
    assert(pixels[(button.y + 72) * screen.scrx + button.x + 32].b == 232);
    const size_t slot_background = (screen.scry - 1) * screen.scrx + 132;
    const size_t overflow_background = (screen.scry - 1) * screen.scrx + button.x;
    assert(pixels[slot_background].a == XJ380_DOCK_ALPHA_DEFAULT);
    const uint8_t alphas[] = {0, 83, 255};
    for (uint8_t alpha : alphas)
    {
        set_task_dock_background_alpha(alpha);
        service_task_dock();
        assert(pixels[slot_background].a == alpha && pixels[overflow_background].a == alpha);
        assert(pixels[(button.y + 72) * screen.scrx + button.x + 32].a == 255);
        check_border();
    }
    check_border();
    assert(!task_dock_pointer(620, 560, 1, true, nullptr)); // Diagonal/outside area.
    assert(!task_dock_pointer(200, 540, 1, true, nullptr)); // 16px icon gap.
    click(160, 545);
    assert(restored == &windows[0]);
    restored = nullptr;

    open_panel();
    int x, y;
    panel_icon_position(0, x, y);
    WINDOWLSP menu_target = nullptr;
    click(x, y, 2, &menu_target);
    assert(menu_target == &windows[5] && !dock_panel_open && !painted_dock_panel.width);
    assert(!restored);
    open_panel();
    panel_icon_position(1, x, y);
    click(x, y);
    assert(restored == &windows[6] && !dock_panel_open);
    restored = nullptr;

    open_panel();
    assert(task_dock_pointer(10, 100, 1, true, nullptr));
    assert(!dock_panel_open);
    assert(task_dock_pointer(10, 100, 1, false, nullptr));
    assert(!restored);
    assert(!task_dock_pointer(10, 100, 1, true, nullptr));

    // A window may close while its icon is pressed, including pointer-address
    // reuse. Never activate the replacement or the next icon shifted into place.
    open_panel();
    panel_icon_position(0, x, y);
    assert(task_dock_pointer(x, y, 1, true, nullptr));
    unregister_task_dock(&windows[5]);
    register_task_dock(&windows[5], prepare_task_dock_entry());
    assert(task_dock_pointer(x, y, 1, false, nullptr));
    assert(!restored);
    reset_task_dock_pointer();
    service_task_dock();
    assert(task_dock_pointer(160, 545, 1, true, nullptr));
    assert(task_dock_pointer(240, 545, 1, false, nullptr));
    assert(!restored);

    open_panel();
    unregister_task_dock(&windows[6]);
    service_task_dock();
    assert(!dock_panel_open && !shown_dock_layout.hidden && shown_dock_layout.visible == 6);
    check_border();
    register_task_dock(&windows[6], prepare_task_dock_entry());
    for (int index = 7; index < 140; ++index) register_task_dock(&windows[index], prepare_task_dock_entry());
    open_panel();
    assert(shown_dock_panel.pages > 1);
    int pages = shown_dock_panel.pages;
    for (int page = 0; page < pages; ++page)
    {
        assert(shown_dock_panel.page == page);
        panel_icon_position(0, x, y);
        if (page + 1 < pages)
        {
            assert(task_dock_scroll(x, y, -1));
            service_task_dock();
        }
    }
    assert(task_dock_scroll(x, y, -1));
    service_task_dock();
    assert(shown_dock_panel.page == pages - 1);
    assert(!task_dock_scroll(5, 5, 1));
    auto rect = shown_dock_panel.rect;
    click(rect.x + 12, rect.y + rect.height - 12);
    assert(shown_dock_panel.page == pages - 2);
    rect = shown_dock_panel.rect;
    click(rect.x + rect.width - 12, rect.y + rect.height - 12);
    assert(shown_dock_panel.page == pages - 1);

    // A user Dock background refresh can erase the shared layer. Invalidation
    // must restore the entry and the open popup without losing its current page.
    std::memset(dock_sheet.buffer, 0, screen.scrx * screen.scry * sizeof(SHEET_BUFFER));
    flush_task_dock();
    service_task_dock();
    assert(shown_dock_panel.page == pages - 1 && painted_dock_panel.width);
    assert(pixels[shown_dock_panel.rect.y * screen.scrx + shown_dock_panel.rect.x].a == 255);
    check_border();

    int refs = icon_refs;
    fail_allocation = 1;
    flush_task_dock();
    service_task_dock();
    assert(task_dock_dirty && refs == icon_refs);
    service_task_dock();
    assert(!task_dock_dirty && refs == icon_refs);
    fail_allocation = 2;
    flush_task_dock();
    service_task_dock();
    assert(task_dock_dirty && !shown_dock_panel.rect.width && refs == icon_refs);
    service_task_dock();
    assert(!task_dock_dirty && shown_dock_panel.rect.width && refs == icon_refs);
    invalidate_on_refresh = true;
    flush_task_dock();
    service_task_dock();
    assert(task_dock_dirty && refs == icon_refs);
    service_task_dock();
    assert(!task_dock_dirty && refs == icon_refs);

    reset_task_dock_pointer();
    assert(!dock_panel_open && !task_dock_pointer(x, y, 1, false, nullptr));
    open_panel();
    have_full_screen_app = true;
    service_task_dock();
    assert(!dock_panel_open && !painted_dock_panel.width);
    assert(!task_dock_pointer(160, 545, 1, true, nullptr));
    have_full_screen_app = false;
    for (int index = 0; index < 140; ++index) unregister_task_dock(&windows[index]);
    service_task_dock();
    assert(shown_dock_count == 0 && icon_refs == 0 && !spin_depth);
    std::free(dock_sheet.buffer);
    std::puts("dock overflow: geometry, focus, pointer capture, menus, paging, close/reuse, repaint and OOM PASS");
}
