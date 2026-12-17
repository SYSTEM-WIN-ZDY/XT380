#include <ime_utf8.h>
#include <graphics/components/text_input_box.h>
#include <global_color.h>
#include <krlibc.h>
#include <proto.hpp>
#include <syscall/pxapi.h>
#include <ttf.h>
#include <graphics/text_layout.h>
#include <clipboard.h>
#include <errno.h>
#include <xime.h>
#include <graphics/window/paint.h>
#include <graphics/window_gpu.h>

static text_input_box_regt_p first_text_input_box;
static text_input_box_regt_p active_text_input_box;
static uint64_t next_text_input_box_id = 1;
static bool                  dragging_text, suppress_release_click;

static void selection_bounds(text_input_box_regt_p box, size_t *start, size_t *end)
{
    *start = box->anchor < box->cursor ? box->anchor : box->cursor;
    *end   = box->anchor > box->cursor ? box->anchor : box->cursor;
}

static void replace_selection(text_input_box_regt_p box, const char *text, size_t bytes)
{
    size_t start, end;
    selection_bounds(box, &start, &end);
    memmove(box->text + start + bytes, box->text + end, box->length - end + 1);
    if (bytes) memcpy(box->text + start, text, bytes);
    box->length = box->length - (end - start) + bytes;
    box->cursor = box->anchor = start + bytes;
}

static text_input_box_regt_p find_text_input_box_by_id(uint64_t id)
{
    text_input_box_regt_p front_p = first_text_input_box;
    while (front_p != NULL)
    {
        if (front_p->id == id) return front_p;
        front_p = front_p->next;
    }
    return NULL;
}

static size_t next_text_input_box_character(text_input_box_regt_p box, size_t position)
{
    if (position >= box->length) return box->length;
    size_t count = ime_utf8_scalar_bytes(box->text + position, box->length - position);
    return position + (count ? count : 1);
}

static size_t copy_text_input_box_span(text_input_box_regt_p box, size_t start, size_t end, char *text)
{
    size_t used = 0;
    if (box->flags & XTEXT_PASSWORD)
    {
        while (start < end)
        {
            text[used++] = '*';
            start        = next_text_input_box_character(box, start);
        }
    }
    else
    {
        used = end - start;
        memcpy(text, box->text + start, used);
    }
    text[used] = '\0';
    return used;
}

static uint64_t text_input_box_span_width(text_input_box_regt_p box, size_t start, size_t end)
{
    if (start == end) return 0;
    char text[TEXT_INPUT_BOX_MAX + 1];
    copy_text_input_box_span(box, start, end, text);
    return text_advance(text, 10);
}

static int text_input_box_prefix_width(text_input_box_regt_p box, size_t start, size_t end, size_t visible_end)
{
    char text[TEXT_INPUT_BOX_MAX + 1];
    copy_text_input_box_span(box, start, visible_end, text);
    size_t prefix_bytes = end - start;
    if (box->flags & XTEXT_PASSWORD)
    {
        prefix_bytes = 0;
        for (size_t position = start; position < end; position = next_text_input_box_character(box, position))
            ++prefix_bytes;
    }
    // Include the pair adjustment before the next glyph, then round the full
    // pen once. Measuring isolated characters/prefixes loses that context.
    return text_prefix_advance(text, prefix_bytes, 10);
}

static int layout_text_input_box(text_input_box_regt_p box, char *visible_text)
{
    uint16_t positions[TEXT_INPUT_BOX_MAX + 1] = {};
    size_t   count = 0, cursor_index = 0, start_index = 0;
    for (size_t position = 0; position < box->length;)
    {
        position = next_text_input_box_character(box, position);
        positions[++count] = (uint16_t)position;
        if (position == box->cursor) cursor_index = count;
        if (position == box->view_start) start_index = count;
    }
    if (start_index > cursor_index) start_index = cursor_index;

    // Keep the caret visible and clip text only at complete UTF-8 characters.
    uint64_t available = (uint64_t)(box->x2 - box->x1 - 11);
    while (start_index > 0 && text_input_box_span_width(box, positions[start_index - 1], box->length) <= available)
    {
        --start_index;
    }
    size_t   low = start_index, high = cursor_index;
    while (low < high)
    {
        size_t middle = (low + high) / 2;
        if (text_input_box_span_width(box, positions[middle], box->cursor) > available)
            low = middle + 1;
        else
            high = middle;
    }
    box->view_start = positions[low];

    low = cursor_index;
    high = count;
    while (low < high)
    {
        size_t middle = (low + high + 1) / 2;
        if (text_input_box_span_width(box, box->view_start, positions[middle]) > available)
            high = middle - 1;
        else
            low = middle;
    }
    size_t visible_length = positions[low] - box->view_start;
    memcpy(visible_text, box->text + box->view_start, visible_length);
    visible_text[visible_length] = '\0';
    box->cursor_x = box->x1 + 6 + text_input_box_prefix_width(box, box->view_start, box->cursor, positions[low]);
    return box->cursor_x;
}

static void redraw_text_input_box_with_focus(text_input_box_regt_p box, bool refresh, bool focused)
{
    if (box == NULL || box->obj_sheet == NULL) return;

    char visible_text[TEXT_INPUT_BOX_MAX + 1];
    int  cursor_x = layout_text_input_box(box, visible_text);

    XTextMetrics metrics = {};
    text_measure(visible_text, 10, false, &metrics);
    int content_top = box->y1 + 2;
    int content_bottom = box->y2 - 1; // Exclusive; identical to the text clip.
    int baseline = text_baseline_in_rect(metrics, content_top, content_bottom - content_top);
    // The reference positions the baseline; selection and the caret cover the
    // full font extent so selected g/j tails keep their highlight background.
    int line_top = baseline - metrics.ascent;
    int line_bottom = baseline + metrics.descent;
    if (line_top < content_top) line_top = content_top;
    if (line_bottom > content_bottom) line_bottom = content_bottom;
    if (line_bottom <= line_top)
    {
        line_top = content_top;
        line_bottom = content_bottom;
    }
    --line_bottom; // Drawing primitives use an inclusive bottom edge.

    SHEET_BUFFER border = BGRAY;
    if (focused) border = WIN_BLUE;
    draw_rect(sht_img, box->obj_sheet, box->x1, box->y1, box->x2, box->y2, WHITE);
    draw_line(sht_img, box->obj_sheet, box->x1, box->y1, box->x2, box->y1, border);
    draw_line(sht_img, box->obj_sheet, box->x1, box->y2, box->x2, box->y2, border);
    draw_line(sht_img, box->obj_sheet, box->x1, box->y1, box->x1, box->y2, border);
    draw_line(sht_img, box->obj_sheet, box->x2, box->y1, box->x2, box->y2, border);

    if (visible_text[0] != '\0')
    {
        size_t start, end;
        selection_bounds(box, &start, &end);
        size_t visible_end = box->view_start + strlen(visible_text);
        if (start < box->view_start) start = box->view_start;
        if (end > visible_end) end = visible_end;
        if (start < end)
        {
            int left  = box->x1 + 6 + text_input_box_prefix_width(box, box->view_start, start, visible_end);
            int right = box->x1 + 6 + text_input_box_prefix_width(box, box->view_start, end, visible_end);
            draw_rect(sht_img, box->obj_sheet, left, line_top, right - 1, line_bottom, SKY_BLUE);
        }
        if (box->flags & XTEXT_PASSWORD)
        {
            size_t used = 0;
            for (size_t pos = box->view_start; pos < visible_end; pos = next_text_input_box_character(box, pos))
                visible_text[used++] = '*';
            visible_text[used] = '\0';
        }
        text_draw_in_rect(box->obj_sheet, visible_text, BLACK, box->x1 + 6, box->y1 + 2,
                          box->x2 - box->x1 - 11, box->y2 - box->y1 - 3, 10);
    }

    if (focused)
    {
        draw_line(sht_img, box->obj_sheet, cursor_x, line_top, cursor_x, line_bottom, WIN_BLUE);
    }

    if (refresh)
    {
        refresh_part_sheet(sht_img, getBX(sht_img, box->obj_sheet) + box->x1,
                           getBY(sht_img, box->obj_sheet) + box->y1,
                           getBX(sht_img, box->obj_sheet) + box->x2 + 1,
                           getBY(sht_img, box->obj_sheet) + box->y2 + 1);
    }
}

static void redraw_text_input_box(text_input_box_regt_p box, bool refresh)
{
    if (box && refresh) window_paint_note_control_change(box->obj_sheet);
    if (box && window_paint_manages_controls(box->obj_sheet))
    {
        text_input_box_regt local = *box;
        local.x2 -= local.x1;
        local.y2 -= local.y1;
        local.x1 = local.y1 = 0;
        struct DrawContext { text_input_box_regt *box; bool focused; } context = {&local, box == active_text_input_box};
        if (window_paint_render_control(box->obj_sheet, box->x1, box->y1, local.x2 + 1, local.y2 + 1,
            [](SHEET *target, void *value) {
                DrawContext *draw = (DrawContext *)value;
                draw->box->obj_sheet = target;
                redraw_text_input_box_with_focus(draw->box, false, draw->focused);
            }, &context))
        {
            box->view_start = local.view_start;
            box->cursor_x = box->x1 + local.cursor_x;
            if (refresh)
                refresh_part_sheet(sht_img, getBX(sht_img, box->obj_sheet) + box->x1,
                                   getBY(sht_img, box->obj_sheet) + box->y1,
                                   getBX(sht_img, box->obj_sheet) + box->x2 + 1,
                                   getBY(sht_img, box->obj_sheet) + box->y2 + 1);
        }
        return;
    }
    redraw_text_input_box_with_focus(box, refresh, box == active_text_input_box);
}

static uint32_t normalize_text_input_box_width(uint32_t width)
{
    if (width == 0) width = TEXT_INPUT_BOX_DEFAULT_WIDTH;
    if (width < TEXT_INPUT_BOX_MIN_WIDTH) width = TEXT_INPUT_BOX_MIN_WIDTH;
    return width;
}

static void set_text_input_box_text(text_input_box_regt_p box, const char *text)
{
    if (box == NULL) return;
    memset(box->text, 0, sizeof(box->text));
    box->length     = 0;
    box->cursor     = 0;
    box->view_start = 0;
    if (text == NULL) return;

    size_t input_length = strlen(text);
    while (box->length < input_length)
    {
        size_t count = ime_utf8_scalar_bytes(text + box->length, input_length - box->length);
        if (count == 0 || count > TEXT_INPUT_BOX_MAX - box->length) break;
        memcpy(box->text + box->length, text + box->length, count);
        box->length += count;
    }
    box->text[box->length] = '\0';
    box->cursor           = box->length;
    box->anchor            = box->cursor;
}

uint64_t register_text_input_box_components(SHEET *sheet, int x, int y)
{
    return register_text_input_box_components(sheet, x, y, TEXT_INPUT_BOX_DEFAULT_WIDTH);
}

uint64_t register_text_input_box_components(SHEET *sheet, int x, int y, uint32_t width)
{
    return register_text_input_box_components(sheet, x, y, width, NULL);
}

uint64_t register_text_input_box_components(SHEET *sheet, int x, int y, uint32_t width, const char *text)
{
    if (sheet == NULL) return 0;
    window_paint_note_control_change(sheet);

    width = normalize_text_input_box_width(width);

    text_input_box_regt_p new_box = (text_input_box_regt_p)malloc(sizeof(text_input_box_regt));
    if (new_box == NULL) return 0;
    memset(new_box, 0, sizeof(text_input_box_regt));

    new_box->obj_sheet = sheet;
    new_box->x1        = x;
    new_box->y1        = y;
    new_box->x2        = x + (int)width;
    new_box->y2        = y + TEXT_INPUT_BOX_HEIGHT;
    new_box->id        = next_text_input_box_id++;
    if (next_text_input_box_id == 0) next_text_input_box_id = 1;
    set_text_input_box_text(new_box, text);

    text_input_box_regt_p front_p = first_text_input_box;
    if (front_p != NULL)
    {
        while (front_p->next != NULL) front_p = front_p->next;
        front_p->next = new_box;
        new_box->prev = front_p;
    }
    else
    {
        first_text_input_box = new_box;
    }

    text_input_box_regt_p old_active = active_text_input_box;
    active_text_input_box = new_box;
    if (old_active != NULL) redraw_text_input_box(old_active, old_active->obj_sheet != sheet);
    redraw_text_input_box(new_box, false);
    return new_box->id;
}

static void unlink_text_input_box(text_input_box_regt_p box)
{
    if (box == NULL) return;
    window_paint_note_control_change(box->obj_sheet);
    if (box == active_text_input_box) active_text_input_box = NULL;
    dragging_text = false;
    if (box->prev != NULL)
        box->prev->next = box->next;
    else
        first_text_input_box = box->next;
    if (box->next != NULL) box->next->prev = box->prev;
}

void unregister_text_input_box_components(SHEET *sheet)
{
    text_input_box_regt_p front_p = first_text_input_box;
    while (front_p != NULL)
    {
        text_input_box_regt_p next = front_p->next;
        if (front_p->obj_sheet == sheet)
        {
            unlink_text_input_box(front_p);
            free(front_p);
        }
        front_p = next;
    }
}

bool unregister_text_input_box_component(uint64_t id)
{
    text_input_box_regt_p box = find_text_input_box_by_id(id);
    if (box == NULL) return false;
    unlink_text_input_box(box);
    free(box);
    return true;
}

bool redraw_text_input_box_components(SHEET *sheet)
{
    if (!sheet) return true;
    bool first = true;
    for (auto *box = first_text_input_box; box; box = box->next)
    {
        if (box->obj_sheet != sheet) continue;
        // These controls still paint through the CPU sheet. A plain refresh
        // with no controls does not need to materialize its window.
        if (first && window_gpu_materialize_sheet(sheet)) return false;
        first = false;
        redraw_text_input_box(box, false);
    }
    return true;
}

bool get_text_input_box_text(uint64_t id, char *buffer, size_t buffer_size)
{
    if (buffer == NULL || buffer_size == 0) return false;

    text_input_box_regt_p box = find_text_input_box_by_id(id);
    if (box == NULL) return false;

    size_t copy_len = box->length;
    if (copy_len >= buffer_size) copy_len = buffer_size - 1;
    memcpy(buffer, box->text, copy_len);
    buffer[copy_len] = '\0';
    return true;
}

void process_text_input_box_click_event(SHEET *current_sht, int x, int y)
{
    if (suppress_release_click)
    {
        suppress_release_click = false;
        return;
    }
    text_input_box_regt_p front_p = first_text_input_box;
    text_input_box_regt_p old_active = active_text_input_box;
    active_text_input_box = NULL;

    while (front_p != NULL)
    {
        if (front_p->obj_sheet == current_sht && x >= front_p->x1 && x <= front_p->x2 &&
            y >= front_p->y1 && y <= front_p->y2)
        {
            active_text_input_box = front_p;
            break;
        }
        front_p = front_p->next;
    }

    if (old_active != active_text_input_box)
    {
        redraw_text_input_box(old_active, true);
        redraw_text_input_box(active_text_input_box, true);
    }
}

bool process_text_input_box_key_event(SHEET *sheet, uint64_t type, uint64_t value, uint32_t modifiers)
{
    text_input_box_regt_p box = active_text_input_box;
    if (!box || box->obj_sheet != sheet) return false;
    bool   changed = false;
    size_t start, end;
    selection_bounds(box, &start, &end);
    if (type == MSG_KEYDOWN)
    {
        bool extend = (modifiers & XIME_MOD_SHIFT) != 0;
        if (value == KEY_LEFT || value == KEY_RIGHT || value == KEY_HOME || value == KEY_END)
        {
            size_t position = box->cursor;
            if (value == KEY_LEFT) position = !extend && start != end ? start : ime_utf8_previous(box->text, position);
            if (value == KEY_RIGHT)
                position = !extend && start != end ? end : next_text_input_box_character(box, position);
            if (value == KEY_HOME) position = 0;
            if (value == KEY_END) position = box->length;
            changed     = position != box->cursor || (!extend && box->anchor != position);
            box->cursor = position;
            if (!extend) box->anchor = position;
        }
        else if (!(box->flags & XTEXT_READ_ONLY))
        {
            if (value == '\b' || value == KEY_BACKSPACE)
            {
                if (start == end) box->anchor = ime_utf8_previous(box->text, box->cursor);
                changed = box->anchor != box->cursor;
                if (changed) replace_selection(box, NULL, 0);
            }
            else if (value == KEY_DELETE)
            {
                if (start == end) box->anchor = next_text_input_box_character(box, box->cursor);
                changed = box->anchor != box->cursor;
                if (changed) replace_selection(box, NULL, 0);
            }
        }
    }
    else if (type == MSG_CHAR && !(box->flags & XTEXT_READ_ONLY))
    {
        char bytes[8];
        memcpy(bytes, &value, sizeof(bytes));
        size_t count = ime_utf8_scalar_bytes(bytes, 4);
        if (count && (unsigned char)bytes[0] >= ' ' && box->length - (end - start) + count <= TEXT_INPUT_BOX_MAX)
        {
            replace_selection(box, bytes, count);
            changed = true;
        }
    }
    if (changed) redraw_text_input_box(box, true);
    return changed;
}

static size_t character_at_x(text_input_box_regt_p box, int x)
{
    size_t visible_end = box->view_start;
    int available = box->x2 - box->x1 - 11;
    while (visible_end < box->length)
    {
        size_t next = next_text_input_box_character(box, visible_end);
        if ((int)text_input_box_span_width(box, box->view_start, next) > available) break;
        visible_end = next;
    }
    size_t position = box->view_start;
    int left = box->x1 + 6;
    if (x < left && position) return ime_utf8_previous(box->text, position);
    while (position < visible_end)
    {
        size_t next = next_text_input_box_character(box, position);
        int right = box->x1 + 6 + text_input_box_prefix_width(box, box->view_start, next, visible_end);
        if (x < left + (right - left + 1) / 2) break;
        left = right;
        position = next;
    }
    // Continue dragging beyond the visible edge one complete character at a
    // time; redraw then scrolls the viewport to keep that caret visible.
    if (x >= box->x2 - 5 && position == visible_end && visible_end < box->length)
        position = next_text_input_box_character(box, visible_end);
    return position;
}

bool text_input_box_pointer(SHEET *sheet, uint32_t action, int x, int y)
{
    if (action == 0)
    {
        text_input_box_regt_p old = active_text_input_box;
        active_text_input_box     = NULL;
        for (text_input_box_regt_p box = first_text_input_box; box; box = box->next)
        {
            if (box->obj_sheet == sheet && x >= box->x1 && x <= box->x2 && y >= box->y1 && y <= box->y2)
            {
                active_text_input_box = box;
                box->cursor = box->anchor = character_at_x(box, x);
                break;
            }
        }
        dragging_text          = active_text_input_box != NULL;
        suppress_release_click = true;
        if (old && old != active_text_input_box) redraw_text_input_box(old, true);
    }
    text_input_box_regt_p box = active_text_input_box;
    if (!box || box->obj_sheet != sheet || !dragging_text) return false;
    if (action != 0) box->cursor = character_at_x(box, x);
    redraw_text_input_box(box, true);
    if (action == 2) dragging_text = false;
    return true;
}

int64_t text_input_box_edit(SHEET *sheet, uint32_t operation, bool password)
{
    text_input_box_regt_p box = active_text_input_box;
    if (!box || box->obj_sheet != sheet) return -ENOENT;
    if (operation == XCLIP_EDIT_SELECT_ALL)
    {
        box->anchor = 0;
        box->cursor = box->length;
        redraw_text_input_box(box, true);
        return 0;
    }
    if (operation != XCLIP_EDIT_COPY && operation != XCLIP_EDIT_CUT) return -EINVAL;
    if (password || (box->flags & XTEXT_PASSWORD)) return -EACCES;
    if (operation == XCLIP_EDIT_CUT && (box->flags & XTEXT_READ_ONLY)) return -EROFS;
    size_t start, end;
    selection_bounds(box, &start, &end);
    if (start == end) return 0;
    XClipResult result = clipboard_set_text(box->text + start, end - start);
    if (result >= 0 && operation == XCLIP_EDIT_CUT)
    {
        replace_selection(box, NULL, 0);
        redraw_text_input_box(box, true);
    }
    return result;
}

int64_t text_input_box_paste(SHEET *sheet, uint64_t id, const char *text, size_t bytes)
{
    text_input_box_regt_p box = find_text_input_box_by_id(id);
    if (!box || box->obj_sheet != sheet) return -ENOENT;
    if (box->flags & XTEXT_READ_ONLY) return -EROFS;
    char   normalized[TEXT_INPUT_BOX_MAX + 1];
    size_t used = 0;
    for (size_t offset = 0; offset < bytes;)
    {
        size_t count = ime_utf8_scalar_bytes(text + offset, bytes - offset);
        if (!count) return -EINVAL;
        char ch = text[offset];
        if (ch == '\r' || ch == '\n' || ch == '\t')
        {
            if (ch == '\r' && offset + 1 < bytes && text[offset + 1] == '\n') ++offset;
            if (used == TEXT_INPUT_BOX_MAX) return -ENOSPC;
            normalized[used++] = ' ';
        }
        else
        {
            if ((unsigned char)ch < 0x20 || ch == 0x7f) return -EINVAL;
            if (count > TEXT_INPUT_BOX_MAX - used) return -ENOSPC;
            memcpy(normalized + used, text + offset, count);
            used += count;
        }
        offset += count;
    }
    size_t start, end;
    selection_bounds(box, &start, &end);
    if (box->length - (end - start) + used > TEXT_INPUT_BOX_MAX) return -ENOSPC;
    replace_selection(box, normalized, used);
    redraw_text_input_box(box, true);
    return 0;
}

int64_t text_input_box_selection(SHEET *sheet, uint64_t id, XTextSelection *selection, bool set)
{
    text_input_box_regt_p box = find_text_input_box_by_id(id);
    if (!box || box->obj_sheet != sheet) return -ENOENT;
    if (set)
    {
        if (selection->size != sizeof(*selection) || selection->version != XCLIP_ABI_VERSION ||
            selection->anchor > box->length || selection->cursor > box->length ||
            ((unsigned char)box->text[selection->anchor] & 0xc0) == 0x80 ||
            ((unsigned char)box->text[selection->cursor] & 0xc0) == 0x80)
            return -EINVAL;
        box->anchor = (size_t)selection->anchor;
        box->cursor = (size_t)selection->cursor;
        redraw_text_input_box(box, true);
    }
    else
        *selection = {sizeof(*selection), XCLIP_ABI_VERSION, box->anchor, box->cursor};
    return 0;
}

int64_t text_input_box_flags(SHEET *sheet, uint64_t id, uint32_t flags)
{
    text_input_box_regt_p box = find_text_input_box_by_id(id);
    if (!box || box->obj_sheet != sheet) return -ENOENT;
    if (flags & ~(XTEXT_READ_ONLY | XTEXT_PASSWORD)) return -EINVAL;
    box->flags = flags;
    redraw_text_input_box(box, true);
    return 0;
}

void put_text_input_box_theme(WINDOWLS *windowls, int x, int y)
{
    put_text_input_box_theme(windowls, x, y, TEXT_INPUT_BOX_DEFAULT_WIDTH);
}

void put_text_input_box_theme(WINDOWLS *windowls, int x, int y, uint32_t width)
{
    if (windowls == NULL) return;
    SHEET *sheet = found_sheet_byid(sht_img, windowls->w_sheet);
    if (sheet == NULL) return;

    width = normalize_text_input_box_width(width);

    draw_rect(sht_img, sheet, x, y, x + (int)width, y + TEXT_INPUT_BOX_HEIGHT, WHITE);
    draw_line(sht_img, sheet, x, y, x + (int)width, y, BGRAY);
    draw_line(sht_img, sheet, x, y + TEXT_INPUT_BOX_HEIGHT, x + (int)width,
              y + TEXT_INPUT_BOX_HEIGHT, BGRAY);
    draw_line(sht_img, sheet, x, y, x, y + TEXT_INPUT_BOX_HEIGHT, BGRAY);
    draw_line(sht_img, sheet, x + (int)width, y, x + (int)width,
              y + TEXT_INPUT_BOX_HEIGHT, BGRAY);
}

uint64_t text_input_box_ime_context(SHEET *sheet, int *x, int *y)
{
    if (!active_text_input_box || active_text_input_box->obj_sheet != sheet) return 0;
    if (x) *x = active_text_input_box->cursor_x;
    if (y) *y = active_text_input_box->y2 + 4;
    return active_text_input_box->id;
}

uint32_t text_input_box_context_flags(SHEET *sheet)
{
    return active_text_input_box && active_text_input_box->obj_sheet == sheet ? active_text_input_box->flags : 0;
}

text_input_box_regt *prepare_paint_text_input(SHEET *source, SHEET *target, uint64_t key, int x, int y,
                                            unsigned width, const char *text, uint64_t *focus, bool reset)
{
    text_input_box_regt *box = (text_input_box_regt *)calloc(1, sizeof(text_input_box_regt));
    if (!box) return NULL;
    text_input_box_regt *existing = first_text_input_box;
    while (existing && (existing->obj_sheet != source || existing->paint_key != key)) existing = existing->next;
    if (existing)
    {
        *box = *existing;
        if (reset) set_text_input_box_text(box, text);
        if (existing == active_text_input_box) *focus = existing->id;
    }
    else
    {
        box->id = next_text_input_box_id++;
        if (!next_text_input_box_id) next_text_input_box_id = 1;
        set_text_input_box_text(box, text);
    }
    box->obj_sheet = target;
    box->paint_key = key;
    box->x1 = x;
    box->y1 = y;
    box->x2 = x + (int)width;
    box->y2 = y + TEXT_INPUT_BOX_HEIGHT;
    box->prev = box->next = NULL;
    return box;
}

void draw_paint_text_input(text_input_box_regt *box, bool focused)
{
    redraw_text_input_box_with_focus(box, false, focused);
}

text_input_box_regt *replace_paint_text_inputs(SHEET *sheet, text_input_box_regt *replacement, uint64_t focus)
{
    bool had_focus = active_text_input_box && active_text_input_box->obj_sheet == sheet;
    if (had_focus) active_text_input_box = NULL;
    text_input_box_regt *removed = NULL;
    text_input_box_regt **link = &first_text_input_box, *previous = NULL;
    while (*link)
    {
        text_input_box_regt *item = *link;
        if (item->obj_sheet == sheet)
        {
            *link = item->next;
            if (*link) (*link)->prev = previous;
            item->next = removed;
            removed = item;
        }
        else { previous = item; link = &item->next; }
    }
    while (replacement)
    {
        text_input_box_regt *item = replacement;
        replacement = item->next;
        item->obj_sheet = sheet;
        item->prev = previous;
        item->next = NULL;
        *link = item;
        previous = item;
        link = &item->next;
        if (item->id == focus) active_text_input_box = item;
    }
    if (had_focus && !active_text_input_box) dragging_text = false;
    return removed;
}
