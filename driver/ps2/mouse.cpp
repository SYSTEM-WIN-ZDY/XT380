#include <user/i18n.h>
#include <user/ui_language.h>
#include <graphics/permissions.h>
#include <graphics/animation.h>
#include <graphics/ime.h>
#include <graphics/raw_input.h>
#include <graphics/pointer_capture.h>
#include <input_method.h>
#if __has_include("../OpenXJ380/kernel/build_settings.h")
#include "../OpenXJ380/kernel/build_settings.h"
#elif __has_include("../../OpenXJ380/kernel/build_settings.h")
#include "../../OpenXJ380/kernel/build_settings.h"
#endif
#include <global_color.h>
#include <graphics/GOP.hpp>
#include <graphics/components/button.h>
#include <graphics/components/dropdown.h>
#include <graphics/components/scroll_bar.h>
#include <graphics/components/text_input_box.h>
#include <graphics/mouse.hpp>
#include <graphics/sheet.h>
#include <graphics/task_dock.h>
#include <openxj380/config.h>
#include <openxj380/socket.h>
#include <proto.hpp>
#include <ps2/keyboard.h>
#include <ps2/mouse.h>
#include <user/ctrlmenu.h>
#include <user/settings.h>
#include <rtc.h>
#include <syscall/pxapi.h>
#include <syscall/syscall.h>
#include <ttf.h>
#include <graphics/text_layout.h>
#include <efi/boot.h>
#include <dlinker.h>
#include <power.h>
#include <cpu/lock.h>
#include <graphics/clipboard.h>
#include <xpointer.h>
#include <xwindow_control.h>

#include "vmmouse.h"
#include <ps2/receive_trace.h>
#include <ps2/status_probe.h>
#include <ps2/boot_query.h>
#include <graphics/diagnostic_log.h>

// IRQ12 is a single producer; publication carries this report identity.
static uint64_t ps2_current_irq_sequence, ps2_current_irq_ns, ps2_current_input_sequence;
static uint64_t ps2_current_irq_identity;

mouse_dec ms_dec;
int       mouse_x = 0;
int       mouse_y = 0;
static ps2::VMwareMouseProtocol g_vmware_mouse;
int       tby;
int       tbx;
static uint8_t g_ps2_mouse_buttons = 0;
static uint8_t g_usb_mouse_buttons = 0;
static spin_t  g_mouse_button_lock = SPIN_INIT;

static void publish_vmware_mouse(void *, const ps2::VMwareMouseEvent &event)
{
    if (event.absolute)
    {
        const int width = (int)get_hor();
        const int height = (int)get_ver();
        if (width <= 0 || height <= 0) return;
        const int x = (int)(uint64_t((uint32_t)event.x) * (uint32_t)(width - 1) / 65535U);
        const int y = (int)(uint64_t((uint32_t)event.y) * (uint32_t)(height - 1) / 65535U);
        graphics_input_publish_absolute_mouse(x, y, event.buttons, event.wheel, (uint64_t)ms_dec.sht_now);
    }
    else
        graphics_input_publish_mouse(event.x, -event.y, event.buttons, event.wheel, 0,
                                     (uint64_t)ms_dec.sht_now);
}

extern char wbutton_close[18][33];
extern char wbutton_little[18][33];
bool        win_c_bt_isl = false;
bool        win_m_bt_isl = false;
#define WINDOW_ALPHA_VALUE 0xaa

SHEET        *mouse_ct_sheet_img;
extern SHEET *desktop_ct_sheet;
extern SHEET *dock_ct_sheet;
MouseType     type;

extern bool have_full_screen_app;
extern bool logo_menu_just_born;
extern bool logo_menu_is_open;
extern bool allow_to_flush;
extern bool desktop_done;

enum MouseCursorShape
{
    MouseCursorStandard = 0,
    MouseCursorHorizontal = 1,
    MouseCursorVertical = 2,
};

enum WindowResizeEdge
{
    WindowResizeLeft = 1,
    WindowResizeRight = 2,
    WindowResizeTop = 4,
    WindowResizeBottom = 8,
};

static const int WINDOW_RESIZE_HOTZONE = 7;
static const int WINDOW_TOP_RESIZE_INSET = 4;
static const int WINDOW_SNAP_HOTZONE = 8;
static const int WINDOW_DRAG_THRESHOLD = 6;
static const int WINDOW_SNAP_PREVIEW_INSET = 8;
static const int REFRESH_RECT_MERGE_GAP = 18;
static const int REFRESH_RECT_MERGE_MAX_WASTE_PERCENT = 35;
static const uint64_t MOUSE_CURSOR_FRAME_INTERVAL_NS = 4166666ULL;
static const uint64_t WINDOW_MOVE_FRAME_INTERVAL_NS = 16666666ULL;
static const uint64_t WINDOW_RESIZE_FRAME_INTERVAL_NS = 16666666ULL;
static const uint32_t WINDOW_MIN_CONTENT_WIDTH = 80;
static const uint32_t WINDOW_MIN_CONTENT_HEIGHT = 60;
static volatile uint64_t g_mouse_pointer_speed_percent = 100;
static volatile uint64_t g_mouse_double_click_speed_ms = XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS;
static int64_t g_mouse_scale_remainder_x = 0;
static int64_t g_mouse_scale_remainder_y = 0;
static spin_t g_mouse_scale_lock = SPIN_INIT;

enum WindowSnapPreviewKind
{
    WindowSnapPreviewNone = 0,
    WindowSnapPreviewMaximize,
    WindowSnapPreviewLeft,
    WindowSnapPreviewRight,
};

static SHEET *g_snap_preview_sheet = NULL;
static WindowSnapPreviewKind g_snap_preview_kind = WindowSnapPreviewNone;
static int g_snap_preview_x = 0;
static int g_snap_preview_y = 0;
static int g_snap_preview_w = 0;
static int g_snap_preview_h = 0;

enum DockWindowMenuAction
{
    DockWindowMenuRestore = 1,
    DockWindowMenuMinimize,
    DockWindowMenuMaximize,
    DockWindowMenuClose,
};

static WINDOWLSP g_dock_window_menu_target = NULL;
static bool g_dock_window_menu_open = false;
static int g_dock_window_menu_x = 0;
static int g_dock_window_menu_y = 0;
static const int DOCK_WINDOW_MENU_WIDTH = 128;
static const int DOCK_WINDOW_MENU_ITEM_HEIGHT = 28;
static const int DOCK_WINDOW_MENU_ITEM_COUNT = 4;

static uint64_t g_last_mouse_cursor_flush_ns = 0;
static bool g_cursor_frame_pending;

static void clamp_drag_window_position(SHEET_INFO *sht, SHEET *sheet, int *x, int *y);
static void update_snap_preview(WINDOWLS *window);

static inline int rect_min_int(int a, int b)
{
    return a < b ? a : b;
}

static inline int rect_max_int(int a, int b)
{
    return a > b ? a : b;
}

static inline int abs_int(int value)
{
    return value < 0 ? -value : value;
}

static int mouse_scale_delta_locked(int value, int64_t *remainder)
{
    uint64_t speed = __atomic_load_n(&g_mouse_pointer_speed_percent, __ATOMIC_RELAXED);
    if (speed < 10) speed = 10;
    if (speed > 400) speed = 400;
    int64_t scaled = (int64_t)value * (int64_t)speed + (remainder != NULL ? *remainder : 0);
    int64_t result = scaled / 100;
    if (remainder != NULL) *remainder = scaled - result * 100;
    return (int)result;
}

static int mouse_scale_delta(int value, int64_t *remainder)
{
    spin_lock(&g_mouse_scale_lock);
    int result = mouse_scale_delta_locked(value, remainder);
    spin_unlock(&g_mouse_scale_lock);
    return result;
}

static void mouse_update_button_source(uint8_t *source_buttons, uint8_t buttons)
{
    if (source_buttons == NULL) return;

    spin_lock(&g_mouse_button_lock);
    uint8_t old_buttons = (uint8_t)ms_dec.btn & 0x07U;
    *source_buttons = buttons & 0x07U;
    uint8_t new_buttons = (uint8_t)(g_ps2_mouse_buttons | g_usb_mouse_buttons) & 0x07U;
    ms_dec.btn = new_buttons;
    uint8_t changed = old_buttons ^ new_buttons;
    __atomic_fetch_or(&ms_dec.pending_btn_down, (uint8_t)(changed & new_buttons), __ATOMIC_RELEASE);
    __atomic_fetch_or(&ms_dec.pending_btn_up, (uint8_t)(changed & old_buttons), __ATOMIC_RELEASE);
    spin_unlock(&g_mouse_button_lock);
}

static inline uint64_t rect_area_int(int x1, int y1, int x2, int y2)
{
    if (x2 <= x1 || y2 <= y1) return 0;
    return (uint64_t)(x2 - x1) * (uint64_t)(y2 - y1);
}

static inline bool rects_close_enough(int x1, int y1, int x2, int y2,
                                      int other_x1, int other_y1, int other_x2, int other_y2)
{
    return x1 <= other_x2 + REFRESH_RECT_MERGE_GAP && other_x1 <= x2 + REFRESH_RECT_MERGE_GAP &&
           y1 <= other_y2 + REFRESH_RECT_MERGE_GAP && other_y1 <= y2 + REFRESH_RECT_MERGE_GAP;
}

static bool should_merge_refresh_rects(int x1, int y1, int x2, int y2,
                                       int other_x1, int other_y1, int other_x2, int other_y2)
{
    if (!rects_close_enough(x1, y1, x2, y2, other_x1, other_y1, other_x2, other_y2)) return false;

    uint64_t source_area = rect_area_int(x1, y1, x2, y2) + rect_area_int(other_x1, other_y1, other_x2, other_y2);
    if (source_area == 0) return true;

    uint64_t merged_area = rect_area_int(rect_min_int(x1, other_x1), rect_min_int(y1, other_y1),
                                         rect_max_int(x2, other_x2), rect_max_int(y2, other_y2));
    if (merged_area <= source_area) return true;

    uint64_t waste = merged_area - source_area;
    return waste * 100 <= source_area * REFRESH_RECT_MERGE_MAX_WASTE_PERCENT;
}

static inline bool sheet_point_in_rect(const SHEET *sheet, int x, int y)
{
    if (sheet == NULL) return false;
    return sheet->bx <= x && x < sheet->bx + (int)sheet->width &&
           sheet->by <= y && y < sheet->by + (int)sheet->height;
}

static bool sheet_pixel_visible_at(const SHEET *sheet, int x, int y)
{
    if (!sheet_point_in_rect(sheet, x, y) || sheet->buffer == NULL ||
        (uint64_t)sheet->buffer < get_physical_memory_offset())
    {
        return false;
    }

    int lx = x - sheet->bx;
    int ly = y - sheet->by;
    SHEET_BUFFER *buffer = (SHEET_BUFFER *)sheet->buffer;
    return buffer[ly * (int)sheet->width + lx].a != 0;
}

static void refresh_union_rect(SHEET_INFO *sht, int x1, int y1, int x2, int y2,
                               int other_x1, int other_y1, int other_x2, int other_y2)
{
    if (sht == NULL) {
        return;
    }
    refresh_part_sheet(sht,
                       rect_min_int(x1, other_x1),
                       rect_min_int(y1, other_y1),
                       rect_max_int(x2, other_x2),
                       rect_max_int(y2, other_y2));
}

static void refresh_two_rects(SHEET_INFO *sht, int x1, int y1, int x2, int y2,
                              int other_x1, int other_y1, int other_x2, int other_y2)
{
    if (sht == NULL) {
        return;
    }
    if (should_merge_refresh_rects(x1, y1, x2, y2, other_x1, other_y1, other_x2, other_y2))
    {
        refresh_union_rect(sht, x1, y1, x2, y2, other_x1, other_y1, other_x2, other_y2);
        return;
    }
    refresh_part_sheet(sht, x1, y1, x2, y2);
    refresh_part_sheet(sht, other_x1, other_y1, other_x2, other_y2);
}

static void refresh_part_sheet_now(SHEET_INFO *sht, int x1, int y1, int x2, int y2)
{
    if (sht == NULL) {
        return;
    }
    refresh_part_sheet(sht, x1, y1, x2, y2);
    flush_sheet_damage_queue_now(sht);
}

static void refresh_union_rect_now(SHEET_INFO *sht, int x1, int y1, int x2, int y2,
                                   int other_x1, int other_y1, int other_x2, int other_y2)
{
    refresh_union_rect(sht, x1, y1, x2, y2, other_x1, other_y1, other_x2, other_y2);
    flush_sheet_damage_queue_now(sht);
}

static void refresh_two_rects_now(SHEET_INFO *sht, int x1, int y1, int x2, int y2,
                                  int other_x1, int other_y1, int other_x2, int other_y2)
{
    refresh_two_rects(sht, x1, y1, x2, y2, other_x1, other_y1, other_x2, other_y2);
    flush_sheet_damage_queue_now(sht);
}

static void refresh_part_sheet_deferred_or_now(SHEET_INFO *sht, int x1, int y1, int x2, int y2)
{
    if (desktop_done) {
        refresh_part_sheet(sht, x1, y1, x2, y2);
        return;
    }
    refresh_part_sheet_now(sht, x1, y1, x2, y2);
}

static void refresh_union_rect_deferred_or_now(SHEET_INFO *sht, int x1, int y1, int x2, int y2,
                                               int other_x1, int other_y1, int other_x2, int other_y2)
{
    if (desktop_done) {
        refresh_union_rect(sht, x1, y1, x2, y2, other_x1, other_y1, other_x2, other_y2);
        return;
    }
    refresh_union_rect_now(sht, x1, y1, x2, y2, other_x1, other_y1, other_x2, other_y2);
}

static void refresh_two_rects_deferred_or_now(SHEET_INFO *sht, int x1, int y1, int x2, int y2,
                                              int other_x1, int other_y1, int other_x2, int other_y2)
{
    if (desktop_done) {
        refresh_two_rects(sht, x1, y1, x2, y2, other_x1, other_y1, other_x2, other_y2);
        return;
    }
    refresh_two_rects_now(sht, x1, y1, x2, y2, other_x1, other_y1, other_x2, other_y2);
}

void flush_mouse_cursor_frame_if_due(SHEET_INFO *sht)
{
    if (sht == NULL || !desktop_done || !__atomic_load_n(&g_cursor_frame_pending, __ATOMIC_ACQUIRE)) return;

    uint64_t now = nanoTime();
    if (g_last_mouse_cursor_flush_ns != 0 && now - g_last_mouse_cursor_flush_ns < MOUSE_CURSOR_FRAME_INTERVAL_NS)
    {
        return;
    }

    __atomic_exchange_n(&g_cursor_frame_pending, false, __ATOMIC_ACQ_REL);
    g_last_mouse_cursor_flush_ns = now;
    flush_sheet_damage_queue_now(sht);
}

static bool apply_pending_window_move(bool force)
{
    if (!ms_dec.win_move_pending || ms_dec.sht_now == NULL || sht_img == NULL) return false;

    uint64_t now = nanoTime();
    if (!force && ms_dec.last_win_move_ns != 0 &&
        now - ms_dec.last_win_move_ns < WINDOW_MOVE_FRAME_INTERVAL_NS)
    {
        return false;
    }

    int his_x = ms_dec.sht_now->bx;
    int his_y = ms_dec.sht_now->by;
    int next_x = ms_dec.pending_win_x;
    int next_y = ms_dec.pending_win_y;
    clamp_drag_window_position(sht_img, ms_dec.sht_now, &next_x, &next_y);

    ms_dec.win_move_pending = false;
    ms_dec.last_win_move_ns = now;
    if (next_x == his_x && next_y == his_y)
    {
        return false;
    }

    setBX(sht_img, ms_dec.sht_now, next_x);
    setBY(sht_img, ms_dec.sht_now, next_y);
    refresh_two_rects_deferred_or_now(sht_img, ms_dec.sht_now->bx, ms_dec.sht_now->by,
                                      ms_dec.sht_now->bx + ms_dec.sht_now->width,
                                      ms_dec.sht_now->by + ms_dec.sht_now->height,
                                      his_x, his_y,
                                      his_x + ms_dec.sht_now->width,
                                      his_y + ms_dec.sht_now->height);
    update_snap_preview(sht_found_win(xwmii, sht_img, ms_dec.sht_now));
    return true;
}

static bool apply_pending_window_resize(bool force)
{
    if (!ms_dec.win_resize_pending || ms_dec.sht_now == NULL || sht_img == NULL) return false;

    uint64_t now = nanoTime();
    if (!force && ms_dec.last_win_resize_ns != 0 &&
        now - ms_dec.last_win_resize_ns < WINDOW_RESIZE_FRAME_INTERVAL_NS)
    {
        return false;
    }

    WINDOWLS *window = sht_found_win(xwmii, sht_img, ms_dec.sht_now);
    if (window == NULL || window->w_sheet == NULL)
    {
        ms_dec.win_resize_pending = false;
        return false;
    }

    int bx = ms_dec.pending_resize_bx;
    int by = ms_dec.pending_resize_by;
    uint32_t width = ms_dec.pending_resize_width;
    uint32_t height = ms_dec.pending_resize_height;

    ms_dec.win_resize_pending = false;
    ms_dec.last_win_resize_ns = now;
    if (width == window->width && height == window->height && bx == window->w_sheet->bx && by == window->w_sheet->by)
    {
        return false;
    }

    if (!resize_window_sheet_preserving_content(xwmii, sht_img, window, bx, by, width, height))
    {
        return false;
    }

    window->is_maximized = false;
    do_message(MSG_RESIZE, window->width, window->height, window->WinMPf, window->w_task);
    return true;
}

static void clamp_drag_window_position(SHEET_INFO *sht, SHEET *sheet, int *x, int *y)
{
    if (sht == NULL || sheet == NULL || x == NULL || y == NULL) {
        return;
    }

    const int visible_title_width = 96;
    const int visible_title_height = 24;

    int min_x = -(int)sheet->width + visible_title_width;
    int max_x = (int)sht->scrx - visible_title_width;
    int min_y = 0;
    int max_y = (int)sht->scry - visible_title_height;

    if (min_x > max_x) {
        min_x = max_x;
    }
    if (min_y > max_y) {
        min_y = max_y;
    }

    if (*x < min_x) *x = min_x;
    if (*x > max_x) *x = max_x;
    if (*y < min_y) *y = min_y;
    if (*y > max_y) *y = max_y;
}

static uint8_t get_window_resize_edges(WINDOWLS *window, int x, int y)
{
    if (window == NULL || window->w_sheet == NULL || window->type != XWIN_NORMAL || !window->can_resize ||
        window->is_maximized)
    {
        return 0;
    }

    SHEET *sheet = window->w_sheet;
    int left = sheet->bx;
    int top = sheet->by;
    int right = sheet->bx + (int)sheet->width;
    int bottom = sheet->by + (int)sheet->height;
    int content_top = sheet->by + 27;
    int content_bottom = sheet->by + (int)sheet->height - 20;

    if (x < left - WINDOW_RESIZE_HOTZONE || x > right + WINDOW_RESIZE_HOTZONE ||
        y < top - WINDOW_RESIZE_HOTZONE || y > bottom + WINDOW_RESIZE_HOTZONE)
    {
        return 0;
    }

    uint8_t edges = 0;
    if (x >= left - WINDOW_RESIZE_HOTZONE &&
        (x <= left + WINDOW_RESIZE_HOTZONE || (x <= left + 12 && y >= content_top && y <= content_bottom)))
        edges |= WindowResizeLeft;
    if (x <= right + WINDOW_RESIZE_HOTZONE &&
        (x >= right - WINDOW_RESIZE_HOTZONE || (x >= right - 12 && y >= content_top && y <= content_bottom)))
        edges |= WindowResizeRight;
    // Leave most of the title bar available for dragging the window.
    if (y >= top - WINDOW_RESIZE_HOTZONE && y <= top + WINDOW_TOP_RESIZE_INSET) edges |= WindowResizeTop;
    if (y <= bottom + WINDOW_RESIZE_HOTZONE && y >= bottom - 20) edges |= WindowResizeBottom;

    return edges;
}

static bool window_can_snap(WINDOWLS *window)
{
    return window != NULL && window->type == XWIN_NORMAL && window->can_maximize && window->w_sheet != NULL;
}

static bool window_titlebar_hit(WINDOWLS *window, int x, int y)
{
    if (!window_can_snap(window) || !window_has_server_frame(window)) return false;

    SHEET *sheet = window->w_sheet;
    int local_x = x - sheet->bx;
    int local_y = y - sheet->by;
    int button_area_left = (int)window->width - 82;
    if (button_area_left < 80) button_area_left = 80;

    return local_y >= 0 && local_y <= 24 && local_x >= 22 && local_x <= button_area_left;
}

static bool is_point_in_window(WINDOWLS *window, int x, int y)
{
    if (window == NULL || window->w_sheet == NULL) return false;

    int left = window->w_sheet->bx;
    int top = window->w_sheet->by;
    int right = left + (int)window->w_sheet->width;
    int bottom = top + (int)window->w_sheet->height;

    if (window_has_server_frame(window))
    {
        left += 12;
        top += 27;
        right -= 12;
        bottom -= 20;
    }

    return x >= left && x < right && y >= top && y < bottom;
}

static bool window_drag_moved_far_enough()
{
    return abs_int(mouse_x - ms_dec.move_start_mouse_x) >= WINDOW_DRAG_THRESHOLD ||
           abs_int(mouse_y - ms_dec.move_start_mouse_y) >= WINDOW_DRAG_THRESHOLD;
}

static void get_window_work_area(SHEET_INFO *sht, int *x, int *y, int *width, int *height)
{
    const int top_reserved = 24;
    const int bottom_reserved = 87;

    *x = 0;
    *y = top_reserved;
    *width = (int)sht->scrx;
    *height = (int)sht->scry - top_reserved - bottom_reserved;

    if (*width < 160) *width = (int)sht->scrx;
    if (*height < 120)
    {
        *y = 0;
        *height = (int)sht->scry;
    }
}

static void store_drag_restore_bounds(WINDOWLS *window)
{
    if (window == NULL) return;

    window->restore_bx = ms_dec.move_start_bx;
    window->restore_by = ms_dec.move_start_by;
    window->restore_width = ms_dec.move_start_width ? ms_dec.move_start_width : window->width;
    window->restore_height = ms_dec.move_start_height ? ms_dec.move_start_height : window->height;
}

static bool resize_window_to_work_rect(WINDOWLS *window, int x, int y, int width, int height, bool maximized)
{
    if (!window_can_snap(window) || width <= 24 || height <= 47) return false;

    uint32_t content_width = (uint32_t)(width - 24);
    uint32_t content_height = (uint32_t)(height - 47);
    if (!resize_window_sheet_preserving_content(xwmii, sht_img, window, x, y, content_width, content_height))
    {
        return false;
    }

    window->is_maximized = maximized;
    lift_sheet(sht_img, window->w_sheet);
    focus_window_dock(window);
    refresh_part_sheet_deferred_or_now(sht_img, window->w_sheet->bx, window->w_sheet->by,
                                       window->w_sheet->bx + window->w_sheet->width,
                                       window->w_sheet->by + window->w_sheet->height);
    do_message(MSG_RESIZE, window->width, window->height, window->WinMPf, window->w_task);
    return true;
}

static bool snap_window_to_top(WINDOWLS *window)
{
    if (!window_can_snap(window) || sht_img == NULL) return false;

    int work_x, work_y, work_w, work_h;
    get_window_work_area(sht_img, &work_x, &work_y, &work_w, &work_h);
    store_drag_restore_bounds(window);
    return resize_window_to_work_rect(window, work_x, work_y, work_w, work_h, true);
}

static bool snap_window_to_half(WINDOWLS *window, bool left)
{
    if (!window_can_snap(window) || sht_img == NULL) return false;

    int work_x, work_y, work_w, work_h;
    get_window_work_area(sht_img, &work_x, &work_y, &work_w, &work_h);

    int left_width = work_w / 2;
    int right_width = work_w - left_width;
    int snap_x = left ? work_x : work_x + left_width;
    int snap_w = left ? left_width : right_width;
    if (snap_w < 160) return false;

    store_drag_restore_bounds(window);
    return resize_window_to_work_rect(window, snap_x, work_y, snap_w, work_h, false);
}

static bool snap_window_on_drag_release(WINDOWLS *window)
{
    if (!window_can_snap(window) || !ms_dec.win_move_dragged || sht_img == NULL) return false;

    if (mouse_y <= WINDOW_SNAP_HOTZONE) return snap_window_to_top(window);
    if (mouse_x <= WINDOW_SNAP_HOTZONE) return snap_window_to_half(window, true);
    if (mouse_x >= (int)sht_img->scrx - 1 - WINDOW_SNAP_HOTZONE) return snap_window_to_half(window, false);
    return false;
}

static WindowSnapPreviewKind snap_preview_kind_at_mouse(WINDOWLS *window)
{
    if (!window_can_snap(window) || !ms_dec.win_move_dragged || sht_img == NULL) return WindowSnapPreviewNone;

    if (mouse_y <= WINDOW_SNAP_HOTZONE) return WindowSnapPreviewMaximize;
    if (mouse_x <= WINDOW_SNAP_HOTZONE) return WindowSnapPreviewLeft;
    if (mouse_x >= (int)sht_img->scrx - 1 - WINDOW_SNAP_HOTZONE) return WindowSnapPreviewRight;
    return WindowSnapPreviewNone;
}

static bool get_snap_preview_rect(WindowSnapPreviewKind kind, int *x, int *y, int *width, int *height)
{
    if (sht_img == NULL || x == NULL || y == NULL || width == NULL || height == NULL ||
        kind == WindowSnapPreviewNone)
    {
        return false;
    }

    int work_x, work_y, work_w, work_h;
    get_window_work_area(sht_img, &work_x, &work_y, &work_w, &work_h);

    if (kind == WindowSnapPreviewMaximize)
    {
        *x = work_x;
        *y = work_y;
        *width = work_w;
        *height = work_h;
    }
    else
    {
        int left_width = work_w / 2;
        int right_width = work_w - left_width;
        *x = (kind == WindowSnapPreviewLeft) ? work_x : work_x + left_width;
        *y = work_y;
        *width = (kind == WindowSnapPreviewLeft) ? left_width : right_width;
        *height = work_h;
        if (*width < 160) return false;
    }

    if (*width > WINDOW_SNAP_PREVIEW_INSET * 2 && *height > WINDOW_SNAP_PREVIEW_INSET * 2)
    {
        *x += WINDOW_SNAP_PREVIEW_INSET;
        *y += WINDOW_SNAP_PREVIEW_INSET;
        *width -= WINDOW_SNAP_PREVIEW_INSET * 2;
        *height -= WINDOW_SNAP_PREVIEW_INSET * 2;
    }

    return *width > 0 && *height > 0;
}

static void draw_snap_preview_sheet(SHEET *sheet)
{
    if (sheet == NULL || sheet->buffer == NULL) return;

    memset(sheet->buffer, 0, (size_t)sheet->width * sheet->height * sizeof(SHEET_BUFFER));
    draw_rect(sht_img, sheet, 0, 0, (int)sheet->width - 1, (int)sheet->height - 1, {0x16, 0x7d, 0xd9, 0x58});

    const SHEET_BUFFER border = {0x48, 0xae, 0xff, 0xd8};
    for (int i = 0; i < 3; ++i)
    {
        draw_rect(sht_img, sheet, i, i, (int)sheet->width - 1 - i, i, border);
        draw_rect(sht_img, sheet, i, (int)sheet->height - 1 - i,
                  (int)sheet->width - 1 - i, (int)sheet->height - 1 - i, border);
        draw_rect(sht_img, sheet, i, i, i, (int)sheet->height - 1 - i, border);
        draw_rect(sht_img, sheet, (int)sheet->width - 1 - i, i,
                  (int)sheet->width - 1 - i, (int)sheet->height - 1 - i, border);
    }

    sheet->is_change = true;
}

static void hide_snap_preview()
{
    SHEET *sheet = g_snap_preview_sheet;
    g_snap_preview_sheet = NULL;
    g_snap_preview_kind = WindowSnapPreviewNone;
    g_snap_preview_x = 0;
    g_snap_preview_y = 0;
    g_snap_preview_w = 0;
    g_snap_preview_h = 0;

    if (sheet == NULL || sht_img == NULL || !sheet_contains(sht_img, sheet)) return;

    int x = sheet->bx;
    int y = sheet->by;
    int w = (int)sheet->width;
    int h = (int)sheet->height;
    delete_sheet(sht_img, sheet);
    refresh_part_sheet_deferred_or_now(sht_img, x, y, x + w, y + h);
}

static void update_snap_preview(WINDOWLS *window)
{
    WindowSnapPreviewKind kind = snap_preview_kind_at_mouse(window);
    if (kind == WindowSnapPreviewNone)
    {
        hide_snap_preview();
        return;
    }

    int x, y, w, h;
    if (!get_snap_preview_rect(kind, &x, &y, &w, &h))
    {
        hide_snap_preview();
        return;
    }

    if (g_snap_preview_sheet != NULL && g_snap_preview_kind == kind &&
        g_snap_preview_x == x && g_snap_preview_y == y &&
        g_snap_preview_w == w && g_snap_preview_h == h)
    {
        return;
    }

    hide_snap_preview();

    int16_t preview_layer = sht_img->sheet_num > 2 ? (int16_t)(sht_img->sheet_num - 1) : -1;
    if (!create_sheet(sht_img, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, FixedSheetType,
                      preview_layer, &g_snap_preview_sheet))
    {
        g_snap_preview_sheet = NULL;
        g_snap_preview_kind = WindowSnapPreviewNone;
        return;
    }

    g_snap_preview_kind = kind;
    g_snap_preview_x = x;
    g_snap_preview_y = y;
    g_snap_preview_w = w;
    g_snap_preview_h = h;
    draw_snap_preview_sheet(g_snap_preview_sheet);
    refresh_part_sheet_deferred_or_now(sht_img, x, y, x + w, y + h);
}

static WINDOWLS *find_resize_window_at(int x, int y, uint8_t *edges_out)
{
    if (edges_out != NULL) *edges_out = 0;
    if (xwmii == NULL || sht_img == NULL || sht_img->start == NULL || have_full_screen_app) return NULL;

    SHEET *front_p = sht_img->start;
    while (front_p->next != NULL) {
        front_p = front_p->next;
    }

    while (front_p != NULL)
    {
        if (front_p == mouse_ct_sheet_img)
        {
            front_p = front_p->front;
            continue;
        }

        WINDOWLS *window = sht_found_win(xwmii, sht_img, front_p);
        if (window != NULL)
        {
            if (window->type == XWIN_NORMAL)
            {
                uint8_t edges = get_window_resize_edges(window, x, y);
                if (edges != 0)
                {
                    if (edges_out != NULL) *edges_out = edges;
                    return window;
                }
            }

            if (sheet_pixel_visible_at(front_p, x, y))
            {
                return NULL;
            }
        }
        else if (sheet_pixel_visible_at(front_p, x, y))
        {
            return NULL;
        }

        front_p = front_p->front;
    }

    return NULL;
}

static void redraw_mouse_cursor(SHEET_INFO *sht, SHEET *csheet, uint8_t shape)
{
    if (sht == NULL || csheet == NULL || csheet->buffer == NULL) return;

    SHEET_BUFFER *buffer = (SHEET_BUFFER *)csheet->buffer;
    memset(buffer, 0, (size_t)csheet->width * csheet->height * sizeof(SHEET_BUFFER));

    int draw_w = 10;
    int draw_h = 21;
    if (shape == MouseCursorHorizontal)
    {
        draw_w = 25;
        draw_h = 13;
    }
    else if (shape == MouseCursorVertical)
    {
        draw_w = 13;
        draw_h = 25;
    }

    for (int y = 0; y < draw_h; y++)
    {
        for (int x = 0; x < draw_w; x++)
        {
            char pixel = '.';
            if (shape == MouseCursorHorizontal) pixel = mouse_horizontal[y][x];
            else if (shape == MouseCursorVertical) pixel = mouse_vertical[y][x];
            else pixel = mouse[y][x];

            if (pixel == '.') { draw_point(sht, csheet, x, y, {0, 0, 0, 0}); }
            else if (pixel == 'w') { draw_point(sht, csheet, x, y, WHITE); }
            else if (pixel == '@') { draw_point(sht, csheet, x, y, BLACK); }
        }
    }
}

static uint8_t cursor_shape_for_resize_edges(uint8_t edges)
{
    if (edges & (WindowResizeLeft | WindowResizeRight)) return MouseCursorHorizontal;
    if (edges & (WindowResizeTop | WindowResizeBottom)) return MouseCursorVertical;
    return MouseCursorStandard;
}

static void update_mouse_cursor_shape(SHEET_INFO *sht, uint8_t shape)
{
    if (sht == NULL || mouse_ct_sheet_img == NULL || ms_dec.cursor_shape == shape) return;

    int old_x = mouse_ct_sheet_img->bx;
    int old_y = mouse_ct_sheet_img->by;
    int old_w = (int)mouse_ct_sheet_img->width;
    int old_h = (int)mouse_ct_sheet_img->height;
    ms_dec.cursor_shape = shape;
    redraw_mouse_cursor(sht, mouse_ct_sheet_img, shape);
    if (!sheet_cursor_is_separate())
        refresh_part_sheet_deferred_or_now(sht, old_x, old_y, old_x + old_w, old_y + old_h);
}

static void update_hover_resize_cursor()
{
    if (ms_dec.left || ms_dec.win_move_lock || ms_dec.win_resize_lock)
    {
        if (!ms_dec.win_resize_lock) update_mouse_cursor_shape(sht_img, MouseCursorStandard);
        return;
    }

    uint8_t edges = 0;
    (void)find_resize_window_at(mouse_x, mouse_y, &edges);
    update_mouse_cursor_shape(sht_img, cursor_shape_for_resize_edges(edges));
}

static void reset_titlebar_click()
{
    ms_dec.first_click = ms_dec.double_click = false;
    ms_dec.click_time = 0;
    ms_dec.titlebar_click_window = ms_dec.titlebar_press_window = NULL;
    ms_dec.titlebar_click_lifetime = ms_dec.titlebar_press_lifetime = 0;
}

static void send_pointer_message(WINDOWLS *window, uint64_t type, int x, int y)
{
    uint64_t high = (uint64_t)(int64_t)x;
    uint64_t low = (uint64_t)(int64_t)y;
    if (window->timed_pointer_input)
    {
        type = xpointer_message_type(type, ms_dec.input_sequence);
        high = ms_dec.input_time_ns;
        low = xpointer_message_position(x, y);
    }
    do_message(type, high, low, window->WinMPf, window->w_task);
}

static void cancel_pointer_clicks()
{
    reset_titlebar_click();
    if (!xwmii || !xwmii->start) return;
    WINDOWLS *window = xwmii->start;
    do
    {
        if (window->timed_pointer_input) send_pointer_message(window, MSG_POINTER_CANCEL, 0, 0);
        window = window->next;
    } while (window && window != xwmii->start);
}

static bool send_desktop_mouse_message(uint64_t type, uint64_t x, uint64_t y)
{
    WINDOWLSP desktop_window = sht_found_win_by_type(xwmii, sht_img, desktop_ct_sheet, XWIN_DESKTOP);
    if (desktop_window == NULL) return false;

    // Commands retain their usual payload; only coordinate input is encoded.
    if (type == MSG_CRL) do_message(type, x, y, desktop_window->WinMPf, desktop_window->w_task);
    else send_pointer_message(desktop_window, type, (int)x, (int)y);
    return true;
}

static bool g_desktop_context_menu_open = false;
static bool g_desktop_left_pressed = false;
static bool g_desktop_left_dragged = false;
static bool g_desktop_middle_pressed = false;
static bool g_desktop_hovered = false;
static int  g_desktop_press_x = 0;
static int  g_desktop_press_y = 0;

enum class MouseHitKind
{
    None,
    Window,
    Desktop,
    Overlay,
};

struct MouseHit
{
    MouseHitKind kind;
    SHEET       *sheet;
    WINDOWLS    *window;
};

static MouseHit mouse_hit_test(int x, int y)
{
    if (sht_img == NULL || xwmii == NULL) return {MouseHitKind::None, NULL, NULL};
    SHEET *sheet = hit_test_sheet(sht_img, x, y);
    if (sheet == NULL) return {MouseHitKind::None, NULL, NULL};
    WINDOWLS *window = sht_found_win(xwmii, sht_img, sheet);
    if (sheet == desktop_ct_sheet && window != NULL && window->type == XWIN_DESKTOP &&
        !have_full_screen_app && y >= 24 && y < (int)sht_img->scry - 87)
        return {MouseHitKind::Desktop, sheet, window};
    if (window != NULL && window->type != XWIN_DESKTOP && window->type != XWIN_DOCK &&
        (sheet->type == MovableSheetType || sheet->type == NoEdgeWindowSheetType ||
         sheet->type == TopWindowSheetType))
        return {MouseHitKind::Window, sheet, window};
    return {MouseHitKind::Overlay, sheet, NULL};
}

static bool desktop_mouse_area_at(int x, int y)
{
    return mouse_hit_test(x, y).kind == MouseHitKind::Desktop;
}

// The input worker holds the window lifetime gate from hit testing through
// delivery. Keep an implicit grab on the press owner until the last release.
static void send_wayland_pointer(int x, int y, uint8_t down, int wheel, bool moved, bool cancel = false)
{
    if (!xwmii || !xwmii->start) return;
    cancel = cancel || graphics_permissions_active();
    const bool blocked = cancel || ms_dec.win_move_lock || ms_dec.win_resize_lock;
    WINDOWLS *hover = blocked ? nullptr : mouse_hit_test(x, y).window;
    if (hover && (!hover->wayland_input || !is_point_in_window(hover, x, y))) hover = nullptr;

    WINDOWLS *grab = nullptr;
    for (auto *window = xwmii->start; window; window = window->next)
    {
        if (window->wayland_input && window->WinMPf && window->wayland_pointer_buttons)
        {
            grab = window;
            break;
        }
    }
    WINDOWLS *target = cancel ? nullptr : (grab ? grab : hover);
    for (auto *window = xwmii->start; window; window = window->next)
    {
        if (!window->wayland_input || !window->WinMPf || window == target) continue;
        if (window->wayland_pointer_focused)
            do_message_unfiltered(MSG_WAYLAND_LEAVE, 0, 0, window->WinMPf, window->w_task);
        window->wayland_pointer_focused = false;
        window->wayland_pointer_buttons = 0;
    }

    if (!target || !target->WinMPf || !target->w_sheet) return;
    const bool framed = window_has_server_frame(target);
    const int x_local = x - target->w_sheet->bx - (framed ? 12 : 0);
    const int y_local = y - target->w_sheet->by - (framed ? 27 : 0);
    if (moved || !target->wayland_pointer_focused)
    {
        do_message_unfiltered(MSG_WAYLAND_MOTION, uint64_t(int64_t(x_local)), uint64_t(int64_t(y_local)),
                              target->WinMPf, target->w_task);
        target->wayland_pointer_focused = true;
    }
    const uint8_t previous = target->wayland_pointer_buttons;
    const uint8_t buttons = (previous | (target == hover || grab ? down : 0)) & ms_dec.btn;
    for (unsigned index = 0; index < 3; ++index)
    {
        const uint8_t mask = 1U << index;
        if ((previous ^ buttons) & mask)
            do_message_unfiltered(MSG_WAYLAND_BUTTON, 0x110 + index, (buttons & mask) != 0,
                                  target->WinMPf, target->w_task);
    }
    target->wayland_pointer_buttons = buttons;
    if (wheel && !blocked)
        do_message_unfiltered(MSG_WAYLAND_AXIS, uint64_t(int64_t(wheel)), 0, target->WinMPf, target->w_task);
    if (target != hover && !buttons)
    {
        do_message_unfiltered(MSG_WAYLAND_LEAVE, 0, 0, target->WinMPf, target->w_task);
        target->wayland_pointer_focused = false;
    }
}

static void send_desktop_pointer_move(int x, int y)
{
    bool hovered = desktop_mouse_area_at(x, y);
    if (ms_dec.left && g_desktop_left_pressed)
    {
        if (abs_int(x - g_desktop_press_x) >= 5 || abs_int(y - g_desktop_press_y) >= 5) g_desktop_left_dragged = true;
        // A desktop drag retains pointer capture when it crosses a window.
        send_desktop_mouse_message(MSG_MOVE, x, y);
    }
    else if (hovered || g_desktop_hovered)
    {
        // The existing MOVE message also carries an off-desktop position on
        // leave, so the desktop can clear a stale weak highlight.
        send_desktop_mouse_message(MSG_MOVE, hovered ? (uint64_t)x : (uint64_t)-1,
                                   hovered ? (uint64_t)y : (uint64_t)-1);
    }
    g_desktop_hovered = hovered;
}

static bool open_desktop_context_menu(int x, int y)
{
    WINDOWLSP desktop_window = sht_found_win_by_type(xwmii, sht_img, desktop_ct_sheet, XWIN_DESKTOP);
    if (desktop_window == NULL) return false;

    do_message(MSG_RBUTTON, (uint64_t)x, (uint64_t)y, desktop_window->WinMPf, desktop_window->w_task);
    g_desktop_context_menu_open = true;
    return true;
}

static bool send_dock_mouse_message(uint64_t type, uint64_t x, uint64_t y)
{
    WINDOWLSP dock_window = sht_found_win_by_type(xwmii, sht_img, dock_ct_sheet, XWIN_DOCK);
    if (dock_window == NULL) return false;

    do_message(type, x, y, dock_window->WinMPf, dock_window->w_task);
    return true;
}

static void close_dock_window_menu()
{
    if (!g_dock_window_menu_open || dock_ct_sheet == NULL || sht_img == NULL) return;

    draw_rect(sht_img, dock_ct_sheet, g_dock_window_menu_x, g_dock_window_menu_y,
              g_dock_window_menu_x + DOCK_WINDOW_MENU_WIDTH - 1,
              g_dock_window_menu_y + DOCK_WINDOW_MENU_ITEM_HEIGHT * DOCK_WINDOW_MENU_ITEM_COUNT - 1,
              {0, 0, 0, 0});
    refresh_part_sheet_deferred_or_now(sht_img, g_dock_window_menu_x, g_dock_window_menu_y,
                                       g_dock_window_menu_x + DOCK_WINDOW_MENU_WIDTH,
                                       g_dock_window_menu_y +
                                           DOCK_WINDOW_MENU_ITEM_HEIGHT * DOCK_WINDOW_MENU_ITEM_COUNT);
    g_dock_window_menu_target = NULL;
    g_dock_window_menu_open = false;
}

static void draw_dock_window_menu(WINDOWLSP window, int x, int y)
{
    if (window == NULL || dock_ct_sheet == NULL || sht_img == NULL || have_full_screen_app) return;

    close_dock_window_menu();

    int menu_w = DOCK_WINDOW_MENU_WIDTH;
    int menu_h = DOCK_WINDOW_MENU_ITEM_HEIGHT * DOCK_WINDOW_MENU_ITEM_COUNT;
    if (x + menu_w > (int)sht_img->scrx) x = (int)sht_img->scrx - menu_w - 4;
    if (y + menu_h > (int)sht_img->scry) y = (int)sht_img->scry - menu_h - 4;
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    g_dock_window_menu_target = window;
    g_dock_window_menu_open = true;
    g_dock_window_menu_x = x;
    g_dock_window_menu_y = y;

    draw_rect(sht_img, dock_ct_sheet, x, y, x + menu_w - 1, y + menu_h - 1, {0xed, 0xf4, 0xff, 0xf2});
    draw_rect(sht_img, dock_ct_sheet, x, y, x + menu_w - 1, y, {0x3a, 0x8d, 0xe8, 0xff});
    draw_rect(sht_img, dock_ct_sheet, x, y + menu_h - 1, x + menu_w - 1, y + menu_h - 1, {0x3a, 0x8d, 0xe8, 0xff});
    draw_rect(sht_img, dock_ct_sheet, x, y, x, y + menu_h - 1, {0x3a, 0x8d, 0xe8, 0xff});
    draw_rect(sht_img, dock_ct_sheet, x + menu_w - 1, y, x + menu_w - 1, y + menu_h - 1, {0x3a, 0x8d, 0xe8, 0xff});

    int language = ui_language_snapshot();
    const char *labels[] = {xj380_translate(language, "system_ui.restore", NULL),
                           xj380_translate(language, "system_ui.minimize", NULL),
                           xj380_translate(language, "system_ui.maximize", NULL),
                           xj380_translate(language, "system_ui.close", NULL)};
    for (unsigned i = 0; i < DOCK_WINDOW_MENU_ITEM_COUNT; ++i)
        text_draw_in_rect(dock_ct_sheet, labels[i], BLACK, x + 12, y + DOCK_WINDOW_MENU_ITEM_HEIGHT * i,
                          menu_w - 24, DOCK_WINDOW_MENU_ITEM_HEIGHT, 10);

    refresh_part_sheet_deferred_or_now(sht_img, x, y, x + menu_w, y + menu_h);
}

static bool handle_dock_window_menu_click(int x, int y)
{
    if (!g_dock_window_menu_open) return false;

    bool inside = x >= g_dock_window_menu_x && x < g_dock_window_menu_x + DOCK_WINDOW_MENU_WIDTH &&
                  y >= g_dock_window_menu_y &&
                  y < g_dock_window_menu_y + DOCK_WINDOW_MENU_ITEM_HEIGHT * DOCK_WINDOW_MENU_ITEM_COUNT;
    WINDOWLSP target = g_dock_window_menu_target;
    int action = inside ? (y - g_dock_window_menu_y) / DOCK_WINDOW_MENU_ITEM_HEIGHT + 1 : 0;
    close_dock_window_menu();
    if (!inside || target == NULL || !window_contains(xwmii, target)) return true;

    if (action == DockWindowMenuRestore)
    {
        restore_and_focus_window(xwmii, sht_img, target);
    }
    else if (action == DockWindowMenuMinimize)
    {
        minimize_window(xwmii, sht_img, target);
    }
    else if (action == DockWindowMenuMaximize)
    {
        if (target->type == XWIN_NORMAL && target->can_maximize) toggle_window_maximized(xwmii, sht_img, target);
    }
    else if (action == DockWindowMenuClose)
    {
        close_window_and_task(xwmii, sht_img, target);
    }

    return true;
}

static bool begin_window_resize_drag(WINDOWLS *window, uint8_t edges)
{
    if (window == NULL || !sheet_contains(sht_img, window->w_sheet) || edges == 0) return false;

    hide_snap_preview();
    ms_dec.win_resize_lock = true;
    ms_dec.win_move_lock = false;
    ms_dec.sht_now = window->w_sheet;
    ms_dec.resize_edges = edges;
    ms_dec.resize_start_mouse_x = mouse_x;
    ms_dec.resize_start_mouse_y = mouse_y;
    ms_dec.resize_start_bx = window->w_sheet->bx;
    ms_dec.resize_start_by = window->w_sheet->by;
    ms_dec.resize_start_width = window->width;
    ms_dec.resize_start_height = window->height;
    ms_dec.win_resize_pending = false;
    ms_dec.last_win_resize_ns = 0;

    lift_sheet(sht_img, window->w_sheet);
    focus_window_dock(window);
    update_mouse_cursor_shape(sht_img, cursor_shape_for_resize_edges(edges));
    refresh_part_sheet_deferred_or_now(sht_img, window->w_sheet->bx, window->w_sheet->by,
                                       window->w_sheet->bx + window->w_sheet->width,
                                       window->w_sheet->by + window->w_sheet->height);
    return true;
}

static bool activate_window_at(int x, int y)
{
    MouseHit hit = mouse_hit_test(x, y);
    if (hit.kind != MouseHitKind::Window && hit.kind != MouseHitKind::Desktop) return false;
    // The Wayland pointer path still delivers this press to the popup. Keep
    // keyboard focus, native caption gestures and the dock on its owner.
    if (hit.window && hit.window->type == XWIN_WAYLAND_POPUP) return false;
    SHEET *active_sheet = hit.sheet;
    if (!sheet_contains(sht_img, active_sheet)) return false;

    graphics_pointer_focus_changing(hit.window);
    ms_dec.sht_now = active_sheet;
    if (hit.kind == MouseHitKind::Desktop)
    {
        // Focus and stacking are independent: the desktop stays behind apps.
        focus_window_dock(NULL);
        return true;
    }
    if (!have_full_screen_app)
    {
        lift_sheet(sht_img, active_sheet);
        if (!sheet_contains(sht_img, active_sheet)) return false;
    }

    focus_window_dock(hit.window);
    refresh_part_sheet_deferred_or_now(sht_img, active_sheet->bx, active_sheet->by,
                                       active_sheet->bx + active_sheet->width,
                                       active_sheet->by + active_sheet->height);
    return true;
}

static bool process_left_button_down(int x, int y)
{
    bool activated = false;
    // The dock menu consumes its outside dismissal on release as well. Keep
    // that whole gesture out of background focus, resize and client handlers.
    if (!ms_dec.left && !g_dock_window_menu_open)
    {
        WINDOWLS *launcher_window = find_window_by_exe_path(xwmii, "/apps/system/launcher/launcher.elf");
        if (launcher_window != NULL && launcher_window->w_sheet != NULL &&
            !is_point_in_window(launcher_window, x, y))
        {
            close_window_and_task(xwmii, sht_img, launcher_window);
        }
        // Resize hotzones extend beyond opaque window pixels. Resolve them
        // before choosing the desktop so one press has one final focus target.
        uint8_t resize_edges = 0;
        WINDOWLS *resize_window = find_resize_window_at(x, y, &resize_edges);
        activated = resize_window != NULL && begin_window_resize_drag(resize_window, resize_edges);
        if (!activated) activated = activate_window_at(x, y);
    }
    ms_dec.left = true;
    return activated;
}

static bool send_window_mouse_message(WINDOWLS *window, uint64_t type, int x, int y)
{
    if (window == NULL || window->w_sheet == NULL || window->type == XWIN_DESKTOP || window->type == XWIN_DOCK ||
        window->wayland_input)
        return false;
    if (x < window->w_sheet->bx + 12 || y < window->w_sheet->by + 27 ||
        x > window->w_sheet->bx + window->w_sheet->width - 12 ||
        y > window->w_sheet->by + window->w_sheet->height - 20)
        return false;

    if (window_has_server_frame(window))
    {
        send_pointer_message(window, type, x - window->w_sheet->bx - 12, y - window->w_sheet->by - 27);
    }
    else
    {
        send_pointer_message(window, type, x - window->w_sheet->bx, y - window->w_sheet->by);
    }
    return true;
}

static void process_left_button_press(int x, int y)
{
    bool activated = process_left_button_down(x, y);
    ms_dec.left_press_window = NULL;
    WINDOWLSP current_window = activated ? sht_found_win(xwmii, sht_img, ms_dec.sht_now) : NULL;
    ms_dec.left_release_window = current_window;

    // A client, border, or different gesture cannot supply the first half of
    // a caption double-click. Keep the press owner separate from client-up.
    if (!ms_dec.win_resize_lock && current_window && window_titlebar_hit(current_window, x, y))
    {
        ms_dec.titlebar_press_window = current_window;
        ms_dec.titlebar_press_lifetime = current_window->lifetime_id;
        ms_dec.titlebar_press_x = x;
        ms_dec.titlebar_press_y = y;
    }
    else reset_titlebar_click();

    g_desktop_left_pressed = current_window != NULL && current_window->type == XWIN_DESKTOP;
    g_desktop_left_dragged = false;
    if (g_desktop_left_pressed)
    {
        g_desktop_press_x = x;
        g_desktop_press_y = y;
        send_desktop_mouse_message(MSG_LBUTTON_PRESS, x, y);
        return;
    }

    if (ms_dec.win_resize_lock || current_window == NULL) return;
    graphics_clipboard_pointer(0, x, y);
    if (current_window != NULL && current_window->w_sheet != NULL)
    {
        if (send_window_mouse_message(current_window, MSG_LBUTTON_PRESS, x, y))
            ms_dec.left_press_window = current_window;
        window_lifetime_lock();
        if (window_contains(xwmii, current_window))
            process_scroll_bar_mouse_down_event(current_window->w_sheet, x - current_window->w_sheet->bx,
                                                y - current_window->w_sheet->by);
        window_lifetime_unlock();
    }

}

static void process_right_button_press(int x, int y)
{
    if (graphics_ime_hit(x, y)) return;
    ms_dec.right = activate_window_at(x, y);
    ms_dec.right_press_window = ms_dec.right ? sht_found_win(xwmii, sht_img, ms_dec.sht_now) : NULL;
    if (!ms_dec.right) return;

    if (ms_dec.right_press_window != NULL && ms_dec.right_press_window->type == XWIN_DESKTOP)
    {
        send_desktop_mouse_message(MSG_RBUTTON_PRESS, x, y);
        return;
    }

    send_window_mouse_message(ms_dec.right_press_window, MSG_RBUTTON_PRESS, x, y);
}

static void process_middle_button_press(int x, int y)
{
    ms_dec.center = activate_window_at(x, y);
    ms_dec.middle_press_window = ms_dec.center ? sht_found_win(xwmii, sht_img, ms_dec.sht_now) : NULL;
    g_desktop_middle_pressed = ms_dec.middle_press_window != NULL &&
                              ms_dec.middle_press_window->type == XWIN_DESKTOP;
    if (!ms_dec.center) return;
    if (g_desktop_middle_pressed)
    {
        send_desktop_mouse_message(MSG_MBUTTON_PRESS, x, y);
        return;
    }

    send_window_mouse_message(ms_dec.middle_press_window, MSG_MBUTTON_PRESS, x, y);
}

static void process_window_resize_drag()
{
    hide_snap_preview();
    WINDOWLS *window = sht_found_win(xwmii, sht_img, ms_dec.sht_now);
    if (window == NULL || window->w_sheet == NULL)
    {
        ms_dec.win_resize_lock = false;
        ms_dec.win_resize_pending = false;
        ms_dec.resize_edges = 0;
        update_mouse_cursor_shape(sht_img, MouseCursorStandard);
        return;
    }

    int dx = mouse_x - ms_dec.resize_start_mouse_x;
    int dy = mouse_y - ms_dec.resize_start_mouse_y;
    int bx = ms_dec.resize_start_bx;
    int by = ms_dec.resize_start_by;
    int width = (int)ms_dec.resize_start_width;
    int height = (int)ms_dec.resize_start_height;

    if (ms_dec.resize_edges & WindowResizeLeft)
    {
        width -= dx;
        bx += dx;
    }
    if (ms_dec.resize_edges & WindowResizeRight) width += dx;
    if (ms_dec.resize_edges & WindowResizeTop)
    {
        height -= dy;
        by += dy;
    }
    if (ms_dec.resize_edges & WindowResizeBottom) height += dy;

    if (width < (int)WINDOW_MIN_CONTENT_WIDTH)
    {
        if (ms_dec.resize_edges & WindowResizeLeft) bx -= (int)WINDOW_MIN_CONTENT_WIDTH - width;
        width = WINDOW_MIN_CONTENT_WIDTH;
    }
    if (height < (int)WINDOW_MIN_CONTENT_HEIGHT)
    {
        if (ms_dec.resize_edges & WindowResizeTop) by -= (int)WINDOW_MIN_CONTENT_HEIGHT - height;
        height = WINDOW_MIN_CONTENT_HEIGHT;
    }

    if (width == (int)window->width && height == (int)window->height && bx == window->w_sheet->bx &&
        by == window->w_sheet->by)
    {
        return;
    }

    ms_dec.pending_resize_bx = bx;
    ms_dec.pending_resize_by = by;
    ms_dec.pending_resize_width = (uint32_t)width;
    ms_dec.pending_resize_height = (uint32_t)height;
    ms_dec.win_resize_pending = true;
    apply_pending_window_resize(false);
}

extern EFI_SYSTEM_TABLE *EFI_ST;
extern BOOT_CONFIG *EFI_BC;

// Release is an edge, not a click: deliver it to the pressed window even when
// the pointer left its client area. MSG_LBUTTON keeps its existing hit-tested
// click behavior. Keep the press owner across focus changes; delete_window
// clears it before freeing a window, just like the existing release owner.
static void send_window_left_release(int x, int y)
{
    graphics_clipboard_pointer(2, x, y);
    WINDOWLSP window = ms_dec.left_press_window;
    ms_dec.left_press_window = NULL;
    if (window == NULL || !window_contains(xwmii, window) || window->w_sheet == NULL || window->wayland_input)
        return;
    int origin_x = window->w_sheet->bx + (window_has_server_frame(window) ? 12 : 0);
    int origin_y = window->w_sheet->by + (window_has_server_frame(window) ? 27 : 0);
    send_pointer_message(window, MSG_LBUTTONUP, x - origin_x, y - origin_y);
}

void process_mouse_button()
{
    if (sht_img == NULL) return;

    if (!allow_to_flush) return;
    tbx = get_mouse_x();
    tby = get_mouse_y();
    uint8_t pending_down = __atomic_exchange_n(&ms_dec.pending_btn_down, 0, __ATOMIC_ACQ_REL);
    uint8_t pending_up = __atomic_exchange_n(&ms_dec.pending_btn_up, 0, __ATOMIC_ACQ_REL);
    bool dropdown_consumed = false;
    if (dropdown_intercepts_input())
    {
        window_lifetime_lock();
        dropdown_consumed = dropdown_pointer(tbx, tby, pending_down, pending_up, ms_dec.btn);
        window_lifetime_unlock();
    }
    if (dropdown_consumed)
    {
        pending_down = pending_up = 0;
        reset_titlebar_click();
    }
    if ((pending_up & 1) && ms_dec.left) send_window_left_release(tbx, tby);
    if ((pending_down & 1) && graphics_ime_pointer(tbx, tby, true))
    {
        pending_down &= ~1;
        reset_titlebar_click();
    }
    if ((pending_up & 1) && graphics_ime_pointer(tbx, tby, false))
    {
        pending_up &= ~1;
        reset_titlebar_click();
    }
    // Capture the whole dock gesture before activating or messaging any window
    // beneath the overlay. A dismissed popup also consumes its outside click.
    bool dock_press = false;
    WINDOWLSP dock_menu_target = NULL;
    for (unsigned button = 1; button <= 2; ++button)
    {
        unsigned mask = 1U << (button - 1);
        if ((pending_down & mask) && task_dock_pointer(tbx, tby, button, true, NULL))
        {
            pending_down &= ~mask;
            dock_press = true;
        }
        if ((pending_up & mask) && task_dock_pointer(tbx, tby, button, false, &dock_menu_target))
            pending_up &= ~mask;
    }
    if (dock_press)
    {
        reset_titlebar_click();
        close_dock_window_menu();
        close_menu(NULL, -1, -1);
        delete_logo_menu();
    }
    if (dock_menu_target)
    {
        int anchor_y = (int)sht_img->scry - 87;
        if (anchor_y > tby) anchor_y = tby;
        draw_dock_window_menu(dock_menu_target, tbx,
                              anchor_y - DOCK_WINDOW_MENU_ITEM_HEIGHT * DOCK_WINDOW_MENU_ITEM_COUNT - 8);
    }
    bool button_changed = pending_down != 0 || pending_up != 0 || ms_dec.btn != ms_dec.last_btn;
    bool mouse_moved = tbx != ms_dec.last_mouse_x || tby != ms_dec.last_mouse_y;
    if (mouse_moved && ms_dec.left) graphics_clipboard_pointer(1, tbx, tby);
    bool left_down_after_up = (pending_down & 0x01) && (pending_up & 0x01) && (ms_dec.btn & 0x01);
    bool right_down_after_up = (pending_down & 0x02) && (pending_up & 0x02) && (ms_dec.btn & 0x02);
    bool center_down_after_up = (pending_down & 0x04) && (pending_up & 0x04) && (ms_dec.btn & 0x04);
    if (pending_down & 0x06) reset_titlebar_click();

    if ((pending_down & 0x01) && !left_down_after_up)
    {
        // 左键按下
        process_left_button_press(tbx, tby);
    }
    if ((pending_up & 0x01) && ms_dec.left)
    {
        bool desktop_left_release = g_desktop_left_pressed;
        if (desktop_left_release)
        {
            send_desktop_mouse_message(MSG_LBUTTON, tbx, tby);
            g_desktop_left_pressed = false;
        }
        bool was_resizing = ms_dec.win_resize_lock;
        bool was_moving = ms_dec.win_move_lock;
        // The release itself may be the first report past the drag threshold.
        bool window_drag_suppressed = was_moving &&
                                      (ms_dec.win_move_dragged || window_drag_moved_far_enough());
        bool window_release_consumed = window_drag_suppressed;
        if (g_desktop_context_menu_open)
        {
            if (!desktop_left_release) send_desktop_mouse_message(MSG_LBUTTON, tbx, tby);
            g_desktop_context_menu_open = false;
            window_release_consumed = true;
        }
        if (was_moving)
        {
            if (window_drag_suppressed)
            {
                // A release report can carry motion that never reached the held-button path.
                ms_dec.pending_win_x = tbx - ms_dec.win_x_offset;
                ms_dec.pending_win_y = tby - ms_dec.win_y_offset;
                ms_dec.win_move_pending = true;
            }
            apply_pending_window_move(true);
        }
        if (was_resizing)
        {
            process_window_resize_drag();
            apply_pending_window_resize(true);
        }
        WINDOWLSP current_window = ms_dec.left_release_window;
        if (current_window != NULL && !window_contains(xwmii, current_window)) current_window = NULL;
        bool titlebar_click = !window_release_consumed && !was_resizing && current_window &&
                              current_window == ms_dec.titlebar_press_window &&
                              current_window->lifetime_id == ms_dec.titlebar_press_lifetime &&
                              mouse_hit_test(tbx, tby).window == current_window &&
                              window_titlebar_hit(current_window, tbx, tby) &&
                              abs_int(tbx - ms_dec.titlebar_press_x) < WINDOW_DRAG_THRESHOLD &&
                              abs_int(tby - ms_dec.titlebar_press_y) < WINDOW_DRAG_THRESHOLD;
        uint64_t click_time = ms_dec.input_time_ns;
        uint64_t double_click_ns =
            __atomic_load_n(&g_mouse_double_click_speed_ms, __ATOMIC_RELAXED) * 1000000ULL;
        bool titlebar_double_click = false;
        if (!titlebar_click)
        {
            reset_titlebar_click();
        }
        else if (ms_dec.first_click && current_window == ms_dec.titlebar_click_window &&
                 current_window->lifetime_id == ms_dec.titlebar_click_lifetime &&
                 abs_int(tbx - ms_dec.titlebar_click_x) < WINDOW_DRAG_THRESHOLD &&
                 abs_int(tby - ms_dec.titlebar_click_y) < WINDOW_DRAG_THRESHOLD &&
                 click_time >= ms_dec.click_time && click_time - ms_dec.click_time < double_click_ns)
        {
            titlebar_double_click = true;
            reset_titlebar_click();
        }
        else
        {
            // A mismatched/expired click is the beginning of a new pair.
            ms_dec.first_click = true;
            ms_dec.double_click = false;
            ms_dec.click_time = click_time;
            ms_dec.titlebar_click_window = current_window;
            ms_dec.titlebar_click_lifetime = current_window->lifetime_id;
            ms_dec.titlebar_click_x = tbx;
            ms_dec.titlebar_click_y = tby;
        }
        ms_dec.titlebar_press_window = NULL;
        g_desktop_left_dragged = false;
        if (!window_release_consumed && !was_resizing && current_window != NULL &&
            current_window->type != XWIN_DESKTOP && mouse_hit_test(tbx, tby).window == current_window)
        {
            SHEET *sheet = current_window->w_sheet;
            const int local_x = tbx - sheet->bx;
            const int local_y = tby - sheet->by;
            if (titlebar_double_click)
            {
                ms_dec.sht_now = sheet;
                toggle_window_maximized(xwmii, sht_img, current_window);
                ms_dec.double_click = false;
                window_release_consumed = true;
            }
            else if (window_has_server_frame(current_window) && local_y >= 5 && local_y < 23)
            {
                // Match the controls drawn by redraw_window_frame_with_buffers.
                // Wayland owns client input below the title bar.
                const int caption_x = local_x - (int)current_window->width;
                if (caption_x >= -21 && caption_x < 20)
                {
                    close_window_and_task(xwmii, sht_img, current_window);
                    current_window = NULL;
                }
                else if (caption_x >= -48 && caption_x < -22)
                {
                    if (current_window->can_maximize)
                    {
                        ms_dec.sht_now = sheet;
                        toggle_window_maximized(xwmii, sht_img, current_window);
                    }
                    else
                    {
                        minimize_window(xwmii, sht_img, current_window);
                    }
                }
                else if (current_window->can_maximize && current_window->width >= 80 &&
                         caption_x >= -74 && caption_x < -48)
                {
                    minimize_window(xwmii, sht_img, current_window);
                }
            }
            else if (!current_window->wayland_input && is_point_in_window(current_window, tbx, tby))
            {
                if (window_has_server_frame(current_window))
                {
                    send_pointer_message(current_window, MSG_LBUTTON, local_x - 12, local_y - 27);
                }
                else
                {
                    send_pointer_message(current_window, MSG_LBUTTON, local_x, local_y);
                }

                window_lifetime_lock();
                if (window_contains(xwmii, current_window))
                {
                    process_click_event(sheet, local_x, local_y);
                    process_scroll_bar_click_event(sheet, local_x, local_y);
                    process_text_input_box_click_event(sheet, local_x, local_y);
                }
                window_lifetime_unlock();
            }
        }
        if (window_drag_suppressed && current_window != NULL)
        {
            hide_snap_preview();
            snap_window_on_drag_release(current_window);
            ms_dec.double_click = false;
        }
        else
        {
            hide_snap_preview();
        }
        // Release follows the press owner. It never replaces keyboard focus
        // with a hover hit, including releases on the desktop or shell chrome.
        ms_dec.left_release_window  = (was_resizing || window_release_consumed) ? NULL : current_window;
        ms_dec.left_release_pending = !was_resizing && !window_release_consumed;

        ms_dec.left          = false;
        window_lifetime_lock();
        process_scroll_bar_mouse_up_event();
        window_lifetime_unlock();
        ms_dec.win_move_lock = false;
        ms_dec.win_resize_lock = false;
        ms_dec.win_move_dragged = false;
        ms_dec.win_move_pending = false;
        ms_dec.win_resize_pending = false;
        ms_dec.resize_edges = 0;
        update_hover_resize_cursor();
    }
    if (left_down_after_up) { process_left_button_press(tbx, tby); }

    if ((pending_down & 0x02) && !right_down_after_up) { process_right_button_press(tbx, tby); }
    if ((pending_up & 0x02) && ms_dec.right)
    {
        WINDOWLSP current_window = ms_dec.right_press_window;
        ms_dec.right_press_window = NULL;
        if (current_window != NULL && window_contains(xwmii, current_window) &&
            current_window->type == XWIN_DESKTOP)
        {
            if (desktop_mouse_area_at(tbx, tby))
            {
                close_dock_window_menu();
                open_desktop_context_menu(tbx, tby);
            }
        }
        else if (current_window != NULL && window_contains(xwmii, current_window) &&
                 mouse_hit_test(tbx, tby).window == current_window)
        {
            g_desktop_context_menu_open = false;
            if (send_window_mouse_message(current_window, MSG_RBUTTON, tbx, tby))
            {
                close_menu(current_window, tbx, tby);
                delete_logo_menu();
                process_right_button_click_event(current_window, tbx, tby);
            }
        }
        ms_dec.right = false;
    }
    if (right_down_after_up) { process_right_button_press(tbx, tby); }

    if ((pending_down & 0x04) && !center_down_after_up) { process_middle_button_press(tbx, tby); }
    if ((pending_up & 0x04) && ms_dec.center)
    {
        WINDOWLSP current_window = ms_dec.middle_press_window;
        ms_dec.middle_press_window = NULL;
        bool live = current_window != NULL && window_contains(xwmii, current_window);
        if (live && g_desktop_middle_pressed)
        {
            send_desktop_mouse_message(MSG_MBUTTON, tbx, tby);
            g_desktop_middle_pressed = false;
        }
        else if (live && mouse_hit_test(tbx, tby).window == current_window)
        {
            send_window_mouse_message(current_window, MSG_MBUTTON, tbx, tby);
        }
        g_desktop_middle_pressed = false;
        ms_dec.center = false;
    }
    if (center_down_after_up) { process_middle_button_press(tbx, tby); }

    if (mouse_moved && mouse_ct_sheet_img != NULL)
    {
        int prev_tbx = getBX(sht_img, mouse_ct_sheet_img);
        int prev_tby = getBY(sht_img, mouse_ct_sheet_img);
        int mouse_w = (int)getXsize(sht_img, mouse_ct_sheet_img);
        int mouse_h = (int)getYsize(sht_img, mouse_ct_sheet_img);
        move_mouse(sht_img, mouse_ct_sheet_img, tbx, tby);
        if (!sheet_cursor_is_separate())
            refresh_two_rects_deferred_or_now(sht_img, prev_tbx, prev_tby, prev_tbx + mouse_w, prev_tby + mouse_h,
                                          getBX(sht_img, mouse_ct_sheet_img), getBY(sht_img, mouse_ct_sheet_img),
                                          getBX(sht_img, mouse_ct_sheet_img) + mouse_w,
                                          getBY(sht_img, mouse_ct_sheet_img) + mouse_h);
        update_hover_resize_cursor();
        if (!sheet_cursor_is_separate()) __atomic_store_n(&g_cursor_frame_pending, true, __ATOMIC_RELEASE);
    }

    if (mouse_moved) send_desktop_pointer_move(tbx, tby);
    if (mouse_moved && ms_dec.left)
    {
        window_lifetime_lock();
        process_scroll_bar_drag_event(tbx, tby);
        window_lifetime_unlock();
    }

    WINDOWLSP current_window = sht_found_win(xwmii, sht_img, ms_dec.sht_now);
    if (mouse_moved && !g_desktop_left_pressed && current_window != NULL && current_window->type != XWIN_DESKTOP &&
        current_window->type != XWIN_DOCK && !current_window->wayland_input &&
        !ms_dec.win_move_lock && !ms_dec.win_resize_lock)
    {
        if (tbx < current_window->w_sheet->bx + 12 ||
            tby < current_window->w_sheet->by + 27 ||
            tbx > current_window->w_sheet->bx + current_window->w_sheet->width -
                      12 ||
            tby > current_window->w_sheet->by +
                      current_window->w_sheet->height - 20)
        { /* do nothing */
        }
        else
        {
            if (current_window->type == XWIN_NORMAL)
            {
                send_pointer_message(current_window, MSG_MOVE, tbx - current_window->w_sheet->bx - 12,
                                     tby - current_window->w_sheet->by - 27);
            }
            else
            {
                send_pointer_message(current_window, MSG_MOVE, tbx - current_window->w_sheet->bx,
                                     tby - current_window->w_sheet->by);
            }
        }
    }

    // 处理滚轮事件
    int scroll = get_mouse_scroll();
    bool dropdown_scrolled = false;
    if (scroll != 0 && dropdown_intercepts_input())
    {
        window_lifetime_lock();
        dropdown_scrolled = dropdown_scroll(scroll);
        window_lifetime_unlock();
    }
    const bool dock_scrolled = scroll != 0 && !dropdown_scrolled && task_dock_scroll(tbx, tby, scroll);
    if (scroll != 0 && !dropdown_scrolled && !dock_scrolled && current_window && !current_window->wayland_input)
    {
        // 发送滚轮消息到当前窗口
        // MSG_ROLLER 消息格式：参数1 = 滚轮方向（正=向上，负=向下）
        do_message(MSG_ROLLER, scroll, 0, current_window->WinMPf, current_window->w_task);
    }

    send_wayland_pointer(tbx, tby, pending_down, dropdown_scrolled || dock_scrolled ? 0 : scroll, mouse_moved,
                         dropdown_consumed);
    ms_dec.last_btn = ms_dec.btn;
    ms_dec.last_mouse_x = tbx;
    ms_dec.last_mouse_y = tby;
}

extern "C" void c_mouse_handler(void *regs_ptr, uint64_t error_code)
{
    ps2_status_read_begin();
    auto received = ps2_receive_begin(12, 0, 0, ms_dec.phase, g_vmware_mouse.active());
    send_eoi();
    const uint8_t status = inb(PS2_CMD_PORT); // Observation only: preserve legacy read/EOI policy.
    uint8_t data = inb(PS2_DATA_PORT);
    ps2_status_read_end(12, received.cpu, received.sequence, received.begin_ns);
    received.status = status;
    received.byte = (status & 0x21U) == 0x21U ? data : 0;
    ps2_current_irq_sequence = received.sequence;
    ps2_current_irq_ns = received.begin_ns;
    ps2_current_irq_identity = received.policy_epoch * 2 + received.policy;
    ps2_current_input_sequence = 0;
    if (g_vmware_mouse.active())
    {
        g_vmware_mouse.handle_byte(data, publish_vmware_mouse, NULL);
        if (!g_vmware_mouse.active())
        {
            ms_dec.phase = 1;
            graphics_input_resync_mouse_source(0);
        }
        ps2_receive_end(received, ms_dec.phase, false, 0);
        return;
    }
    bool packet_complete = mousedecode(data);
    ps2_receive_end(received, ms_dec.phase, packet_complete, ps2_current_input_sequence);
#if !OPENXJ380_INPUT_OUTPUT_DISABLED
    OpenXJ380MouseInterruptInfo event = {};
    event.regs = regs_ptr;
    event.error_code = error_code;
    event.source = OPENXJ380_INPUT_SOURCE_PS2;
    event.packet_byte = data;
    event.packet_complete = packet_complete ? 1 : 0;
    event.buttons = ms_dec.buf[0] & 0x07;
    event.delta_x = packet_complete ? (int16_t)ms_dec.x : 0;
    event.delta_y = packet_complete ? (int16_t)ms_dec.y : 0;
    event.wheel = packet_complete && (type == OnlyScroll || type == FiveButton) ?
                      (int16_t)-(int8_t)ms_dec.buf[3] : 0;
    event.x = mouse_x;
    event.y = mouse_y;
    OpenXJ380Socket_MouseInterrupte(&event);
#else
    (void)regs_ptr;
    (void)error_code;
#endif
}

void process_mouse_info()
{
#if CONFIG_KERNEL_DEBUG_MOUSE_LOOP
    static uint64_t last_mouse_trace_ns = 0;
    static uint8_t last_trace_buttons = 0;
#endif
    ms_dec.need_flush = false;
    bool consumed_left_click = false;

    if (graphics_permissions_mouse())
    {
        reset_titlebar_click();
        return;
    }
    process_mouse_button();

    if (ms_dec.left_release_pending)
    {
        int  click_x  = get_mouse_x();
        int  click_y  = get_mouse_y();
        bool handled  = false;
        int  menu_x1  = sht_img->scrx * 0.1875;
        tbx = click_x;
        tby = click_y;

        WINDOWLSP current_window = ms_dec.left_release_window;
        if (current_window != NULL && !window_contains(xwmii, current_window)) current_window = NULL;
        bool full_screen_click_already_sent = have_full_screen_app && current_window != NULL &&
                                              ms_dec.left_release_window == current_window;
        if (toast_manager_handle_mouse_click(click_x, click_y))
        {
            handled = true;
        }
        else if (handle_dock_window_menu_click(click_x, click_y))
        {
            handled = true;
        }
        else if (have_full_screen_app && current_window != NULL && !full_screen_click_already_sent)
        {
            send_pointer_message(current_window, MSG_LBUTTON, click_x, click_y);
            handled = true;
        }
        else if (full_screen_click_already_sent)
        {
            handled = true;
        }

        if (!handled && !have_full_screen_app)
        {
            // 底栏和快捷栏点击优先，不依赖 ms_dec.sht_now，避免被错误命中窗口吞掉事件。
            if (click_x > 24 && click_y > sht_img->scry - 24 - 63 && click_x < 24 + 84)
            {
                handled = send_dock_mouse_message(MSG_LBUTTON, click_x, click_y);
                if (!handled) xj380_launch_control_center(NULL, NULL);
                handled = true;
            }
            else if (click_y < 24)
            {
                if (click_x > menu_x1 && click_x < menu_x1 + 32)
                {
                    draw_logo_menu();
                    handled = true;
                }
                else
                {
                    handled = send_dock_mouse_message(MSG_LBUTTON, click_x, click_y);
                }
            }
        }

        if (!handled && logo_menu_is_open && click_x > menu_x1 && click_x < menu_x1 + 100)
        {
            if (click_y > 28 && click_y < 50)
            {
                // 重启
                do_xapi_PowerAction(XPOWER_REBOOT);
                handled = true;
            }
            else if (click_y > 50 && click_y < 72)
            {
                // 关机
                do_xapi_PowerAction(XPOWER_SHUTDOWN);
                handled = true;
            }
            else if (click_y > 72 && click_y < 94)
            {
                // 刷新
                send_desktop_mouse_message(MSG_CRL, 0, 0);
                handled = true;
            }
        }

        if (handled)
        {
            consumed_left_click = true;
            ms_dec.double_click = false;
        }
        close_menu(ms_dec.left_release_window, tbx, tby);
        delete_logo_menu();
        ms_dec.left_release_window  = NULL;
        ms_dec.left_release_pending = false;
        try_write_serial_fmt("mouse: click release pos=%d,%d handled=%d window=%p\n", click_x, click_y, handled ? 1 : 0,
                             (void *)current_window);
    }

    if (!consumed_left_click && ms_dec.left && ms_dec.left_release_window != NULL &&
        window_contains(xwmii, ms_dec.left_release_window) &&
        ms_dec.left_release_window->type != XWIN_DESKTOP)
    {
        if (ms_dec.win_resize_lock)
        {
            process_window_resize_drag();
        }
        else if (!ms_dec.win_move_lock)
        {
            SHEET *movable_sheet = found_sheet_movable(sht_img, mouse_x, mouse_y);
            if (movable_sheet == NULL || movable_sheet != ms_dec.left_release_window->w_sheet || have_full_screen_app)
            {
                // 点在了标题栏外
                ms_dec.win_move_lock = false;
                ms_dec.win_move_pending = false;
                hide_snap_preview();
            }
            else
            {
                // 点在了窗口上
                ms_dec.win_move_lock = true;
                ms_dec.sht_now       = get_sheet(sht_img, movable_sheet);
                WINDOWLSP moving_window = sht_found_win(xwmii, sht_img, ms_dec.sht_now);
                if (!sheet_contains(sht_img, ms_dec.sht_now))
                {
                    ms_dec.win_move_lock = false;
                    ms_dec.sht_now       = NULL;
                    ms_dec.win_move_pending = false;
                    hide_snap_preview();
                }
                else if (moving_window != NULL && moving_window->is_maximized)
                {
                    ms_dec.win_move_lock = false;
                    ms_dec.win_move_pending = false;
                    hide_snap_preview();
                }
                else
                {
                    graphics_animation_cancel_position(ms_dec.sht_now);
                    ms_dec.win_x_offset = mouse_x - ms_dec.sht_now->bx;
                    ms_dec.win_y_offset = mouse_y - ms_dec.sht_now->by;
                    ms_dec.move_start_mouse_x = mouse_x;
                    ms_dec.move_start_mouse_y = mouse_y;
                    ms_dec.move_start_bx = ms_dec.sht_now->bx;
                    ms_dec.move_start_by = ms_dec.sht_now->by;
                    ms_dec.move_start_width = moving_window != NULL ? moving_window->width : 0;
                    ms_dec.move_start_height = moving_window != NULL ? moving_window->height : 0;
                    ms_dec.win_move_dragged = false;
                    ms_dec.win_move_pending = false;
                    ms_dec.last_win_move_ns = 0;
                }
            }
        }
        else
        {
            if (ms_dec.sht_now == NULL)
            {
                ms_dec.win_move_lock = false;
                ms_dec.win_move_pending = false;
                hide_snap_preview();
                ms_dec.need_flush = false;
                return;
            }
            // 移动窗口
            int next_x = mouse_x - ms_dec.win_x_offset;
            int next_y = mouse_y - ms_dec.win_y_offset;
            if (window_drag_moved_far_enough()) ms_dec.win_move_dragged = true;
            clamp_drag_window_position(sht_img, ms_dec.sht_now, &next_x, &next_y);
            ms_dec.pending_win_x = next_x;
            ms_dec.pending_win_y = next_y;
            ms_dec.win_move_pending = true;
            apply_pending_window_move(false);
        }
    }

#if CONFIG_KERNEL_DEBUG_MOUSE_LOOP
    uint64_t now = nanoTime();
    uint8_t buttons = (uint8_t)ms_dec.btn;
    if (now - last_mouse_trace_ns >= 1000000000ULL &&
        (buttons != last_trace_buttons || ms_dec.left_release_pending))
    {
        try_write_serial_fmt("mouse: loop pos=%d,%d btn=0x%x pending=%d,%d\n", tbx, tby, buttons,
                             ms_dec.pending_btn_down, ms_dec.pending_btn_up);
        last_mouse_trace_ns = now;
        last_trace_buttons = buttons;
    }
#endif
}

bool mousedecode(uint8_t data)
{
    if (ms_dec.phase == 0)
    {
        if (data == 0xfa) { ms_dec.phase = 1; }
        return false;
    }
    if (ms_dec.phase == 1)
    {
        if ((data & 0xc8) == 0x08)
        {
            ms_dec.buf[0] = data;
            ms_dec.phase  = 2;
        }
        return 0;
    }
    if (ms_dec.phase == 2)
    {
        ms_dec.buf[1] = data;
        ms_dec.phase  = 3;
        return 0;
    }
    if (ms_dec.phase == 3)
    {
        ms_dec.buf[2] = data;
        ms_dec.phase  = 1;
        ms_dec.x      = ms_dec.buf[1];
        ms_dec.y      = ms_dec.buf[2];

        if ((ms_dec.buf[0] & 0x10) != 0) ms_dec.x |= 0xffffff00;
        if ((ms_dec.buf[0] & 0x20) != 0) ms_dec.y |= 0xffffff00;
        ms_dec.y = -ms_dec.y;
        if (type == OnlyScroll || type == FiveButton)
        {
            ms_dec.phase = 4;
            return 0;
        }
        else
        {
            ps2_current_input_sequence = graphics_input_publish_ps2_mouse(ms_dec.x, ms_dec.y, ms_dec.buf[0] & 0x07, 0,
                                         (uint64_t)ms_dec.sht_now, ps2_current_irq_sequence, ps2_current_irq_ns, ps2_current_irq_identity);
            return true;
        }
    }
    if (ms_dec.phase == 4)
    {
        ms_dec.buf[3]   = data;
        ms_dec.phase    = 1;
        int wheel_delta = ms_dec.buf[3];
        if (wheel_delta >= 255) wheel_delta = -1;

        ps2_current_input_sequence = graphics_input_publish_ps2_mouse(ms_dec.x, ms_dec.y, ms_dec.buf[0] & 0x07, -wheel_delta,
                                     (uint64_t)ms_dec.sht_now, ps2_current_irq_sequence, ps2_current_irq_ns, ps2_current_irq_identity);
        return true;
    }
    return false;
}

int get_mouse_x()
{
    return mouse_x;
}

int get_mouse_y()
{
    return mouse_y;
}

void set_mouse_position(int x, int y)
{
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > (int)get_hor() - 1) x = (int)get_hor() - 1;
    if (y > (int)get_ver() - 1) y = (int)get_ver() - 1;

    int old_x = mouse_x;
    int old_y = mouse_y;
    mouse_x = x;
    mouse_y = y;

    ms_dec.win_move_lock = false;
    ms_dec.win_resize_lock = false;
    ms_dec.sht_now = NULL;
    ms_dec.win_move_pending = false;
    ms_dec.win_resize_pending = false;
    ms_dec.last_win_move_ns = 0;
    ms_dec.last_win_resize_ns = 0;
    ms_dec.resize_edges = 0;
    ms_dec.cursor_shape = MouseCursorStandard;
    ms_dec.last_btn = ms_dec.btn;
    ms_dec.last_mouse_x = mouse_x;
    ms_dec.last_mouse_y = mouse_y;
    hide_snap_preview();

    if (sht_img == NULL || mouse_ct_sheet_img == NULL) {
        return;
    }

    int mouse_w = (int)getXsize(sht_img, mouse_ct_sheet_img);
    int mouse_h = (int)getYsize(sht_img, mouse_ct_sheet_img);
    move_mouse(sht_img, mouse_ct_sheet_img, mouse_x, mouse_y);
    if (!sheet_cursor_is_separate())
        refresh_two_rects_deferred_or_now(sht_img, old_x, old_y, old_x + mouse_w, old_y + mouse_h,
                                      getBX(sht_img, mouse_ct_sheet_img), getBY(sht_img, mouse_ct_sheet_img),
                                      getBX(sht_img, mouse_ct_sheet_img) + mouse_w,
                                      getBY(sht_img, mouse_ct_sheet_img) + mouse_h);
    if (!sheet_cursor_is_separate()) __atomic_store_n(&g_cursor_frame_pending, true, __ATOMIC_RELEASE);
}

void center_mouse_cursor()
{
    set_mouse_position((int)(get_hor() - 16) / 2, (int)(get_ver() - 28 - 29) / 2);
}

int get_mouse_scroll()
{
    int scroll = ms_dec.scroll;
    ms_dec.scroll = 0;  // 读取后重置
    return scroll;
}

extern "C" void mouse_inject_report(int dx, int dy, uint8_t buttons, int wheel)
{
    graphics_input_publish_mouse(dx, dy, buttons, wheel, 1, (uint64_t)ms_dec.sht_now);
}

void mouse_cancel_capture_gestures()
{
    // A capture transition must not complete a cached click/drag on a later
    // desktop report. Preserve physical levels until their real release.
    ms_dec.last_btn = ms_dec.btn;
    ms_dec.pending_btn_down = ms_dec.pending_btn_up = 0;
    ms_dec.left = ms_dec.right = ms_dec.center = false;
    ms_dec.left_release_pending = ms_dec.need_flush = false;
    ms_dec.left_press_window = ms_dec.left_release_window = NULL;
    ms_dec.right_press_window = ms_dec.middle_press_window = NULL;
    g_desktop_left_pressed = g_desktop_left_dragged = g_desktop_middle_pressed = false;
    ms_dec.scroll = 0;
    cancel_pointer_clicks();
}

// Only the graphics worker mutates the GUI pointer state. IRQs publish complete
// reports, so a later position or button edge cannot overwrite an earlier click.
void mouse_apply_input(const GraphicsRawInput &event)
{
    ms_dec.input_time_ns = event.timestamp_ns;
    ms_dec.input_sequence = event.sequence;
    // Lease routing precedes desktop scaling/clipping and consumes no second
    // device stream. Physical button levels still advance on captured reports.
    if (graphics_pointer_capture_input(event))
    {
        mouse_update_button_source(event.source == 0 ? &g_ps2_mouse_buttons : &g_usb_mouse_buttons, event.buttons);
        ms_dec.last_btn = ms_dec.btn;
        ms_dec.pending_btn_down = ms_dec.pending_btn_up = 0;
        ms_dec.left = ms_dec.right = ms_dec.center = false;
        ms_dec.left_release_pending = false;
        ms_dec.scroll = 0;
        return;
    }
    if (event.kind == GraphicsRawInputKind::Resync || event.kind == GraphicsRawInputKind::MouseResync)
    {
        g_ps2_mouse_buttons = event.source_buttons[0];
        g_usb_mouse_buttons = event.source_buttons[1];
        ms_dec.btn = g_ps2_mouse_buttons | g_usb_mouse_buttons;
        ms_dec.last_btn = ms_dec.btn;
        ms_dec.pending_btn_down = ms_dec.pending_btn_up = 0;
        ms_dec.left = ms_dec.right = ms_dec.center = false;
        ms_dec.left_release_pending = false;
        cancel_pointer_clicks();
        ms_dec.left_press_window = ms_dec.left_release_window = NULL;
        ms_dec.right_press_window = ms_dec.middle_press_window = NULL;
        g_desktop_left_pressed = g_desktop_left_dragged = g_desktop_middle_pressed = false;
        ms_dec.win_move_lock = ms_dec.win_resize_lock = false;
        ms_dec.win_move_pending = ms_dec.win_resize_pending = false;
        ms_dec.scroll = 0;
        hide_snap_preview();
        // A reset can be a permission dialog opening. Withdraw pointer focus
        // without turning a previously held button into a client click.
        send_wayland_pointer(mouse_x, mouse_y, 0, 0, false, true);
        return;
    }
    if (event.kind == GraphicsRawInputKind::AbsoluteMouse)
    {
        spin_lock(&g_mouse_scale_lock);
        g_mouse_scale_remainder_x = 0;
        g_mouse_scale_remainder_y = 0;
        spin_unlock(&g_mouse_scale_lock);
        mouse_x = event.absolute_x;
        mouse_y = event.absolute_y;
    }
    else
    {
        mouse_x += mouse_scale_delta(event.dx, &g_mouse_scale_remainder_x);
        mouse_y += mouse_scale_delta(event.dy, &g_mouse_scale_remainder_y);
    }
    mouse_update_button_source(event.source == 0 ? &g_ps2_mouse_buttons : &g_usb_mouse_buttons, event.buttons);
    ms_dec.scroll += mouse_transform_wheel_delta(event.wheel);
    if (mouse_x < 0) mouse_x = 0;
    if (mouse_y < 0) mouse_y = 0;
    if (mouse_x > get_hor() - 1) mouse_x = get_hor() - 1;
    if (mouse_y > get_ver() - 1) mouse_y = get_ver() - 1;
    ms_dec.need_flush = true;
    process_mouse_info();
}

extern "C" void mouse_set_settings(uint64_t pointer_speed_percent, uint64_t double_click_ms)
{
    if (pointer_speed_percent < 10) pointer_speed_percent = 10;
    if (pointer_speed_percent > 400) pointer_speed_percent = 400;
    if (double_click_ms < XJ380_MOUSE_DOUBLE_CLICK_MIN_MS) double_click_ms = XJ380_MOUSE_DOUBLE_CLICK_MIN_MS;
    if (double_click_ms > XJ380_MOUSE_DOUBLE_CLICK_MAX_MS) double_click_ms = XJ380_MOUSE_DOUBLE_CLICK_MAX_MS;
    __atomic_store_n(&g_mouse_pointer_speed_percent, pointer_speed_percent, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mouse_double_click_speed_ms, double_click_ms, __ATOMIC_RELAXED);
    spin_lock(&g_mouse_scale_lock);
    g_mouse_scale_remainder_x = 0;
    g_mouse_scale_remainder_y = 0;
    spin_unlock(&g_mouse_scale_lock);
}

extern "C" uint64_t mouse_get_pointer_speed_percent()
{
    return __atomic_load_n(&g_mouse_pointer_speed_percent, __ATOMIC_RELAXED);
}

extern "C" uint64_t mouse_get_double_click_speed_ms()
{
    return __atomic_load_n(&g_mouse_double_click_speed_ms, __ATOMIC_RELAXED);
}

EXPORT_SYMBOL(mouse_inject_report);

static bool send_command(uint8_t value)
{
    if (!wait_ps2_write()) return false;
    outb(PS2_CMD_PORT, KB_SEND2MOUSE);
    if (!wait_ps2_write()) return false;
    outb(PS2_DATA_PORT, value);
    return inb(PS2_DATA_PORT) != 0xfa;
}

void mouse_wait(uint8_t a_type)
{
    uint64_t time_ns = nanoTime() + 1ULL * 1000000000ULL;
    if (!a_type)
    {
        while (nanoTime() < time_ns)
        {
            if (inb(PORT_KB_STATUS) & MOUSE_BBIT) break;
        }
    }
    else
    {
        while (nanoTime() < time_ns)
        {
            if (!((inb(PORT_KB_STATUS) & MOUSE_ABIT))) break;
        }
    }
}

void mouse_write(uint8_t write)
{
    mouse_wait(1);
    outb(PORT_KB_CMD, KB_SEND2MOUSE);
    mouse_wait(1);
    outb(PORT_KB_DATA, write);
}

uint8_t mouse_read()
{
    mouse_wait(0);
    char t = inb(PORT_KB_DATA);
    return t;
}

static MouseType get_mouse_type()
{
    send_command(0xf3);
    send_command(200);

    send_command(0xf3);
    send_command(100);

    send_command(0xf3);
    send_command(80);

    send_command(0xf2);
    if (!wait_ps2_read()) return Standard;
    uint8_t type0 = inb(PS2_DATA_PORT);
    return type0 == 0x3 ? OnlyScroll : (type0 == 0x4 ? FiveButton : Standard);
}

extern "C" bool keyboard_preserve_boot_byte(uint8_t value);

void mouse_init()
{
    // Module startup precedes IRQ/scheduler enablement. Every command reply is
    // consumed by this one bounded owner; runtime status probes are read-only.
    const ps2::BootIo io{
        nullptr,
        [](void *, uint16_t port) -> uint8_t { return inb(port); },
        [](void *, uint16_t port, uint8_t byte) { outb(port, byte); },
        [](void *) -> uint64_t { return nanoTime(); },
        [](void *) { __asm__ volatile("pause" : : : "memory"); },
        [](void *, uint8_t byte) { return keyboard_preserve_boot_byte(byte); }};
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0" : "=r"(flags) : : "memory");
    const bool boot_safe = !(flags & (1ULL << 9)) && !scheduler_is_enabled();
    ps2::BootIdentity identity{};
    if (boot_safe) identity = ps2::BootQuery(io).run();
    else identity.error = 4; // Reject accidental runtime command ownership.

    graphics_diagnostics_printf(
        "PS2_ID schema=1 error=%u query_error=%u enabled=%u recovered=%u id=%u synaptics=%u "
        "before_valid=%u before=%u,%u,%u identify_valid=%u identify=%u,%u,%u "
        "modes_valid=%u modes=%u,%u,%u capabilities_valid=%u capabilities=%u,%u,%u "
        "configured_valid=%u configured=%u,%u,%u retries=%u keys=%u keys_lost=%u discarded_aux=%u step=%u boot_safe=%u\n",
        identity.error, identity.query_error, identity.enabled, identity.recovered, identity.id, identity.synaptics,
        identity.before_valid, identity.before[0], identity.before[1], identity.before[2],
        identity.identify_valid, identity.identify[0], identity.identify[1], identity.identify[2],
        identity.modes_valid, identity.modes[0], identity.modes[1], identity.modes[2],
        identity.capabilities_valid, identity.capabilities[0], identity.capabilities[1], identity.capabilities[2],
        identity.configured_valid, identity.configured[0], identity.configured[1], identity.configured[2],
        identity.retries, identity.keys, identity.keys_lost, identity.discarded_aux, identity.step, boot_safe);
    write_serial_fmt("ps2 boot: enabled=%u error=%u query_error=%u id=%u synaptics=%u recovered=%u\n",
                     identity.enabled, identity.error, identity.query_error, identity.id,
                     identity.synaptics, identity.recovered);
    if (!identity.enabled || identity.error) return;
    type = identity.id == 3 ? OnlyScroll : identity.id == 4 ? FiveButton : Standard;

    // 14. 初始化状态变量
    mouse_x              = (get_hor() - 16) / 2;
    mouse_y              = (get_ver() - 28 - 29) / 2;
    // 所有初始化命令的 ACK 都已经在 mouse_init() 内同步读走了，
    // 这里应当直接进入首字节等待状态，否则运行期数据包会被一直丢掉。
    g_ps2_mouse_buttons = 0;
    g_usb_mouse_buttons = 0;
    spin_init(&g_mouse_button_lock);
    ms_dec.phase         = 1;
    ms_dec.win_move_lock = false;
    ms_dec.win_resize_lock = false;
    ms_dec.sht_now       = NULL;
    ms_dec.need_flush    = false;
    ms_dec.last_btn      = ms_dec.btn;
    ms_dec.last_mouse_x  = mouse_x;
    ms_dec.last_mouse_y  = mouse_y;
    ms_dec.win_move_pending = false;
    ms_dec.win_resize_pending = false;
    ms_dec.pending_win_x    = mouse_x;
    ms_dec.pending_win_y    = mouse_y;
    ms_dec.last_win_move_ns = 0;
    ms_dec.last_win_resize_ns = 0;
    ms_dec.pending_btn_down = 0;
    ms_dec.pending_btn_up   = 0;
    ms_dec.first_click   = false;
    ms_dec.double_click  = false;
    ms_dec.left_release_pending = false;
    ms_dec.left          = false;
    ms_dec.left_release_window  = NULL;
    ms_dec.right_press_window = ms_dec.middle_press_window = NULL;
    ms_dec.left_press_window = NULL;
    ms_dec.right         = false;
    ms_dec.center        = false;
    ms_dec.scroll        = 0;
    ms_dec.resize_edges  = 0;
    ms_dec.cursor_shape  = MouseCursorStandard;

    printk("Mouse initialized successfully, type: %d\n", type);
    if (g_vmware_mouse.initialize(ps2::vmware_backdoor_supported(), ps2::vmware_backdoor_call, NULL))
        printk("vmware mouse: absolute pointer enabled\n");
}

// void mouse_init()
// {
//     wait_KB_write();
//     outb(PORT_KB_CMD, KB_EN_MOUSE_INTFACE);

//     delay_ms(100);

//     wait_KB_write();
//     outb(PORT_KB_CMD, KB_SEND2MOUSE);
//     wait_KB_write();
//     outb(PORT_KB_DATA, MOUSE_EN);

//     delay_ms(100);

//     wait_KB_write();
//     outb(PORT_KB_CMD, KBCMD_WRITE_CMD);
//     wait_KB_write();
//     outb(PORT_KB_DATA, KB_INIT_MODE);

//     mouse_x      = (get_hor() - 16) / 2;
//     mouse_y      = (get_ver() - 28 - 29) / 2;
//     ms_dec.phase = 0;

//     ms_dec.win_move_lock = false;
//     ms_dec.sht_now       = NULL;
// }

void draw_mouse(SHEET_INFO *sht, SHEET *csheet)
{
    ms_dec.cursor_shape = MouseCursorStandard;
    redraw_mouse_cursor(sht, csheet, MouseCursorStandard);
}

void move_mouse(SHEET_INFO *sht, SHEET *csheet, int px, int py)
{
    if (sht) sheet_move_cursor(csheet, px, py);
}
