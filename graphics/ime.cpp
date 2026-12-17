#include <global_color.h>
#include <graphics/components/text_input_box.h>
#include <graphics/components/dropdown.h>
#include <graphics/ime.h>
#include <input_method.h>
#include <ime_utf8.h>
#include <proto.hpp>
#include <ps2/keyboard.h>
#include <ps2/mouse.h>
#include <syscall/pxapi.h>
#include <syscall/xapi_user.h>
#include <ttf.h>
#include <graphics/text_layout.h>
#include <clipboard.h>
#include <graphics/clipboard.h>

extern mouse_dec ms_dec;
static XImeUiV2  displayed_ui;
static uint64_t  displayed_revision;
static bool      candidate_pressed;
static int       panel_x, panel_y, panel_width, panel_height;
static int backing_width, layout_size;
static const int PANEL_HEIGHT = 88, CANDIDATE_TOP = 29, CANDIDATE_HEIGHT = 28, ARROWS_WIDTH = 58;
static uint32_t pressed_kind;
static uint64_t pressed_value, pressed_revision, pressed_context;
static uint64_t layout_revision;
static ImeModeNotice displayed_notice;
static bool notice_visible;
static int candidate_left[XIME_MAX_CANDIDATES], candidate_right[XIME_MAX_CANDIDATES];

static WINDOWLS *current_window()
{
    return sht_found_win(xwmii, sht_img, ms_dec.sht_now);
}

static void synchronize_focus()
{
    ImeFocus  value  = {};
    WINDOWLS *window = current_window();
    if (window && window->w_task && window->w_task->parent_group)
    {
        value.pid      = window->w_task->parent_group->pid;
        value.tid      = window->w_task->tid;
        value.window   = window->ime_user_handle;
        value.callback = (uint64_t)window->WinMPf;
        value.control  = window->ime_control;
        value.flags    = window->ime_context_flags;
        const bool framed = window_has_server_frame(window);
        int x = window->ime_caret_x + (framed ? 12 : 0), y = window->ime_caret_y + (framed ? 27 : 0);
        uint64_t control = text_input_box_ime_context(window->w_sheet, &x, &y);
        if (control)
        {
            value.control = control;
            value.flags   = XIME_CONTEXT_ENABLED | (window->ime_context_flags & XIME_CONTEXT_PASSWORD);
            uint32_t text_flags = text_input_box_context_flags(window->w_sheet);
            if (text_flags & XTEXT_PASSWORD) value.flags |= XIME_CONTEXT_PASSWORD;
            if (text_flags & XTEXT_READ_ONLY) value.flags &= ~XIME_CONTEXT_ENABLED;
        }
        if (!user_session_is_ready() || window->type == XWIN_LOGIN) value.flags = 0;
        value.x = window->w_sheet->bx + x;
        value.y = window->w_sheet->by + y;
    }
    ime_set_focus(&value);
}

void graphics_ime_text(uint64_t type, uint64_t value, uint64_t callback, tcb_t task)
{
    if (type != MSG_CHAR && type != MSG_KEYDOWN) return;
    WINDOWLS *window = current_window();
    if (window && !window->wayland_input && window->w_task == task && (uint64_t)window->WinMPf == callback)
        process_text_input_box_key_event(window->w_sheet, type, value);
}

uint64_t graphics_ime_set_context(uint64_t address)
{
    XImeContext context = {};
    if (!copy_from_user_pagedir(xapi_current_pagedir(), &context, (void *)address, sizeof(context)))
        return (uint64_t)-EFAULT;
    if (context.size != sizeof(context) || context.version != XIME_ABI_VERSION || context.reserved ||
        (context.flags & ~(XIME_CONTEXT_ENABLED | XIME_CONTEXT_PASSWORD)))
        return (uint64_t)-EINVAL;
    tcb_t caller = get_current_task();
    if (!caller || !caller->parent_group) return (uint64_t)-ESRCH;
    window_lifetime_lock();
    int result = -ENOENT;
    for (WINDOWLS *window = xwmii->start; window; window = window->next)
    {
        if (window->ime_user_handle != context.window) continue;
        result = -EPERM;
        if (window->w_task && window->w_task->parent_group == caller->parent_group)
        {
            window->ime_context_flags = context.flags;
            window->ime_control       = context.control;
            window->ime_caret_x       = context.caret_x < 0 ? 0 : context.caret_x > 16384 ? 16384 : context.caret_x;
            window->ime_caret_y       = context.caret_y < 0 ? 0 : context.caret_y > 16384 ? 16384 : context.caret_y;
            synchronize_focus();
            result = 0;
        }
        break;
    }
    window_lifetime_unlock();
    return (uint64_t)result;
}

void graphics_ime_initialize()
{
    backing_width = sht_img->scrx < 1016 ? (int)sht_img->scrx : 1016;
    panel_width = backing_width;
    panel_height = PANEL_HEIGHT;
    layout_size = (backing_width - ARROWS_WIDTH - 20) / 72;
    if (layout_size < 1) layout_size = 1;
    if (layout_size > (int)XIME_MAX_CANDIDATES) layout_size = XIME_MAX_CANDIDATES;
    create_sheet(sht_img, 0, 0, backing_width, panel_height, FixedSheetType, 32765, &ime_ct_sheet_img);
    if (ime_ct_sheet_img) memset(ime_ct_sheet_img->buffer, 0, backing_width * panel_height * sizeof(SHEET_BUFFER));
    ime_set_text_sink(graphics_ime_text);
}

// Clip only the label. The engine retains the original candidate for commit.
static void fit_label(char *out, size_t capacity, const char *text, int pixels)
{
    uint16_t positions[XIME_COMMIT_BYTES];
    size_t count = 0, used = 0;
    positions[count++] = 0;
    while (text[used] && used + 4 < capacity && count < XIME_COMMIT_BYTES)
    {
        size_t n = ime_utf8_scalar_bytes(text + used, 4);
        if (!n) break;
        used += n;
        positions[count++] = (uint16_t)used;
    }
    memcpy(out, text, used);
    out[used] = 0;
    if (pixels <= 0) { out[0] = 0; return; }
    if (text_advance(out, 10) <= pixels) return;
    size_t low = 0, high = count;
    while (low + 1 < high)
    {
        size_t middle = (low + high) / 2;
        size_t bytes = positions[middle];
        memcpy(out, text, bytes);
        memcpy(out + bytes, "...", 4);
        if (text_advance(out, 10) <= pixels) low = middle;
        else high = middle;
    }
    used = positions[low];
    memcpy(out, text, used);
    memcpy(out + used, "...", 4);
    if (text_advance(out, 10) > pixels) out[0] = 0;
}

static void rounded_box(int left, int top, int width, int height, int radius, const SHEET_BUFFER &color)
{
    for (int row = 0; row < height; ++row)
    {
        int distance = row < radius ? 2 * (radius - row) - 1 :
                       row >= height - radius ? 2 * (row - (height - radius)) + 1 : 0;
        int inset = 0;
        while (inset < radius && (2 * (radius - inset) - 1) * (2 * (radius - inset) - 1) +
                                distance * distance > 4 * radius * radius)
            ++inset;
        draw_rect(sht_img, ime_ct_sheet_img, left + inset, top + row, left + width - inset - 1, top + row, color);
    }
}

static void render_mode_bubble(uint32_t mode)
{
    // An opaque white capsule, exactly 24 px tall with a 12 px radius.
    // The transparent backing sheet adds no shadow, border or pointer.
    rounded_box(0, 0, panel_width, 24, 12, SHEET_BUFFER WHITE);
    char label[8];
    strcpy(label, mode == XIME_MODE_CHINESE ? "中" : "ABC");
    text_draw_in_rect(ime_ct_sheet_img, label, BLACK, 0, 0, panel_width, 24, 8, false, true);
}

static void render_panel()
{
    if (!ime_ct_sheet_img) return;
    XImeUiV2 next = displayed_ui;
    int x = panel_x, y = panel_y;
    bool changed = ime_snapshot_ui_v2(&next, &x, &y, &displayed_revision);
    ImeModeNotice notice = {};
    bool show_notice = ime_snapshot_mode_notice(&notice) && !next.visible;
    if (!changed && show_notice == notice_visible &&
        (!show_notice || (notice.revision == displayed_notice.revision &&
                          notice.x == displayed_notice.x && notice.y == displayed_notice.y))) return;
    notice_visible = show_notice;
    displayed_notice = notice;
    int old_x = panel_x, old_y = panel_y;
    displayed_ui = next;
    memset(ime_ct_sheet_img->buffer, 0, backing_width * panel_height * sizeof(SHEET_BUFFER));
    unsigned visible = next.count < (unsigned)layout_size ? next.count : (unsigned)layout_size;
    int wanted = 24 + ARROWS_WIDTH;
    for (unsigned i = 0; i < visible; ++i)
    {
        int width = text_advance(next.candidates[i], 10) + 28;
        if (width < 72) width = 72;
        if (width > 190) width = 190;
        wanted += width;
    }
    if (wanted < 440) wanted = 440;
    panel_width = wanted < backing_width ? wanted : backing_width;
    if (show_notice)
    {
        int width = text_advance(notice.mode == XIME_MODE_CHINESE ? (char *)"中" : (char *)"ABC", 8) + 16;
        if (width < 32) width = 32;
        panel_width = width < backing_width ? width : backing_width;
        x = notice.x;
        y = notice.y + 2;
    }
    int visible_height = show_notice ? 24 : panel_height;
    if (x + panel_width > (int)sht_img->scrx) x = (int)sht_img->scrx - panel_width;
    bool above = y + visible_height > (int)sht_img->scry;
    if (above) y -= visible_height + 30;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    panel_x = x;
    panel_y = y;
    setBX(sht_img, ime_ct_sheet_img, x);
    setBY(sht_img, ime_ct_sheet_img, y);
    if (show_notice)
        render_mode_bubble(notice.mode);
    else if (next.visible)
    {
        draw_rect(sht_img, ime_ct_sheet_img, 0, 0, panel_width - 1, panel_height - 1, WHITE);
        draw_line(sht_img, ime_ct_sheet_img, 0, 0, panel_width - 1, 0, WIN_BLUE);
        char text[XIME_COMMIT_BYTES + 8];
        fit_label(text, sizeof(text), next.preedit, panel_width - 20);
        text_draw_in_rect(ime_ct_sheet_img, text, BLACK, 10, 2, panel_width - 20, 25, 10);
        int available = panel_width - ARROWS_WIDTH - 20;
        for (uint32_t i = 0; i < visible; ++i)
        {
            int left = 10 + available * (int)i / (int)visible;
            int right = 10 + available * (int)(i + 1) / (int)visible;
            candidate_left[i] = left;
            candidate_right[i] = right;
            if (i == next.selected)
                draw_rect(sht_img, ime_ct_sheet_img, left, CANDIDATE_TOP, right - 2,
                          CANDIDATE_TOP + CANDIDATE_HEIGHT - 2, GRAY);
            char label[XIME_LABEL_BYTES + 8];
            sprintf(label, "%u.%s", i + 1, next.candidates[i]);
            fit_label(text, sizeof(text), label, right - left - 8);
            text_draw_in_rect(ime_ct_sheet_img, text, BLACK, left + 3, CANDIDATE_TOP,
                              right - left - 8, CANDIDATE_HEIGHT - 2, 10);
        }
        int arrow_x = panel_width - ARROWS_WIDTH;
        char previous[] = "<", following[] = ">";
        text_draw_in_rect(ime_ct_sheet_img, previous,
                          next.flags & XIME_UI_PREVIOUS ? SHEET_BUFFER BLACK : SHEET_BUFFER GRAY,
                          arrow_x, CANDIDATE_TOP, 28, CANDIDATE_HEIGHT - 2, 10, false, true);
        text_draw_in_rect(ime_ct_sheet_img, following,
                          next.flags & XIME_UI_NEXT ? SHEET_BUFFER BLACK : SHEET_BUFFER GRAY,
                          arrow_x + 28, CANDIDATE_TOP, 28, CANDIDATE_HEIGHT - 2, 10, false, true);
        fit_label(text, sizeof(text), next.preview, panel_width - 20);
        text_draw_in_rect(ime_ct_sheet_img, text, WIN_BLUE, 10, 59, panel_width - 20, 26, 10);
        if (next.version == XIME_ABI_V2 && next.page_size != (uint32_t)layout_size &&
            next.revision != layout_revision)
        {
            layout_revision = next.revision;
            ime_ui_action(XIME_EVENT_LAYOUT, layout_size, next.revision, next.context);
        }
    }
    refresh_part_sheet(sht_img, old_x, old_y, old_x + backing_width, old_y + panel_height);
    refresh_part_sheet(sht_img, x, y, x + backing_width, y + panel_height);
}

bool graphics_ime_hit(int x, int y)
{
    return displayed_ui.visible && x >= panel_x && x < panel_x + panel_width &&
           y >= panel_y && y < panel_y + panel_height;
}

static bool pointer_action(int x, int y, uint32_t *kind, uint64_t *value)
{
    if (!graphics_ime_hit(x, y)) return false;
    x -= panel_x;
    y -= panel_y;
    if (y < CANDIDATE_TOP || y >= CANDIDATE_TOP + CANDIDATE_HEIGHT) return false;
    if (x >= panel_width - ARROWS_WIDTH)
    {
        *kind = XIME_EVENT_PAGE;
        *value = x < panel_width - ARROWS_WIDTH + 28 ? 0 : 1;
        return displayed_ui.flags & (*value ? XIME_UI_NEXT : XIME_UI_PREVIOUS);
    }
    for (uint32_t i = 0; i < displayed_ui.count && i < (uint32_t)layout_size; ++i)
    {
        if (x >= candidate_left[i] && x < candidate_right[i])
        {
            *kind = XIME_EVENT_CANDIDATE;
            *value = i;
            return true;
        }
    }
    return false;
}

bool graphics_ime_pointer(int x, int y, bool pressed)
{
    if (pressed)
    {
        candidate_pressed = graphics_ime_hit(x, y);
        pressed_kind = 0;
        pointer_action(x, y, &pressed_kind, &pressed_value);
        pressed_revision = displayed_ui.revision;
        pressed_context = displayed_ui.context;
        return candidate_pressed;
    }
    if (!candidate_pressed) return false;
    candidate_pressed = false;
    uint32_t kind = 0;
    uint64_t value = 0;
    if (pointer_action(x, y, &kind, &value) && kind == pressed_kind && value == pressed_value &&
        displayed_ui.revision == pressed_revision && displayed_ui.context == pressed_context)
        ime_ui_action(kind, value, pressed_revision, pressed_context);
    return true;
}

static void deliver_ready()
{
    ImeDelivery delivery;
    ImeKeyDelivery key;
    while (ime_take_key_delivery(&delivery, &key))
    {
        WINDOWLS *window = current_window();
        if (!window || !window->w_task || !window->w_task->parent_group) break;
        if (window->ime_user_handle != delivery.target.window ||
            window->w_task->parent_group->pid != delivery.target.pid || window->w_task->tid != delivery.target.tid ||
            (uint64_t)window->WinMPf != delivery.target.callback)
        {
            synchronize_focus();
            continue;
        }
        // This worker holds the existing window lifetime gate through focus
        // validation and message publication; a close cannot free its target.
        if (!window->wayland_input)
            do_message_unfiltered(delivery.message, 0, delivery.value, window->WinMPf, window->w_task);
        else if (window->ime_control == delivery.target.control &&
                 (window->ime_context_flags & (XIME_CONTEXT_ENABLED | XIME_CONTEXT_PASSWORD)) == XIME_CONTEXT_ENABLED)
        {
            // Only explicit engine commits are text. Tag them with the
            // focused field so a delayed callback cannot type into its successor.
            if (key.committed)
                do_message_unfiltered(MSG_CHAR, delivery.target.control, delivery.value, window->WinMPf, window->w_task);
            else if (key.evdev_key)
            {
                do_message_unfiltered(MSG_WAYLAND_KEYDOWN, key.evdev_key, key.modifiers, window->WinMPf, window->w_task);
                if (key.released)
                    do_message_unfiltered(MSG_WAYLAND_KEYUP, key.evdev_key, key.release_modifiers,
                                          window->WinMPf, window->w_task);
            }
        }
    }
}

// Called under the input worker's window lifetime gate, after focus retargeting.
// Non-text surfaces, password fields and evdev-only keys retain the raw path.
bool graphics_ime_filter_wayland_key(WINDOWLS *window, const ImeRawKey &event)
{
    if (!event.value || !window->ime_control ||
        (window->ime_context_flags & (XIME_CONTEXT_ENABLED | XIME_CONTEXT_PASSWORD)) != XIME_CONTEXT_ENABLED)
        return false;
    synchronize_focus();
    deliver_ready();
    uint64_t character = event.value;
    if (character == KEY_ENTER) character = '\n';
    if (character == KEY_BACKSPACE) character = '\b';
    bool filtered = ime_filter_wayland_key(event.type, event.value, character, event.evdev_key, event.modifiers,
                                           (uint64_t)window->WinMPf, window->w_task);
    deliver_ready();
    return filtered;
}

void graphics_ime_poll()
{
    if (!sht_img || !xwmii) return;
    clipboard_expire();
    ime_service();
    // The next poll re-reads current focus and pending deliveries. Waiting here
    // would stall pointer servicing even when no IME UI work is due.
    if (!window_lifetime_try_lock()) return;
    dropdown_check_focus(ms_dec.sht_now);
    synchronize_focus();
    deliver_ready();
    render_panel();
    window_lifetime_unlock();
}

// The graphics worker calls this once per ordered raw key, after earlier
// pointer reports have established their window and control focus.
void graphics_ime_dispatch_key(const ImeRawKey &event)
{
    if (!sht_img || !xwmii) return;
    window_lifetime_lock();
    dropdown_check_focus(ms_dec.sht_now);
    if (dropdown_key(event.type, event.value))
    {
        window_lifetime_unlock();
        return;
    }
    synchronize_focus();
    deliver_ready();
    WINDOWLS *window = current_window();
    if (window && window->w_task && event.sheet == (uint64_t)window->w_sheet)
    {
        ime_set_modifiers(event.modifiers);
        if (!graphics_clipboard_key(window, event))
        {
            do_message(event.type, 0, event.value, window->WinMPf, window->w_task);
            deliver_ready();
            if (event.type == MSG_KEYDOWN)
            {
                uint64_t value = event.value;
                uint64_t type = value >= ' ' && value < 128 ? MSG_CHAR : MSG_SPCHAR;
                if (value == KEY_ENTER) value = '\n';
                if (value == KEY_BACKSPACE) value = '\b';
                do_message(type, 0, value, window->WinMPf, window->w_task);
            }
            deliver_ready();
        }
    }
    window_lifetime_unlock();
}
