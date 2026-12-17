#include <graphics/highlight.h>
#include <graphics/highlight_timeline.h>
#include <highlight_notice.h>
#include <ime_utf8.h>
#include <proto.hpp>
#include <ttf.h>
#include <graphics/text_layout.h>
#include <user/user.h>

extern SHEET_INFO *sht_img;
extern SHEET *dock_ct_sheet;
extern XWM_INFO *xwmii;
extern bool have_full_screen_app;

namespace
{

constexpr int kHeight = 24;
constexpr int kTop = 40; // 24px shortcut bar plus a 16px gap.
constexpr int kBorder = 3;
constexpr int kPadding = 12;
constexpr int kFontSize = 10;

struct Palette
{
    SHEET_BUFFER background;
    SHEET_BUFFER edge;
};

// Exact RGB values from art-design/重点栏.png; all backgrounds stay opaque.
const Palette palettes[] = {
    {{0x00, 0x63, 0x8e, 255}, {0x00, 0xa2, 0xe8, 255}},
    {{0x83, 0x7c, 0x00, 255}, {0xff, 0xf2, 0x00, 255}},
    {{0x8f, 0x4a, 0x00, 255}, {0xff, 0x84, 0x00, 255}},
    {{0x85, 0x08, 0x00, 255}, {0xff, 0x10, 0x00, 255}},
    {{0x1a, 0x6c, 0x00, 255}, {0x32, 0xd4, 0x00, 255}},
};

struct Presentation
{
    int x, y, width;
    unsigned alpha;
    uint32_t style;
    bool visible;
};

bool initialized;
HighlightNotice *playing;
HighlightTimeline timeline;
bool outgoing;
uint64_t rendered_session;
uint32_t rendered_style;
unsigned char *glyph;
unsigned glyph_width, glyph_height;
int glyph_left, glyph_top, text_width, reference_height;
int final_width;
int prepared_screen_width;
uint64_t retry_after_ns;
Presentation shown;

static void clear_cache()
{
    free(glyph);
    glyph = NULL;
    glyph_width = glyph_height = 0;
    final_width = 0;
}

static unsigned measure(const char *text)
{
    int width = text_advance(text, kFontSize);
    return width > 0 ? (unsigned)width : 0;
}

static bool prepare(HighlightNotice *notice)
{
    int max_width = (int)sht_img->scrx - 64;
    // Bound the transient coverage cache on unusually wide displays.
    if (max_width > 2430) max_width = 2430;
    int text_limit = max_width - 2 * (kBorder + kPadding);
    if (text_limit < 20) return false;

    char label[XHIGHLIGHT_TEXT_MAX + 4];
    uint16_t boundaries[XHIGHLIGHT_TEXT_MAX + 1];
    size_t count = 1, bytes = 0;
    boundaries[0] = 0;
    while (notice->text[bytes])
    {
        size_t n = ime_utf8_scalar_bytes(notice->text + bytes, XHIGHLIGHT_TEXT_MAX - bytes);
        if (!n) return false;
        bytes += n;
        boundaries[count++] = (uint16_t)bytes;
    }
    memcpy(label, notice->text, bytes + 1);
    unsigned width = measure(label);
    if (width > (unsigned)text_limit)
    {
        size_t low = 0, high = count;
        while (low + 1 < high)
        {
            size_t middle = (low + high) / 2;
            bytes = boundaries[middle];
            memcpy(label, notice->text, bytes);
            memcpy(label + bytes, "...", 4);
            if (measure(label) <= (unsigned)text_limit) low = middle;
            else high = middle;
        }
        bytes = boundaries[low];
        memcpy(label, notice->text, bytes);
        memcpy(label + bytes, "...", 4);
        width = measure(label);
    }
    if (!width || width > (unsigned)text_limit) return false;
    XTextMetrics metrics = {};
    if (!text_measure(label, kFontSize, false, &metrics)) return false;
    int bitmap_width = metrics.ink_right - metrics.ink_left;
    int bitmap_height = metrics.ink_bottom - metrics.ink_top;
    if (bitmap_width <= 0 || bitmap_height <= 0) return false;

    // Cache only coverage, retaining its signed offset from the logical pen.
    // Rendering is outside sheet/dock spin locks, just like the old mask cache.
    size_t pixels = (size_t)bitmap_width * bitmap_height;
    SHEET_BUFFER *rgba = (SHEET_BUFFER *)malloc(pixels * sizeof(SHEET_BUFFER));
    unsigned char *bitmap = (unsigned char *)malloc(pixels);
    if (!rgba || !bitmap)
    {
        free(rgba);
        free(bitmap);
        return false;
    }
    memset(rgba, 0, pixels * sizeof(SHEET_BUFFER));
    SHEET target = {};
    target.buffer = rgba;
    target.width = bitmap_width;
    target.height = bitmap_height;
    XTextRequest request = {};
    request.size = sizeof(request);
    request.version = XTEXT_VERSION;
    request.operation = XTEXT_DRAW;
    request.style = text_ui_style(kFontSize);
    request.style.anchor = XTEXT_ANCHOR_REFERENCE;
    request.x = -metrics.ink_left;
    request.y = -metrics.ink_top;
    request.color = 0xffffffff;
    bool drawn = ttf_text_draw(&target, &request, label, NULL);
    if (drawn)
        for (size_t i = 0; i < pixels; ++i) bitmap[i] = rgba[i].a;
    free(rgba);
    if (!drawn)
    {
        free(bitmap);
        return false;
    }
    clear_cache();
    glyph = bitmap;
    glyph_width = bitmap_width;
    glyph_height = bitmap_height;
    glyph_left = metrics.ink_left;
    glyph_top = metrics.ink_top;
    text_width = metrics.advance_x;
    reference_height = metrics.reference_bottom - metrics.reference_top;
    final_width = (int)width + 2 * (kBorder + kPadding);
    // Equal width/screen parity keeps the center exact at every integer step.
    if ((final_width ^ (int)sht_img->scrx) & 1) ++final_width;
    prepared_screen_width = (int)sht_img->scrx;
    rendered_style = notice->style;
    rendered_session = notice->session;
    return true;
}

static bool desktop_visible()
{
    if (!sht_img || !dock_ct_sheet || !xwmii || !user_session_is_ready() || have_full_screen_app ||
        sht_img->scrx < 128 || sht_img->scry < kTop + kHeight)
        return false;
    window_lifetime_lock();
    bool visible = find_window_by_exe_path(xwmii, "/apps/system/desktop/desktop.elf") != NULL &&
                   find_window_by_exe_path(xwmii, "/apps/system/dock/dock.elf") != NULL;
    window_lifetime_unlock();
    return visible;
}

static void suspend()
{
    if (playing) highlight_notice_requeue(playing);
    playing = NULL;
    outgoing = false;
    shown = {};
    clear_cache();
}

static void damage(const Presentation &previous)
{
    if (previous.visible == shown.visible && previous.x == shown.x && previous.y == shown.y &&
        previous.width == shown.width && previous.alpha == shown.alpha && previous.style == shown.style)
        return;
    if (!previous.visible && !shown.visible) return;
    int x1 = shown.visible ? shown.x : previous.x;
    int y1 = shown.visible ? shown.y : previous.y;
    int x2 = x1 + (shown.visible ? shown.width : previous.width);
    int y2 = y1 + kHeight;
    if (previous.visible)
    {
        x1 = MIN(x1, previous.x);
        y1 = MIN(y1, previous.y);
        x2 = MAX(x2, previous.x + previous.width);
        y2 = MAX(y2, previous.y + kHeight);
    }
    refresh_part_sheet(sht_img, x1, y1, x2, y2);
}

} // namespace

void graphics_highlight_initialize()
{
    initialized = true;
    highlight_notice_set_backend(true);
}

void graphics_highlight_tick(uint64_t now_ns)
{
    if (!initialized || (!playing && !outgoing && !highlight_notice_pending())) return;
    Presentation previous = shown;
    if (!desktop_visible())
    {
        suspend();
        damage(previous);
        return;
    }

    if ((playing || outgoing) && !highlight_notice_session_valid(rendered_session))
    {
        highlight_notice_release(playing);
        playing = NULL;
        outgoing = false;
        clear_cache();
    }
    if ((playing || outgoing) && prepared_screen_width != (int)sht_img->scrx) suspend();
    if (playing || outgoing)
    {
        // Complete first: a warning arriving on the completion frame must not
        // resurrect an already finished request. Only D preempts, never D/D.
        HighlightSample sample = highlight_timeline_sample(&timeline, now_ns);
        if (sample.finished)
        {
            highlight_notice_release(playing);
            playing = NULL;
            outgoing = false;
            clear_cache();
        }
        else if (playing && playing->style != XHIGHLIGHT_WARNING && highlight_notice_pending(true))
        {
            highlight_timeline_interrupt(&timeline, now_ns);
            highlight_notice_requeue(playing);
            playing = NULL;
            outgoing = true;
        }
    }
    if (!playing && !outgoing && (!retry_after_ns || now_ns >= retry_after_ns || highlight_notice_pending(true)))
    {
        HighlightNotice *next = highlight_notice_take();
        if (next)
        {
            if (!highlight_notice_session_valid(next->session)) highlight_notice_release(next);
            else if (!prepare(next))
            {
                highlight_notice_requeue(next);
                retry_after_ns = now_ns + 250000000ULL;
            }
            else
            {
                // Session changes can race slow font preparation. Publish only
                // after validating again, without retaining a process pointer.
                if (!highlight_notice_session_valid(next->session))
                {
                    highlight_notice_release(next);
                    clear_cache();
                }
                else
                {
                    playing = next;
                    retry_after_ns = 0;
                    highlight_timeline_start(&timeline, now_ns, next->style == XHIGHLIGHT_WARNING);
                }
            }
        }
    }

    shown = {};
    if (playing || outgoing)
    {
        HighlightSample sample = highlight_timeline_sample(&timeline, now_ns);
        int minimum_width = 2 * kBorder + ((int)sht_img->scrx & 1);
        int width = animation_interpolate(minimum_width, final_width, (XAnimI32)sample.width);
        if ((width ^ (int)sht_img->scrx) & 1) ++width;
        shown = {((int)sht_img->scrx - width) / 2, kTop, width, sample.alpha, rendered_style, !sample.finished};
    }
    damage(previous);
}

void graphics_highlight_compose(SHEET_BUFFER *pixels, int x, int y, int width, int height)
{
    if (!shown.visible || !pixels || !glyph || width <= 0 || height <= 0) return;
    int left = MAX(x, shown.x), right = MIN(x + width, shown.x + shown.width);
    int top = MAX(y, shown.y), bottom = MIN(y + height, shown.y + kHeight);
    if (left >= right || top >= bottom) return;
    const Palette &palette = palettes[shown.style - 1];
    int text_left = shown.x + (shown.width - text_width) / 2 + glyph_left;
    int text_top = shown.y + (kHeight - reference_height) / 2 + glyph_top;
    for (int py = top; py < bottom; ++py)
    {
        for (int px = left; px < right; ++px)
        {
            bool edge = px < shown.x + kBorder || px >= shown.x + shown.width - kBorder;
            SHEET_BUFFER color = edge ? palette.edge : palette.background;
            int gx = px - text_left, gy = py - text_top;
            if (!edge && shown.alpha && gx >= 0 && gy >= 0 && gx < (int)glyph_width && gy < (int)glyph_height)
            {
                unsigned coverage = ((unsigned)glyph[(size_t)gy * glyph_width + gx] * shown.alpha + 32768U) >> 16;
                color.r = (uint8_t)((255U * coverage + color.r * (255U - coverage) + 127U) / 255U);
                color.g = (uint8_t)((255U * coverage + color.g * (255U - coverage) + 127U) / 255U);
                color.b = (uint8_t)((255U * coverage + color.b * (255U - coverage) + 127U) / 255U);
            }
            pixels[(size_t)(py - y) * width + px - x] = color;
        }
    }
}
