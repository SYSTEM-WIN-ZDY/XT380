#include <screen_capture.h>
#include <ahci/ahci.h>
#include <efi/boot.h>
#include <efi/efi.h>
#include <efi/fbc.h>
#include <errno.h>
#include <font.h>
#include <fs/fatfs/fatfs.h>
#include <fs/partition.h>
#include <fs/vfs/devfs.h>
#include <fs/vfs/sys.h>
#include <fs/vfs/vfs.h>
#include <global_color.h>
#include <graphics/GOP.hpp>
#include <graphics/accel2d_damage.h>
#include <graphics/accel2d_display.h>
#include <graphics/gpu_runtime.h>
#include <graphics/pointer_capture.h>
#include <graphics/sheet.h>
#include <graphics/svg.h>
#include <graphics/window/window.h>
#include <graphics/task_dock.h>
#include <graphics/window/paint.h>
#include <graphics/window/paint_batch.h>
#include <graphics/window_gpu.h>
#include <xwindow_control.h>
#include <krlibc.h>
#include <mm/frame.h>
#include <pci/pci.h>
#include <proto.hpp>
#include <rtc.h>
#include <syscall/pxapi.h>
#include <syscall/xapi_user.h>
#include <task/pcb.h>
#include <ttf.h>
#include <ttf_font.h>
#include <graphics/components/button.h>
#include <graphics/components/scroll_bar.h>
#include <graphics/components/text_input_box.h>

bool winRD_lock = false;

struct TextControlGuard
{
    TextControlGuard()
    {
        window_lifetime_lock();
    }
    ~TextControlGuard()
    {
        window_lifetime_unlock();
    }
};

static bool xapi_owns_text_control(uint64_t id)
{
    tcb_t task = get_current_task();
    if (!task || !xwmii) return false;
    XTextSelection selection;
    for (WINDOWLS *window = xwmii->start; window; window = window->next)
        if (window->w_task && window->w_task->parent_group == task->parent_group &&
            text_input_box_selection(window->w_sheet, id, &selection, false) == 0)
            return true;
    return false;
}

static WINDOW_HANDLE *xapi_get_window_handle(uint64_t handle)
{
    if (window_paint_is_handle(handle)) return window_paint_resolve(handle);
    if (handle < KERNEL_AREA_MEM) return NULL;
    WINDOW_HANDLE *window_handle = (WINDOW_HANDLE *)handle;
    if (window_handle == NULL || window_handle->WindowNodePtr == NULL) return NULL;
    if (!window_contains(xwmii, window_handle->WindowNodePtr)) return NULL;
    return window_handle;
}

static SHEET *xapi_find_window_sheet(WINDOW_HANDLE *handle)
{
    if (handle == NULL || handle->WindowNodePtr == NULL || handle->WindowNodePtr->w_sheet == NULL) return NULL;
    SHEET *sheet = handle->WindowNodePtr->w_sheet;
    return handle->is_paint_surface ? sheet : found_sheet_byid(sht_img, sheet);
}

static SHEET *xapi_get_window_sheet(WINDOW_HANDLE *handle, const G2DRect *writes = nullptr,
                                    uint32_t write_count = 1)
{
    SHEET *sheet = xapi_find_window_sheet(handle);
    if (sheet && !handle->is_paint_surface && window_gpu_materialize(handle->WindowNodePtr, writes, write_count))
        return NULL;
    return sheet;
}

static int xapi_copy_gui_string(char **out, uint64_t user_str)
{
    return xapi_copy_string_from_user(out, (const char *)user_str, XAPI_USER_STRING_MAX);
}

static char *xapi_build_gui_path(uint64_t user_path)
{
    char *path = NULL;
    if (xapi_copy_string_from_user(&path, (const char *)user_path, XAPI_USER_PATH_MAX) < 0) return NULL;

    char *full_path = vfs_cwd_path_build(path);
    free(path);
    return full_path;
}

static size_t xgui_strnlen(const char *str, size_t max_len)
{
    if (str == NULL) return 0;
    size_t len = 0;
    while (len < max_len && str[len] != '\0') len++;
    return len;
}

static void xgui_append_cstr(char *dst, size_t dst_size, const char *src)
{
    if (dst == NULL || dst_size == 0 || src == NULL) return;
    size_t used = xgui_strnlen(dst, dst_size);
    if (used >= dst_size - 1) return;
    size_t copy_len = xgui_strnlen(src, dst_size - used - 1);
    memcpy(dst + used, src, copy_len);
    dst[used + copy_len] = '\0';
}

static bool clip_window_region(WINDOW_HANDLE *handle, const SHEET *sheet, uint32_t *x, uint32_t *y, uint32_t *width,
                               uint32_t *height, int *base_x, int *base_y)
{
    if (sheet == NULL) return false;

    int xsize = (int)sheet->width;
    int ysize = (int)sheet->height;
    int content_x = 0;
    int content_y = 0;
    int content_w = xsize;
    int content_h = ysize;

    if (window_has_server_frame(handle->WindowNodePtr))
    {
        content_x = 12;
        content_y = 27;
        content_w -= 24;
        content_h -= 47;
    }

    if (content_w <= 0 || content_h <= 0) return false;
    if (*x >= (uint32_t)content_w || *y >= (uint32_t)content_h) return false;

    if (*width > (uint32_t)(content_w - (int)*x)) *width = (uint32_t)(content_w - (int)*x);
    if (*height > (uint32_t)(content_h - (int)*y)) *height = (uint32_t)(content_h - (int)*y);
    if (*width == 0 || *height == 0) return false;

    *base_x = content_x;
    *base_y = content_y;
    return true;
}

static bool xapi_window_content_bounds(WINDOW_HANDLE *handle, SHEET **sheet_out, int *base_x, int *base_y,
                                       int *content_w, int *content_h)
{
    SHEET *sheet = xapi_find_window_sheet(handle);
    if (sheet == NULL) return false;

    int x = 0;
    int y = 0;
    int w = (int)sheet->width;
    int h = (int)sheet->height;
    if (window_has_server_frame(handle->WindowNodePtr))
    {
        x = 12;
        y = 27;
        w -= 24;
        h -= 47;
    }

    if (w <= 0 || h <= 0) return false;
    *sheet_out = sheet;
    *base_x = x;
    *base_y = y;
    *content_w = w;
    *content_h = h;
    return true;
}

static uint32_t clamp_window_coord(uint32_t value, int limit)
{
    if (limit <= 0) return 0;
    if (value >= (uint32_t)limit) return (uint32_t)(limit - 1);
    return value;
}

static bool clip_window_rect(uint32_t *x1, uint32_t *y1, uint32_t *x2, uint32_t *y2, int content_w, int content_h)
{
    if (content_w <= 0 || content_h <= 0) return false;
    if (*x1 > *x2)
    {
        uint32_t tmp = *x1;
        *x1 = *x2;
        *x2 = tmp;
    }
    if (*y1 > *y2)
    {
        uint32_t tmp = *y1;
        *y1 = *y2;
        *y2 = tmp;
    }
    if (*x1 >= (uint32_t)content_w || *y1 >= (uint32_t)content_h) return false;

    *x2 = clamp_window_coord(*x2, content_w);
    *y2 = clamp_window_coord(*y2, content_h);
    return *x1 <= *x2 && *y1 <= *y2;
}

static bool clip_window_line(uint32_t *x1, uint32_t *y1, uint32_t *x2, uint32_t *y2, int content_w, int content_h)
{
    if (content_w <= 0 || content_h <= 0) return false;
    if ((*x1 >= (uint32_t)content_w && *x2 >= (uint32_t)content_w) ||
        (*y1 >= (uint32_t)content_h && *y2 >= (uint32_t)content_h))
    {
        return false;
    }

    *x1 = clamp_window_coord(*x1, content_w);
    *x2 = clamp_window_coord(*x2, content_w);
    *y1 = clamp_window_coord(*y1, content_h);
    *y2 = clamp_window_coord(*y2, content_h);
    return true;
}

static void xapi_mark_window_dirty(WINDOW_HANDLE *handle, int x1, int y1, int x2, int y2)
{
    if (handle == NULL) return;
    if (x1 > x2)
    {
        int tmp = x1;
        x1 = x2;
        x2 = tmp;
    }
    if (y1 > y2)
    {
        int tmp = y1;
        y1 = y2;
        y2 = tmp;
    }

    if (!handle->dirty)
    {
        handle->dirty = true;
        handle->dirty_x1 = x1;
        handle->dirty_y1 = y1;
        handle->dirty_x2 = x2;
        handle->dirty_y2 = y2;
        return;
    }

    if (x1 < handle->dirty_x1) handle->dirty_x1 = x1;
    if (y1 < handle->dirty_y1) handle->dirty_y1 = y1;
    if (x2 > handle->dirty_x2) handle->dirty_x2 = x2;
    if (y2 > handle->dirty_y2) handle->dirty_y2 = y2;
}

static void xapi_mark_window_full_dirty(WINDOW_HANDLE *handle)
{
    SHEET *sheet = xapi_get_window_sheet(handle);
    if (sheet == NULL) return;
    handle->dirty = true;
    handle->dirty_x1 = 0;
    handle->dirty_y1 = 0;
    handle->dirty_x2 = (int)sheet->width;
    handle->dirty_y2 = (int)sheet->height;
}

int do_xapi_CreateWindow(uint64_t handle, uint64_t xwin)
{
    page_directory_t *pagedir = xapi_current_pagedir();
    if (pagedir == NULL || handle == 0 || xwin == 0) return false;
    if (!user_range_mapped(pagedir, (void *)handle, sizeof(uint64_t))) return false;

    XWINDOW window_info;
    memset(&window_info, 0, sizeof(window_info));
    if (!copy_from_user_pagedir(pagedir, &window_info, (void *)xwin, sizeof(window_info))) return false;
    const uint8_t window_type = window_info.sets & XWIN_TYPE_MASK;
    const bool popup = window_type == XWIN_WAYLAND_POPUP;
    XWindowPopupPlacement placement = {};
    if (popup && (window_info.sets != (XWIN_WAYLAND_POPUP | XWIN_CLIENT_DECORATED | XWIN_WAYLAND_INPUT) ||
                  !copy_from_user_pagedir(pagedir, &placement, (void *)(xwin + sizeof(XWINDOW)), sizeof(placement))))
        return false;

    char *title = NULL;
    if (window_info.title != NULL &&
        xapi_copy_string_from_user(&title, window_info.title, XAPI_USER_STRING_MAX) < 0)
        return false;

    while (true)
    {
        if (winRD_lock) { break; }
        scheduler_yield();
    }
    WINDOW_HANDLE *WindowHandle = (WINDOW_HANDLE *)malloc(sizeof(WINDOW_HANDLE));
    if (WindowHandle == NULL)
    {
        free(title);
        return false;
    }
    memset(WindowHandle, 0, sizeof(WINDOW_HANDLE));
    WINDOWLS *prepared = NULL;
    TDB_t dock_entry = NULL;
    if (window_type == XWIN_NORMAL || popup)
    {
        prepared = prepare_normal_window(xwmii, sht_img, title ? title : "", window_info.width,
                                         window_info.height, (window_info.sets & XWIN_SUPPORT_RESIZEABLE) != 0,
                                         (window_info.sets & XWIN_CLIENT_DECORATED) != 0);
        if (prepared)
        {
            prepared->wayland_input = (window_info.sets & XWIN_WAYLAND_INPUT) != 0;
            if (!popup) dock_entry = prepare_task_dock_entry();
        }
    }
    WindowLifetimeGuard lifetime;
    bool created = false;
    if (window_type == XWIN_NORMAL || popup)
    {
        created = prepared && publish_normal_window(xwmii, sht_img, prepared, dock_entry, popup ? &placement : nullptr);
        if (created) WindowHandle->WindowNodePtr = prepared;
    }
    else if (window_type == XWIN_FRAME_OFF)
    {
        created = create_window_fmoff(xwmii, sht_img, &WindowHandle->WindowNodePtr, window_info.width,
                                      window_info.height);
    }
    else if (window_type == XWIN_FULL_SCR)
    {
        created = create_window_fscr(xwmii, sht_img, &WindowHandle->WindowNodePtr);
    }
    else if (window_type == XWIN_DESKTOP)
    {
        created = create_window_desktop(xwmii, sht_img, &WindowHandle->WindowNodePtr);
    }
    else if (window_type == XWIN_DOCK)
    {
        created = create_window_dock(xwmii, sht_img, &WindowHandle->WindowNodePtr);
    }
    else if (window_type == XWIN_LOGIN)
    {
        created = create_window_login(xwmii, sht_img, &WindowHandle->WindowNodePtr);
    }
    else
    {
        free(WindowHandle);
        free(title);
        return false;
    }

    if (!created || WindowHandle->WindowNodePtr == NULL)
    {
        free(WindowHandle);
        free(title);
        return false;
    }

    uint64_t user_handle = (uint64_t)WindowHandle;
    WindowHandle->WindowNodePtr->ime_user_handle = user_handle;
    WindowHandle->WindowNodePtr->wayland_input =
        (window_type == XWIN_NORMAL || popup) && (window_info.sets & XWIN_WAYLAND_INPUT) != 0;
    WindowHandle->WindowNodePtr->client_close_request = (window_info.sets & XWIN_CLIENT_CLOSE_REQUEST) != 0;
    if (!copy_to_user_pagedir(pagedir, (void *)handle, &user_handle, sizeof(user_handle)))
    {
        delete_window(xwmii, sht_img, WindowHandle->WindowNodePtr);
        free(WindowHandle);
        free(title);
        return false;
    }

    free(title);
    return true;
}

// Resolve the published handle while the window lifetime gate is held.
int64_t do_xapi_WindowControl(uint64_t handle, uint64_t operation, uint64_t argument)
{
    WindowLifetimeGuard lifetime;
    tcb_t task = get_current_task();
    if (!task || !task->parent_group || !xwmii) return -EBADF;
    WINDOWLS *window = nullptr;
    for (auto *entry = xwmii->start; handle && entry; entry = entry->next)
        if (entry->ime_user_handle == handle && entry->w_task && entry->w_task->parent_group == task->parent_group)
        {
            window = entry;
            break;
        }

    if (operation == XWINDOW_POINTER_CAPABILITIES)
    {
        if (argument || (handle && !window)) return -EINVAL;
        return graphics_pointer_capabilities();
    }
    if (operation == XWINDOW_FULLSCREEN_CAPABILITIES)
        return argument || (handle && !window) ? -EINVAL : 0;
    if (window && window->type == XWIN_WAYLAND_POPUP)
        return operation == XWINDOW_QUERY && !argument ? XWINDOW_STATE_CLIENT_DECORATED : -EOPNOTSUPP;
    if (!window || window->type != XWIN_NORMAL) return -EBADF;
    if (operation >= XWINDOW_POINTER_LOCK && operation <= XWINDOW_POINTER_STATUS)
        return window->wayland_input ? graphics_pointer_control(window, operation, argument) : -EOPNOTSUPP;
    if (operation != XWINDOW_RESIZE && argument) return -EINVAL;
    switch (operation)
    {
    case XWINDOW_QUERY:
        break;
    case XWINDOW_MINIMIZE:
        if (!minimize_window(xwmii, sht_img, window)) return -EAGAIN;
        break;
    case XWINDOW_MAXIMIZE:
    case XWINDOW_RESTORE:
        if (window->is_maximized != (operation == XWINDOW_MAXIMIZE) &&
            !toggle_window_maximized(xwmii, sht_img, window)) return -EAGAIN;
        break;
    case XWINDOW_ACTIVATE:
        if (!restore_and_focus_window(xwmii, sht_img, window)) return -EAGAIN;
        break;
    default:
        return -EOPNOTSUPP;
    }
    return (window->is_maximized ? XWINDOW_STATE_MAXIMIZED : 0) |
           (window->client_decorated ? XWINDOW_STATE_CLIENT_DECORATED : 0);
}

int do_xapi_SetWindowTitle(uint64_t handle, uint64_t str)
{
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return false;
    char *WindowTitle = NULL;
    if (xapi_copy_gui_string(&WindowTitle, str) < 0) return false;
    change_title(xwmii, sht_img, WindowHandle->WindowNodePtr, WindowTitle);
    free(WindowTitle);

    return true;
}

int do_xapi_CloseWindow(uint64_t handle)
{
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL || WindowHandle->WindowNodePtr == NULL) return false;
    delete_window(xwmii, sht_img, WindowHandle->WindowNodePtr);
    WindowHandle->WindowNodePtr = NULL;

    return true;
}

int do_xapi_SetIcon(uint64_t handle, uint64_t path)
{
    if (!xwmii || !handle || !path) return false;
    char *icon_path = xapi_build_gui_path(path);
    if (!icon_path) return false;
    TaskDockIcon icon = prepare_task_dock_icon(icon_path);
    bool updated = false;
    {
        WindowLifetimeGuard lifetime;
        // The target may have closed during the file read. Resolve the published
        // handle here so a recycled window node cannot receive the old icon.
        for (WINDOWLS *window = xwmii->start; window; window = window->next)
        {
            if (window->ime_user_handle != handle) continue;
            change_task_dock_icon(window, icon_path, icon);
            updated = true;
            break;
        }
    }
    if (!updated) release_task_dock_icon(icon);
    free(icon_path);
    return updated;
}

int do_xapi_GetWindowSize(uint64_t handle, uint64_t w, uint64_t h)
{
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL || w == 0 || h == 0) return false;

    uint64_t width  = WindowHandle->WindowNodePtr->width;
    uint64_t height = WindowHandle->WindowNodePtr->height;
    page_directory_t *pagedir = xapi_current_pagedir();
    if (!copy_to_user_pagedir(pagedir, (void *)w, &width, sizeof(width))) return false;
    if (!copy_to_user_pagedir(pagedir, (void *)h, &height, sizeof(height))) return false;

    return true;
}

static bool xapi_draw_fills(WINDOW_HANDLE *handle, SHEET *sheet, const G2DRect *rects, uint32_t count, uint32_t color)
{
    const G2DColor rgba{uint8_t(color >> 24), uint8_t(color >> 16), uint8_t(color >> 8), uint8_t(color)};
    bool recorded = false;
    if (handle->is_paint_surface)
        recorded = window_paint_fills(handle, rects, count, rgba);
    else if (count && count <= max_live_paint_ops)
    {
        G2DOperation ops[max_live_paint_ops]{};
        for (uint32_t i = 0; i < count; ++i)
            ops[i] = {G2D_OP_FILL, 0, nullptr, nullptr, rects[i], 0, 0, rgba, 0};
        const auto result = window_paint_live_draw(handle, ops, count);
        if (result == WindowDrawResult::Stale) return false;
        recorded = result == WindowDrawResult::Published;
    }
    if (!recorded)
    {
        if (!window_paint_flush(handle)) return false;
        sheet = xapi_get_window_sheet(handle, rects, count);
        if (!sheet) return false;
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        const G2DRect &rect   = rects[i];
        const int      right  = rect.x + int(rect.width);
        const int      bottom = rect.y + int(rect.height);
        if (!recorded)
            draw_rect(sht_img, sheet, rect.x, rect.y, right - 1, bottom - 1, {rgba.r, rgba.g, rgba.b, rgba.a});
        xapi_mark_window_dirty(handle, rect.x, rect.y, right, bottom);
    }
    return true;
}

int do_xapi_DrawPoint(uint64_t handle, uint32_t x, uint32_t y, uint32_t color)
{
    const bool defer = graphics_gpu_live_paint_enabled();
    WINDOW_HANDLE *WindowHandle = defer && window_paint_is_handle(handle) ? window_paint_resolve_deferred(handle)
                                                                         : xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return false;

    SHEET *sheet = NULL;
    int base_x = 0;
    int base_y = 0;
    int content_w = 0;
    int content_h = 0;
    if (!xapi_window_content_bounds(WindowHandle, &sheet, &base_x, &base_y, &content_w, &content_h)) return false;
    if (x >= (uint32_t)content_w || y >= (uint32_t)content_h) return false;
    const G2DRect area{int32_t(x) + base_x, int32_t(y) + base_y, 1, 1};
    if (defer) return xapi_draw_fills(WindowHandle, sheet, &area, 1, color);
    if (!xapi_get_window_sheet(WindowHandle, &area)) return false;

    draw_point(sht_img, sheet, area.x, area.y,
               {(uint8_t)((color >> 24) & 0xFF), (uint8_t)((color >> 16) & 0xFF), (uint8_t)((color >> 8) & 0xFF),
                (uint8_t)((color) & 0xFF)});
    xapi_mark_window_dirty(WindowHandle, area.x, area.y, area.x + 1, area.y + 1);

    return true;
}

int do_xapi_DrawLine(uint64_t handle, uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2, uint32_t color)
{
    WINDOW_HANDLE *WindowHandle = window_paint_is_handle(handle) ? window_paint_resolve_deferred(handle)
                                                               : xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return false;

    SHEET *sheet = NULL;
    int base_x = 0;
    int base_y = 0;
    int content_w = 0;
    int content_h = 0;
    if (!xapi_window_content_bounds(WindowHandle, &sheet, &base_x, &base_y, &content_w, &content_h)) return false;

    if (!clip_window_line(&x1, &y1, &x2, &y2, content_w, content_h)) return false;
    if (x1 == x2 || y1 == y2)
    {
        // The inclusive rasterized line is one row or column of RGBA copies.
        if (!clip_window_rect(&x1, &y1, &x2, &y2, content_w, content_h)) return false;
        const G2DRect area{int(x1) + base_x, int(y1) + base_y, x2 - x1 + 1, y2 - y1 + 1};
        return xapi_draw_fills(WindowHandle, sheet, &area, 1, color);
    }
    const G2DRect start{int32_t(x1) + base_x, int32_t(y1) + base_y, 1, 1};
    const G2DRect end{int32_t(x2) + base_x, int32_t(y2) + base_y, 1, 1};
    const bool live_gpu = graphics_gpu_live_paint_enabled();
    G2DRect damage{};
    if (live_gpu)
    {
        damage = g2d_damage_bounds(start, end);
        const bool major_x = damage.width >= damage.height;
        // The legacy fixed-point line can step one pixel below its endpoint
        // on a descending minor axis. Include that pixel before testing overlap.
        int32_t &minor_origin = major_x ? damage.y : damage.x;
        if (minor_origin > 0 && (major_x ? end.y < start.y : end.x < start.x))
        {
            uint32_t &minor_extent = major_x ? damage.height : damage.width;
            --minor_origin;
            ++minor_extent;
        }
    }
    if (!window_paint_flush(WindowHandle) || !xapi_get_window_sheet(WindowHandle, live_gpu ? &damage : nullptr))
        return false;
    draw_line(sht_img, sheet, start.x, start.y, end.x, end.y,
              {uint8_t(color >> 24), uint8_t(color >> 16), uint8_t(color >> 8), uint8_t(color)});
    if (live_gpu)
        xapi_mark_window_dirty(WindowHandle, damage.x, damage.y, damage.x + int(damage.width),
                               damage.y + int(damage.height));
    else
        xapi_mark_window_dirty(WindowHandle, start.x, start.y, end.x + 1, end.y + 1);

    return true;
}

int do_xapi_DrawRect_fill(uint64_t handle, uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2, uint32_t color)
{
    WINDOW_HANDLE *WindowHandle = window_paint_is_handle(handle) ? window_paint_resolve_deferred(handle)
                                                               : xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return false;

    SHEET *sheet = NULL;
    int base_x = 0;
    int base_y = 0;
    int content_w = 0;
    int content_h = 0;
    if (!xapi_window_content_bounds(WindowHandle, &sheet, &base_x, &base_y, &content_w, &content_h)) return false;

    if (!clip_window_rect(&x1, &y1, &x2, &y2, content_w, content_h)) return false;
    const G2DRect fill_area{(int)x1 + base_x, (int)y1 + base_y, x2 - x1 + 1, y2 - y1 + 1};
    return xapi_draw_fills(WindowHandle, sheet, &fill_area, 1, color);
}

int do_xapi_DrawRect(uint64_t handle, uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2, uint32_t color)
{
    WINDOW_HANDLE *WindowHandle = window_paint_is_handle(handle) ? window_paint_resolve_deferred(handle)
                                                               : xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return false;

    SHEET *sheet = NULL;
    int base_x = 0;
    int base_y = 0;
    int content_w = 0;
    int content_h = 0;
    if (!xapi_window_content_bounds(WindowHandle, &sheet, &base_x, &base_y, &content_w, &content_h)) return false;

    if (!clip_window_rect(&x1, &y1, &x2, &y2, content_w, content_h)) return false;
    const int      left   = int(x1) + base_x, top = int(y1) + base_y;
    const int      right  = int(x2) + base_x, bottom = int(y2) + base_y;
    const uint32_t width  = x2 - x1 + 1, height = y2 - y1 + 1;
    if (width == 1 || height == 1)
    {
        const G2DRect area{left, top, width, height};
        return xapi_draw_fills(WindowHandle, sheet, &area, 1, color);
    }
    // Disjoint strips preserve the border and leave the interior untouched.
    const G2DRect edges[] = {
        {left, top, width, 1}, {left, bottom, width, 1}, {left, top + 1, 1, height - 2},
        {right, top + 1, 1, height - 2},
    };
    return xapi_draw_fills(WindowHandle, sheet, edges, height > 2 ? 4 : 2, color);
}

// int do_xapi_DrawCircle_fill(uint64_t handle, uint32_t x, uint32_t y, uint32_t radius, uint32_t color) {
//     WINDOW_HANDLE *WindowHandle = (WINDOW_HANDLE *)(handle);

//     draw_circle(sht_img, WindowHandle->WindowNodePtr->w_sheet, x + 5, y + 22, radius, true, {(uint8_t)((color >> 24) & 0xFF), (uint8_t)((color >> 16) & 0xFF), (uint8_t)((color >> 8) & 0xFF), (uint8_t)((color) & 0xFF)});
// }

// int do_xapi_DrawCircle(uint64_t handle, uint32_t x, uint32_t y, uint32_t radius, uint32_t color) {
//     WINDOW_HANDLE *WindowHandle = (WINDOW_HANDLE *)(handle);

//     draw_circle(sht_img, WindowHandle->WindowNodePtr->w_sheet, x + 5, y + 22, radius, false, {(uint8_t)((color >> 24) & 0xFF), (uint8_t)((color >> 16) & 0xFF), (uint8_t)((color >> 8) & 0xFF), (uint8_t)((color) & 0xFF)});
// }

struct TextOverlayTarget
{
    WINDOW_HANDLE *handle;
    bool           stale = false;
};

static bool draw_text_overlay(SHEET *sheet, int x, int y, int width, int height,
                              SHEET_BUFFER *const *layers, unsigned count, void *context)
{
    auto &target = *static_cast<TextOverlayTarget *>(context);
    if (!count || count > max_live_paint_ops) return false;
    G2DSurfaceView sources[max_live_paint_ops]{};
    for (unsigned i = 0; i < count; ++i)
        if (g2d_view_init_packed(&sources[i], layers[i], width, height, G2D_RGBA8888, G2D_ACCESS_READ) != G2D_OK)
            return false;
    const G2DRect rect{0, 0, uint32_t(width), uint32_t(height)};
    if (target.handle->is_paint_surface)
        return count == 1
                   ? window_paint_image(sheet, x, y, sources[0], rect, G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER)
                   : window_paint_composite_layers(sheet, x, y, sources, count);

    G2DOperation ops[max_live_paint_ops]{};
    for (unsigned i = 0; i < count; ++i)
        ops[i] = {G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, nullptr, &sources[i], rect, x, y, {}, 0};
    const auto result = window_paint_live_draw(target.handle, ops, count);
    if (result == WindowDrawResult::Published) return true;
    if (result == WindowDrawResult::Stale)
    {
        target.stale = true;
        return false;
    }

    // Reuse the prepared glyph pixels. A CPU write outside the retained
    // rectangle only needs the CPU backing for that area.
    const G2DRect write{x, y, rect.width, rect.height};
    G2DSurfaceView backing{};
    if (!xapi_get_window_sheet(target.handle, &write) ||
        g2d_view_init_packed(&backing, sheet->buffer, sheet->width, sheet->height, G2D_RGBA8888,
                             G2D_ACCESS_READ_WRITE) != G2D_OK)
        return false;
    for (unsigned i = 0; i < count; ++i)
    {
        ops[i].dst = &backing;
        if (g2d_query_cpu(&ops[i]) != G2D_OK) return false;
    }
    for (unsigned i = 0; i < count; ++i)
        g2d_execute(&ops[i]); // All views were validated before changing the backing.
    return true;
}

static int xapi_draw_text_request(XTextRequest *request, const char *text, XTextMetrics *metrics,
                                   const TTFFontFace *face = nullptr)
{
    // Keep the window and its sheet alive while measuring and rasterizing;
    // font work is outside the compositor's short spin-locked sections.
    WindowPaintCall paint_call(XAPI_DRAW_TEXT, request->handle);
    if (!paint_call.valid)
    {
        return -EBADF;
    }
    WindowLifetimeGuard lifetime(!paint_call.state);
    WINDOW_HANDLE *handle = paint_call.state ? window_paint_resolve_deferred(request->handle)
                                           : xapi_get_window_handle(request->handle);
    tcb_t task = get_current_task();
    tcb_t owner = handle ? handle->WindowNodePtr->w_task : NULL;
    if (!handle || !task || !owner || task->parent_group != owner->parent_group)
    {
        return -EBADF;
    }
    SHEET *sheet = NULL;
    int base_x = 0, base_y = 0, width = 0, height = 0;
    if (!xapi_window_content_bounds(handle, &sheet, &base_x, &base_y, &width, &height))
    {
        return -EBADF;
    }
    int64_t anchor_x = (int64_t)request->x + base_x;
    int64_t anchor_y = (int64_t)request->y + base_y;
    if (anchor_x < (-2147483647LL - 1) || anchor_x > 2147483647LL ||
        anchor_y < (-2147483647LL - 1) || anchor_y > 2147483647LL)
    {
        return -EINVAL;
    }
    int64_t left = 0, top = 0, right = width, bottom = height;
    if (request->flags & XTEXT_CLIP)
    {
        if (request->clip_x > left) left = request->clip_x;
        if (request->clip_y > top) top = request->clip_y;
        int64_t clip_right = (int64_t)request->clip_x + request->clip_width;
        int64_t clip_bottom = (int64_t)request->clip_y + request->clip_height;
        if (clip_right < right) right = clip_right;
        if (clip_bottom < bottom) bottom = clip_bottom;
    }
    if (left > width) left = width;
    if (top > height) top = height;
    if (right < left) right = left;
    if (bottom < top) bottom = top;
    request->x = (int32_t)anchor_x;
    request->y = (int32_t)anchor_y;
    request->flags |= XTEXT_CLIP;
    request->clip_x = (int32_t)left + base_x;
    request->clip_y = (int32_t)top + base_y;
    request->clip_width = (int32_t)(right - left);
    request->clip_height = (int32_t)(bottom - top);
    bool use_overlay = handle->is_paint_surface;
    if (!use_overlay && handle->WindowNodePtr->type == XWIN_NORMAL && graphics_gpu_live_paint_enabled())
    {
        lock_sheet_manager();
        const auto *layer = window_gpu_layer_locked(sheet);
        use_overlay = layer && layer->preserve_alpha;
        unlock_sheet_manager();
    }
    TextOverlayTarget target{handle};
    const unsigned layers = graphics_gpu_live_paint_enabled() ? max_live_paint_ops : 1;
    bool success = use_overlay && (g2d_driver_capabilities() & G2D_CAP_COMPOSITE) &&
                   ttf_text_draw(sheet, request, text, metrics, face, draw_text_overlay, &target, layers);
    if (target.stale) return -EAGAIN;
    if (!success)
    {
        const G2DRect clip{request->clip_x, request->clip_y, uint32_t(request->clip_width),
                           uint32_t(request->clip_height)};
        if (!window_paint_flush(handle) || !xapi_get_window_sheet(handle, &clip)) return -EIO;
        success = ttf_text_draw(sheet, request, text, metrics, face);
    }
    if (success && metrics->ink_right > metrics->ink_left && metrics->ink_bottom > metrics->ink_top)
    {
        int64_t x1 = anchor_x + metrics->ink_left, y1 = anchor_y + metrics->ink_top;
        int64_t x2 = anchor_x + metrics->ink_right, y2 = anchor_y + metrics->ink_bottom;
        if (x1 < request->clip_x) x1 = request->clip_x;
        if (y1 < request->clip_y) y1 = request->clip_y;
        if (x2 > request->clip_x + request->clip_width) x2 = request->clip_x + request->clip_width;
        if (y2 > request->clip_y + request->clip_height) y2 = request->clip_y + request->clip_height;
        if (x2 > x1 && y2 > y1) xapi_mark_window_dirty(handle, (int)x1, (int)y1, (int)x2, (int)y2);
    }
    return success ? 0 : -EINVAL;
}

int64_t do_xapi_TextLayout(uint64_t user_request)
{
    page_directory_t *pagedir = xapi_current_pagedir();
    uint32_t header[2];
    if (!copy_from_user_pagedir(pagedir, header, (const void *)user_request, sizeof(header))) return -EFAULT;
    XTextRequestV2 extended = {};
    bool version2 = header[0] == sizeof(extended) && header[1] == XTEXT_VERSION_SPECIFY;
    if (!version2 && (header[0] != sizeof(XTextRequest) || header[1] != XTEXT_VERSION)) return -EINVAL;
    size_t bytes = version2 ? sizeof(extended) : sizeof(XTextRequest);
    if (!copy_from_user_pagedir(pagedir, &extended, (const void *)user_request, bytes)) return -EFAULT;
    // Recheck the copied header: another thread may modify user memory between copies.
    if (extended.base.size != header[0] || extended.base.version != header[1]) return -EINVAL;
    XTextRequest &request = extended.base;
    if (request.operation >= XTEXT_LOAD_FONT)
    {
        if (!version2 || request.operation > XTEXT_UNLOAD_FONT) return -EINVAL;
        return ttf_font_lifecycle_user(&extended);
    }
    bool specified = version2 && request.style.font == XTEXT_FONT_SPECIFY && extended.font_handle != 0;
    if ((!specified && (extended.font_handle || request.style.font > XTEXT_FONT_BOLD)) ||
        (request.operation != XTEXT_CARET && request.byte_offset != 0) ||
        request.operation > XTEXT_CARET || (request.flags & ~(XTEXT_CLIP | XTEXT_INK_LEFT)) != 0 ||
        request.style.reserved != 0 ||
        request.style.unit > XTEXT_SIZE_EM_PIXELS || request.style.anchor > XTEXT_ANCHOR_LINE_TOP ||
        request.style.reference > XTEXT_REFERENCE_HAN || request.style.size == 0 || request.style.size > 256 ||
        ((request.flags & XTEXT_CLIP) && (request.clip_width < 0 || request.clip_height < 0)))
        return -EINVAL;
    if ((request.operation != XTEXT_DRAW && request.result == 0) ||
        (request.result != 0 && !user_range_mapped(pagedir, (void *)request.result, sizeof(XTextMetrics))))
        return -EFAULT;

    struct FontLease
    {
        TTFFontFace face = {};
        ~FontLease() { ttf_font_release(&face); }
    } lease;
    tcb_t task = get_current_task();
    pcb_t owner = task ? task->parent_group : nullptr;
    int acquired = specified ? ttf_font_acquire_specified(owner, pagedir, extended.font_handle, &lease.face)
                             : ttf_font_acquire(request.style.font, &lease.face);
    if (acquired < 0) return acquired;

    char *text = NULL;
    if (request.operation != XTEXT_GET_FONT)
    {
        int result = xapi_copy_gui_string(&text, request.text);
        if (result < 0) return result;
    }
    XTextMetrics metrics = {};
    bool success = false;
    if (request.operation == XTEXT_CARET)
    {
        success = ttf_text_position(&request.style, text, request.byte_offset, &metrics, &lease.face);
    }
    else if (request.operation != XTEXT_DRAW)
    {
        success = ttf_text_metrics(&request.style, text, &metrics, &lease.face);
    }
    else
    {
        int result = xapi_draw_text_request(&request, text, &metrics, &lease.face);
        if (result < 0)
        {
            free(text);
            return result;
        }
        success = true;
    }
    free(text);
    if (!success) return -EINVAL;
    if (request.result != 0 && !copy_to_user_pagedir(pagedir, (void *)request.result, &metrics, sizeof(metrics)))
        return -EFAULT;
    return 0;
}

static int xapi_draw_legacy_text(uint64_t handle, uint32_t x, uint32_t y, uint64_t user_text, uint32_t size,
                                 uint32_t color, bool mono, uint64_t user_width)
{
    char *text = NULL;
    if (xapi_copy_gui_string(&text, user_text) < 0) return false;
    XTextRequest request = {};
    request.flags = XTEXT_INK_LEFT;
    request.handle = handle;
    request.style = {mono ? XTEXT_FONT_MONO : XTEXT_FONT_UI, size, XTEXT_SIZE_NATIVE,
                      XTEXT_ANCHOR_LINE_TOP, XTEXT_REFERENCE_AUTO, 0};
    // Legacy registers are unsigned, but a clipped offscreen origin is signed.
    request.x = (int32_t)x;
    request.y = (int32_t)y;
    request.color = (color >> 8) | (color << 24);
    XTextMetrics metrics = {};
    int result = xapi_draw_text_request(&request, text, &metrics);
    free(text);
    if (result < 0) return false;
    if (user_width != 0)
    {
        uint32_t width = metrics.advance_x > 0 ? (uint32_t)metrics.advance_x : 0;
        if (!copy_to_user_pagedir(xapi_current_pagedir(), (void *)user_width, &width, sizeof(width))) return false;
    }
    return true;
}

int do_xapi_DrawText(uint64_t handle, uint32_t x, uint32_t y, uint64_t str, uint32_t size, uint32_t color)
{
    return xapi_draw_legacy_text(handle, x, y, str, size, color, false, 0);
}

int do_xapi_DrawTextl(uint64_t handle, uint64_t place, uint64_t str, uint32_t size, uint32_t color, uint64_t width)
{
    return xapi_draw_legacy_text(handle, (uint32_t)(place >> 32), (uint32_t)place, str, size, color, false, width);
}

int do_xapi_DrawSWText(uint64_t handle, uint32_t x, uint32_t y, uint64_t str, uint32_t size, uint32_t color)
{
    return xapi_draw_legacy_text(handle, x, y, str, size, color, true, 0);
}

static void xapi_copy_window_rows(const SHEET &sheet, const G2DRect &area, uint64_t buffer, bool alpha)
{
    const auto *pixels = static_cast<const SHEET_BUFFER *>(sheet.buffer);
    const size_t pixel_bytes = alpha ? sizeof(SHEET_BUFFER) : sizeof(SHEET_BUFFER_WOA);
    const size_t row_bytes = size_t(area.width) * pixel_bytes;
    page_directory_t *pagedir = xapi_current_pagedir();
    for (uint32_t y = 0; y < area.height; ++y)
    {
        const auto *source = pixels + (uint64_t(area.y) + y) * sheet.width + area.x;
        auto *target = reinterpret_cast<uint8_t *>(buffer + uint64_t(y) * row_bytes);
        if (alpha)
        {
            if (!copy_to_user_pagedir(pagedir, target, source, row_bytes)) return;
        }
        else
        {
            for (uint32_t x = 0; x < area.width; ++x)
            {
                const SHEET_BUFFER_WOA pixel{source[x].r, source[x].g, source[x].b};
                if (!copy_to_user_pagedir(pagedir, target + size_t(x) * sizeof(pixel), &pixel, sizeof(pixel))) return;
            }
        }
    }
}

static void xapi_read_window_buffer(uint64_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                                    uint64_t buffer, bool alpha)
{
    if (!buffer) return;
    WindowReadSnapshot snapshot;
    {
        WindowLifetimeGuard lifetime(!window_paint_is_handle(handle));
        WINDOW_HANDLE *window = xapi_get_window_handle(handle);
        if (!window) return;
        tcb_t task  = get_current_task();
        tcb_t owner = window->WindowNodePtr->w_task;
        if (!task || !owner || task->parent_group != owner->parent_group) return;
        const SHEET *sheet = xapi_find_window_sheet(window);
        int base_x = 0, base_y = 0;
        if (!clip_window_region(window, sheet, &x, &y, &width, &height, &base_x, &base_y)) return;
        const G2DRect area{int32_t(x) + base_x, int32_t(y) + base_y, width, height};
        const size_t pixel_bytes = alpha ? sizeof(SHEET_BUFFER) : sizeof(SHEET_BUFFER_WOA);
        size_t bytes;
        if (!xapi_checked_mul_size(size_t(width) * pixel_bytes, height, &bytes) ||
            buffer > ~uint64_t(0) - bytes || !window_snapshot_gpu_pixels(sheet, area, snapshot))
            return;
        if (!snapshot.pixels)
        {
            xapi_copy_window_rows(*sheet, area, buffer, alpha);
            return;
        }
    }
    window_read_pixels(snapshot, buffer, alpha);
}

void do_xapi_ReadBuffer(uint64_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint64_t buffer)
{
    xapi_read_window_buffer(handle, x, y, width, height, buffer, false);
}

static int xapi_paint_write_buffer(WINDOW_HANDLE *handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                                   uint64_t buffer, bool alpha)
{
    const G2DRect area{int32_t(x), int32_t(y), width, height};
    const bool live = !handle->is_paint_surface;
    if (live && !window_paint_accepts_live_bitmap(handle, area)) return 0;
    // Snapshot user memory before deferral. Whole rows avoid a user copy per
    // RGB pixel, and backward expansion preserves the packed legacy layout.
    const uint64_t count = uint64_t(width) * height;
    if (!(g2d_driver_capabilities() & G2D_CAP_BLIT) || count > (64ULL * 1024 * 1024) / sizeof(SHEET_BUFFER))
    {
        return window_paint_flush(handle) ? 0 : -EIO;
    }
    const size_t pixel_bytes = alpha ? sizeof(SHEET_BUFFER) : sizeof(SHEET_BUFFER_WOA);
    const size_t row_bytes   = size_t(width) * pixel_bytes;
    if (buffer > ~uint64_t(0) - count * pixel_bytes) return -EFAULT;
    auto *pixels = static_cast<SHEET_BUFFER *>(malloc(size_t(count) * sizeof(SHEET_BUFFER)));
    if (!pixels)
    {
        return window_paint_flush(handle) ? 0 : -EIO;
    }
    page_directory_t *pagedir = xapi_current_pagedir();
    bool              copied  = true;
    for (uint32_t row = 0; row < height && copied; ++row)
        copied = copy_from_user_pagedir(pagedir, reinterpret_cast<uint8_t *>(pixels) + size_t(row) * row_bytes,
                                        reinterpret_cast<void *>(buffer + uint64_t(row) * row_bytes), row_bytes);
    if (copied && !alpha)
        for (uint64_t i = count; i; --i)
        {
            const auto pixel = reinterpret_cast<const SHEET_BUFFER_WOA *>(pixels)[i - 1];
            pixels[i - 1]    = {pixel.r, pixel.g, pixel.b, 255};
        }
    G2DSurfaceView source{};
    auto result = WindowDrawResult::Fallback;
    if (copied && g2d_view_init_packed(&source, pixels, width, height, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK)
    {
        const G2DRect rect{0, 0, width, height};
        if (live)
        {
            const G2DOperation op{G2D_OP_BLIT, G2D_COPY_RGBA, nullptr, &source, rect, area.x, area.y, {}, 0};
            result = window_paint_live_draw(handle, &op, 1);
        }
        else if (window_paint_image(handle->WindowNodePtr->w_sheet, area.x, area.y, source,
                                    rect, G2D_OP_BLIT, G2D_COPY_RGBA))
            result = WindowDrawResult::Published;
    }
    int written = copied ? int(result == WindowDrawResult::Published) : -EFAULT;
    if (result == WindowDrawResult::Stale) written = -EAGAIN;
    if (live && copied && result == WindowDrawResult::Fallback)
    {
        // The device wait may have allowed the application to change its
        // buffer. Fall back using the same pixels accepted before submission.
        SHEET *sheet = xapi_get_window_sheet(handle, &area);
        if (sheet && sheet->buffer)
        {
            auto *backing = static_cast<SHEET_BUFFER *>(sheet->buffer);
            for (uint32_t row = 0; row < height; ++row)
                memcpy(backing + (size_t(y) + row) * sheet->width + x, pixels + size_t(row) * width,
                       size_t(width) * sizeof(SHEET_BUFFER));
            written = 1;
        }
        else written = -EIO;
    }
    free(pixels);
    if (!live && result != WindowDrawResult::Published && !window_paint_flush(handle)) return -EIO;
    return written;
}

void do_xapi_WriteBuffer(uint64_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint64_t buffer)
{
    WINDOW_HANDLE    *WindowHandle = window_paint_is_handle(handle) ? window_paint_resolve_deferred(handle)
                                                               : xapi_get_window_handle(handle);
    if (WindowHandle == NULL || buffer == 0) return;
    SHEET_BUFFER_WOA *buf          = (SHEET_BUFFER_WOA *)buffer;
    int               base_x       = 0;
    int               base_y       = 0;
    const SHEET      *sheet        = xapi_find_window_sheet(WindowHandle);
    if (!clip_window_region(WindowHandle, sheet, &x, &y, &width, &height, &base_x, &base_y)) return;
    const size_t xsize = sheet->width;
    const G2DRect area{int32_t(x) + base_x, int32_t(y) + base_y, width, height};
    const int copied = xapi_paint_write_buffer(WindowHandle, area.x, area.y, width, height, buffer, false);
    if (copied < 0) return;
    if (copied > 0)
    {
        xapi_mark_window_dirty(WindowHandle, (int)x + base_x, (int)y + base_y, (int)(x + width) + base_x,
                               (int)(y + height) + base_y);
        return;
    }
    SHEET_BUFFER *src = (SHEET_BUFFER *)get_sheet_buffer(sht_img, xapi_get_window_sheet(WindowHandle, &area));
    if (src == NULL) return;
    page_directory_t *pagedir = xapi_current_pagedir();
    for (int wy = 0; wy < (int)height; wy++)
    {
        SHEET_BUFFER *dst_row = &src[(wy + y + base_y) * xsize + (x + base_x)];
        size_t src_offset = 0;
        if (!xapi_checked_mul_size((size_t)wy, (size_t)width * sizeof(SHEET_BUFFER_WOA), &src_offset)) return;
        for (int wx = 0; wx < (int)width; wx++)
        {
            SHEET_BUFFER_WOA pixel;
            if (!copy_from_user_pagedir(pagedir, &pixel,
                                        (uint8_t *)buf + src_offset + (size_t)wx * sizeof(pixel), sizeof(pixel)))
                return;
            dst_row[wx].r = pixel.r;
            dst_row[wx].g = pixel.g;
            dst_row[wx].b = pixel.b;
            dst_row[wx].a = 255;
        }
    }
    xapi_mark_window_dirty(WindowHandle, (int)x + base_x, (int)y + base_y, (int)(x + width) + base_x,
                           (int)(y + height) + base_y);
}

void do_xapi_ReadBufferA(uint64_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint64_t buffer)
{
    xapi_read_window_buffer(handle, x, y, width, height, buffer, true);
}

void do_xapi_WriteBufferA(uint64_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint64_t buffer)
{
    WINDOW_HANDLE *WindowHandle = window_paint_is_handle(handle) ? window_paint_resolve_deferred(handle)
                                                               : xapi_get_window_handle(handle);
    if (WindowHandle == NULL || buffer == 0) return;
    SHEET_BUFFER  *buf          = (SHEET_BUFFER *)buffer;
    int            base_x       = 0;
    int            base_y       = 0;
    const SHEET   *sheet        = xapi_find_window_sheet(WindowHandle);
    if (!clip_window_region(WindowHandle, sheet, &x, &y, &width, &height, &base_x, &base_y)) return;
    const size_t xsize = sheet->width;
    const G2DRect area{int32_t(x) + base_x, int32_t(y) + base_y, width, height};
    const int copied = xapi_paint_write_buffer(WindowHandle, area.x, area.y, width, height, buffer, true);
    if (copied < 0) return;
    if (copied > 0)
    {
        xapi_mark_window_dirty(WindowHandle, (int)x + base_x, (int)y + base_y, (int)(x + width) + base_x,
                               (int)(y + height) + base_y);
        return;
    }
    SHEET_BUFFER *src = (SHEET_BUFFER *)get_sheet_buffer(sht_img, xapi_get_window_sheet(WindowHandle, &area));
    if (src == NULL) return;
    page_directory_t *pagedir = xapi_current_pagedir();
    size_t row_bytes = 0;
    if (!xapi_checked_mul_size(width, sizeof(SHEET_BUFFER), &row_bytes)) return;
    for (int wy = 0; wy < (int)height; wy++)
    {
        SHEET_BUFFER *dst_row = &src[(wy + y + base_y) * xsize + (x + base_x)];
        size_t src_offset = 0;
        if (!xapi_checked_mul_size((size_t)wy, row_bytes, &src_offset)) return;
        if (!copy_from_user_pagedir(pagedir, dst_row, (uint8_t *)buf + src_offset, row_bytes)) return;
    }
    xapi_mark_window_dirty(WindowHandle, (int)x + base_x, (int)y + base_y, (int)(x + width) + base_x,
                           (int)(y + height) + base_y);
}

uint64_t do_xapi_CaptureScreen(uint64_t buffer, uint64_t pixel_capacity, uint64_t width, uint64_t height)
{
    if (sht_img == NULL || sht_img->temp_buffer == NULL) return (uint64_t)-ENODEV;
    if (width == 0 || height == 0) return (uint64_t)-EINVAL;

    uint32_t screen_width = sht_img->scrx;
    uint32_t screen_height = sht_img->scry;
    if (screen_width == 0 || screen_height == 0) return (uint64_t)-EINVAL;
    page_directory_t *pagedir = xapi_current_pagedir();
    if (!copy_to_user_pagedir(pagedir, (void *)width, &screen_width, sizeof(screen_width)) ||
        !copy_to_user_pagedir(pagedir, (void *)height, &screen_height, sizeof(screen_height)))
        return (uint64_t)-EFAULT;
    if (buffer == 0) return 0;

    size_t pixel_count = 0;
    size_t byte_count = 0;
    if (!xapi_checked_mul_size((size_t)screen_width, (size_t)screen_height, &pixel_count) ||
        !xapi_checked_mul_size(pixel_count, sizeof(SHEET_BUFFER), &byte_count))
        return (uint64_t)-EINVAL;
    if (pixel_capacity < pixel_count) return (uint64_t)-ENOSPC;

    ScreenCaptureAccess access;
    if (access.result < 0) return (uint64_t)access.result;
    SHEET_BUFFER *snapshot = (SHEET_BUFFER *)malloc(byte_count);
    if (snapshot == NULL) return (uint64_t)-ENOMEM;

    if (!copy_screen_snapshot(sht_img, snapshot, pixel_count))
    {
        free(snapshot);
        return (uint64_t)-EAGAIN;
    }
    for (size_t i = 0; i < pixel_count; ++i) snapshot[i].a = 0xff;

    // The kernel posts ALERT; the application cannot suppress it. Keep the
    // capture lease until user delivery completes, including all error returns.
    int notice = screen_capture_post_notice();
    if (notice < 0)
    {
        free(snapshot);
        return (uint64_t)notice;
    }
    bool copied = copy_to_user_pagedir(pagedir, (void *)buffer, snapshot, byte_count);
    free(snapshot);
    return copied ? 0 : (uint64_t)-EFAULT;
}

static SHEET *xapi_prepare_refresh(WINDOW_HANDLE *handle)
{
    SHEET *sheet = xapi_find_window_sheet(handle);
    if (!sheet || handle->is_paint_surface) return sheet;
    // The shared Dock can receive independent CPU icon updates after refresh.
    if (handle->WindowNodePtr->type == XWIN_DOCK && window_gpu_materialize(handle->WindowNodePtr)) return nullptr;
    return redraw_text_input_box_components(sheet) ? sheet : nullptr;
}

int do_xapi_RefreshWindow(uint64_t handle)
{
    // Damage registration never consumes private pixels or completes a GPU batch.
    WINDOW_HANDLE *WindowHandle = window_paint_is_handle(handle) ? window_paint_resolve_deferred(handle)
                                                               : xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return false;
    SHEET *sheet = xapi_prepare_refresh(WindowHandle);
    if (sheet == NULL) return false;
    // The user Dock paints the background in this shared overlay. Repaint its
    // kernel-managed icons/popup after a full clear or a bottom-bar update.
    if (WindowHandle->WindowNodePtr && WindowHandle->WindowNodePtr->type == XWIN_DOCK &&
        (!WindowHandle->dirty || (int64_t)WindowHandle->dirty_y2 > (int64_t)sht_img->scry - 87))
        flush_task_dock();
    if (WindowHandle->is_paint_surface)
        return window_paint_refresh(WindowHandle, WindowHandle->dirty ? WindowHandle->dirty_x1 : 0,
                                    WindowHandle->dirty ? WindowHandle->dirty_y1 : 0,
                                    WindowHandle->dirty ? WindowHandle->dirty_x2 : sheet->width,
                                    WindowHandle->dirty ? WindowHandle->dirty_y2 : sheet->height);
    int            bx           = getBX(sht_img, sheet);
    int            by           = getBY(sht_img, sheet);
    int            ex           = 0;
    int            ey           = 0;
    if (WindowHandle->dirty)
    {
        bx += WindowHandle->dirty_x1;
        by += WindowHandle->dirty_y1;
        ex = getBX(sht_img, sheet) + WindowHandle->dirty_x2;
        ey = getBY(sht_img, sheet) + WindowHandle->dirty_y2;
        WindowHandle->dirty = false;
    }
    else
    {
        ex = bx + getXsize(sht_img, sheet);
        ey = by + getYsize(sht_img, sheet);
    }
    refresh_part_sheet(sht_img, bx, by, ex, ey);

    return true;
}

int do_xapi_RefreshPartWindow(uint64_t handle, uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2)
{
    // Damage registration never consumes private pixels or completes a GPU batch.
    WINDOW_HANDLE *WindowHandle = window_paint_is_handle(handle) ? window_paint_resolve_deferred(handle)
                                                               : xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return false;
    SHEET *sheet = xapi_prepare_refresh(WindowHandle);
    if (sheet == NULL) return false;
    if (WindowHandle->WindowNodePtr && WindowHandle->WindowNodePtr->type == XWIN_DOCK &&
        (int64_t)y2 > (int64_t)sht_img->scry - 87)
        flush_task_dock();
    if (window_paint_refresh(WindowHandle, x1, y1, x2, y2)) return true;
    int            bx           = getBX(sht_img, sheet) + x1;
    int            by           = getBY(sht_img, sheet) + y1;
    int            ex           = getBX(sht_img, sheet) + x2;
    int            ey           = getBY(sht_img, sheet) + y2;
    refresh_part_sheet(sht_img, bx, by, ex, ey);

    return true;
}

int xapi_doDrawSvg(uint64_t handle, uint32_t x, uint32_t y, uint32_t width, uint64_t svg_text, uint64_t enable_trans)
{
    WINDOW_HANDLE *window_handle = xapi_get_window_handle(handle);
    char          *svg_string    = NULL;
    if (xapi_copy_gui_string(&svg_string, svg_text) < 0) return -1;
    if (!window_handle || !window_handle->WindowNodePtr || !window_handle->WindowNodePtr->w_sheet || !svg_string)
    {
        free(svg_string);
        return -1;
    }
    if (width == 0) { free(svg_string); return -1; }

    SHEET *sheet = xapi_get_window_sheet(window_handle);
    if (!sheet) { free(svg_string); return -1; }

    int content_x = 0;
    int content_y = 0;
    int content_w = (int)sheet->width;
    int content_h = (int)sheet->height;

    if (window_has_server_frame(window_handle->WindowNodePtr))
    {
        content_x = 12;
        content_y = 27;
        content_w -= 24;
        content_h -= 47;
    }

    if (content_w <= 0 || content_h <= 0) { free(svg_string); return -1; }
    if (x >= (uint32_t)content_w || y >= (uint32_t)content_h) { free(svg_string); return -1; }

    uint32_t max_width = (uint32_t)(content_w - (int)x);
    if (width > max_width) { width = max_width; }
    if (width == 0) { free(svg_string); return -1; }

    int ret = xapi_drawSvgBySheet(sht_img, window_handle->WindowNodePtr->w_sheet, (int)x + content_x,
                                  (int)y + content_y, (int)width, svg_string, enable_trans != 0);
    xapi_mark_window_full_dirty(window_handle);
    free(svg_string);
    return ret;
}

int xapi_doDrawFA(uint64_t handle, uint32_t x, uint32_t y, uint32_t width, uint64_t name, uint64_t enable_trans)
{
    WINDOW_HANDLE *window_handle = xapi_get_window_handle(handle);
    char          *fa_name       = NULL;
    if (xapi_copy_gui_string(&fa_name, name) < 0) return -1;
    if (!window_handle || !window_handle->WindowNodePtr || !window_handle->WindowNodePtr->w_sheet || !fa_name)
    {
        free(fa_name);
        return -1;
    }
    if (width == 0) { free(fa_name); return -1; }

    SHEET *sheet = xapi_get_window_sheet(window_handle);
    if (!sheet) { free(fa_name); return -1; }

    int content_x = 0;
    int content_y = 0;
    int content_w = (int)sheet->width;
    int content_h = (int)sheet->height;

    if (window_has_server_frame(window_handle->WindowNodePtr))
    {
        content_x = 12;
        content_y = 27;
        content_w -= 24;
        content_h -= 47;
    }

    if (content_w <= 0 || content_h <= 0) { free(fa_name); return -1; }
    if (x >= (uint32_t)content_w || y >= (uint32_t)content_h) { free(fa_name); return -1; }

    uint32_t max_width = (uint32_t)(content_w - (int)x);
    if (width > max_width) { width = max_width; }
    if (width == 0) { free(fa_name); return -1; }

    int ret = xapi_drawFABySheet(sht_img, window_handle->WindowNodePtr->w_sheet, (int)x + content_x,
                                 (int)y + content_y, (int)width, fa_name, enable_trans != 0);
    xapi_mark_window_full_dirty(window_handle);
    free(fa_name);
    return ret;
}

static void xapi_blend_decoded_picture(WINDOW_HANDLE *handle, SHEET *sheet, const G2DRect &damage,
                                       const G2DSurfaceView &source, const G2DRect &rect)
{
    constexpr uint32_t mode = G2D_BLEND_LEGACY_COVERAGE;
    bool drawn = false;
    if (handle->is_paint_surface)
        drawn = window_paint_image(sheet, damage.x, damage.y, source, rect, G2D_OP_COMPOSITE, mode);
    else
    {
        const G2DOperation op{G2D_OP_COMPOSITE, mode, nullptr, &source, rect, damage.x, damage.y, {}, 0};
        const auto result = window_paint_live_draw(handle, &op, 1);
        if (result == WindowDrawResult::Stale) return;
        drawn = result == WindowDrawResult::Published;
    }
    if (!drawn)
    {
        G2DSurfaceView backing{};
        drawn = window_paint_flush(handle) && xapi_get_window_sheet(handle, &damage) &&
                g2d_view_init_packed(&backing, sheet->buffer, sheet->width, sheet->height, G2D_RGBA8888,
                                     G2D_ACCESS_READ_WRITE) == G2D_OK &&
                g2d_composite(&backing, damage.x, damage.y, &source, &rect, mode) == G2D_OK;
    }
    if (drawn)
        xapi_mark_window_dirty(handle, damage.x, damage.y,
                               damage.x + int32_t(damage.width), damage.y + int32_t(damage.height));
}

static void xapi_draw_picture(uint64_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint64_t path)
{
    if (!width || !height || uint64_t(width) * height > __INT_MAX__ / sizeof(SHEET_BUFFER)) return;
    const bool live = !window_paint_is_handle(handle);
    const auto resolve = [&] { return live ? xapi_get_window_handle(handle) : window_paint_resolve_deferred(handle); };
    WINDOWLS *window;
    SHEET *sheet;
    uint64_t identity, generation;
    G2DRect damage{};
    {
        WindowLifetimeGuard lifetime(live);
        WINDOW_HANDLE *target = resolve();
        sheet = xapi_find_window_sheet(target);
        if (!sheet) return;
        window = target->WindowNodePtr;
        identity = window->lifetime_id;
        if (live) lock_sheet_manager();
        generation = sheet->buffer_generation;
        if (window_has_server_frame(window))
        {
            x += 12;
            y += 27;
        }
        damage = g2d_damage_intersection({int32_t(x), int32_t(y), width, height},
                                         {0, 0, sheet->width, sheet->height});
        if (live) unlock_sheet_manager();
        if (!damage.width) return;
    }
    char *filepath = xapi_build_gui_path(path);
    if (!filepath) return;
    auto *pixels = decode_picture_blend(filepath, int(width), int(height));
    free(filepath);
    if (!pixels) return;
    {
        WindowLifetimeGuard lifetime(live);
        // Decoding owns no live pointers. Revalidate identity before handing
        // the copied bitmap to either the GPU recorder or the CPU renderer.
        WINDOW_HANDLE *target = nullptr;
        if (!live || (window_contains(xwmii, window) && window->lifetime_id == identity)) target = resolve();
        bool current = target && target->WindowNodePtr == window && xapi_find_window_sheet(target) == sheet;
        if (current)
        {
            if (live) lock_sheet_manager();
            current = sheet->buffer_generation == generation;
            if (live) unlock_sheet_manager();
        }
        if (current)
        {
            G2DSurfaceView source{};
            if (g2d_view_init_packed(&source, pixels, width, height, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK)
            {
                const G2DRect rect{int32_t(int64_t(damage.x) - int32_t(x)), int32_t(int64_t(damage.y) - int32_t(y)),
                                   damage.width, damage.height};
                xapi_blend_decoded_picture(target, sheet, damage, source, rect);
            }
        }
    }
    free(pixels);
}

void do_xapi_DrawBMP(uint64_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint64_t path)
{
    xapi_draw_picture(handle, x, y, width, height, path);
}

void do_xapi_DrawPNG(uint64_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint64_t path)
{
    xapi_draw_picture(handle, x, y, width, height, path);
}

void do_xapi_DrawPicture(uint64_t handle, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint64_t path)
{
    xapi_draw_picture(handle, x, y, width, height, path);
}

uint64_t do_xapi_LoadPicture(uint64_t buffer, uint32_t width, uint32_t height, uint64_t path)
{
    if (buffer == 0 || width == 0 || height == 0) return false;

    size_t pixel_count = 0;
    size_t byte_count  = 0;
    if (!xapi_checked_mul_size((size_t)width, (size_t)height, &pixel_count) ||
        !xapi_checked_mul_size(pixel_count, sizeof(SHEET_BUFFER), &byte_count))
        return false;

    char *filepath = xapi_build_gui_path(path);
    if (filepath == NULL) return false;

    SHEET_BUFFER *kernel_buffer = (SHEET_BUFFER *)malloc(byte_count);
    if (kernel_buffer == NULL)
    {
        free(filepath);
        return false;
    }

    bool loaded = LoadPicture(kernel_buffer, (int)width, (int)height, filepath);
    free(filepath);
    if (!loaded)
    {
        free(kernel_buffer);
        return false;
    }

    bool copied = copy_to_user_pagedir(xapi_current_pagedir(), (void *)buffer, kernel_buffer, byte_count);
    free(kernel_buffer);
    return copied ? true : false;
}

void do_xapi_Button(uint64_t handle, uint64_t x, uint64_t y, uint64_t CRLid, uint64_t text)
{
    TextControlGuard guard;
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return;
    if (xapi_get_window_sheet(WindowHandle) == NULL) return;
    char          *button_text  = NULL;
    if (xapi_copy_gui_string(&button_text, text) < 0) return;

    if (window_has_server_frame(WindowHandle->WindowNodePtr))
    {
        put_button_theme(WindowHandle->WindowNodePtr, x + 12, y + 27, button_text, CRLid, false);
    }
    else
    {
        put_button_theme(WindowHandle->WindowNodePtr, x, y, button_text, CRLid, false);
    }
    xapi_mark_window_full_dirty(WindowHandle);
    free(button_text);
}

void do_xapi_ButtonEmp(uint64_t handle, uint64_t x, uint64_t y, uint64_t CRLid, uint64_t text)
{
    TextControlGuard guard;
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return;
    if (xapi_get_window_sheet(WindowHandle) == NULL) return;
    char          *button_text  = NULL;
    if (xapi_copy_gui_string(&button_text, text) < 0) return;

    if (window_has_server_frame(WindowHandle->WindowNodePtr))
    {
        put_button_theme(WindowHandle->WindowNodePtr, x + 12, y + 27, button_text, CRLid, true);
    }
    else
    {
        put_button_theme(WindowHandle->WindowNodePtr, x, y, button_text, CRLid, true);
    }
    xapi_mark_window_full_dirty(WindowHandle);
    free(button_text);
}

void do_xapi_DeleteButton(uint64_t handle, uint64_t CRLid)
{
    TextControlGuard guard;
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return;
    SHEET *sheet = xapi_get_window_sheet(WindowHandle);
    if (sheet == NULL) return;
    unregister_button_components(sheet, CRLid);
}

void do_xapi_PutSwitch(uint64_t handle, uint64_t x, uint64_t y, uint64_t status, uint64_t CRLid)
{
    TextControlGuard guard;
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return;
    if (xapi_get_window_sheet(WindowHandle) == NULL) return;

    if (window_has_server_frame(WindowHandle->WindowNodePtr))
    {
        x += 12;
        y += 27;
    }

    put_switch_theme(WindowHandle->WindowNodePtr, x, y, status, CRLid);
    xapi_mark_window_dirty(WindowHandle, (int)x, (int)y, (int)x + 52, (int)y + 24);
}

void do_xapi_SetSwitch(uint64_t handle, uint64_t CRLid, uint64_t status)
{
    TextControlGuard guard;
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return;

    SHEET *sheet = xapi_get_window_sheet(WindowHandle);
    if (sheet == NULL) return;
    set_switch_components(sheet, CRLid, status);
    xapi_mark_window_full_dirty(WindowHandle);
}

void do_xapi_DeleteSwitch(uint64_t handle, uint64_t CRLid)
{
    TextControlGuard guard;
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return;

    SHEET *sheet = xapi_get_window_sheet(WindowHandle);
    if (sheet == NULL) return;
    unregister_switch_components(sheet, CRLid);
}

void do_xapi_DrawCheckbox(uint64_t CBid)
{
    draw_checkbox_components(CBid);
}

int do_xapi_GetCheckbox(uint64_t CBid)
{
    return get_checkbox_components(CBid);
}

static void do_xapi_PutScrollBar(uint64_t handle, uint64_t x, uint64_t y, uint64_t length, uint64_t thumb_length,
                                 uint64_t CRLid, ScrollBarDirection direction)
{
    TextControlGuard guard;
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return;
    if (xapi_get_window_sheet(WindowHandle) == NULL) return;

    if (length < SCROLL_BAR_SIZE) length = SCROLL_BAR_SIZE;
    if (thumb_length < SCROLL_BAR_MIN_THUMB) thumb_length = SCROLL_BAR_MIN_THUMB;
    if (thumb_length > length) thumb_length = length;

    if (window_has_server_frame(WindowHandle->WindowNodePtr))
    {
        x += 12;
        y += 27;
    }

    put_scroll_bar_theme(WindowHandle->WindowNodePtr, (int)x, (int)y, (int)length, (int)thumb_length, (int)CRLid,
                         direction);
    if (direction == ScrollBarVertical)
    {
        xapi_mark_window_dirty(WindowHandle, (int)x, (int)y, (int)x + SCROLL_BAR_SIZE, (int)y + (int)length);
    }
    else
    {
        xapi_mark_window_dirty(WindowHandle, (int)x, (int)y, (int)x + (int)length, (int)y + SCROLL_BAR_SIZE);
    }
}

void do_xapi_PutVerticalScrollBar(uint64_t handle, uint64_t x, uint64_t y, uint64_t length, uint64_t thumb_length,
                                  uint64_t CRLid)
{
    do_xapi_PutScrollBar(handle, x, y, length, thumb_length, CRLid, ScrollBarVertical);
}

void do_xapi_PutHorizontalScrollBar(uint64_t handle, uint64_t x, uint64_t y, uint64_t length, uint64_t thumb_length,
                                    uint64_t CRLid)
{
    do_xapi_PutScrollBar(handle, x, y, length, thumb_length, CRLid, ScrollBarHorizontal);
}

void do_xapi_DeleteScrollBar(uint64_t handle, uint64_t CRLid)
{
    TextControlGuard guard;
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return;

    SHEET *sheet = xapi_get_window_sheet(WindowHandle);
    if (sheet == NULL) return;
    unregister_scroll_bar_components(sheet, CRLid);
}

void do_xapi_SetScrollBarPosition(uint64_t handle, uint64_t CRLid, uint64_t position)
{
    TextControlGuard guard;
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return;

    SHEET *sheet = xapi_get_window_sheet(WindowHandle);
    if (sheet == NULL) return;
    set_scroll_bar_position_components(sheet, (int)CRLid, (int)position);
}

uint64_t do_xapi_PutTextInputBox(uint64_t handle, uint64_t x, uint64_t y, uint64_t width, uint64_t text)
{
    TextControlGuard guard;
    tcb_t            task  = get_current_task();
    bool             owned = false;
    if (task && xwmii)
        for (WINDOWLS *window = xwmii->start; window; window = window->next)
            if (window->ime_user_handle == handle && window->w_task &&
                window->w_task->parent_group == task->parent_group)
            {
                owned = true;
                break;
            }
    if (!owned) return 0;
    WINDOW_HANDLE *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return 0;

    char *initial_text = NULL;
    if (text != 0 && xapi_copy_gui_string(&initial_text, text) < 0) return 0;

    if (window_has_server_frame(WindowHandle->WindowNodePtr))
    {
        x += 12;
        y += 27;
    }

    SHEET   *sheet = xapi_get_window_sheet(WindowHandle);
    if (sheet == NULL)
    {
        free(initial_text);
        return 0;
    }
    uint64_t id    = register_text_input_box_components(sheet, (int)x, (int)y, (uint32_t)width, initial_text);
    free(initial_text);
    if (id == 0) return 0;

    xapi_mark_window_full_dirty(WindowHandle);
    return id;
}

uint64_t do_xapi_GetTextInputBox(uint64_t id, uint64_t text)
{
    TextControlGuard guard;
    if (!xapi_owns_text_control(id)) return false;
    if (id == 0 || text == 0) return false;

    char buffer[TEXT_INPUT_BOX_MAX + 1];
    memset(buffer, 0, sizeof(buffer));
    if (!get_text_input_box_text(id, buffer, sizeof(buffer))) return false;

    size_t copy_len = xgui_strnlen(buffer, sizeof(buffer) - 1) + 1;
    return copy_to_user_pagedir(xapi_current_pagedir(), (void *)text, buffer, copy_len);
}

uint64_t do_xapi_DeleteTextInputBox(uint64_t id)
{
    TextControlGuard guard;
    if (!xapi_owns_text_control(id)) return false;
    if (id == 0) return false;
    return unregister_text_input_box_component(id);
}

void do_xapi_Broken(char *info)
{
    char *kinfo = NULL;
    if (xapi_copy_string_from_user(&kinfo, info, 48) < 0) kinfo = strdup("");
    WINDOWLS *BrokenNoticeWindow = prepare_normal_window(xwmii, sht_img, "Oops!", 400, 136, false);
    if (!BrokenNoticeWindow)
    {
        free(kinfo);
        return;
    }
    char title[64];
    memset(title, 0, sizeof(char) * 64);
    strncpy(title, get_current_task()->name, sizeof(title) - 1);
    xgui_append_cstr(title, sizeof(title), " 崩溃了！");
    char einfo[64];
    memset(einfo, 0, sizeof(char) * 64);
    strncpy(einfo, "崩溃信息：", sizeof(einfo) - 1);
    xgui_append_cstr(einfo, sizeof(einfo), kinfo);
    SHEET *notice = BrokenNoticeWindow->w_sheet;
    text_draw_centered(notice, title, BLACK, 20, 31, 384, 32, 16);
    text_draw_centered(notice, einfo, BGRAY, 20, 65, 384, 22, 10);
    text_draw_centered(notice, "您可以向应用程序开发者提供本窗口信息，", BGRAY, 20, 89, 384, 22, 10);
    text_draw_centered(notice, "以便协助定位问题。", BGRAY, 20, 113, 384, 22, 10);
    draw_rect(sht_img, notice, 12, 147, 411, 162, GRAY);
    TDB_t dock_entry = prepare_task_dock_entry();
    WindowLifetimeGuard lifetime;
    publish_normal_window(xwmii, sht_img, BrokenNoticeWindow, dock_entry);
    free(kinfo);
}

void do_xapi_RegisterRightButtonMenu(uint64_t handle, uint64_t items, uint64_t count)
{
    WINDOW_HANDLE       *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL || items == 0 || count == 0 || count > 64) return;

    page_directory_t *pagedir = xapi_current_pagedir();
    RightMenuItem_user *MenuItems = (RightMenuItem_user *)calloc(count, sizeof(RightMenuItem_user));
    if (MenuItems == NULL) return;
    for (uint64_t i = 0; i < count; i++)
    {
        RightMenuItem_user user_item;
        if (!copy_from_user_pagedir(pagedir, &user_item, (RightMenuItem_user *)items + i, sizeof(user_item)))
        {
            for (uint64_t j = 0; j < i; j++) free(MenuItems[j].text);
            free(MenuItems);
            return;
        }
        MenuItems[i].CRLid = user_item.CRLid;
        if (xapi_copy_string_from_user(&MenuItems[i].text, user_item.text, 64) < 0)
        {
            MenuItems[i].text = strdup("");
            if (MenuItems[i].text == NULL)
            {
                for (uint64_t j = 0; j < i; j++) free(MenuItems[j].text);
                free(MenuItems);
                return;
            }
        }
    }

    register_right_rb_button_menu(WindowHandle->WindowNodePtr, MenuItems, count);
    for (uint64_t i = 0; i < count; i++) free(MenuItems[i].text);
    free(MenuItems);
}

void do_xapi_DeleteRightButtonMenu(uint64_t handle)
{
    WINDOW_HANDLE       *WindowHandle = xapi_get_window_handle(handle);
    if (WindowHandle == NULL) return;

    unregister_right_rb_button_menu_components(WindowHandle->WindowNodePtr);
}
