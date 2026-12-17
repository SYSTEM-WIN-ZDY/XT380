#include <graphics/window/paint_controls.h>
#include <errno.h>
#include <krlibc.h>
#include <ttf.h>
#include <graphics/text_layout.h>
#include <syscall/pxapi.h>

void destroy_paint_controls(PaintControls *controls)
{
    if (!controls) return;
    while (controls->buttons)
    {
        button_regt *item = controls->buttons;
        controls->buttons = item->next;
        free(item);
    }
    while (controls->bars)
    {
        scroll_bar_regt *item = controls->bars;
        controls->bars = item->next;
        free(item);
    }
    while (controls->inputs)
    {
        text_input_box_regt *item = controls->inputs;
        controls->inputs = item->next;
        free(item);
    }
    while (controls->dropdowns)
    {
        dropdown_regt *item = controls->dropdowns;
        controls->dropdowns = item->next;
        free(item);
    }
    free(controls);
}

int prepare_paint_controls(WINDOWLS *window, SHEET *target, XPaintControl *items, unsigned count,
                           PaintControls **out)
{
    PaintControls *controls = (PaintControls *)calloc(1, sizeof(PaintControls));
    if (!controls) return -ENOMEM;
    *out = controls; // The caller retires even an incompletely prepared batch.
    const bool framed = window_has_server_frame(window);
    int left = framed ? 12 : 0;
    int top = framed ? 27 : 0;
    for (unsigned i = 0; i < count; ++i)
    {
        XPaintControl &item = items[i];
        if (!item.key || item.type < XPAINT_BUTTON || item.type > XPAINT_CHECKBOX ||
            item.flags & ~(XPAINT_CONTROL_FOCUS | XPAINT_CONTROL_RESET_TEXT) ||
            (item.flags && item.type != XPAINT_TEXT_INPUT)) return -EINVAL;
        for (unsigned j = 0; j < i; ++j) if (items[j].key == item.key) return -EINVAL;
        if (item.type == XPAINT_DROPDOWN && (!dropdown_valid_options(item) || item.width < 48)) return -EINVAL;
        item.text[sizeof(item.text) - 1] = '\0';
        int width = item.width, height = 24;
        if (item.type == XPAINT_BUTTON) width = text_advance(item.text, 10) + 22;
        if (item.type == XPAINT_SWITCH) width = 52;
        if (item.type == XPAINT_CHECKBOX)
        {
            if (width == 0) width = 18;
            if (height == 0) height = 18;
        }
        if (item.type == XPAINT_SCROLLBAR) { width = SCROLL_BAR_SIZE; height = item.height; }
        if (item.x < 0 || item.y < 0 || width < 1 || height < 1 ||
            width > (int)window->width || height > (int)window->height ||
            item.x > (int)window->width - width || item.y > (int)window->height - height ||
            (item.type == XPAINT_CHECKBOX && (width < 18 || height < 18)) ||
            (item.type != XPAINT_TEXT_INPUT && item.type != XPAINT_CHECKBOX && item.key > 0x7fffffffULL)) return -EINVAL;
        int x = item.x + left, y = item.y + top;
        item.native_id = 0;
        if (item.type == XPAINT_TEXT_INPUT)
        {
            if (width < TEXT_INPUT_BOX_MIN_WIDTH) return -EINVAL;
            text_input_box_regt *box = prepare_paint_text_input(window->w_sheet, target, item.key, x, y,
                                                               width, item.text, &controls->focus,
                                                               item.flags & XPAINT_CONTROL_RESET_TEXT);
            if (!box) return -ENOMEM;
            box->next = controls->inputs;
            controls->inputs = box;
            item.native_id = box->id;
            if (item.flags & XPAINT_CONTROL_FOCUS) controls->focus = box->id;
        }
        else if (item.type == XPAINT_DROPDOWN)
        {
            dropdown_regt *dropdown = (dropdown_regt *)calloc(1, sizeof(dropdown_regt));
            if (!dropdown) return -ENOMEM;
            dropdown->sheet = target;
            dropdown->key = item.key;
            dropdown->x = x;
            dropdown->y = y;
            dropdown->width = width;
            dropdown->selected = item.value;
            dropdown->count = item.extent;
            memcpy(dropdown->labels, item.text, sizeof(dropdown->labels));
            dropdown->next = controls->dropdowns;
            controls->dropdowns = dropdown;
        }
        else if (item.type == XPAINT_SCROLLBAR)
        {
            if (height < SCROLL_BAR_SIZE || item.value < SCROLL_BAR_MIN_THUMB || item.value > height ||
                item.extent < 0 || item.extent > height - item.value) return -EINVAL;
            scroll_bar_regt *bar = (scroll_bar_regt *)calloc(1, sizeof(scroll_bar_regt));
            if (!bar) return -ENOMEM;
            bar->obj_sheet = target;
            bar->x1 = x; bar->y1 = y; bar->x2 = x + width - 1; bar->y2 = y + height - 1;
            bar->CRLid = (int)item.key;
            bar->direction = ScrollBarVertical;
            bar->thumb_length = item.value;
            bar->thumb_position = item.extent;
            bar->next = controls->bars;
            controls->bars = bar;
        }
        else
        {
            button_regt *button = (button_regt *)calloc(1, sizeof(button_regt));
            if (!button) return -ENOMEM;
            button->obj_sheet = target;
            button->x1 = x; button->y1 = y; button->x2 = x + width; button->y2 = y + height;
            button->CRLid = item.key;
            button->is_switch = item.type == XPAINT_SWITCH;
            button->is_checkbox = item.type == XPAINT_CHECKBOX;
            button->switch_status = item.value != 0;
            button->next = controls->buttons;
            controls->buttons = button;
        }
    }
    return 0;
}

bool render_paint_controls(PaintControls *controls, const XPaintControl *items, unsigned count)
{
    // Private control nodes contain all the state needed for drawing. There is
    // no live registry access, text focus change, or refresh during this pass.
    for (button_regt *button = controls->buttons; button; button = button->next)
    {
        const char *label = "";
        for (unsigned i = 0; i < count; ++i)
            if (items[i].key == (uint64_t)button->CRLid) { label = items[i].text; break; }
        if (!draw_paint_button(button->obj_sheet, button, label)) return false;
    }
    for (scroll_bar_regt *bar = controls->bars; bar; bar = bar->next) draw_scroll_bar(bar);
    for (text_input_box_regt *box = controls->inputs; box; box = box->next)
        draw_paint_text_input(box, box->id == controls->focus);
    for (dropdown_regt *item = controls->dropdowns; item; item = item->next)
        if (!draw_paint_dropdown(item->sheet, item)) return false;
    return true;
}

void publish_paint_controls(SHEET *source, PaintControls *controls)
{
    // Caller owns the window lifetime lock. No allocation, rendering or free:
    // detached old nodes are released after the pixel publication lock ends.
    controls->buttons = replace_paint_buttons(source, controls->buttons);
    controls->bars = replace_paint_scroll_bars(source, controls->bars);
    controls->inputs = replace_paint_text_inputs(source, controls->inputs, controls->focus);
    controls->dropdowns = replace_paint_dropdowns(source, controls->dropdowns);
}
