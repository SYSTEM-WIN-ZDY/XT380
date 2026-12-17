#pragma once

#include <stdint.h>
#include <graphics/sheet.h>
#include <graphics/window/window.h>

typedef struct button_regt *button_regt_p;

struct button_regt
{
    SHEET  *obj_sheet;
    int     x1;
    int     y1;
    int     x2;
    int     y2;
    uint64_t CRLid;
    bool    is_switch;
    bool    is_checkbox;
    int     switch_status;
    button_regt_p prev;
    button_regt_p next;
};

void register_button_components(SHEET *sheet, int x1, int y1, int x2, int y2, uint64_t CRLid);
void unregister_button_components(SHEET *sheet, uint64_t CRLid);
void unregister_switch_components(SHEET *sheet, uint64_t CRLid);
void set_switch_components(SHEET *sheet, uint64_t CRLid, int status);
void draw_checkbox_components(uint64_t CRLid);
int get_checkbox_components(uint64_t CRLid);
void process_click_event(SHEET *current_sht, int x, int y);
void put_button_theme(WINDOWLS *windowls, int x, int y, char *str, uint64_t CRLid, bool underline);
void put_switch_theme(WINDOWLS *windowls, int x, int y, int status, uint64_t CRLid);
bool draw_paint_button(SHEET *sheet, button_regt *button, const char *label);
button_regt *replace_paint_buttons(SHEET *sheet, button_regt *replacement);
