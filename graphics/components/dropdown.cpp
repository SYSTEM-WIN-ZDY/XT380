#include <graphics/components/dropdown.h>
#include <graphics/window/paint.h>
#include <graphics/text_layout.h>
#include <krlibc.h>
#include <ps2/keyboard.h>
#include <syscall/pxapi.h>

static const int DROPDOWN_HEIGHT = 24;
static const int DROPDOWN_ROW = 28;
static dropdown_regt *first_dropdown;
static dropdown_regt *active_dropdown;
static SHEET *dropdown_popup;
static int popup_first, popup_rows, popup_hover = -1, popup_pressed = -1;
static unsigned captured_buttons;
static bool input_active;
static bool swallowed_keys[256];

bool dropdown_intercepts_input()
{
    // Only a readiness hint crosses the lifetime gate. Callers must still
    // acquire that gate before looking at popup/control pointers.
    return __atomic_load_n(&input_active, __ATOMIC_ACQUIRE);
}

static void publish_input_state()
{
    __atomic_store_n(&input_active, dropdown_popup != NULL || captured_buttons != 0, __ATOMIC_RELEASE);
}

bool dropdown_valid_options(const XPaintControl &item)
{
    if (item.extent < 1 || item.extent > (int)XPAINT_DROPDOWN_MAX_ITEMS ||
        item.value < -1 || item.value >= item.extent) return false;
    bool terminated = false;
    for (unsigned i = 0; i < sizeof(item.text); ++i) if (!item.text[i]) { terminated = true; break; }
    if (!terminated) return false;
    int count = 1;
    bool empty = true;
    for (const char *p = item.text; *p; ++p)
    {
        if (*p == '\r') return false;
        if (*p == '\n')
        {
            if (empty) return false;
            ++count;
            empty = true;
        }
        else empty = false;
    }
    return !empty && count == item.extent;
}

static void option_label(const dropdown_regt *item, int index, char *label)
{
    label[0] = '\0';
    if (index < 0 || index >= item->count) return;
    const char *start = item->labels;
    for (int i = 0; i < index; ++i) start = strchr(start, '\n') + 1;
    const char *end = strchr(start, '\n');
    size_t length = end ? (size_t)(end - start) : strlen(start);
    memcpy(label, start, length);
    label[length] = '\0';
}

bool draw_paint_dropdown(SHEET *target, const dropdown_regt *item)
{
    const int x = item->x, y = item->y, width = item->width;
    draw_rect(sht_img, target, x, y, x + width - 1, y + DROPDOWN_HEIGHT - 1, {95, 116, 140, 255});
    draw_rect(sht_img, target, x + 1, y + 1, x + width - 2, y + DROPDOWN_HEIGHT - 2, {244, 247, 251, 255});
    for (int row = 0; row < 4; ++row)
        draw_line(sht_img, target, x + width - 18 + row, y + 10 + row,
                  x + width - 12 - row, y + 10 + row, {34, 47, 62, 255});
    char label[256];
    option_label(item, item->selected, label);
    return text_draw_in_rect(target, label, {20, 30, 42, 255}, x + 7, y, width - 34, DROPDOWN_HEIGHT, 10);
}

static void close_popup(bool notify)
{
    dropdown_regt *item = active_dropdown;
    active_dropdown = NULL;
    if (dropdown_popup)
    {
        int x = dropdown_popup->bx, y = dropdown_popup->by;
        int width = dropdown_popup->width, height = dropdown_popup->height;
        delete_sheet(sht_img, dropdown_popup);
        dropdown_popup = NULL;
        refresh_part_sheet(sht_img, x, y, x + width, y + height);
    }
    popup_hover = popup_pressed = -1;
    publish_input_state();
    if (notify && item)
    {
        WINDOWLS *window = sht_found_win(xwmii, sht_img, item->sheet);
        if (window) do_message(MSG_CRL, item->key, (uint64_t)(int64_t)item->selected, window->WinMPf, window->w_task);
    }
}

void dropdown_check_focus(SHEET *focused)
{
    // Global shortcuts and programmatic activation can change windows without
    // an outside pointer click. Never keep capturing another window's keys.
    if (active_dropdown && focused && focused != active_dropdown->sheet && focused != dropdown_popup)
        close_popup(true);
}

static void paint_popup(SHEET *target)
{
    draw_rect(sht_img, target, 0, 0, target->width - 1, target->height - 1, {95, 116, 140, 255});
    draw_rect(sht_img, target, 1, 1, target->width - 2, target->height - 2, {249, 251, 254, 255});
    for (int row = 0; row < popup_rows; ++row)
    {
        int index = popup_first + row, top = 1 + row * DROPDOWN_ROW;
        if (index == popup_hover)
            draw_rect(sht_img, target, 1, top, target->width - 2, top + DROPDOWN_ROW - 1, {215, 233, 251, 255});
        char label[256];
        option_label(active_dropdown, index, label);
        text_draw_in_rect(target, label, {20, 30, 42, 255}, 24, top, target->width - 32, DROPDOWN_ROW, 10);
        if (index == active_dropdown->selected)
            text_draw_in_rect(target, ">", {35, 90, 155, 255}, 7, top, 14, DROPDOWN_ROW, 10);
    }
}

static void redraw_popup()
{
    if (!dropdown_popup || !active_dropdown) return;
    window_paint_render_control(dropdown_popup, 0, 0, dropdown_popup->width, dropdown_popup->height,
        [](SHEET *target, void *) { paint_popup(target); }, NULL);
    refresh_part_sheet(sht_img, dropdown_popup->bx, dropdown_popup->by,
                       dropdown_popup->bx + dropdown_popup->width, dropdown_popup->by + dropdown_popup->height);
}

static bool open_popup(dropdown_regt *item)
{
    close_popup(false);
    if (!sht_img || sht_img->scrx < 48 || sht_img->scry < DROPDOWN_ROW + 2) return false;
    int width = item->width;
    for (int i = 0; i < item->count; ++i)
    {
        char label[256];
        option_label(item, i, label);
        int measured = text_advance(label, 10) + 36;
        if (measured > width) width = measured;
    }
    if (width > (int)sht_img->scrx) width = sht_img->scrx;
    int x = item->sheet->bx + item->x, y = item->sheet->by + item->y + DROPDOWN_HEIGHT;
    if (x > (int)sht_img->scrx - width) x = (int)sht_img->scrx - width;
    if (x < 0) x = 0;
    int below = (int)sht_img->scry - y;
    int above = item->sheet->by + item->y;
    int available = below >= above ? below : above;
    if (available > (int)sht_img->scry) available = sht_img->scry;
    popup_rows = (available - 2) / DROPDOWN_ROW;
    if (popup_rows < 1) popup_rows = 1;
    if (popup_rows > 8) popup_rows = 8;
    if (popup_rows > item->count) popup_rows = item->count;
    int height = popup_rows * DROPDOWN_ROW + 2;
    if (height > below) y = item->sheet->by + item->y - height;
    if (y < 0) y = 0;
    if (y > (int)sht_img->scry - height) y = (int)sht_img->scry - height;
    SHEET *popup = allocate_sheet(width, height, TopSheetType);
    if (!popup) return false;
    active_dropdown = item;
    popup_hover = item->selected;
    popup_first = item->selected >= popup_rows ? item->selected - popup_rows + 1 : 0;
    popup_pressed = -1;
    paint_popup(popup); // The sheet is private until every row is drawn.
    publish_sheet(sht_img, popup, x, y, 32764, &dropdown_popup);
    publish_input_state();
    refresh_part_sheet(sht_img, x, y, x + width, y + height);
    return true;
}

dropdown_regt *replace_paint_dropdowns(SHEET *sheet, dropdown_regt *replacement)
{
    dropdown_regt *removed = NULL;
    dropdown_regt **link = &first_dropdown;
    while (*link)
    {
        dropdown_regt *item = *link;
        if (item->sheet != sheet) { link = &item->next; continue; }
        *link = item->next;
        if (item == active_dropdown)
        {
            active_dropdown = NULL;
            for (dropdown_regt *next = replacement; next; next = next->next)
                if (next->key == item->key && next->x == item->x && next->y == item->y &&
                    next->width == item->width && next->selected == item->selected &&
                    next->count == item->count && !strcmp(next->labels, item->labels))
                {
                    active_dropdown = next;
                    break;
                }
        }
        item->next = removed;
        removed = item;
    }
    while (replacement)
    {
        dropdown_regt *item = replacement;
        replacement = item->next;
        item->sheet = sheet;
        item->next = first_dropdown;
        first_dropdown = item;
    }
    return removed;
}

void reconcile_dropdown_popup()
{
    if (dropdown_popup && !active_dropdown) close_popup(false);
}

void unregister_dropdowns(SHEET *sheet)
{
    dropdown_regt *removed = replace_paint_dropdowns(sheet, NULL);
    reconcile_dropdown_popup();
    while (removed)
    {
        dropdown_regt *item = removed;
        removed = item->next;
        free(item);
    }
}

bool process_dropdown_click_event(SHEET *sheet, int x, int y)
{
    for (dropdown_regt *item = first_dropdown; item; item = item->next)
        if (item->sheet == sheet && x >= item->x && x < item->x + item->width &&
            y >= item->y && y < item->y + DROPDOWN_HEIGHT)
        {
            if (!open_popup(item))
            {
                WINDOWLS *window = sht_found_win(xwmii, sht_img, sheet);
                if (window) do_message(MSG_CRL, item->key, (uint64_t)(int64_t)item->selected,
                                       window->WinMPf, window->w_task);
            }
            return true;
        }
    return false;
}

static int popup_hit(int x, int y)
{
    if (!dropdown_popup || x <= dropdown_popup->bx || x >= dropdown_popup->bx + (int)dropdown_popup->width - 1 ||
        y <= dropdown_popup->by || y >= dropdown_popup->by + (int)dropdown_popup->height - 1) return -1;
    return popup_first + (y - dropdown_popup->by - 1) / DROPDOWN_ROW;
}

bool dropdown_pointer(int x, int y, unsigned down, unsigned up, unsigned buttons)
{
    bool consumed = dropdown_popup || captured_buttons;
    if (!consumed) return false;
    captured_buttons |= down;
    if (dropdown_popup && active_dropdown)
    {
        int hit = popup_hit(x, y);
        if (down & 1) popup_pressed = hit;
        if (up)
        {
            dropdown_regt *item = active_dropdown;
            if ((up & 1) && popup_pressed >= 0 && popup_pressed == hit)
            {
                item->selected = hit;
                window_paint_note_control_change(item->sheet);
                dropdown_regt local = *item;
                local.x = local.y = 0;
                window_paint_render_control(item->sheet, item->x, item->y, item->width, DROPDOWN_HEIGHT,
                    [](SHEET *target, void *context) { draw_paint_dropdown(target, (dropdown_regt *)context); }, &local);
                refresh_part_sheet(sht_img, item->sheet->bx + item->x, item->sheet->by + item->y,
                                   item->sheet->bx + item->x + item->width,
                                   item->sheet->by + item->y + DROPDOWN_HEIGHT);
            }
            close_popup(true);
        }
        else if (hit != popup_hover)
        {
            popup_hover = hit;
            redraw_popup();
        }
    }
    captured_buttons &= buttons;
    publish_input_state();
    return true;
}

bool dropdown_scroll(int delta)
{
    if (!dropdown_popup || !active_dropdown) return false;
    int64_t next = (int64_t)popup_first - delta;
    int maximum = active_dropdown->count - popup_rows;
    if (next < 0) next = 0;
    if (next > maximum) next = maximum;
    if (next != popup_first) { popup_first = next; popup_hover = -1; redraw_popup(); }
    return true;
}

bool dropdown_key(uint64_t type, uint64_t key)
{
    if (type == MSG_KEYUP && key < 256 && swallowed_keys[key])
    {
        swallowed_keys[key] = false;
        return true;
    }
    if (!dropdown_popup || !active_dropdown) return key < 256 && swallowed_keys[key];
    if (type != MSG_KEYDOWN) return true;
    if (key < 256) swallowed_keys[key] = true;
    // PS/2 and USB text keys may use ASCII rather than the public special-key
    // constants. Accept both encodings without forwarding a consumed release.
    if (key == KEY_ESC || key == 27 || key == KEY_TAB || key == '\t') close_popup(true);
    else if (key == KEY_ENTER || key == '\n' || key == '\r' || key == KEY_SPACE || key == ' ')
    {
        if (popup_hover >= 0)
        {
            // Reuse pointer completion so native painting and invalidation are identical.
            int x = dropdown_popup->bx + 2;
            int y = dropdown_popup->by + 2 + (popup_hover - popup_first) * DROPDOWN_ROW;
            dropdown_pointer(x, y, 1, 0, 1);
            dropdown_pointer(x, y, 0, 1, 0);
        }
        else close_popup(true);
    }
    else if (key == KEY_UP || key == KEY_DOWN || key == KEY_HOME || key == KEY_END)
    {
        if (key == KEY_HOME) popup_hover = 0;
        else if (key == KEY_END) popup_hover = active_dropdown->count - 1;
        else if (key == KEY_UP) popup_hover = popup_hover <= 0 ? 0 : popup_hover - 1;
        else popup_hover = popup_hover + 1 < active_dropdown->count ? popup_hover + 1 : active_dropdown->count - 1;
        if (popup_hover < popup_first) popup_first = popup_hover;
        if (popup_hover >= popup_first + popup_rows) popup_first = popup_hover - popup_rows + 1;
        redraw_popup();
    }
    return true;
}
