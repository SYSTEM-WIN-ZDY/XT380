#pragma once

#include <graphics/components/button.h>
#include <graphics/components/scroll_bar.h>
#include <graphics/components/text_input_box.h>
#include <graphics/components/dropdown.h>
#include <xpaint.h>

// These lists are private until publication. All access to the live control
// registries is serialized by window_lifetime_lock, including input dispatch.
struct PaintControls
{
    button_regt *buttons;
    scroll_bar_regt *bars;
    text_input_box_regt *inputs;
    dropdown_regt *dropdowns;
    uint64_t focus;
};

int prepare_paint_controls(WINDOWLS *window, SHEET *target, XPaintControl *items, unsigned count,
                           PaintControls **out);
bool render_paint_controls(PaintControls *controls, const XPaintControl *items, unsigned count);
void publish_paint_controls(SHEET *source, PaintControls *controls);
void destroy_paint_controls(PaintControls *controls);
