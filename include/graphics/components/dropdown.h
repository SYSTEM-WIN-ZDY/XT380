#pragma once

#include <graphics/sheet.h>
#include <xpaint.h>

// Registry and popup state are protected by the window lifetime gate. The
// compositor only sees complete private renderings published under its lock.
struct dropdown_regt
{
    dropdown_regt *next;
    SHEET *sheet;
    uint64_t key;
    int x, y, width, selected, count;
    char labels[256];
};

bool dropdown_valid_options(const XPaintControl &item);
bool draw_paint_dropdown(SHEET *target, const dropdown_regt *item);
dropdown_regt *replace_paint_dropdowns(SHEET *sheet, dropdown_regt *replacement);
void reconcile_dropdown_popup();
void unregister_dropdowns(SHEET *sheet);
bool process_dropdown_click_event(SHEET *sheet, int x, int y);
bool dropdown_intercepts_input();
void dropdown_check_focus(SHEET *focused);
bool dropdown_pointer(int x, int y, unsigned down, unsigned up, unsigned buttons);
bool dropdown_scroll(int delta);
bool dropdown_key(uint64_t type, uint64_t key);
