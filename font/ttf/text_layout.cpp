#include "stb_ttf.h"
#include <cpu/lock.h>
#include <krlibc.h>
#include <ttf.h>
#include <ttf_font.h>

extern stbtt_fontinfo font;
extern stbtt_fontinfo font_c;
SHEET_BUFFER LCD_AlphaBlend(SHEET_BUFFER foreground, SHEET_BUFFER background, uint8_t coverage);

namespace
{
int pixel_round(float value)
{
    return value < 0 ? (int)(value - 0.5f) : (int)(value + 0.5f);
}

int maximum(int a, int b) { return a > b ? a : b; }
int minimum(int a, int b) { return a < b ? a : b; }

bool valid_style(const XTextStyle *style, bool specified = false)
{
    return style && (style->font <= XTEXT_FONT_BOLD || (specified && style->font == XTEXT_FONT_SPECIFY)) &&
           style->size > 0 && style->size <= 256 &&
           style->unit <= XTEXT_SIZE_EM_PIXELS && style->anchor <= XTEXT_ANCHOR_LINE_TOP &&
           style->reference <= XTEXT_REFERENCE_HAN && style->reserved == 0;
}

struct LayoutFace
{
    TTFFontFace face = {};
    bool owned = false, valid = false;

    LayoutFace(const XTextStyle &style, const TTFFontFace *selected)
    {
        if (selected)
        {
            face = *selected;
            valid = face.info && face.info->data && face.info->numGlyphs > 0 && face.role <= XTEXT_FONT_BOLD;
        }
        else
        {
            owned = true;
            valid = ttf_font_acquire(style.font, &face) == 0;
        }
    }

    ~LayoutFace()
    {
        if (owned) ttf_font_release(&face);
    }
};

float font_scale(const XTextStyle &style, const stbtt_fontinfo *info)
{
    return style.unit == XTEXT_SIZE_EM_PIXELS ? stbtt_ScaleForMappingEmToPixels(info, (float)style.size)
                                            : stbtt_ScaleForPixelHeight(info, (float)style.size * 2.0f);
}

struct LayoutGlyph
{
    stbtt_fontinfo *info;
    int index;
    float scale, advance;
    bool fallback;
};

LayoutGlyph layout_glyph(const XTextStyle &style, stbtt_fontinfo *primary, int rune, int cell_width)
{
    LayoutGlyph result = {primary, stbtt_FindGlyphIndex(primary, rune), font_scale(style, primary), 0, false};
    // The bundled mono face covers only a subset of CJK and Latin. Reuse the
    // trusted UI face for missing translated glyphs, retaining terminal cells.
    if (!result.index && style.font == XTEXT_FONT_MONO && font.data && font.numGlyphs > 0)
    {
        int alternate = stbtt_FindGlyphIndex(&font, rune);
        if (alternate)
        {
            result.info = &font;
            result.index = alternate;
            result.scale = font_scale(style, &font);
            result.fallback = true;
            bool wide = (rune >= 0x1100 && rune <= 0x115f) || (rune >= 0x2e80 && rune <= 0xa4cf) ||
                        (rune >= 0xac00 && rune <= 0xd7a3) || (rune >= 0xf900 && rune <= 0xfaff) ||
                        (rune >= 0xff01 && rune <= 0xff60) || (rune >= 0xffe0 && rune <= 0xffe6) ||
                        (rune >= 0x20000 && rune <= 0x3fffd);
            result.advance = (float)(cell_width * (wide ? 2 : 1));
            int alternate_advance, bearing;
            stbtt_GetGlyphHMetrics(&font, alternate, &alternate_advance, &bearing);
            if (alternate_advance == 0) result.advance = 0; // Combining marks retain their zero advance.
            return result;
        }
    }
    int advance, bearing;
    stbtt_GetGlyphHMetrics(primary, result.index, &advance, &bearing);
    result.advance = advance * result.scale;
    return result;
}

struct CachedMetrics
{
    const unsigned char *data;
    uint64_t generation;
    XTextStyle style;
    XTextMetrics metrics;
};

CachedMetrics cache[128] = {};
unsigned cache_next = 0;
spin_t cache_lock = SPIN_INIT;

bool same_style(const XTextStyle &a, const XTextStyle &b)
{
    // Anchor affects only a run's ink bounds, never font calibration.
    return a.font == b.font && a.size == b.size && a.unit == b.unit && a.reference == b.reference;
}

// Measure actual gray coverage, rather than a font-wide bounding box or .notdef.
// Allocations and rasterization always happen outside the metadata spin lock.
bool reference_coverage(stbtt_fontinfo *info, float scale, int codepoint, int *top, int *bottom, bool *failed)
{
    int glyph = stbtt_FindGlyphIndex(info, codepoint);
    if (glyph == 0) { return false; }
    int left, y0, right, y1;
    stbtt_GetGlyphBitmapBox(info, glyph, scale, scale, &left, &y0, &right, &y1);
    int width = right - left, height = y1 - y0;
    if (width <= 0 || height <= 0) { return false; }
    if (width > 4096 || height > 4096) { *failed = true; return false; }
    unsigned char *mask = (unsigned char *)malloc((size_t)width * height);
    if (!mask) { *failed = true; return false; }
    stbtt_MakeGlyphBitmap(info, mask, width, height, width, scale, scale, glyph);
    int first = height, last = -1;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            if (mask[y * width + x]) {
                first = minimum(first, y);
                last = maximum(last, y);
            }
        }
    }
    free(mask);
    if (last < first) { return false; }
    *top = y0 + first;
    *bottom = y0 + last + 1;
    return true;
}

bool get_font_metrics(const XTextStyle &style, const TTFFontFace &selected, XTextMetrics *out)
{
    stbtt_fontinfo *info = selected.info;
    if (!info->data || info->numGlyphs <= 0) { return false; }
    spin_lock(&cache_lock);
    for (const CachedMetrics &entry : cache) {
        if (entry.data == info->data && entry.generation == selected.generation && same_style(entry.style, style)) {
            *out = entry.metrics;
            spin_unlock(&cache_lock);
            return true;
        }
    }
    spin_unlock(&cache_lock);

    XTextMetrics result = {};
    result.size = sizeof(result);
    result.version = XTEXT_VERSION;
    float scale = font_scale(style, info);
    int ascent, descent, gap;
    stbtt_GetFontVMetrics(info, &ascent, &descent, &gap);
    result.ascent = pixel_round(ascent * scale);
    result.descent = maximum(0, pixel_round(-descent * scale));
    result.line_gap = maximum(0, pixel_round(gap * scale));
    result.line_height = maximum(1, result.ascent + result.descent + result.line_gap);
    int top = -result.ascent, bottom = result.descent;
    bool have = false, failed = false;
    if (style.reference != XTEXT_REFERENCE_HAN) {
        have = reference_coverage(info, scale, 'H', &top, &bottom, &failed);
    }
    if (style.reference == XTEXT_REFERENCE_HAN ||
        (style.reference == XTEXT_REFERENCE_AUTO && style.font != XTEXT_FONT_MONO)) {
        int han_top, han_bottom;
        if (reference_coverage(info, scale, 0x7530, &han_top, &han_bottom, &failed)) {
            top = have ? minimum(top, han_top) : han_top;
            bottom = have ? maximum(bottom, han_bottom) : han_bottom;
            have = true;
        }
    }
    if (!have) { reference_coverage(info, scale, 'H', &top, &bottom, &failed); }
    result.reference_top = top;
    result.reference_bottom = bottom;
    int x_top, x_bottom;
    if (reference_coverage(info, scale, 'x', &x_top, &x_bottom, &failed)) { result.x_height = x_bottom - x_top; }
    if (failed) { return false; } // Never publish an OOM fallback as permanent calibration.
    int advance, bearing;
    stbtt_GetCodepointHMetrics(info, '0', &advance, &bearing);
    result.ch_width = maximum(1, pixel_round(advance * scale));

    spin_lock(&cache_lock);
    cache[cache_next] = {info->data, selected.generation, style, result};
    cache_next = (cache_next + 1) % (sizeof(cache) / sizeof(cache[0]));
    spin_unlock(&cache_lock);
    *out = result;
    return true;
}

int anchor_baseline(const XTextStyle &style, const XTextMetrics &metrics)
{
    if (style.anchor == XTEXT_ANCHOR_REFERENCE) { return -metrics.reference_top; }
    if (style.anchor == XTEXT_ANCHOR_LINE_TOP) { return metrics.ascent; }
    return 0;
}

struct Bounds
{
    int left, top, right, bottom;
    bool valid;

    void add(int x0, int y0, int x1, int y1)
    {
        if (x1 <= x0 || y1 <= y0) { return; }
        if (!valid) { left = x0; top = y0; right = x1; bottom = y1; valid = true; }
        else {
            left = minimum(left, x0); top = minimum(top, y0);
            right = maximum(right, x1); bottom = maximum(bottom, y1);
        }
    }

    void publish(XTextMetrics *metrics) const
    {
        metrics->ink_left = valid ? left : 0;
        metrics->ink_top = valid ? top : 0;
        metrics->ink_right = valid ? right : 0;
        metrics->ink_bottom = valid ? bottom : 0;
    }
};

constexpr uint64_t maximum_overlay_pixels = 65536;

struct Paint
{
    SHEET *sheet;
    SHEET_BUFFER *layers[ttf_text_composite_layers];
    size_t layer_pixels;
    unsigned layer_count, layer_limit;
    int64_t origin_x, origin_y;
    int left, top, right, bottom;
    SHEET_BUFFER color;
    Bounds dirty;

    ~Paint()
    {
        for (unsigned i = 0; i < layer_count; ++i) free(layers[i]);
    }

    bool add_layer()
    {
        if (layer_count >= layer_limit || layer_pixels > maximum_overlay_pixels / (layer_count + 1))
            return false;
        auto *pixels = static_cast<SHEET_BUFFER *>(calloc(layer_pixels, sizeof(SHEET_BUFFER)));
        if (!pixels) return false;
        layers[layer_count++] = pixels;
        return true;
    }
};

bool paint_glyph(Paint &paint, stbtt_fontinfo *info, float scale, int glyph, int x, int y,
                 int x0, int y0, int x1, int y1)
{
    int64_t gx = paint.origin_x + x, gy = paint.origin_y + y;
    int64_t left = gx + x0, top = gy + y0, right = gx + x1, bottom = gy + y1;
    if (left < paint.left) { left = paint.left; }
    if (top < paint.top) { top = paint.top; }
    if (right > paint.right) { right = paint.right; }
    if (bottom > paint.bottom) { bottom = paint.bottom; }
    if (right <= left || bottom <= top || paint.color.a == 0) { return true; }
    int width = x1 - x0, height = y1 - y0;
    if (width > 4096 || height > 4096) { return false; }
    unsigned char *mask = (unsigned char *)malloc((size_t)width * height);
    if (!mask) { return false; }
    stbtt_MakeGlyphBitmap(info, mask, width, height, width, scale, scale, glyph);
    SHEET_BUFFER *pixels = (SHEET_BUFFER *)paint.sheet->buffer;
    for (int64_t row = top; row < bottom; ++row) {
        for (int64_t col = left; col < right; ++col) {
            unsigned char alpha = mask[(row - gy - y0) * width + col - gx - x0];
            if (!alpha) { continue; }
            if (paint.layer_count)
            {
                const uint8_t effective = (uint32_t(paint.color.a) * alpha + 127) / 255;
                if (effective)
                {
                    const size_t index = (row - paint.top) * (paint.right - paint.left) + col - paint.left;
                    unsigned layer = 0;
                    // Only the operations that touch the same pixel have a
                    // dependency. Preserve their exact order across layers.
                    while (layer < paint.layer_count && paint.layers[layer][index].a) ++layer;
                    if (layer == paint.layer_count && !paint.add_layer())
                    {
                        free(mask);
                        return false;
                    }
                    paint.layers[layer][index] = {paint.color.r, paint.color.g, paint.color.b, effective};
                }
            }
            else
            {
                size_t index = (size_t)row * paint.sheet->width + col;
                pixels[index] = LCD_AlphaBlend(paint.color, pixels[index], alpha);
            }
            paint.dirty.add((int)(col - paint.origin_x), (int)(row - paint.origin_y),
                            (int)(col - paint.origin_x + 1), (int)(row - paint.origin_y + 1));
        }
    }
    free(mask);
    return true;
}

// The same fractional pen, kerning, controls and anchor drive measurement and paint.
// Clip only coverage at the end; a clipped prefix must not change subsequent positions.
bool layout(const XTextStyle &style, stbtt_fontinfo *info, const char *text, XTextMetrics *metrics, Paint *paint)
{
    if (!text) { return true; }
    float pen = 0;
    stbtt_fontinfo *previous_face = nullptr;
    int previous = 0, line_y = anchor_baseline(style, *metrics), advance = 0;
    Bounds bounds = {};
    unsigned bytes = 0;
    while (*text) {
        if (++metrics->glyphs > 65536 || bytes >= 262144) { return false; }
        Rune rune;
        int count = chartorune(&rune, text);
        if (count <= 0 || count > 4) { return false; }
        text += count;
        bytes += count;
        if (rune == '\n' || rune == '\r') {
            advance = maximum(advance, pixel_round(pen));
            pen = 0; previous = 0;
            if (rune == '\n') { line_y += metrics->line_height; }
            continue;
        }
        if (rune == '\t') {
            int tab = maximum(1, metrics->ch_width * 4);
            pen = (float)(((int)pen / tab + 1) * tab);
            previous = 0;
            continue;
        }
        if (rune < 32 || rune == 127) { continue; }
        LayoutGlyph glyph = layout_glyph(style, info, rune, metrics->ch_width);
        if (previous && previous_face == glyph.info && !glyph.fallback)
            pen += stbtt_GetGlyphKernAdvance(glyph.info, previous, glyph.index) * glyph.scale;
        int x0, y0, x1, y1;
        stbtt_GetGlyphBitmapBox(glyph.info, glyph.index, glyph.scale, glyph.scale, &x0, &y0, &x1, &y1);
        int px = pixel_round(pen);
        bounds.add(px + x0, line_y + y0, px + x1, line_y + y1);
        if (paint && x1 > x0 && y1 > y0 &&
            !paint_glyph(*paint, glyph.info, glyph.scale, glyph.index, px, line_y, x0, y0, x1, y1)) { return false; }
        pen += glyph.advance;
        previous = glyph.index;
        previous_face = glyph.fallback ? nullptr : glyph.info;
        if (pen < -16777216.0f || pen > 16777216.0f || line_y > 16777216) { return false; }
    }
    metrics->advance_x = maximum(advance, pixel_round(pen));
    bounds.publish(metrics);
    return true;
}

XTextStyle native_style(int size, bool mono)
{
    return {mono ? XTEXT_FONT_MONO : XTEXT_FONT_UI, (uint32_t)size, XTEXT_SIZE_NATIVE,
            XTEXT_ANCHOR_REFERENCE, XTEXT_REFERENCE_AUTO, 0};
}

uint32_t packed_color(SHEET_BUFFER color)
{
    return ((uint32_t)color.a << 24) | ((uint32_t)color.r << 16) | ((uint32_t)color.g << 8) | color.b;
}
}

bool ttf_text_metrics(const XTextStyle *style, const char *text, XTextMetrics *metrics)
{
    return ttf_text_metrics(style, text, metrics, nullptr);
}

bool ttf_text_metrics(const XTextStyle *style, const char *text, XTextMetrics *metrics, const TTFFontFace *selected)
{
    if (!valid_style(style, selected != nullptr) || !metrics) return false;
    LayoutFace lease(*style, selected);
    if (!lease.valid) return false;
    XTextStyle resolved = *style;
    resolved.font = lease.face.role;
    if (!get_font_metrics(resolved, lease.face, metrics)) return false;
    return layout(resolved, lease.face.info, text, metrics, nullptr);
}

bool ttf_text_position(const XTextStyle *style, const char *text, uint32_t byte_offset, XTextMetrics *metrics)
{
    return ttf_text_position(style, text, byte_offset, metrics, nullptr);
}

bool ttf_text_position(const XTextStyle *style, const char *text, uint32_t byte_offset, XTextMetrics *metrics,
                       const TTFFontFace *selected)
{
    if (!text || !valid_style(style, selected != nullptr) || !metrics || byte_offset > 262144) return false;
    LayoutFace lease(*style, selected);
    if (!lease.valid) return false;
    XTextStyle resolved = *style;
    resolved.font = lease.face.role;
    if (!get_font_metrics(resolved, lease.face, metrics)) return false;
    stbtt_fontinfo *info = lease.face.info;
    float pen = 0;
    stbtt_fontinfo *previous_face = nullptr;
    unsigned offset = 0, glyphs = 0;
    int previous = 0;
    while (*text) {
        if (++glyphs > 65536) { return false; }
        Rune rune;
        int count = chartorune(&rune, text);
        if (count <= 0 || count > 4 || offset > byte_offset) { return false; }
        LayoutGlyph glyph = {};
        if (rune >= 32 && rune != 127)
        {
            glyph = layout_glyph(resolved, info, rune, metrics->ch_width);
            if (previous && previous_face == glyph.info && !glyph.fallback)
                pen += stbtt_GetGlyphKernAdvance(glyph.info, previous, glyph.index) * glyph.scale;
        }
        // Include the pair's adjustment before reporting the next glyph origin.
        if (offset == byte_offset) { metrics->advance_x = pixel_round(pen); return true; }
        if (offset + count > byte_offset) { return false; }
        if (rune == '\n' || rune == '\r') { pen = 0; previous = 0; }
        else if (rune == '\t') {
            int tab = maximum(1, metrics->ch_width * 4);
            pen = (float)(((int)pen / tab + 1) * tab); previous = 0;
        }
        else if (rune >= 32 && rune != 127) {
            pen += glyph.advance;
            previous = glyph.index;
            previous_face = glyph.fallback ? nullptr : glyph.info;
        }
        text += count; offset += count;
        if (pen < -16777216.0f || pen > 16777216.0f) { return false; }
    }
    if (offset != byte_offset) { return false; }
    metrics->advance_x = pixel_round(pen);
    return true;
}

bool ttf_text_draw(SHEET *sheet, const XTextRequest *request, const char *text, XTextMetrics *metrics)
{
    return ttf_text_draw(sheet, request, text, metrics, nullptr);
}

bool ttf_text_draw(SHEET *sheet, const XTextRequest *request, const char *text, XTextMetrics *metrics,
                   const TTFFontFace *selected)
{
    return ttf_text_draw(sheet, request, text, metrics, selected, nullptr);
}

bool ttf_text_draw(SHEET *sheet, const XTextRequest *request, const char *text, XTextMetrics *metrics,
                   const TTFFontFace *selected, TTFTextComposite composite, void *context, unsigned maximum_layers)
{
    XTextMetrics local_metrics;
    if (!metrics) { metrics = &local_metrics; }
    if (!sheet || !sheet->buffer || !request || !valid_style(&request->style, selected != nullptr)) return false;
    LayoutFace lease(request->style, selected);
    if (!lease.valid) return false;
    XTextStyle resolved = request->style;
    resolved.font = lease.face.role;
    if (!ttf_text_metrics(&resolved, text, metrics, &lease.face)) return false;
    int shift = (request->flags & XTEXT_INK_LEFT) ? -metrics->ink_left : 0;
    Paint paint = {};
    paint.sheet = sheet;
    paint.origin_x = (int64_t)request->x + shift;
    paint.origin_y = request->y;
    paint.right = sheet->width;
    paint.bottom = sheet->height;
    paint.color = {(uint8_t)(request->color >> 16), (uint8_t)(request->color >> 8),
                   (uint8_t)request->color, (uint8_t)(request->color >> 24)};
    if (request->flags & XTEXT_CLIP) {
        int64_t right = (int64_t)request->clip_x + maximum(0, request->clip_width);
        int64_t bottom = (int64_t)request->clip_y + maximum(0, request->clip_height);
        paint.left = maximum(0, request->clip_x);
        paint.top = maximum(0, request->clip_y);
        if (right < paint.right) { paint.right = (int)right; }
        if (bottom < paint.bottom) { paint.bottom = (int)bottom; }
    }
    if (composite)
    {
        // Bound the allocation by visible ink. Large runs retain the ordinary CPU path.
        const int64_t ink_left = paint.origin_x + metrics->ink_left, ink_top = paint.origin_y + metrics->ink_top;
        const int64_t ink_right = paint.origin_x + metrics->ink_right, ink_bottom = paint.origin_y + metrics->ink_bottom;
        const int64_t left = ink_left > paint.left ? ink_left : paint.left;
        const int64_t top = ink_top > paint.top ? ink_top : paint.top;
        const int64_t right = ink_right < paint.right ? ink_right : paint.right;
        const int64_t bottom = ink_bottom < paint.bottom ? ink_bottom : paint.bottom;
        if (left >= right || top >= bottom || !paint.color.a)
        {
            paint.dirty.publish(metrics);
            return true;
        }
        const uint64_t pixels = uint64_t(right - left) * uint64_t(bottom - top);
        if (pixels > maximum_overlay_pixels) return false;
        paint.layer_pixels = size_t(pixels);
        paint.layer_limit = maximum_layers < ttf_text_composite_layers ? maximum_layers : ttf_text_composite_layers;
        if (!paint.add_layer()) return false;
        paint.left = int(left);
        paint.top = int(top);
        paint.right = int(right);
        paint.bottom = int(bottom);
    }
    XTextMetrics drawn;
    bool success = get_font_metrics(resolved, lease.face, &drawn) &&
                   layout(resolved, lease.face.info, text, &drawn, &paint);
    if (paint.layer_count && success && paint.dirty.valid)
        success = composite(sheet, paint.left, paint.top, paint.right - paint.left, paint.bottom - paint.top,
                            paint.layers, paint.layer_count, context);
    if (!success) return false;
    paint.dirty.publish(metrics);
    if (paint.dirty.valid) { metrics->ink_left += shift; metrics->ink_right += shift; }
    return true;
}

void ttf_text_forget_font(const unsigned char *data, uint64_t generation)
{
    spin_lock(&cache_lock);
    for (CachedMetrics &entry : cache)
        if (entry.data == data && entry.generation == generation) entry = {};
    spin_unlock(&cache_lock);
}

bool text_measure(const char *text, int size, bool mono, XTextMetrics *metrics)
{
    XTextStyle style = native_style(size, mono);
    return ttf_text_metrics(&style, text, metrics);
}

int text_measure_advance(const char *text, int size, bool mono)
{
    XTextMetrics metrics;
    return text_measure(text, size, mono, &metrics) ? metrics.advance_x : 0;
}

int text_prefix_advance(const char *text, size_t bytes, int size, bool mono)
{
    XTextStyle style = native_style(size, mono);
    XTextMetrics metrics;
    return bytes <= 262144 && ttf_text_position(&style, text, (uint32_t)bytes, &metrics) ? metrics.advance_x : 0;
}

bool text_draw_label(SHEET *sheet, const char *text, SHEET_BUFFER color, int x, int y, int size, bool mono)
{
    XTextRequest request = {};
    request.style = native_style(size, mono);
    request.flags = XTEXT_INK_LEFT;
    request.x = x; request.y = y; request.color = packed_color(color);
    XTextMetrics metrics;
    return ttf_text_draw(sheet, &request, text, &metrics);
}

bool text_draw_centered(SHEET *sheet, const char *text, SHEET_BUFFER color, int x, int y, int width,
                        int height, int size, bool mono)
{
    XTextMetrics metrics;
    if (!text_measure(text, size, mono, &metrics)) { return false; }
    XTextRequest request = {};
    request.style = native_style(size, mono);
    request.style.anchor = XTEXT_ANCHOR_BASELINE;
    request.x = x + (width - metrics.advance_x) / 2;
    request.y = y + (height - (metrics.reference_bottom - metrics.reference_top)) / 2 - metrics.reference_top;
    request.color = packed_color(color);
    request.flags = XTEXT_CLIP;
    request.clip_x = x; request.clip_y = y; request.clip_width = width; request.clip_height = height;
    return ttf_text_draw(sheet, &request, text, &metrics);
}
