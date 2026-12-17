// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_image.h>
#include <graphics/gpu_runtime.h>
#include <graphics/rect_partition.h>
#include <graphics/render_capture.h>
#include <graphics/retained_image.h>
#include <graphics/sheet.h>
#include <graphics/window/paint.h>
#include <graphics/window/window.h>
#include <graphics/window_gpu.h>
#include <graphics/window_gpu_abi.h>
#include <proto.hpp>
#include <syscall/xapi_user.h>

extern "C" G2DStatus g2d_readback_image_region(G2DSurface *, const G2DRect *, G2DSurface **) __attribute__((weak));
extern "C" G2DStatus g2d_readback_image_checked(G2DSurface *) __attribute__((weak));

namespace {
struct Slot
{
    SHEET         *sheet;
    uint64_t       generation;
    WindowGpuLayer layer;
};

// This registry extends the product compositor without changing SHEET or
// WINDOWLS layout. All slot accesses use the existing sheet metadata lock.
constexpr unsigned maximum_gpu_windows = 64;
Slot               slots[maximum_gpu_windows];

Slot *find_slot(const SHEET *sheet)
{
    if (!sheet) return nullptr;
    for (auto &slot : slots)
        if (slot.sheet == sheet) return &slot;
    return nullptr;
}

int image_error(G2DStatus status)
{
    if (status == G2D_NO_MEMORY) return -ENOMEM;
    if (status == G2D_BUSY || status == G2D_PENDING) return -EAGAIN;
    if (status == G2D_UNSUPPORTED) return -EOPNOTSUPP;
    return -EIO;
}

void copy_window_gpu_row(SHEET_BUFFER *target, const uint8_t *source, uint32_t width, uint32_t format,
                         bool preserve_alpha)
{
    if (format == G2D_RGBA8888 && preserve_alpha)
    {
        memcpy(target, source, size_t(width) * sizeof(*target));
        return;
    }
    const unsigned red = format == G2D_BGRA8888 ? 2 : 0;
    for (uint32_t x = 0; x < width; ++x, source += 4)
        target[x] = {source[red], source[1], source[2 - red], preserve_alpha ? source[3] : uint8_t(255)};
}

WINDOWLS *owned_window(uint64_t handle, pcb_t owner)
{
    if (!handle || !owner || !xwmii) return nullptr;
    for (WINDOWLS *window = xwmii->start; window; window = window->next)
        if (window->ime_user_handle == handle && window->w_task && window->w_task->parent_group == owner) return window;
    return nullptr;
}

int read_image(uint64_t address)
{
    tcb_t task = get_current_task();
    if (!task || !task->parent_group) return -EBADF;
    XWindowGpuRead request{};
    if (!copy_from_user_pagedir(task->parent_group->pagedir, &request, (void *)address, sizeof(request)))
        return -EFAULT;
    if (request.version != XWINDOW_GPU_VERSION || request.flags || request.reserved || !request.pixels) return -EINVAL;
    GfxCapturedImage *image  = nullptr;
    int               result = gfx_captured_image_acquire_fd(request.image_fd, &image);
    if (result) return result;
    G2DSurface    *surface = gfx_captured_image_surface(image);
    G2DSurfaceDesc desc{};
    G2DStatus      status = g2d_surface_describe(surface, &desc);
    if (status != G2D_OK || request.width != desc.width || request.height != desc.height ||
        uint64_t(desc.width) * desc.height * 4 > 64ULL * 1024 * 1024 ||
        request.pixels > ~uint64_t(0) - uint64_t(desc.width) * desc.height * 4)
    {
        gfx_captured_image_release(image);
        return -EINVAL;
    }
    status = g2d_readback_image(surface);
    G2DSurfaceMap map{};
    if (status == G2D_OK) status = g2d_cpu_wait_begin(surface, G2D_ACCESS_READ, &map, 1000000000ULL);
    if (status != G2D_OK)
    {
        gfx_captured_image_release(image);
        return image_error(status);
    }
    auto *row = static_cast<uint8_t *>(malloc(size_t(desc.width) * 4));
    if (!row) result = -ENOMEM;
    for (uint32_t y = 0; !result && y < desc.height; ++y)
    {
        const auto    *source = static_cast<const uint8_t *>(map.view.pixels) + uint64_t(y) * desc.stride_bytes;
        const unsigned red    = desc.format == G2D_BGRA8888 ? 2 : 0;
        for (uint32_t x = 0; x < desc.width; ++x)
        {
            row[x * 4]     = source[x * 4 + 2 - red];
            row[x * 4 + 1] = source[x * 4 + 1];
            row[x * 4 + 2] = source[x * 4 + red];
            row[x * 4 + 3] = source[x * 4 + 3];
        }
        if (!copy_to_user_pagedir(task->parent_group->pagedir, (void *)(request.pixels + uint64_t(y) * desc.width * 4),
                                  row, size_t(desc.width) * 4))
            result = -EFAULT;
    }
    free(row);
    g2d_cpu_end(&map, nullptr);
    gfx_captured_image_release(image);
    return result;
}

void clear_client_padding(WINDOWLS *window, uint32_t width, uint32_t height, uint32_t left, uint32_t top)
{
    // The window gate excludes scene capture and paint/resize publication.
    // Only bounded pixel writes occur under each metadata-lock interval; no
    // source-image readback, rendering, allocation or blocking work is needed.
    SHEET *sheet = window->w_sheet;
    for (uint32_t y = 0; y < window->height;)
    {
        uint32_t budget = 65536 / sizeof(SHEET_BUFFER);
        lock_sheet_manager();
        while (y < window->height)
        {
            uint32_t first = y < height ? width : 0;
            uint32_t count = window->width - first;
            if (count > budget) break;
            auto *row = static_cast<SHEET_BUFFER *>(sheet->buffer) + size_t(y + top) * sheet->width + left;
            for (uint32_t x = first; x < window->width; ++x)
                row[x] = {0, 0, 0, 255};
            budget -= count;
            ++y;
        }
        unlock_sheet_manager();
    }
}
} // namespace

bool window_gpu_snapshot_locked(const SHEET *sheet, WindowGpuLayer *layer)
{
    if (!layer) return false;
    *layer     = {};
    Slot *slot = find_slot(sheet);
    if (!slot || slot->generation != sheet->buffer_generation) return false;
    *layer = slot->layer;
    gfx_retained_image_retain(layer->image);
    return true;
}

const WindowGpuLayer *window_gpu_layer_locked(const SHEET *sheet)
{
    Slot *slot = find_slot(sheet);
    return slot && slot->generation == sheet->buffer_generation ? &slot->layer : nullptr;
}

GfxRetainedImage *window_gpu_detach_locked(const SHEET *sheet)
{
    Slot *slot = find_slot(sheet);
    if (!slot) return nullptr;
    GfxRetainedImage *image = slot->layer.image;
    *slot                   = {};
    return image;
}

void window_gpu_release_layer(WindowGpuLayer *layer)
{
    if (!layer) return;
    gfx_retained_image_release(layer->image);
    *layer = {};
}

bool window_gpu_publish_paint_locked(SHEET *sheet, const WindowGpuLayer &layer, GfxRetainedImage **retired)
{
    if (!sheet || !layer.image || !layer.preserve_alpha || !retired) return false;
    *retired   = nullptr;
    Slot *slot = find_slot(sheet);
    if (!slot)
        for (auto &candidate : slots)
            if (!candidate.sheet)
            {
                slot = &candidate;
                break;
            }
    if (!slot) return false;
    gfx_retained_image_retain(layer.image);
    *retired = slot->layer.image;
    ++sheet->buffer_generation;
    *slot = {sheet, sheet->buffer_generation, layer};
    sheet_manager_note_mutation();
    return true;
}

GfxRetainedImage *window_gpu_resize_locked(const SHEET *sheet, uint64_t old_generation, uint32_t width,
                                          uint32_t height, int32_t x, int32_t y)
{
    Slot *slot = find_slot(sheet);
    if (!slot || slot->generation != old_generation) return nullptr;
    auto &layer = slot->layer;
    const G2DRect old_area{layer.x, layer.y, layer.source.width, layer.source.height};
    const G2DRect retained = gpu::intersect_rectangles(old_area, {x, y, width, height});
    if (!retained.width) return window_gpu_detach_locked(sheet);
    slot->generation = sheet->buffer_generation;
    layer.source.x += retained.x - layer.x;
    layer.source.y += retained.y - layer.y;
    layer.source.width = retained.width;
    layer.source.height = retained.height;
    layer.x = retained.x;
    layer.y = retained.y;
    return nullptr;
}

G2DStatus window_gpu_readback(const WindowGpuLayer &layer)
{
    G2DSurface *surface = gfx_retained_image_surface(layer.image);
    if (layer.recover_on_loss && g2d_readback_image_checked) return g2d_readback_image_checked(surface);
    return g2d_readback_image(surface);
}

void window_gpu_retire_lost(const WindowGpuLayer &lost)
{
    if (!lost.image || !lost.recover_on_loss) return;
    WindowLifetimeGuard lifetime;
    SHEET *sheet = nullptr;
    G2DRect area{};
    lock_sheet_manager();
    for (const auto &slot : slots)
    {
        if (!slot.sheet || slot.layer.image != lost.image || !slot.layer.recover_on_loss ||
            slot.generation != slot.sheet->buffer_generation)
            continue;
        sheet = slot.sheet;
        area = gpu::intersect_rectangles({0, 0, sheet->width, sheet->height},
                                         {slot.layer.x, slot.layer.y, slot.layer.source.width, slot.layer.source.height});
        break;
    }
    unlock_sheet_manager();
    if (!sheet) return; // The captured image can outlive a replacement or a closed window.

    // The lifetime gate excludes painters, resize and scene captures. Clear
    // only the lost pixels, so the CPU never presents their stale backing.
    if (area.width && sheet->buffer)
    {
        const size_t row_bytes = size_t(area.width) * sizeof(SHEET_BUFFER);
        const uint32_t rows = row_bytes < 65536 ? uint32_t(65536 / row_bytes) : 1;
        auto *pixels = static_cast<SHEET_BUFFER *>(sheet->buffer) + size_t(area.y) * sheet->width + area.x;
        for (uint32_t y = 0; y < area.height;)
        {
            const uint32_t end = y + (rows < area.height - y ? rows : area.height - y);
            lock_sheet_manager();
            for (; y < end; ++y) memset(pixels + size_t(y) * sheet->width, 0, row_bytes);
            unlock_sheet_manager();
        }
    }
    lock_sheet_manager();
    GfxRetainedImage *retired = window_gpu_detach_locked(sheet);
    ++sheet->buffer_generation;
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    window_paint_rearm_live(sheet);
    gfx_retained_image_release(retired);
    if (sht_img && area.width)
    {
        const int left = sheet->bx + area.x, top = sheet->by + area.y;
        refresh_part_sheet(sht_img, left, top, left + int(area.width), top + int(area.height));
    }
    try_write_serial_fmt("gpu paint: discarded lost resident image width=%u height=%u\n", area.width, area.height);
}

int window_gpu_materialize(WINDOWLS *window, const G2DRect *writes, uint32_t write_count)
{
    WindowLifetimeGuard lifetime;
    if (!window || !window->w_sheet) return -EBADF;
    SHEET         *sheet = window->w_sheet;
    WindowGpuLayer layer{};
    lock_sheet_manager();
    bool retained = window_gpu_snapshot_locked(sheet, &layer);
    unlock_sheet_manager();
    if (!retained) return 0;

    if (writes && write_count && layer.preserve_alpha && graphics_gpu_live_paint_enabled())
    {
        const G2DRect resident{layer.x, layer.y, layer.source.width, layer.source.height};
        uint32_t i = 0;
        for (; i < write_count; ++i)
            if (gpu::intersect_rectangles(resident, writes[i]).width) break;
        if (i == write_count)
        {
            window_gpu_release_layer(&layer);
            return 0;
        }
    }

    G2DSurface   *surface = gfx_retained_image_surface(layer.image);
    G2DStatus     status  = window_gpu_readback(layer);
    if (status == G2D_IMAGE_LOST)
    {
        window_gpu_retire_lost(layer);
        window_gpu_release_layer(&layer);
        return 0;
    }
    G2DSurfaceMap map{};
    if (status == G2D_OK) status = g2d_cpu_wait_begin(surface, G2D_ACCESS_READ, &map, 1000000000ULL);
    if (status != G2D_OK)
    {
        window_gpu_release_layer(&layer);
        return image_error(status);
    }
    const size_t row_bytes = size_t(layer.source.width) * sizeof(SHEET_BUFFER);
    auto        *pixels    = static_cast<SHEET_BUFFER *>(malloc(row_bytes * layer.source.height));
    if (!pixels)
    {
        g2d_cpu_end(&map, nullptr);
        window_gpu_release_layer(&layer);
        return -ENOMEM;
    }
    // Convert outside the metadata lock, preserving native window alpha.
    for (uint32_t y = 0; y < layer.source.height; ++y)
    {
        const auto *source = static_cast<const uint8_t *>(map.view.pixels) +
                             uint64_t(layer.source.y + y) * map.view.desc.stride_bytes + uint64_t(layer.source.x) * 4;
        copy_window_gpu_row(pixels + size_t(y) * layer.source.width, source, layer.source.width,
                            map.view.desc.format, layer.preserve_alpha);
    }
    g2d_cpu_end(&map, nullptr);

    // The recursive window gate excludes scene capture, resize and app commits.
    // Keep each memcpy section bounded and restore IRQs between row groups.
    const uint32_t rows_per_chunk = row_bytes < 65536 ? uint32_t(65536 / row_bytes) : 1;
    for (uint32_t y = 0; y < layer.source.height;)
    {
        uint32_t end = y + rows_per_chunk;
        if (end > layer.source.height) end = layer.source.height;
        lock_sheet_manager();
        for (; y < end; ++y)
            memcpy(static_cast<SHEET_BUFFER *>(sheet->buffer) + size_t(layer.y + y) * sheet->width + layer.x,
                   pixels + size_t(y) * layer.source.width, row_bytes);
        unlock_sheet_manager();
    }
    lock_sheet_manager();
    GfxRetainedImage *retired = window_gpu_detach_locked(sheet);
    ++sheet->buffer_generation;
    sheet_manager_note_mutation();
    unlock_sheet_manager();
    if (retired && layer.recover_on_loss)
        window->automatic_paint = WindowPaintAdmission::NeedsFullOverwrite;
    window_paint_drop_live_spare(sheet);
    gfx_retained_image_release(retired);
    free(pixels);
    window_gpu_release_layer(&layer);
    return 0;
}

int window_gpu_materialize_sheet(SHEET *sheet)
{
    WindowLifetimeGuard lifetime;
    lock_sheet_manager();
    const bool gpu = window_gpu_layer_locked(sheet) != nullptr;
    unlock_sheet_manager();
    if (!gpu) return 0;
    for (WINDOWLS *window = xwmii ? xwmii->start : nullptr; window; window = window->next)
        if (window->w_sheet == sheet) return window_gpu_materialize(window);
    return -EBADF;
}

WindowReadSnapshot::~WindowReadSnapshot()
{
    window_gpu_release_layer(&layer);
    free(pixels);
}

bool window_snapshot_gpu_pixels(const SHEET *sheet, const G2DRect &area, WindowReadSnapshot &snapshot)
{
    if (!sheet || !sheet->buffer || !area.width || !area.height || area.x < 0 || area.y < 0 ||
        uint64_t(area.x) + area.width > sheet->width || uint64_t(area.y) + area.height > sheet->height ||
        size_t(area.height) > __SIZE_MAX__ / sizeof(SHEET_BUFFER) / area.width)
        return false;

    lock_sheet_manager();
    window_gpu_snapshot_locked(sheet, &snapshot.layer);
    unlock_sheet_manager();
    const auto &layer = snapshot.layer;
    const G2DRect overlap = gpu::intersect_rectangles(area, {layer.x, layer.y, layer.source.width, layer.source.height});
    if (!overlap.width) return true;
    auto *pixels = static_cast<SHEET_BUFFER *>(malloc(size_t(area.width) * area.height * sizeof(SHEET_BUFFER)));
    if (!pixels) return false;
    snapshot.pixels  = pixels;
    snapshot.area    = area;
    snapshot.overlap = overlap;

    const auto *backing = static_cast<const SHEET_BUFFER *>(sheet->buffer);
    const uint32_t left = uint32_t(overlap.x - area.x), end = left + overlap.width;
    for (uint32_t y = 0; y < area.height; ++y)
    {
        const uint32_t sheet_y = uint32_t(area.y) + y;
        const auto *source     = backing + size_t(sheet_y) * sheet->width + area.x;
        auto       *target     = pixels + size_t(y) * area.width;
        if (sheet_y >= uint32_t(overlap.y) && sheet_y - uint32_t(overlap.y) < overlap.height)
        {
            if (left) memcpy(target, source, size_t(left) * sizeof(*target));
            if (end < area.width) memcpy(target + end, source + end, size_t(area.width - end) * sizeof(*target));
        }
        else
            memcpy(target, source, size_t(area.width) * sizeof(*target));
    }
    return true;
}

int window_read_pixels(WindowReadSnapshot &snapshot, uint64_t address, bool alpha)
{
    const G2DRect &area = snapshot.area, &overlap = snapshot.overlap;
    const auto    &layer  = snapshot.layer;
    auto          *pixels = static_cast<SHEET_BUFFER *>(snapshot.pixels);
    if (!pixels) return -EINVAL;
    const size_t count = size_t(area.width) * area.height;
    const size_t bytes = count * (alpha ? sizeof(SHEET_BUFFER) : sizeof(SHEET_BUFFER_WOA));
    if (!address || address > ~uint64_t(0) - bytes) return -EFAULT;

    const G2DRect rect{layer.source.x + (overlap.x - layer.x), layer.source.y + (overlap.y - layer.y),
                       overlap.width, overlap.height};
    G2DSurface   *surface = gfx_retained_image_surface(layer.image);
    G2DSurface   *crop    = nullptr;
    G2DSurfaceMap map{};
    G2DStatus status = g2d_readback_image_region ? g2d_readback_image_region(surface, &rect, &crop) : G2D_UNSUPPORTED;
    if (status == G2D_UNSUPPORTED || status == G2D_BUSY) status = window_gpu_readback(layer);
    if (status == G2D_IMAGE_LOST) window_gpu_retire_lost(layer);
    if (status == G2D_OK) status = g2d_cpu_wait_begin(crop ? crop : surface, G2D_ACCESS_READ, &map, 1000000000ULL);
    if (status == G2D_OK)
    {
        const auto *source = static_cast<const uint8_t *>(map.view.pixels);
        if (!crop) source += uint64_t(rect.y) * map.view.desc.stride_bytes + uint64_t(rect.x) * 4;
        auto *target = pixels + size_t(overlap.y - area.y) * area.width + (overlap.x - area.x);
        for (uint32_t y = 0; y < overlap.height; ++y)
            copy_window_gpu_row(target + size_t(y) * area.width, source + uint64_t(y) * map.view.desc.stride_bytes,
                                overlap.width, map.view.desc.format, layer.preserve_alpha);
        g2d_cpu_end(&map, nullptr);
    }
    g2d_surface_release(crop);
    if (status != G2D_OK) return image_error(status);

    // Copy to the user only after the entire rectangle is available. RGB
    // packing can reuse the private snapshot in forward order.
    if (!alpha)
    {
        auto *out = reinterpret_cast<uint8_t *>(pixels);
        for (size_t i = 0; i < count; ++i)
        {
            const SHEET_BUFFER pixel = pixels[i];
            *out++ = pixel.r;
            *out++ = pixel.g;
            *out++ = pixel.b;
        }
    }
    return copy_to_user_pagedir(xapi_current_pagedir(), (void *)address, pixels, bytes) ? 0 : -EFAULT;
}

int64_t window_gpu_control(uint64_t operation, uint64_t address)
{
    if (operation == XWINDOW_GPU_QUERY)
        return address ? -EINVAL : (g2d_driver_capabilities() ? int64_t(XWINDOW_GPU_VERSION) : -EOPNOTSUPP);
    if (operation == XWINDOW_GPU_READ) return read_image(address);
    const bool clipped = operation == XWINDOW_GPU_PUBLISH_CLIPPED;
    if (operation != XWINDOW_GPU_PUBLISH && !clipped) return -EINVAL;
    tcb_t task = get_current_task();
    if (!task || !task->parent_group) return -EBADF;
    XWindowGpuImage request{};
    if (!copy_from_user_pagedir(task->parent_group->pagedir, &request, (void *)address, sizeof(request)))
        return -EFAULT;
    if (request.version != XWINDOW_GPU_VERSION || request.flags || request.reserved || !request.width ||
        !request.height || request.width > 8192 || request.height > 8192 || request.source_x < 0 ||
        request.source_y < 0)
        return -EINVAL;

    // Resolve the actual open file once, before taking the window gate. A
    // concurrent close/reuse of this number cannot redirect the acquisition.
    GfxCapturedImage *image  = nullptr;
    int               result = gfx_captured_image_acquire_fd(request.image_fd, &image);
    if (result) return result;
    G2DSurfaceDesc desc{};
    if (g2d_surface_describe(gfx_captured_image_surface(image), &desc) != G2D_OK ||
        uint64_t(request.source_x) + request.width > desc.width ||
        uint64_t(request.source_y) + request.height > desc.height)
    {
        gfx_captured_image_release(image);
        return -EINVAL;
    }

    WindowLifetimeGuard lifetime;
    WINDOWLS           *window = owned_window(request.window, task->parent_group);
    if (!window || !window->w_sheet || window->type != 0)
        result = -EBADF;
    else if (!clipped && (window->width != request.width || window->height != request.height))
        result = -EAGAIN;
    else
    {
        SHEET         *sheet = window->w_sheet;
        const bool framed    = window_has_server_frame(window);
        const uint32_t left  = framed ? 12 : 0;
        const uint32_t top   = framed ? 27 : 0;
        if (!window->width || !window->height || window->width > 8192 || window->height > 8192 || !sheet->buffer ||
            left > sheet->width || top > sheet->height || window->width > sheet->width - left ||
            window->height > sheet->height - top)
        {
            gfx_captured_image_release(image);
            return -EINVAL;
        }
        const uint32_t width  = request.width < window->width ? request.width : window->width;
        const uint32_t height = request.height < window->height ? request.height : window->height;
        bool client_damage = false;
        int origin_x = 0, origin_y = 0;
        lock_sheet_manager();
        Slot *slot = find_slot(sheet);
        if (!slot)
            for (auto &candidate : slots)
                if (!candidate.sheet)
                {
                    slot = &candidate;
                    break;
                }
        if (!slot)
            result = -ENOSPC;
        else
        {
            if (width < window->width || height < window->height)
            {
                // Slot admission is known to succeed before changing backing
                // pixels. The recursive window gate keeps this slot stable.
                unlock_sheet_manager();
                clear_client_padding(window, width, height, left, top);
                lock_sheet_manager();
            }
            const WindowGpuLayer &previous_layer = slot->layer;
            // Replacing a current, opaque image with the same full client
            // footprint cannot change the frame or any other desktop pixels.
            client_damage = slot->sheet == sheet && slot->generation == sheet->buffer_generation &&
                            !previous_layer.preserve_alpha && width == window->width && height == window->height &&
                            previous_layer.x == int32_t(left) && previous_layer.y == int32_t(top) &&
                            previous_layer.source.width == width && previous_layer.source.height == height;
            origin_x = sheet->bx;
            origin_y = sheet->by;
            GfxRetainedImage *previous = previous_layer.image;
            ++sheet->buffer_generation; // Reject unpublished CPU paints of an older frame.
            *slot = {
                sheet,
                sheet->buffer_generation,
                {reinterpret_cast<GfxRetainedImage *>(image), {request.source_x, request.source_y, width, height},
                 int32_t(left), int32_t(top), false}
            };
            image = reinterpret_cast<GfxCapturedImage *>(previous);
            sheet_manager_note_mutation();
        }
        unlock_sheet_manager();
        if (!result)
        {
            if (client_damage)
            {
                const G2DRect client{int32_t(left), int32_t(top), width, height};
                refresh_sheet_regions(sht_img, &client, 1, origin_x, origin_y);
            }
            else
                refresh_sheet(sht_img);
        }
    }
    gfx_captured_image_release(image);
    return result;
}
