#pragma once

#include <stdint.h>

#define XJ380_TASKBAR_ALPHA_KEY "taskbar_alpha"
#define XJ380_SHORTCUT_BAR_ALPHA_KEY "shortcut_bar_alpha"
#define XJ380_DOCK_ALPHA_DEFAULT 125
#define XJ380_DOCK_ALPHA_MAX 255
#define XJ380_SHORTCUT_BAR_HEIGHT 24

// Private graphics calls from the Dock process to synchronize the bar and overlay backgrounds.
#define SXAH_SET_TASKBAR_ALPHA      128956723895689216ULL
#define SXAH_SET_SHORTCUT_BAR_ALPHA 128956723895689217ULL

static inline int xj380_shortcut_bar_right(uint64_t width)
{
    return (int)(width * 13 / 16);
}

static inline uint32_t xj380_shortcut_bar_color(uint8_t alpha)
{
    return 0xffffff00U | alpha;
}

static inline uint8_t xj380_dock_alpha_from_number(double value)
{
    if (!(value >= 0 && value <= XJ380_DOCK_ALPHA_MAX)) return XJ380_DOCK_ALPHA_DEFAULT;
    uint8_t alpha = (uint8_t)value;
    return value == alpha ? alpha : XJ380_DOCK_ALPHA_DEFAULT;
}
