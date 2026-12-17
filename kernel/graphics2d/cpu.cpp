#include "internal.h"
#include <graphics/accel2d_device_frame.h>

namespace {
static int64_t minimum(int64_t first, int64_t second)
{
    return first < second ? first : second;
}

} // namespace

G2DRegion g2d_clip_region(const G2DOperation &op)
{
    G2DRegion region = {op.rect.x, op.rect.y, op.dst_x, op.dst_y, op.rect.width, op.rect.height};
    if (op.type == G2D_OP_FILL)
    {
        region.dx = region.sx;
        region.dy = region.sy;
    }
    else
    {
        if (region.sx < 0)
        {
            region.width += region.sx;
            region.dx    -= region.sx;
            region.sx     = 0;
        }
        if (region.sy < 0)
        {
            region.height += region.sy;
            region.dy     -= region.sy;
            region.sy      = 0;
        }
    }
    if (region.dx < 0)
    {
        region.width += region.dx;
        region.sx    -= region.dx;
        region.dx     = 0;
    }
    if (region.dy < 0)
    {
        region.height += region.dy;
        region.sy     -= region.dy;
        region.dy      = 0;
    }
    region.width  = minimum(region.width, (int64_t)op.dst->desc.width - region.dx);
    region.height = minimum(region.height, (int64_t)op.dst->desc.height - region.dy);
    if (op.type != G2D_OP_FILL)
    {
        region.width  = minimum(region.width, (int64_t)op.src->desc.width - region.sx);
        region.height = minimum(region.height, (int64_t)op.src->desc.height - region.sy);
    }
    return region;
}

namespace {
static uint64_t pixel_offset(const G2DSurfaceView &view, int64_t x, int64_t y)
{
    return uint64_t(y) * view.desc.stride_bytes + uint64_t(x) * 4;
}

static uint8_t *pixel_at(const G2DSurfaceView &view, int64_t x, int64_t y)
{
    return (uint8_t *)view.pixels + pixel_offset(view, x, y);
}

static G2DColor read_color(const uint8_t *pixel, uint32_t format)
{
    if (format == G2D_RGBA8888) return {pixel[0], pixel[1], pixel[2], pixel[3]};
    return {pixel[2], pixel[1], pixel[0], pixel[3]};
}

static void write_color(uint8_t *pixel, uint32_t format, G2DColor color)
{
    pixel[0] = format == G2D_RGBA8888 ? color.r : color.b;
    pixel[1] = color.g;
    pixel[2] = format == G2D_RGBA8888 ? color.b : color.r;
    pixel[3] = color.a;
}

static bool regions_overlap(const G2DOperation &op, const G2DRegion &region, bool managed = false)
{
    // Each managed surface owns independent storage. Relative offsets also
    // work before a self-copy's CPU allocation exists.
    if (managed && op.src != op.dst) return false;
    uintptr_t source      = (managed ? 0 : (uintptr_t)op.src->pixels) + pixel_offset(*op.src, region.sx, region.sy);
    uintptr_t target      = (managed ? 0 : (uintptr_t)op.dst->pixels) + pixel_offset(*op.dst, region.dx, region.dy);
    uint64_t  row_bytes   = (uint64_t)region.width * 4;
    uint64_t  source_span = (uint64_t)(region.height - 1) * op.src->desc.stride_bytes + row_bytes;
    uint64_t  target_span = (uint64_t)(region.height - 1) * op.dst->desc.stride_bytes + row_bytes;
    // Conservative across row padding. No pointer comparisons/subtraction between unrelated allocations.
    return source < target + target_span && target < source + source_span;
}

static void move_row(uint8_t *destination, const uint8_t *source, uint64_t bytes)
{
    uintptr_t target = (uintptr_t)destination, from = (uintptr_t)source;
    if (target == from) return;
    if ((target < from && from - target >= bytes) || (target > from && target - from >= bytes))
    {
        memcpy(destination, source, (__SIZE_TYPE__)bytes);
    }
    else if (target < from)
    {
        for (uint64_t offset = 0; offset < bytes; ++offset)
            destination[offset] = source[offset];
    }
    else
    {
        for (uint64_t offset = bytes; offset; --offset)
            destination[offset - 1] = source[offset - 1];
    }
}

static G2DColor blend_sheet(G2DColor foreground, G2DColor background, bool peek)
{
    if (!peek)
    {
        if (!foreground.a) return background;
        if (foreground.a == 255) return foreground;
    }
    uint32_t alpha = foreground.a, inverse = 255 - alpha;
    background.r = (uint8_t)((foreground.r * alpha + background.r * inverse) >> 8);
    background.g = (uint8_t)((foreground.g * alpha + background.g * inverse) >> 8);
    background.b = (uint8_t)((foreground.b * alpha + background.b * inverse) >> 8);
    return background;
}

} // namespace

G2DColor g2d_blend_coverage(G2DColor foreground, G2DColor background, uint8_t coverage)
{
    // Keep every division in the same place as the active integer LCD_AlphaBlend implementation.
    uint32_t alpha             = ((uint32_t)foreground.a * coverage + 127) / 255;
    uint32_t destination_alpha = background.a;
    if (!alpha) return background;
    if (alpha == 255) return foreground;
    uint32_t inverse      = 255 - alpha;
    uint32_t output_alpha = alpha + (destination_alpha * inverse + 127) / 255;
    if (!output_alpha) return {0, 0, 0, 0};
    G2DColor result = background;
    result.r = (uint8_t)(((uint32_t)foreground.r * alpha + (uint32_t)background.r * destination_alpha * inverse / 255 +
                          output_alpha / 2) /
                         output_alpha);
    result.g = (uint8_t)(((uint32_t)foreground.g * alpha + (uint32_t)background.g * destination_alpha * inverse / 255 +
                          output_alpha / 2) /
                         output_alpha);
    result.b = (uint8_t)(((uint32_t)foreground.b * alpha + (uint32_t)background.b * destination_alpha * inverse / 255 +
                          output_alpha / 2) /
                         output_alpha);
    result.a = (uint8_t)output_alpha;
    return result;
}

static G2DStatus query_operation(const G2DOperation *operation, bool managed, bool deferred_destination)
{
    if (!operation) return G2D_INVALID;
    const G2DOperation &op = *operation;
    if (op.type != G2D_OP_FILL && op.type != G2D_OP_BLIT && op.type != G2D_OP_COMPOSITE) return G2D_UNSUPPORTED;
    uint32_t  destination_access = op.type == G2D_OP_COMPOSITE ? G2D_ACCESS_READ_WRITE : G2D_ACCESS_WRITE;
    G2DStatus status             = g2d_check_view(op.dst, destination_access, !managed && !deferred_destination);
    if (status != G2D_OK) return status;
    if (op.type == G2D_OP_FILL) return op.mode == 0 ? G2D_OK : G2D_UNSUPPORTED;
    status = g2d_check_view(op.src, G2D_ACCESS_READ, !managed);
    if (status != G2D_OK) return status;
    if (op.type == G2D_OP_BLIT)
    {
        if (op.mode > G2D_COPY_RGB_OPAQUE || op.alpha_threshold > 255) return G2D_UNSUPPORTED;
    }
    else
    {
        if (op.mode > G2D_BLEND_LEGACY_PEEK_RESOLVE || op.src->desc.alpha_mode != G2D_ALPHA_STRAIGHT ||
            op.dst->desc.alpha_mode != G2D_ALPHA_STRAIGHT)
            return G2D_UNSUPPORTED;
    }
    G2DRegion region = g2d_clip_region(op);
    if (region.width <= 0 || region.height <= 0) return G2D_OK;
    if (!deferred_destination && regions_overlap(op, region, managed) &&
        (op.type == G2D_OP_COMPOSITE || op.src->desc.stride_bytes != op.dst->desc.stride_bytes ||
         op.src->desc.format != op.dst->desc.format))
        return G2D_UNSUPPORTED;
    return G2D_OK;
}

G2DStatus g2d_query_operation(const G2DOperation *operation, bool managed)
{
    return query_operation(operation, managed, false);
}

G2DStatus g2d_query_recording(const G2DOperation *operation)
{
    const bool deferred = operation && operation->dst && !operation->dst->pixels;
    return query_operation(operation, false, deferred);
}

G2DStatus g2d_query_cpu(const G2DOperation *operation)
{
    return g2d_query_operation(operation, false);
}

G2DStatus g2d_execute(const G2DOperation *operation)
{
    G2DStatus status = g2d_query_cpu(operation);
    if (status != G2D_OK) return status;
    const G2DOperation &op     = *operation;
    G2DRegion           region = g2d_clip_region(op);
    if (region.width <= 0 || region.height <= 0) return G2D_OK;
    uint64_t row_bytes = (uint64_t)region.width * 4;
    if (op.type == G2D_OP_FILL)
    {
        uint8_t *first = pixel_at(*op.dst, region.dx, region.dy);
        for (int64_t x = 0; x < region.width; ++x)
            write_color(first + x * 4, op.dst->desc.format, op.color);
        for (int64_t y = 1; y < region.height; ++y)
            memcpy(pixel_at(*op.dst, region.dx, region.dy + y), first, (__SIZE_TYPE__)row_bytes);
        return G2D_OK;
    }

    bool overlap = regions_overlap(op, region);
    bool reverse = overlap && (uintptr_t)pixel_at(*op.dst, region.dx, region.dy) >
                                  (uintptr_t)pixel_at(*op.src, region.sx, region.sy);
    bool same_format = op.src->desc.format == op.dst->desc.format;
    for (int64_t row = 0; row < region.height; ++row)
    {
        int64_t        y           = reverse ? region.height - row - 1 : row;
        uint8_t       *destination = pixel_at(*op.dst, region.dx, region.dy + y);
        const uint8_t *source      = pixel_at(*op.src, region.sx, region.sy + y);
        if (op.type == G2D_OP_BLIT && op.mode == G2D_COPY_RGBA && same_format)
        {
            move_row(destination, source, row_bytes);
            continue;
        }
        for (int64_t column = 0; column < region.width; ++column)
        {
            int64_t  x          = reverse ? region.width - column - 1 : column;
            G2DColor foreground = read_color(source + x * 4, op.src->desc.format);
            if (op.type == G2D_OP_BLIT)
            {
                if (op.mode == G2D_COPY_ALPHA_TEST && foreground.a <= op.alpha_threshold) continue;
                if (op.mode == G2D_COPY_RGB_ZERO_ALPHA) foreground.a = 0;
                if (op.mode == G2D_COPY_RGB_OPAQUE) foreground.a = 255;
                write_color(destination + x * 4, op.dst->desc.format, foreground);
                continue;
            }
            if (op.mode != G2D_BLEND_LEGACY_PEEK && op.mode != G2D_BLEND_LEGACY_PEEK_RESOLVE)
            {
                if (!foreground.a) continue;
                if (foreground.a == 255 && same_format)
                {
                    // Preserve the old compositor's fast path for opaque runs.
                    int64_t count = 1;
                    while (column + count < region.width && source[(x + count) * 4 + 3] == 255)
                        ++count;
                    memcpy(destination + x * 4, source + x * 4, (__SIZE_TYPE__)(count * 4));
                    column += count - 1;
                    continue;
                }
            }
            G2DColor background = read_color(destination + x * 4, op.dst->desc.format);
            G2DColor result;
            switch (op.mode)
            {
            case G2D_BLEND_LEGACY_SHEET:
            case G2D_BLEND_LEGACY_PEEK:
                result = blend_sheet(foreground, background, op.mode == G2D_BLEND_LEGACY_PEEK);
                break;
            case G2D_BLEND_LEGACY_SHEET_MASK:
                result = blend_sheet(foreground, background, false);
                if (foreground.a < 255) result.a = background.a >= 128 ? 254 : 1;
                break;
            case G2D_BLEND_LEGACY_PEEK_RESOLVE:
                if (background.a != 1 && background.a != 254) continue;
                result = blend_sheet(foreground, background, true);
                result.a ^= 1;
                break;
            default:
                result = g2d_blend_coverage(foreground, background,
                                            op.mode == G2D_BLEND_LEGACY_COVERAGE ? foreground.a : 255);
                break;
            }
            write_color(destination + x * 4, op.dst->desc.format, result);
        }
    }
    return G2D_OK;
}

G2DStatus g2d_fill_rect(G2DSurfaceView *dst, const G2DRect *rect, G2DColor color)
{
    if (!rect) return G2D_INVALID;
    G2DOperation operation = {};
    operation.type         = G2D_OP_FILL;
    operation.dst          = dst;
    operation.rect         = *rect;
    operation.color        = color;
    return g2d_execute(&operation);
}

G2DStatus g2d_blit(G2DSurfaceView *dst, int32_t dst_x, int32_t dst_y, const G2DSurfaceView *src, const G2DRect *rect,
                   uint32_t mode, uint32_t alpha_threshold)
{
    if (!rect) return G2D_INVALID;
    G2DOperation operation    = {};
    operation.type            = G2D_OP_BLIT;
    operation.mode            = mode;
    operation.dst             = dst;
    operation.src             = src;
    operation.rect            = *rect;
    operation.dst_x           = dst_x;
    operation.dst_y           = dst_y;
    operation.alpha_threshold = alpha_threshold;
    return g2d_execute(&operation);
}

G2DStatus g2d_composite(G2DSurfaceView *dst, int32_t dst_x, int32_t dst_y, const G2DSurfaceView *src,
                        const G2DRect *rect, uint32_t mode)
{
    if (!rect) return G2D_INVALID;
    G2DOperation operation = {};
    operation.type         = G2D_OP_COMPOSITE;
    operation.mode         = mode;
    operation.dst          = dst;
    operation.src          = src;
    operation.rect         = *rect;
    operation.dst_x        = dst_x;
    operation.dst_y        = dst_y;
    return g2d_execute(&operation);
}
