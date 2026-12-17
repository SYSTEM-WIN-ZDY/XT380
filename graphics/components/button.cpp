#include <graphics/sheet.h>
#include <graphics/components/button.h>
#include <graphics/components/dropdown.h>
#include <proto.hpp>
#include <ttf.h>
#include <graphics/text_layout.h>
#include <syscall/syscall.h>
#include <graphics/window/paint.h>

button_regt_p first_button;

static const int SWITCH_WIDTH  = 52;
static const int SWITCH_HEIGHT = 24;
static const int CHECKBOX_SIZE = 18;

static const char *switch_theme_path(int status)
{
    return status != 0 ? "/system/resources/icon/switch_on.png" : "/system/resources/icon/switch_off.png";
}

static void draw_switch_components(button_regt_p button)
{
    if (button == NULL || button->obj_sheet == NULL) return;

    if (window_paint_manages_controls(button->obj_sheet))
    {
        button_regt local = *button;
        local.x1 = local.y1 = 0;
        window_paint_render_control(button->obj_sheet, button->x1, button->y1, SWITCH_WIDTH, SWITCH_HEIGHT,
            [](SHEET *target, void *context) {
                button_regt *copy = (button_regt *)context;
                copy->obj_sheet = target;
                draw_switch_components(copy);
            }, &local);
        return;
    }

    SHEET_BUFFER *mtl = NULL;
    LoadPictureOgM(&mtl, (char *)switch_theme_path(button->switch_status));
    if (mtl == NULL) return;

    copy_buffer_blend_by_id(sht_img, button->obj_sheet, mtl, button->x1, button->y1, SWITCH_WIDTH, SWITCH_HEIGHT);
    free(mtl);
}

// X 和 Y 为相对位置
void register_button_components(SHEET *sheet, int x1, int y1, int x2, int y2, uint64_t CRLid)
{
    if (sheet == NULL) return;
    window_paint_note_control_change(sheet);

    button_regt_p new_button = (button_regt_p)malloc(sizeof(button_regt));
    if (new_button == NULL) return;
    new_button->obj_sheet = sheet;
    new_button->x1 = x1;
    new_button->y1 = y1;
    new_button->x2 = x2;
    new_button->y2 = y2;
    new_button->CRLid = CRLid;
    new_button->is_switch = false;
    new_button->is_checkbox = false;
    new_button->switch_status = 0;
    new_button->next = NULL;

    button_regt_p front_p = first_button;
    if (front_p != NULL)
    {
        while (true)
        {
            if (front_p->next == NULL)
            {
                // 仅需在末尾插入即可
                front_p->next = new_button;
                new_button->prev = front_p;
                break;
            }
            front_p = front_p->next;
        }
    }
    else
    {
        first_button = new_button;
        new_button->prev = NULL;
    }
}

static void register_switch_components(SHEET *sheet, int x1, int y1, uint64_t CRLid, int status)
{
    if (sheet == NULL) return;
    window_paint_note_control_change(sheet);

    button_regt_p new_switch = (button_regt_p)malloc(sizeof(button_regt));
    if (new_switch == NULL) return;
    new_switch->obj_sheet = sheet;
    new_switch->x1 = x1;
    new_switch->y1 = y1;
    new_switch->x2 = x1 + SWITCH_WIDTH;
    new_switch->y2 = y1 + SWITCH_HEIGHT;
    new_switch->CRLid = CRLid;
    new_switch->is_switch = true;
    new_switch->is_checkbox = false;
    new_switch->switch_status = status != 0 ? 1 : 0;
    new_switch->next = NULL;

    button_regt_p front_p = first_button;
    if (front_p != NULL)
    {
        while (true)
        {
            if (front_p->next == NULL)
            {
                front_p->next = new_switch;
                new_switch->prev = front_p;
                break;
            }
            front_p = front_p->next;
        }
    }
    else
    {
        first_button = new_switch;
        new_switch->prev = NULL;
    }
}

void unregister_button_components(SHEET *sheet, uint64_t CRLid)
{
    button_regt_p front_p = first_button;
    while (front_p != NULL)
    {
        button_regt_p next = front_p->next;
        if (front_p->obj_sheet == sheet && front_p->CRLid == CRLid)
        {
            window_paint_note_control_change(sheet);
            if (front_p->prev != NULL)
                front_p->prev->next = front_p->next;
            else
                first_button = front_p->next;
            if (front_p->next != NULL) front_p->next->prev = front_p->prev;
            free(front_p);
        }
        front_p = next;
    }
}

void unregister_switch_components(SHEET *sheet, uint64_t CRLid)
{
    button_regt_p front_p = first_button;
    while (front_p != NULL)
    {
        button_regt_p next = front_p->next;
        if (front_p->obj_sheet == sheet && front_p->CRLid == CRLid && front_p->is_switch)
        {
            window_paint_note_control_change(sheet);
            if (front_p->prev != NULL)
                front_p->prev->next = front_p->next;
            else
                first_button = front_p->next;
            if (front_p->next != NULL) front_p->next->prev = front_p->prev;
            free(front_p);
        }
        front_p = next;
    }
}

void set_switch_components(SHEET *sheet, uint64_t CRLid, int status)
{
    button_regt_p front_p = first_button;
    while (front_p != NULL)
    {
        if (front_p->obj_sheet == sheet && front_p->CRLid == CRLid && front_p->is_switch)
        {
            window_paint_note_control_change(sheet);
            front_p->switch_status = status != 0 ? 1 : 0;
            draw_switch_components(front_p);
        }
        front_p = front_p->next;
    }
}

static void draw_checkbox_pixels(SHEET *sheet, const button_regt *button)
{
    const int x = button->x1;
    const int y = button->y1;
    const SHEET_BUFFER border = {95, 116, 140, 255};
    const SHEET_BUFFER fill = {249, 251, 254, 255};
    const SHEET_BUFFER check = {35, 90, 155, 255};

    draw_rect(sht_img, sheet, x, y, x + CHECKBOX_SIZE - 1, y + CHECKBOX_SIZE - 1, fill);
    draw_line(sht_img, sheet, x, y, x + CHECKBOX_SIZE - 1, y, border);
    draw_line(sht_img, sheet, x, y + CHECKBOX_SIZE - 1, x + CHECKBOX_SIZE - 1, y + CHECKBOX_SIZE - 1, border);
    draw_line(sht_img, sheet, x, y, x, y + CHECKBOX_SIZE - 1, border);
    draw_line(sht_img, sheet, x + CHECKBOX_SIZE - 1, y, x + CHECKBOX_SIZE - 1, y + CHECKBOX_SIZE - 1, border);
    if (!button->switch_status) return;

    draw_line(sht_img, sheet, x + 3, y + 9, x + 7, y + 13, check);
    draw_line(sht_img, sheet, x + 7, y + 13, x + 15, y + 4, check);
    draw_line(sht_img, sheet, x + 4, y + 9, x + 7, y + 12, check);
    draw_line(sht_img, sheet, x + 7, y + 12, x + 14, y + 4, check);
}

static void draw_checkbox_component(button_regt *button)
{
    if (button == NULL || button->obj_sheet == NULL) return;

    const int width = button->x2 - button->x1;
    const int height = button->y2 - button->y1;
    if (width < CHECKBOX_SIZE || height < CHECKBOX_SIZE) return;

    if (window_paint_manages_controls(button->obj_sheet))
    {
        button_regt local = *button;
        local.x1 = local.y1 = 0;
        window_paint_render_control(button->obj_sheet, button->x1, button->y1, width, height,
            [](SHEET *target, void *context) {
                button_regt *copy = (button_regt *)context;
                copy->obj_sheet = target;
                draw_paint_button(target, copy, "");
            }, &local);
        return;
    }

    draw_checkbox_pixels(button->obj_sheet, button);
}

static bool checkbox_belongs_to_current_process(const button_regt *button)
{
    tcb_t current = get_current_task();
    if (current == NULL || current->parent_group == NULL || button == NULL || button->obj_sheet == NULL) return false;
    WINDOWLS *window = sht_found_win(xwmii, sht_img, button->obj_sheet);
    return window != NULL && window->w_task != NULL && window->w_task->parent_group == current->parent_group;
}

void draw_checkbox_components(uint64_t CRLid)
{
    for (button_regt_p front_p = first_button; front_p != NULL; front_p = front_p->next)
    {
        if (!front_p->is_checkbox || front_p->CRLid != CRLid || !checkbox_belongs_to_current_process(front_p)) continue;
        draw_checkbox_component(front_p);
        refresh_part_sheet(sht_img, getBX(sht_img, front_p->obj_sheet) + front_p->x1,
                           getBY(sht_img, front_p->obj_sheet) + front_p->y1,
                           getBX(sht_img, front_p->obj_sheet) + front_p->x2,
                           getBY(sht_img, front_p->obj_sheet) + front_p->y2);
    }
}

int get_checkbox_components(uint64_t CRLid)
{
    for (button_regt_p front_p = first_button; front_p != NULL; front_p = front_p->next)
        if (front_p->is_checkbox && front_p->CRLid == CRLid && checkbox_belongs_to_current_process(front_p))
            return front_p->switch_status != 0 ? 1 : 0;
    return 0;
}

void process_click_event(SHEET *current_sht, int x, int y)
{
    if (process_dropdown_click_event(current_sht, x, y)) return;
    button_regt_p front_p = first_button;
    while (true)
    {
        if (front_p == NULL)
        {
            break;
        }
        else if (front_p->obj_sheet == current_sht)
        {
            WINDOWLSP current_window = sht_found_win(xwmii, sht_img, current_sht);
            if (x >= front_p->x1 && x <= front_p->x2 
             && y >= front_p->y1 && y <= front_p->y2)
            {
                if (current_window != NULL)
                {
                    if (front_p->is_switch || front_p->is_checkbox)
                    {
                        window_paint_note_control_change(current_sht);
                        front_p->switch_status = front_p->switch_status == 0 ? 1 : 0;
                        if (front_p->is_switch) draw_switch_components(front_p);
                        else draw_checkbox_component(front_p);
                        refresh_part_sheet(sht_img, getBX(sht_img, current_sht) + front_p->x1,
                                           getBY(sht_img, current_sht) + front_p->y1,
                                           getBX(sht_img, current_sht) + front_p->x2,
                                           getBY(sht_img, current_sht) + front_p->y2);
                        do_message(MSG_CRL, front_p->CRLid, front_p->switch_status, current_window->WinMPf,
                                   current_window->w_task);
                    }
                    else
                    {
                        do_message(MSG_CRL, front_p->CRLid, 0, current_window->WinMPf, current_window->w_task);
                    }
                }
            }
        }
        front_p = front_p->next;
    }
}

void put_button_theme(WINDOWLS *windowls, int x, int y, char *str, uint64_t CRLid, bool underline)
{
    int width = text_advance(str, 10);
    SHEET_BUFFER *mtl;
    SHEET_BUFFER *dst = (SHEET_BUFFER *)malloc((width + 22) * 24 * 4);
    if (dst == NULL) return;
    if (!underline) { LoadPictureOgM(&mtl, "/system/resources/icon/button.png"); }
    else { LoadPictureOgM(&mtl, "/system/resources/icon/buttonemp.png"); }
    resize_theme_width(dst, mtl, width + 22, 52, 24);
    copy_buffer_blend_by_id(sht_img, windowls->w_sheet, dst, x, y, width + 22, 24);
    register_button_components(found_sheet_byid(sht_img, windowls->w_sheet), 
                               x, y, x + width + 22, y + 24, CRLid);

    SHEET_BUFFER color = underline ? SHEET_BUFFER{255, 255, 255, 255} : SHEET_BUFFER{0, 0, 0, 255};
    text_draw_centered(windowls->w_sheet, str, color, x, y, width + 22, 24, 10);

    free(mtl);
    free(dst);
}

void put_switch_theme(WINDOWLS *windowls, int x, int y, int status, uint64_t CRLid)
{
    SHEET *sheet = found_sheet_byid(sht_img, windowls->w_sheet);
    register_switch_components(sheet, x, y, CRLid, status);

    button_regt tmp;
    tmp.obj_sheet = sheet;
    tmp.x1 = x;
    tmp.y1 = y;
    tmp.x2 = x + SWITCH_WIDTH;
    tmp.y2 = y + SWITCH_HEIGHT;
    tmp.CRLid = CRLid;
    tmp.is_switch = true;
    tmp.is_checkbox = false;
    tmp.switch_status = status != 0 ? 1 : 0;
    tmp.prev = NULL;
    tmp.next = NULL;
    draw_switch_components(&tmp);
}

// Immutable decoded themes are shared by transactional windows. Duplicate
// first loads are harmless; only a complete image is published to the cache.
static SHEET_BUFFER *paint_button_themes[3];

static SHEET_BUFFER *paint_button_theme(unsigned index)
{
    SHEET_BUFFER *pixels = __atomic_load_n(&paint_button_themes[index], __ATOMIC_ACQUIRE);
    if (pixels) return pixels;
    SHEET_BUFFER *loaded = (SHEET_BUFFER *)malloc(52 * 24 * sizeof(SHEET_BUFFER));
    if (!loaded) return NULL;
    const char *path = index == 0 ? "/system/resources/icon/button.png" : switch_theme_path(index == 2);
    if (!LoadPicture(loaded, 52, 24, (char *)path)) { free(loaded); return NULL; }
    SHEET_BUFFER *expected = NULL;
    if (!__atomic_compare_exchange_n(&paint_button_themes[index], &expected, loaded, false,
                                      __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
    {
        free(loaded);
        return expected;
    }
    return loaded;
}

bool draw_paint_button(SHEET *sheet, button_regt *button, const char *label)
{
    if (button->is_checkbox)
    {
        draw_checkbox_pixels(sheet, button);
        return true;
    }

    SHEET_BUFFER *theme = paint_button_theme(button->is_switch ? (button->switch_status ? 2 : 1) : 0);
    if (!theme) return false;
    int width = button->x2 - button->x1;
    if (button->is_switch)
        copy_buffer_blend_by_id(sht_img, sheet, theme, button->x1, button->y1, SWITCH_WIDTH, SWITCH_HEIGHT);
    else
    {
        SHEET_BUFFER *pixels = (SHEET_BUFFER *)malloc((size_t)width * 24 * sizeof(SHEET_BUFFER));
        if (!pixels) return false;
        resize_theme_width(pixels, theme, width, 52, 24);
        copy_buffer_blend_by_id(sht_img, sheet, pixels, button->x1, button->y1, width, 24);
        free(pixels);
        text_draw_in_rect(sheet, label, {0, 0, 0, 255}, button->x1, button->y1, width, 24, 10, false, true);
    }
    return true;
}

button_regt *replace_paint_buttons(SHEET *sheet, button_regt *replacement)
{
    button_regt *removed = NULL;
    button_regt **link = &first_button, *previous = NULL;
    while (*link)
    {
        button_regt *item = *link;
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
        button_regt *item = replacement;
        replacement = item->next;
        item->obj_sheet = sheet;
        item->prev = previous;
        item->next = NULL;
        *link = item;
        previous = item;
        link = &item->next;
    }
    return removed;
}
