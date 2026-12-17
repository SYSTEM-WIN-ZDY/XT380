#pragma once

#include <graphics/sheet.h>
#include <graphics/window/window.h>
#include <stdint.h>
#include <xclipboard.h>

#define TEXT_INPUT_BOX_DEFAULT_WIDTH 180
#define TEXT_INPUT_BOX_MIN_WIDTH     24
#define TEXT_INPUT_BOX_HEIGHT        24
#define TEXT_INPUT_BOX_MAX           255

typedef struct text_input_box_regt *text_input_box_regt_p;

struct text_input_box_regt
{
    SHEET  *obj_sheet;
    int     x1;
    int     y1;
    int     x2;
    int     y2;
    uint64_t id;
    uint64_t paint_key;
    char    text[TEXT_INPUT_BOX_MAX + 1];
    size_t  length;
    // UTF-8 byte offsets, always at character boundaries.
    size_t  cursor;
    size_t                anchor;
    uint32_t              flags;
    size_t  view_start;
    int     cursor_x;
    text_input_box_regt_p prev;
    text_input_box_regt_p next;
};

uint64_t register_text_input_box_components(SHEET *sheet, int x, int y);
uint64_t register_text_input_box_components(SHEET *sheet, int x, int y, uint32_t width);
uint64_t register_text_input_box_components(SHEET *sheet, int x, int y, uint32_t width, const char *text);
void unregister_text_input_box_components(SHEET *sheet);
bool unregister_text_input_box_component(uint64_t id);
bool get_text_input_box_text(uint64_t id, char *buffer, size_t buffer_size);
bool redraw_text_input_box_components(SHEET *sheet);
void process_text_input_box_click_event(SHEET *current_sht, int x, int y);
bool    process_text_input_box_key_event(SHEET *current_sht, uint64_t msg_type, uint64_t value, uint32_t modifiers = 0);
bool    text_input_box_pointer(SHEET *sheet, uint32_t action, int x, int y);
int64_t text_input_box_edit(SHEET *sheet, uint32_t operation, bool password);
int64_t text_input_box_paste(SHEET *sheet, uint64_t id, const char *text, size_t bytes);
int64_t text_input_box_selection(SHEET *sheet, uint64_t id, XTextSelection *selection, bool set);
int64_t text_input_box_flags(SHEET *sheet, uint64_t id, uint32_t flags);
void put_text_input_box_theme(WINDOWLS *windowls, int x, int y);
void put_text_input_box_theme(WINDOWLS *windowls, int x, int y, uint32_t width);

uint64_t text_input_box_ime_context(SHEET *sheet, int *x, int *y);
uint32_t text_input_box_context_flags(SHEET *sheet);
text_input_box_regt *prepare_paint_text_input(SHEET *source, SHEET *target, uint64_t key, int x, int y,
                                            unsigned width, const char *text, uint64_t *focus, bool reset);
void draw_paint_text_input(text_input_box_regt *box, bool focused);
text_input_box_regt *replace_paint_text_inputs(SHEET *sheet, text_input_box_regt *replacement, uint64_t focus);
