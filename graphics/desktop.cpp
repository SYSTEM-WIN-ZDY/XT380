#include <ahci/ahci.h>
#include <cpu/regio.h>
#include <device.h>
#include <efi/boot.h>
#include <efi/efi.h>
#include <efi/fbc.h>
#include <font.h>
#include <fs/fatfs/fatfs.h>
#include <fs/partition.h>
#include <fs/vfs/devfs.h>
#include <fs/vfs/sys.h>
#include <fs/vfs/vfs.h>
#include <global_color.h>
#include <graphics/GOP.hpp>
#include <graphics/sheet.h>
#include <graphics/svg.h>
#include <graphics/window/window.h>
#include <hda/hda.h>
#include <hda/pcspk.h>
#include <krlibc.h>
#include <mm/frame.h>
#include <mutex.h>
#include <graphics/task_dock.h>
#include <graphics/task_dock_layout.h>
#include <nvme/nvme.h>
#include <pci/pci.h>
#include <pipe.h>
#include <proto.hpp>
#include <ps2/keyboard.h>
#include <ps2/mouse.h>
#include <rtc.h>
#include <sb16.h>
#include <syscall/signal.h>
#include <syscall/syscall.h>
#include <task/kernel_worker.h>
#include <task/pcb.h>
#include <ttf.h>
#include <graphics/text_layout.h>
#include <user/dock_settings.h>
#include <user/i18n.h>
#include <user/ui_language.h>

void init_dock(SHEET_INFO *sht, SHEET *csheet)
{
    int scrx = sht->scrx;
    int scry = sht->scry;
    int tmpx = scrx * 0.75; // 75%
    int tmpy = scry - 48;
    draw_rect(sht, csheet, 0, scry - 48, tmpx - 1, scry - 1, DOCK_COL);

    for (int y = 0; y <= 47; y++)
    {
        for (int x = 0; x <= y; x++)
        {
            draw_point(sht, csheet, x + tmpx, y + tmpy, DOCK_COL);
        }
    }

    draw_logo(sht, csheet, 24, scry - 24 - 63);
    flush_task_dock();
}

void init_shortcut_dock(SHEET_INFO *sht, SHEET *csheet)
{
    int x1 = sht->scrx * 0.1875;
    int y1 = 0;
    int x2 = sht->scrx * 0.8125;
    int y2 = 24;
    draw_rect(sht, csheet, x1, y1, x2 - 1, y2 - 1, DOCK_COL);

    draw_studio_logo(sht, csheet, x1 + 8, 4);

    int language = ui_language_snapshot();
    const char *keys[] = {"system_ui.files", "system_ui.settings", "system_ui.terminal", "system_ui.processes",
                          "system_ui.about"};
    const int offsets[] = {32, 65, 99, 133, 166};
    for (unsigned i = 0; i < 5; ++i)
        text_draw_in_rect(csheet, xj380_translate(language, keys[i], NULL), BLACK,
                          x1 + offsets[i], 0, 30, 24, 10, false, true);
    // PrintString(sht, ct_sheet, x1 + 32, 4, "Files", BLACK);
    // PrintString(sht, ct_sheet, x1 + 32 + 40 + 8, 4, "Settings", BLACK);
    // PrintString(sht, ct_sheet, x1 + 32 + 40 + 8 + 64 + 8, 4, "Terminal", BLACK);
    // PrintString(sht, ct_sheet, x1 + 32 + 40 + 8 + 64 + 8 + 64 + 8, 4, "Graphics", BLACK);
    // PrintString(sht, ct_sheet, x1 + 32 + 40 + 8 + 64 + 8 + 64 + 8 + 64 + 8, 4, "About", BLACK);
    tm time;
    time_read(&time);
    draw_rect(sht, csheet, x2 - 40, 0, x2 - 3, 23, DOCK_COL);
    char clock[8];
    snprintf(clock, sizeof(clock), "%02u:%02u", time.tm_hour % 24, time.tm_min);
    text_draw_in_rect(csheet, clock, BLACK, x2 - 44, 0, 42, 24, 10, true, true);
}

SHEET_BUFFER LCD_AlphaBlend(SHEET_BUFFER foreground_color, SHEET_BUFFER background_color, uint8_t alpha)
{
    uint8_t       text_r   = foreground_color.r;
    uint8_t       text_g   = foreground_color.g;
    uint8_t       text_b   = foreground_color.b;
    uint8_t       text_a   = foreground_color.a;
    uint8_t       coverage = alpha;
    SHEET_BUFFER *dst      = &background_color;

    // 转换为浮点运算（0.0-1.0范围）
    float cov       = coverage / 255.0f;
    float txt_alpha = text_a / 255.0f;
    float src_alpha = cov * txt_alpha;

    // 源颜色预乘alpha
    float src_r = (text_r / 255.0f) * src_alpha;
    float src_g = (text_g / 255.0f) * src_alpha;
    float src_b = (text_b / 255.0f) * src_alpha;

    // 目标颜色预乘alpha
    float dst_a = dst->a / 255.0f;
    float dst_r = (dst->r / 255.0f) * dst_a;
    float dst_g = (dst->g / 255.0f) * dst_a;
    float dst_b = (dst->b / 255.0f) * dst_a;

    // 混合计算
    float blended_alpha = src_alpha + dst_a * (1.0f - src_alpha);
    if (blended_alpha <= 0.0f) return {0, 0, 0, 0};

    // 颜色混合
    float blended_r = (src_r + dst_r * (1.0f - src_alpha)) / blended_alpha;
    float blended_g = (src_g + dst_g * (1.0f - src_alpha)) / blended_alpha;
    float blended_b = (src_b + dst_b * (1.0f - src_alpha)) / blended_alpha;

    // 转换回0-255并存储
    dst->r = (uint8_t)(blended_r * 255 + 0.5f);
    dst->g = (uint8_t)(blended_g * 255 + 0.5f);
    dst->b = (uint8_t)(blended_b * 255 + 0.5f);
    dst->a = (uint8_t)(blended_alpha * 255 + 0.5f);
    return *dst;
}

void draw_logo(SHEET_INFO *sht, SHEET *csheet, int xi, int yi)
{ PrintPicture_blend(sht, csheet, xi, yi, 84, 64, "/system/resources/xj380.png"); }

void draw_studio_logo(SHEET_INFO *sht, SHEET *csheet, int xi, int yi)
{ PrintPicture_blend(sht, csheet, xi, yi, 16, 16, "/system/resources/xingji.png"); }

TASK_DOCK_BLOCK tmp_dock_block   = {.mcount = 0, .next = NULL};
TDB_t           first_dock_block = &tmp_dock_block;

int task_dock_index_bx = 132;

extern SHEET *dock_ct_sheet;

char out_focus_window_dock_ball_bitmap[4][5] = {
    ".##.",
    "####",
    "####",
    ".##.",
};

char in_focus_window_dock_ball_bitmap[4][17] = {
    ".##############.",
    "################",
    "################",
    ".##############.",
};

spin_t task_dock_lock = SPIN_INIT;
static mutex_t task_dock_render_lock = {SPIN_INIT, MUTEX_UNLOCKED, NULL, NULL, 0, false};

struct TASK_DOCK_RENDER_ITEM
{
    TaskDockIcon icon;
    uint64_t dock_id;
    bool in_focus;
};

static volatile bool task_dock_dirty;
static volatile uint64_t task_dock_generation;
static uint8_t task_dock_background_alpha = XJ380_DOCK_ALPHA_DEFAULT;
static bool icon_worker_started;
static uint64_t task_dock_sequence;

// Presentation state belongs to the graphics worker and is serialized with
// painting. Snapshots retain icons, never application window/node pointers.
static TASK_DOCK_RENDER_ITEM *shown_dock_items;
static int shown_dock_count;
static TaskDockLayout shown_dock_layout;
static TaskDockPanel shown_dock_panel;
static TaskDockRect painted_dock_panel;
static TaskDockRect painted_dock_overflow;
static int painted_dock_slots;
static int shown_dock_width, shown_dock_height;
static bool dock_panel_open;
static int dock_panel_page;

struct TASK_DOCK_POINTER_CAPTURE
{
    bool active;
    TaskDockHitType type;
    uint64_t dock_id;
};

static TASK_DOCK_POINTER_CAPTURE dock_pointer_capture[2];

static int snapshot_task_dock(TASK_DOCK_RENDER_ITEM **items_out)
{
    if (items_out == NULL) return -1;
    *items_out = NULL;
    for (int attempt = 0; attempt < 3; attempt++)
    {
        size_t count = 0;
        spin_lock(&task_dock_lock);
        for (TDB_t item = first_dock_block; item != NULL; item = item->next)
            if (item->mcount) ++count;
        spin_unlock(&task_dock_lock);
        if (!count) return 0;
        TASK_DOCK_RENDER_ITEM *items = (TASK_DOCK_RENDER_ITEM *)malloc(count * sizeof(*items));
        if (!items) return -1;
        spin_lock(&task_dock_lock);
        size_t current = 0;
        for (TDB_t item = first_dock_block; item != NULL; item = item->next)
            if (item->mcount) ++current;
        if (current > count)
        {
            spin_unlock(&task_dock_lock);
            free(items);
            continue;
        }
        size_t index = 0;
        for (TDB_t item = first_dock_block; item != NULL && index < current; item = item->next)
        {
            if (!item->mcount) continue;
            retain_task_dock_icon(item->icon);
            items[index++] = {item->icon, item->dock_id, item->in_focus};
        }
        spin_unlock(&task_dock_lock);
        *items_out = items;
        return (int)index;
    }
    return -1;
}

static void release_task_dock_snapshot(TASK_DOCK_RENDER_ITEM *items, int count)
{
    for (int index = 0; index < count; ++index) release_task_dock_icon(items[index].icon);
    free(items);
}

static void publish_task_dock_pixels(const TaskDockRect &rect, const SHEET_BUFFER *pixels)
{
    SHEET_BUFFER transparent[64 * 64] = {};
    // Copy bounded tiles under the sheet lifetime/geometry lock. Preparing,
    // blending, allocating and compositor refresh all remain outside it.
    for (int cy = 0; cy < rect.height; cy += 64)
    {
        for (int cx = 0; cx < rect.width; cx += 64)
        {
            int width = rect.width - cx < 64 ? rect.width - cx : 64;
            int height = rect.height - cy < 64 ? rect.height - cy : 64;
            lock_sheet_manager();
            SHEET *sheet = dock_ct_sheet;
            if (sheet && sheet->buffer)
            {
                int left = rect.x + cx < 0 ? 0 : rect.x + cx;
                int top = rect.y + cy < 0 ? 0 : rect.y + cy;
                int right = rect.x + cx + width;
                int bottom = rect.y + cy + height;
                if (right > (int)sheet->width) right = (int)sheet->width;
                if (bottom > (int)sheet->height) bottom = (int)sheet->height;
                if (left < right && top < bottom)
                {
                    for (int row = top; row < bottom; ++row)
                    {
                        const SHEET_BUFFER *source = pixels ?
                            pixels + (size_t)(row - rect.y) * rect.width + left - rect.x : transparent;
                        memcpy((SHEET_BUFFER *)sheet->buffer + (size_t)row * sheet->width + left,
                               source, (size_t)(right - left) * sizeof(SHEET_BUFFER));
                    }
                    sheet_manager_note_mutation();
                }
            }
            unlock_sheet_manager();
        }
    }
    refresh_part_sheet(sht_img, rect.x, rect.y, rect.x + rect.width, rect.y + rect.height);
}

static void compose_task_dock_icon(SHEET_BUFFER *tile, int stride, int left, int top,
                                   const TASK_DOCK_RENDER_ITEM *item)
{
    const SHEET_BUFFER *pixels = item ? task_dock_icon_pixels(item->icon) : NULL;
    if (pixels)
    {
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x)
            {
                SHEET_BUFFER &destination = tile[(top + y) * stride + left + x];
                const SHEET_BUFFER &source = pixels[y * 64 + x];
                destination = LCD_AlphaBlend(source, destination, source.a);
            }
    }
    else if (item)
        for (int y = 12; y < 52; ++y)
            for (int x = 12; x < 52; ++x) tile[(top + y) * stride + left + x] = {80, 132, 190, 255};
    if (item)
    {
        int width = item->in_focus ? 16 : 4;
        int ball_left = item->in_focus ? 24 : 30;
        SHEET_BUFFER focused_color = WIN_BLUE;
        SHEET_BUFFER inactive_color = BGRAY;
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < width; ++x)
                if ((item->in_focus ? in_focus_window_dock_ball_bitmap[y][x] :
                                     out_focus_window_dock_ball_bitmap[y][x]) == '#')
                    tile[(top + y + 71) * stride + left + x + ball_left] =
                        item->in_focus ? focused_color : inactive_color;
    }
}

static void paint_task_dock_item(const TASK_DOCK_RENDER_ITEM *item, const TaskDockRect &rect,
                                const SHEET_BUFFER &bar_color, bool overflow = false)
{
    SHEET_BUFFER tile[64 * TASK_DOCK_HEIGHT] = {};
    int right = (int)((uint64_t)sht_img->scrx * 3 / 4);
    for (int y = 0; y < rect.height; ++y)
    {
        int bar_y = rect.y + y - ((int)sht_img->scry - 48);
        for (int x = 0; x < rect.width; ++x)
            if (bar_y >= 0 && (rect.x + x < right || rect.x + x - right <= bar_y))
                tile[y * rect.width + x] = bar_color;
    }
    if (overflow)
    {
        SHEET_BUFFER background = dock_panel_open ? SHEET_BUFFER{210, 230, 255, 255} :
                                                    SHEET_BUFFER{237, 244, 255, 242};
        SHEET_BUFFER dots = WIN_BLUE;
        for (int y = 8; y < 56; ++y)
            for (int x = 2; x < rect.width - 2; ++x) tile[y * rect.width + x] = background;
        int dot_size = rect.width >= 40 ? 6 : 2;
        for (int dot = -1; dot <= 1; ++dot)
        {
            int left = rect.width / 2 + dot * (dot_size + 6) - dot_size / 2;
            for (int y = 29; y < 29 + dot_size; ++y)
                for (int x = left; x < left + dot_size; ++x)
                    if (x >= 0 && x < rect.width) tile[y * rect.width + x] = dots;
        }
        int ball_width = item && item->in_focus ? 16 : 4;
        if (ball_width > rect.width) ball_width = rect.width;
        for (int y = 71; y < 75; ++y)
            for (int x = 0; x < ball_width; ++x)
                tile[y * rect.width + (rect.width - ball_width) / 2 + x] =
                    item && item->in_focus ? dots : SHEET_BUFFER{128, 128, 128, 255};
    }
    else if (item) compose_task_dock_icon(tile, rect.width, 0, 0, item);
    publish_task_dock_pixels(rect, tile);
}

static void erase_task_dock_panel()
{
    if (painted_dock_panel.width > 0) publish_task_dock_pixels(painted_dock_panel, NULL);
    painted_dock_panel = {};
}

static void close_task_dock_panel()
{
    // Erase synchronously before another menu is placed in the same overlay.
    // A deferred erase could otherwise destroy that menu on the next repaint.
    erase_task_dock_panel();
    dock_panel_open = false;
    dock_panel_page = 0;
    shown_dock_panel = {};
    flush_task_dock();
}

static bool paint_task_dock_panel(const TaskDockPanel &panel, const TASK_DOCK_RENDER_ITEM *items)
{
    const TaskDockRect &rect = panel.rect;
    SHEET_BUFFER *pixels = (SHEET_BUFFER *)malloc((size_t)rect.width * rect.height * sizeof(*pixels));
    if (!pixels) return false;
    SHEET target = {};
    target.buffer = pixels;
    target.width = rect.width;
    target.height = rect.height;
    SHEET_BUFFER edge = WIN_BLUE;
    for (int y = 0; y < rect.height; ++y)
        for (int x = 0; x < rect.width; ++x)
            pixels[y * rect.width + x] = x == 0 || y == 0 || x == rect.width - 1 || y == rect.height - 1 ?
                                         edge : SHEET_BUFFER{237, 244, 255, 242};
    for (int index = 0; index < panel.count; ++index)
    {
        int left = TASK_DOCK_PANEL_PADDING + (index % panel.columns) * TASK_DOCK_STEP + 8;
        int top = TASK_DOCK_PANEL_PADDING + (index / panel.columns) * TASK_DOCK_STEP;
        compose_task_dock_icon(pixels, rect.width, left, top, &items[panel.first + index]);
    }
    int footer_y = rect.height - TASK_DOCK_PANEL_FOOTER;
    char position[48];
    snprintf(position, sizeof(position), "%d / %d", panel.page + 1, panel.pages);
    text_draw_in_rect(&target, position, BLACK, 40, footer_y, rect.width - 80,
                      TASK_DOCK_PANEL_FOOTER, 10, false, true);
    SHEET_BUFFER disabled = BGRAY;
    text_draw_in_rect(&target, "<", panel.page > 0 ? edge : disabled,
                      0, footer_y, 40, TASK_DOCK_PANEL_FOOTER, 10, false, true);
    text_draw_in_rect(&target, ">", panel.page + 1 < panel.pages ? edge : disabled,
                      rect.width - 40, footer_y, 40, TASK_DOCK_PANEL_FOOTER, 10, false, true);
    publish_task_dock_pixels(rect, pixels);
    free(pixels);
    painted_dock_panel = rect;
    return true;
}

extern bool have_full_screen_app;
bool user_dock_owns_dock_sheet = false;

void flush_task_dock()
{
    // GUI callers publish only an invalidation. No VFS, decode, allocation or
    // rendering remains in a window-create/focus/close lifetime transaction.
    __atomic_add_fetch(&task_dock_generation, 1ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&task_dock_dirty, true, __ATOMIC_RELEASE);
}

void set_task_dock_background_alpha(uint8_t alpha)
{
    if (__atomic_exchange_n(&task_dock_background_alpha, alpha, __ATOMIC_ACQ_REL) != alpha) flush_task_dock();
}

static void task_dock_icon_worker(void *)
{
    for (;;)
    {
        if (process_task_dock_icon()) flush_task_dock();
        else scheduler_sleep_ns(10000000ULL);
    }
}

void task_dock_service_init()
{
    if (icon_worker_started) return;
    // Dock startup runs in the graphics worker. Prepared publication keeps
    // allocation outside IRQ/preemption scopes and preserves the caller state.
    int64_t result = (int64_t)create_kernel_worker((void *)task_dock_icon_worker, NULL, "dock-icons");
    icon_worker_started = result >= 0;
}

void service_task_dock()
{
    if (user_dock_owns_dock_sheet || !sht_img || !dock_ct_sheet) return;
    if (have_full_screen_app)
    {
        if (dock_panel_open) reset_task_dock_pointer();
        return;
    }
    if (!icon_worker_started && process_task_dock_icon()) flush_task_dock();
    if (shown_dock_width != (int)sht_img->scrx || shown_dock_height != (int)sht_img->scry) flush_task_dock();
    if (!__atomic_exchange_n(&task_dock_dirty, false, __ATOMIC_ACQ_REL)) return;
    if (mutex_lock_recoverable(&task_dock_render_lock) < 0) return;
    uint64_t generation = __atomic_load_n(&task_dock_generation, __ATOMIC_ACQUIRE);
    SHEET_BUFFER bar_color = DOCK_COL;
    bar_color.a = __atomic_load_n(&task_dock_background_alpha, __ATOMIC_ACQUIRE);
    TASK_DOCK_RENDER_ITEM *items = NULL;
    int count = snapshot_task_dock(&items);
    if (count >= 0)
    {
        TaskDockLayout layout = task_dock_layout(sht_img->scrx, sht_img->scry, count, task_dock_index_bx);
        TaskDockPanel panel = task_dock_panel(layout, sht_img->scrx, dock_panel_page);
        if (!layout.hidden || !panel.pages) dock_panel_open = false;
        dock_panel_page = panel.page;
        erase_task_dock_panel();
        if (painted_dock_overflow.width > 0) paint_task_dock_item(NULL, painted_dock_overflow, bar_color);
        painted_dock_overflow = {};
        int slots = layout.visible;
        int clear_slots = painted_dock_slots > slots ? painted_dock_slots : slots;
        for (int index = 0; index < clear_slots; ++index)
        {
            TaskDockRect rect = {task_dock_index_bx + TASK_DOCK_STEP * index, layout.top, 64, TASK_DOCK_HEIGHT};
            paint_task_dock_item(index < slots ? &items[index] : NULL, rect, bar_color);
        }
        painted_dock_slots = slots;
        if (layout.hidden)
        {
            TASK_DOCK_RENDER_ITEM folded = {};
            for (int index = layout.visible; index < count; ++index)
                folded.in_focus = folded.in_focus || items[index].in_focus;
            paint_task_dock_item(&folded, layout.overflow, bar_color, true);
            painted_dock_overflow = layout.overflow;
        }
        bool painted = !dock_panel_open || paint_task_dock_panel(panel, items);
        if (painted && __atomic_load_n(&task_dock_generation, __ATOMIC_ACQUIRE) == generation)
        {
            // Hit testing needs identities only. Do not pin decoded images for
            // closed windows while a fullscreen application suspends painting.
            for (int index = 0; index < count; ++index)
            {
                release_task_dock_icon(items[index].icon);
                items[index].icon = 0;
            }
            release_task_dock_snapshot(shown_dock_items, shown_dock_count);
            shown_dock_items = items;
            shown_dock_count = count;
            shown_dock_layout = layout;
            shown_dock_panel = dock_panel_open ? panel : TaskDockPanel{};
            shown_dock_width = sht_img->scrx;
            shown_dock_height = sht_img->scry;
            items = NULL;
        }
        else
        {
            __atomic_store_n(&task_dock_dirty, true, __ATOMIC_RELEASE);
            // Partial/stale painting must never activate an icon from the old
            // layout. The next successful render publishes matching hit data.
            release_task_dock_snapshot(shown_dock_items, shown_dock_count);
            shown_dock_items = NULL;
            shown_dock_count = 0;
            shown_dock_layout = {};
            shown_dock_panel = {};
        }
    }
    else __atomic_store_n(&task_dock_dirty, true, __ATOMIC_RELEASE);
    if (items) release_task_dock_snapshot(items, count);
    mutex_unlock(&task_dock_render_lock);
}

bool task_dock_pointer(int x, int y, unsigned button, bool pressed, WINDOWLSP *menu_target)
{
    if (menu_target) *menu_target = NULL;
    if (button < 1 || button > 2 || !sht_img || have_full_screen_app || user_dock_owns_dock_sheet) return false;
    service_task_dock();
    if (mutex_lock_recoverable(&task_dock_render_lock) < 0) return false;
    TaskDockHit hit = task_dock_hit(shown_dock_layout, shown_dock_panel, dock_panel_open, x, y,
                                   task_dock_index_bx);
    uint64_t id = hit.type == TaskDockHitType::Icon && hit.index < shown_dock_count ?
                      shown_dock_items[hit.index].dock_id : 0;
    TASK_DOCK_POINTER_CAPTURE &capture = dock_pointer_capture[button - 1];
    if (pressed)
    {
        bool consumed = hit.type != TaskDockHitType::None || dock_panel_open;
        capture = {consumed, hit.type, id};
        if (dock_panel_open && hit.type == TaskDockHitType::None) close_task_dock_panel();
        mutex_unlock(&task_dock_render_lock);
        return consumed;
    }
    TASK_DOCK_POINTER_CAPTURE saved = capture;
    capture = {};
    if (!saved.active)
    {
        mutex_unlock(&task_dock_render_lock);
        return false;
    }
    WINDOWLSP target = NULL;
    if (saved.type == hit.type && saved.dock_id == id)
    {
        if (hit.type == TaskDockHitType::Icon && id)
        {
            // The caller holds the window lifetime guard. Resolve the retained
            // dock identity under the metadata lock, then act after unlocking.
            spin_lock(&task_dock_lock);
            for (TDB_t item = first_dock_block; item; item = item->next)
                if (item->dock_id == id) { target = item->windowls; break; }
            spin_unlock(&task_dock_lock);
            if (dock_panel_open) close_task_dock_panel();
        }
        else if (button == 1 && hit.type == TaskDockHitType::Overflow)
        {
            if (dock_panel_open) close_task_dock_panel();
            else { dock_panel_open = true; dock_panel_page = 0; flush_task_dock(); }
        }
        else if (button == 1 && hit.type == TaskDockHitType::PreviousPage && dock_panel_page > 0)
        {
            --dock_panel_page;
            flush_task_dock();
        }
        else if (button == 1 && hit.type == TaskDockHitType::NextPage &&
                 dock_panel_page + 1 < shown_dock_panel.pages)
        {
            ++dock_panel_page;
            flush_task_dock();
        }
    }
    mutex_unlock(&task_dock_render_lock);
    if (target && window_contains(xwmii, target))
    {
        if (button == 1) restore_and_focus_window(xwmii, sht_img, target);
        else if (menu_target) *menu_target = target;
    }
    return true;
}

bool task_dock_scroll(int x, int y, int delta)
{
    if (!delta || !sht_img || have_full_screen_app || user_dock_owns_dock_sheet) return false;
    service_task_dock();
    if (mutex_lock_recoverable(&task_dock_render_lock) < 0) return false;
    bool consumed = dock_panel_open && shown_dock_panel.rect.contains(x, y);
    if (consumed)
    {
        int page = dock_panel_page + (delta > 0 ? -1 : 1);
        if (page >= 0 && page < shown_dock_panel.pages)
        {
            dock_panel_page = page;
            flush_task_dock();
        }
    }
    mutex_unlock(&task_dock_render_lock);
    return consumed;
}

void reset_task_dock_pointer()
{
    if (mutex_lock_recoverable(&task_dock_render_lock) < 0) return;
    dock_pointer_capture[0] = {};
    dock_pointer_capture[1] = {};
    if (dock_panel_open) close_task_dock_panel();
    mutex_unlock(&task_dock_render_lock);
}

void abort_task_dock_render_for_process(pcb_t process)
{
    if (process && mutex_abort_for_process(&task_dock_render_lock, process)) flush_task_dock();
}

TDB_t prepare_task_dock_entry()
{
    TDB_t item = (TDB_t)calloc(1, sizeof(TASK_DOCK_BLOCK));
    if (!item) return NULL;
    strcpy(item->path, "/system/resources/icon/unknowexe.png");
    item->icon = prepare_task_dock_icon(item->path);
    item->mcount = 1;
    return item;
}

void register_task_dock(WINDOWLSP window, TDB_t item)
{
    if (!item) return;
    if (user_dock_owns_dock_sheet || !window)
    {
        release_task_dock_icon(item->icon);
        free(item);
        return;
    }
    item->windowls = window;
    spin_lock(&task_dock_lock);
    item->dock_id = ++task_dock_sequence;
    TDB_t tail = first_dock_block;
    while (tail->next) tail = tail->next;
    tail->next = item;
    spin_unlock(&task_dock_lock);
    flush_task_dock();
}

void unregister_task_dock(WINDOWLSP window)
{
    if (user_dock_owns_dock_sheet || !window) return;
    TDB_t removed = NULL;
    spin_lock(&task_dock_lock);
    TDB_t previous = first_dock_block;
    for (TDB_t item = previous->next; item; item = item->next)
    {
        if (item->windowls == window)
        {
            previous->next = item->next;
            removed = item;
            break;
        }
        previous = item;
    }
    spin_unlock(&task_dock_lock);
    if (removed)
    {
        release_task_dock_icon(removed->icon);
        free(removed);
    }
    flush_task_dock();
}

void focus_window_dock(WINDOWLSP window)
{
    if (user_dock_owns_dock_sheet) return;
    spin_lock(&task_dock_lock);
    for (TDB_t item = first_dock_block; item; item = item->next)
        item->in_focus = window && item->windowls == window;
    spin_unlock(&task_dock_lock);
    flush_task_dock();
}

void change_task_dock_icon(WINDOWLSP window, const char *path, TaskDockIcon icon)
{
    if (user_dock_owns_dock_sheet || !window)
    {
        release_task_dock_icon(icon);
        return;
    }
    TaskDockIcon retired = 0;
    bool found = false;
    spin_lock(&task_dock_lock);
    for (TDB_t item = first_dock_block; item; item = item->next)
        if (item->windowls == window)
        {
            retired = item->icon;
            item->icon = icon;
            item->in_focus = false;
            item->path[0] = '\0';
            if (path) strncpy(item->path, path, sizeof(item->path) - 1);
            found = true;
            break;
        }
    spin_unlock(&task_dock_lock);
    release_task_dock_icon(found ? retired : icon);
    flush_task_dock();
}

void save_window_xy(WINDOWLSP window)
{
    if (user_dock_owns_dock_sheet || !window) return;
    spin_lock(&task_dock_lock);
    for (TDB_t item = first_dock_block; item; item = item->next)
        if (item->windowls == window)
        {
            item->bmx = window->w_sheet->bx;
            item->bmy = window->w_sheet->by;
            item->in_focus = false;
            item->min_mode = true;
            break;
        }
    spin_unlock(&task_dock_lock);
    flush_task_dock();
}

TDB_t find_dock_icon(int index)
{
    TDB_t front_p = first_dock_block;
    for (int i = 0; i < index + 1; i++)
    {
        if (front_p->next == NULL) { return NULL; }
        front_p = front_p->next;
    }

    return front_p;
}

void draw_app_message_box(char *title, char *text)
{
    if (user_dock_owns_dock_sheet) return;
    if (have_full_screen_app) return;

    int scdx = fbc_addr->horizontal_resolution * 13 / 16 - 1;
    draw_rect(sht_img, dock_ct_sheet, scdx - 300, 28, scdx, 128, DOCK_COL);

    text_draw_in_rect(dock_ct_sheet, title, BLACK, scdx - 292, 32, 284, 30, 16);
    text_draw_in_rect(dock_ct_sheet, text, BLACK, scdx - 292, 66, 284, 24, 10);
    refresh_part_sheet(sht_img, scdx - 300, 28, scdx, 128);

    delay_s_hp(5);

    draw_rect(sht_img, dock_ct_sheet, scdx - 300, 28, scdx, 128, {0, 0, 0, 0});
    refresh_part_sheet(sht_img, scdx - 300, 28, scdx, 128);
}

bool logo_menu_just_born = false;
bool logo_menu_is_open = false;

void draw_logo_menu()
{
    if (user_dock_owns_dock_sheet) return;
    if (have_full_screen_app) return;
    int x1 = sht_img->scrx * 0.1875;
    draw_rect(sht_img, dock_ct_sheet, x1, 28, x1 + 99, 93, DOCK_COL);
    int language = ui_language_snapshot();
    text_draw_in_rect(dock_ct_sheet, xj380_translate(language, "system_ui.reboot", NULL), {0, 0, 0, 255}, x1 + 8, 28, 84, 22, 10);
    text_draw_in_rect(dock_ct_sheet, xj380_translate(language, "system_ui.shutdown", NULL), {0, 0, 0, 255}, x1 + 8, 50, 84, 22, 10);
    text_draw_in_rect(dock_ct_sheet, xj380_translate(language, "system_ui.refresh", NULL), {0, 0, 0, 255}, x1 + 8, 72, 84, 22, 10);
    refresh_part_sheet(sht_img, x1, 28, x1 + 100, 94);
    logo_menu_just_born = true;
    logo_menu_is_open = true;
}

void delete_logo_menu()
{
    if (user_dock_owns_dock_sheet) return;
    if (have_full_screen_app) { return; }
    if (logo_menu_just_born)
    {
        logo_menu_just_born = false;
        return;
    }

    int x1 = sht_img->scrx * 0.1875;
    draw_rect(sht_img, dock_ct_sheet, x1, 28, x1 + 99, 93, {0, 0, 0, 0});
    refresh_part_sheet(sht_img, x1, 28, x1 + 100, 94);
    logo_menu_is_open = false;
}
