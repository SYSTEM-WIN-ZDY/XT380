#pragma once

#include "stdint.h"

// Product-owned ABI; keep identical to user/xapi/include/xpaint.h.
#define XAPI_WINDOW_PAINT 7494
#define XAPI_DRAW_CHECKBOX 7522
#define XAPI_GET_CHECKBOX  7523
#define XPAINT_BEGIN      0U
#define XPAINT_COMMIT     1U
#define XPAINT_CANCEL     2U
#define XPAINT_CONTROLS   3U
#define XPAINT_BITMAP_OVER 4U
#define XPAINT_SAVE_CHECKPOINT 5U
#define XPAINT_RESTORE_CHECKPOINT 6U
#define XPAINT_SAVE_WALLPAPER 7U
#define XPAINT_RESTORE_WALLPAPER 8U
#define XPAINT_RESTORE_OPAQUE_WALLPAPER 9U
#define XPAINT_BITMAP_MAX_BYTES (4U * 1024U * 1024U)

#define XPAINT_CONTROLS_VERSION 1U
#define XPAINT_MAX_CONTROLS     192U
#define XPAINT_BUTTON           1U
#define XPAINT_SWITCH           2U
#define XPAINT_TEXT_INPUT       3U
#define XPAINT_SCROLLBAR        4U
#define XPAINT_DROPDOWN         5U
#define XPAINT_CHECKBOX         6U
#define XPAINT_DROPDOWN_MAX_ITEMS 32U
#define XPAINT_CONTROL_FOCUS    1U
#define XPAINT_CONTROL_RESET_TEXT 2U

// A complete desired control layout. key is stable within one window;
// native_id is returned for text-input APIs only after a successful commit.
// Dropdown: width is explicit, value is the selected zero-based index (-1 for
// none), extent is the option count, and text contains newline-separated labels.
// Checkbox: value is zero when clear and nonzero when checked. width and height
// default to 18 pixels when omitted.
// MSG_CONTROL returns key/index on selection or dismissal (unchanged on cancel).
typedef struct XPaintControl
{
    uint64_t key, native_id;
    uint32_t type, flags;
    int32_t x, y, width, height, value, extent;
    char text[256];
} XPaintControl;

typedef struct XPaintControls
{
    uint32_t size, version, count, reserved;
    uint64_t items;
} XPaintControls;

typedef struct XPaintBitmap
{
    uint32_t size, reserved;
    int32_t x, y;
    uint32_t width, height;
    uint64_t pixels;
} XPaintBitmap;

typedef struct XPaintCheckpointRect
{
    int32_t x, y;
    uint32_t width, height;
} XPaintCheckpointRect;

#ifdef __cplusplus
static_assert(sizeof(XPaintControl) == 304, "XPaintControl ABI");
static_assert(sizeof(XPaintControls) == 24, "XPaintControls ABI");
static_assert(sizeof(XPaintBitmap) == 32, "XPaintBitmap ABI");
static_assert(sizeof(XPaintCheckpointRect) == 16, "XPaintCheckpointRect ABI");
#endif

// Surface handles are IDs, never pointers into the kernel address space.
#define XPAINT_HANDLE_MASK 0xffff000000000000ULL
#define XPAINT_HANDLE_TAG  0x7ffe000000000000ULL
