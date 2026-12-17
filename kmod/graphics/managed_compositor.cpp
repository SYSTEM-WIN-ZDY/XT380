#include <graphics/accel2d_damage.h>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_device_frame.h>
#include <graphics/managed_compositor.h>
#include <graphics/pixel_compare.h>
#include <graphics/command_order.h>

extern "C" void *memcpy(void *, const void *, __SIZE_TYPE__);
extern "C" G2DStatus g2d_surface_create_device_target(const G2DSurfaceDesc *, G2DSurface **)
    __attribute__((weak));

namespace gpu {
namespace {
G2DRect copy_changed_row(uint8_t *target, const uint8_t *input, uint32_t width, uint32_t y)
{
    // Skip unchanged blocks, then find pixel boundaries without accessing the
    // row padding. Borrowed snapshots need not be aligned.
    constexpr uint32_t block = 8;
    uint32_t           left  = 0;
    while (width - left >= block && equal_pixel_bytes(target + left * 4, input + left * 4, block * 4))
        left += block;
    while (left < width && equal_pixel_bytes(target + left * 4, input + left * 4, 4))
        ++left;
    if (left == width) return {};

    uint32_t right = width;
    while (right - left >= block &&
           equal_pixel_bytes(target + (right - block) * 4, input + (right - block) * 4, block * 4))
        right -= block;
    while (right > left + 1 && equal_pixel_bytes(target + (right - 1) * 4, input + (right - 1) * 4, 4))
        --right;
    memcpy(target + left * 4, input + left * 4, (right - left) * 4);
    return {int32_t(left), int32_t(y), right - left, 1};
}

// Find a conservative all-opaque interior around the center of the clipped
// source. Borders/textures can retain arbitrary alpha. This is a CPU scan of
// the caller's immutable snapshot, never a read of a device surface.
G2DRect opaque_interior(const G2DSurfaceView &view, const G2DRect &rect)
{
    const auto *pixels = static_cast<const uint8_t *>(view.pixels);
    const auto  opaque = [&](int32_t x, int32_t y) {
        return pixels[uint64_t(y) * view.desc.stride_bytes + uint64_t(x) * 4 + 3] == 255;
    };
    const int32_t cx = rect.x + int32_t(rect.width / 2), cy = rect.y + int32_t(rect.height / 2);
    if (!opaque(cx, cy)) return {};
    int32_t left = cx, right = cx + 1, top = cy, bottom = cy + 1;
    while (left > rect.x && opaque(left - 1, cy))
        --left;
    while (right < int64_t(rect.x) + rect.width && opaque(right, cy))
        ++right;
    const auto opaque_row = [&](int32_t y) {
        for (int32_t x = left; x < right; ++x)
            if (!opaque(x, y)) return false;
        return true;
    };
    while (top > rect.y && opaque_row(top - 1))
        --top;
    while (bottom < int64_t(rect.y) + rect.height && opaque_row(bottom))
        ++bottom;
    const uint64_t area = uint64_t(right - left) * (bottom - top);
    // Small or highly fragmented rectangles do not justify extra fences.
    if (area < 4096 || area * 2 < uint64_t(rect.width) * rect.height) return {};
    return {left, top, uint32_t(right - left), uint32_t(bottom - top)};
}
} // namespace

G2DStatus ManagedCompositor::retire_completion(bool wait)
{
    if (!pending_) return G2D_OK;
    G2DStatus status = wait ? g2d_fence_wait(pending_, G2D_DEVICE_TIMEOUT_NS * 2) : G2D_PENDING;
    // The queue worker may finish between observations. Retire only the status
    // read below, never an earlier PENDING or waiter timeout: losing a terminal
    // device error would let the next flush publish an incomplete GPU canvas.
    const G2DStatus completion = g2d_fence_poll(pending_);
    if (completion == G2D_PENDING) return status;
    status = completion;
    G2DFenceInfo info{};
    if (g2d_fence_info(pending_, &info) == G2D_OK)
    {
        stats_.gpu_commands += info.device_commands;
        stats_.cpu_commands += info.cpu_commands;
        graphics_perf_commands(pending_performance_, info.device_commands, info.cpu_commands);
    }
    graphics_perf_end(GFXPERF_RENDER_FENCE, pending_performance_, 0, status == G2D_OK);
    pending_performance_ = {};
    g2d_fence_release(pending_);
    pending_ = nullptr;
    return status;
}

void ManagedCompositor::clear_images()
{
    for (uint32_t i = 0; i < image_count_; ++i)
    {
        g2d_surface_release(images_[i]);
        images_[i] = nullptr;
    }
    image_count_ = 0;
}

void ManagedCompositor::discard()
{
    if (device_only_)
    {
        // An aborted GPU frame may have accepted only a prefix, or lost its
        // resident allocation. Never reuse that incomplete canvas as a frame.
        g2d_surface_release(output_);
        output_ = nullptr;
        width_ = height_ = format_ = 0;
    }
    device_only_        = false;
    device_error_       = G2D_OK;
    peek_mask_recorded_ = false;
    active_             = false;
    asynchronous_ = draining_ = false;
    count_                    = 0;
    capture_index_            = 0;
    clear_images();
    for (auto &entry : sources_)
        entry.frame_key = nullptr;
}

void ManagedCompositor::clear_sources()
{
    for (auto &entry : sources_)
    {
        g2d_surface_release(entry.surface);
        entry = {};
    }
    source_bytes_ = 0;
}

G2DStatus ManagedCompositor::close()
{
    discard();
    G2DStatus status = retire_completion(false);
    if (pending_) return G2D_BUSY;
    clear_sources();
    g2d_surface_release(output_);
    output_ = nullptr;
    width_ = height_ = format_ = 0;
    return status;
}

G2DStatus ManagedCompositor::begin(uint32_t width, uint32_t height, bool native_copy_groups)
{
    return begin_format(width, height, G2D_RGBA8888, native_copy_groups, false);
}

G2DStatus ManagedCompositor::begin_format(uint32_t width, uint32_t height, uint32_t format, bool native_copy_groups,
                                         bool device_target)
{
    // A second begin must not discard the continuation of an accepted frame.
    if (active_ && asynchronous_) return G2D_BUSY;
    discard();
    G2DStatus status = retire_completion(false);
    if (status != G2D_OK) return status;
    if (!width || !height || width > 8192 || height > 8192 || uint64_t(width) * height > 8U * 1024 * 1024)
        return G2D_UNSUPPORTED;
    if (format != G2D_RGBA8888 && format != G2D_BGRA8888) return G2D_UNSUPPORTED;
    if (device_target || !output_ || width_ != width || height_ != height || format_ != format)
    {
        G2DSurfaceDesc desc{width, height, uint64_t(width) * 4, format, G2D_ALPHA_STRAIGHT};
        G2DSurface    *replacement = nullptr;
        status = device_target ? g2d_surface_create_device_target(&desc, &replacement)
                               : g2d_surface_create(&desc, &replacement);
        if (status != G2D_OK) return status;
        g2d_surface_release(output_);
        output_ = replacement;
        width_  = width;
        height_ = height;
        format_ = format;
    }
    native_copy_groups_ = native_copy_groups;
    active_             = true;
    return G2D_OK;
}

G2DStatus ManagedCompositor::begin_async(uint32_t width, uint32_t height, bool native_copy_groups)
{
    G2DStatus status = begin(width, height, native_copy_groups);
    if (status == G2D_OK) asynchronous_ = true;
    return status;
}

G2DStatus ManagedCompositor::begin_gpu_async(uint32_t width, uint32_t height, uint32_t format,
                                            const G2DColor *initial_color)
{
    if (!g2d_driver_capabilities()) return G2D_UNSUPPORTED;
    const bool device_target = initial_color && g2d_surface_create_device_target;
    const G2DStatus status = begin_format(width, height, format, false, device_target);
    if (status != G2D_OK) return status;
    asynchronous_ = device_only_ = true;
    // The first device write initializes the whole canvas before any layer blends into it.
    return initial_color ? fill({0, 0, width, height}, *initial_color) : G2D_OK;
}

G2DStatus ManagedCompositor::begin_gpu_target_async(uint32_t width, uint32_t height, uint32_t format,
                                                    G2DSurface *target)
{
    if (!target || !g2d_driver_capabilities()) return G2D_UNSUPPORTED;
    if (active_ && asynchronous_) return G2D_BUSY;
    discard();
    G2DStatus status = retire_completion(false);
    if (status != G2D_OK) return status;
    if (!width || !height || width > 8192 || height > 8192 || uint64_t(width) * height > 8U * 1024 * 1024 ||
        (format != G2D_RGBA8888 && format != G2D_BGRA8888))
        return G2D_UNSUPPORTED;
    G2DSurfaceDesc desc{};
    status = g2d_surface_describe(target, &desc);
    if (status != G2D_OK) return status;
    if (desc.width != width || desc.height != height || desc.format != format) return G2D_UNSUPPORTED;
    g2d_surface_release(output_);
    g2d_surface_retain(target);
    output_             = target;
    width_              = width;
    height_             = height;
    format_             = format;
    native_copy_groups_ = false;
    asynchronous_       = device_only_ = active_ = true;
    return G2D_OK;
}

void ManagedCompositor::next_source_capture()
{
    ++capture_index_;
    peek_mask_recorded_ = false;
}

G2DStatus ManagedCompositor::flush()
{
    if (device_only_ && device_error_ != G2D_OK) return device_error_;
    G2DStatus status = retire_completion(!asynchronous_);
    if (device_only_ && status != G2D_OK && status != G2D_PENDING) device_error_ = status;
    if (status != G2D_OK || !count_) return status;
    // Borders and opaque interiors often occupy disjoint pixels. Preserve all
    // dependencies while avoiding a device-engine round trip for each strip.
    const uint64_t capabilities = g2d_driver_capabilities();
    if (native_copy_groups_ && (capabilities & G2D_CAP_COMPOSITE))
        group_independent_commands(commands_, count_);
    auto           native_type  = [&](const G2DCommand &command) {
        if (device_only_) return 1U;
        const uint64_t capability = command.type == G2D_OP_FILL   ? G2D_CAP_FILL
                                               : command.type == G2D_OP_BLIT ? G2D_CAP_BLIT
                                                                             : G2D_CAP_COMPOSITE;
        if (!(capabilities & capability)) return 0U;
        // Engine switches stay inside the native driver. A core submission
        // boundary checkpoints CPU pixels, which must happen only after the
        // complete device-capable frame. CPU capability boundaries still need
        // that checkpoint so software alpha sees preceding GPU writes.
        return 1U;
    };
    const uint32_t total = count_;
    for (uint32_t first = 0; first < total;)
    {
        uint32_t end = first + 1;
        while (end < total && native_type(commands_[end]) == native_type(commands_[first]))
            ++end;
        // Preserve the ordered CPU checkpoint at each capability boundary. A
        // BLT-only backend can batch fills/opaque copies around CPU alpha work,
        // rather than making an entire desktop frame CPU-only. Exact mode and
        // format admission still belongs to the core's per-operation query.
        const auto        fence_performance = graphics_perf_begin(GFXPERF_RENDER_FENCE);
        GraphicsPerfScope submit_performance(GFXPERF_SUBMIT);
        status = device_only_ ? g2d_submit_device_frame(commands_ + first, end - first, nullptr, 0, &pending_)
                              : g2d_submit_frame(commands_ + first, end - first, nullptr, 0, &pending_);
        if (asynchronous_ && status == G2D_BUSY)
        {
            // No command was accepted. Preserve this group and its inputs;
            // a contended executor does not make the retained scene invalid.
            submit_performance.cancel();
            graphics_perf_cancel(GFXPERF_RENDER_FENCE, fence_performance);
            return G2D_PENDING;
        }
        submit_performance.finish(status == G2D_OK);
        if (status != G2D_OK)
            graphics_perf_end(GFXPERF_RENDER_FENCE, fence_performance, 0, false);
        else
        {
            pending_performance_ = fence_performance;
            if (native_copy_groups_)
            {
                unsigned previous = 0;
                for (uint32_t i = first; i < end; ++i)
                {
                    const unsigned type = !native_type(commands_[i])                                   ? 0
                                          : commands_[i].type == G2D_OP_COMPOSITE || commands_[i].mode ? 2
                                                                                                       : 1;
                    if (type != previous)
                    {
                        if (type == 1)
                            ++stats_.copy_groups;
                        else if (type == 2)
                            ++stats_.blend_groups;
                    }
                    previous = type;
                }
            }
        }
        if (status != G2D_OK)
        {
            if (device_only_) device_error_ = status;
            return status;
        }
        if (asynchronous_)
        {
            // The queue copied the accepted group. Keep the remaining groups
            // and all source identities until this fence retires; the caller
            // resumes the same operation without replaying an accepted prefix.
            for (uint32_t i = end; i < total; ++i)
                commands_[i - end] = commands_[i];
            count_    = total - end;
            draining_ = true;
            ++stats_.batches;
            return G2D_PENDING;
        }
        count_ = 0; // Accepted groups must never be resubmitted after an error.
        ++stats_.batches;
        status = retire_completion(true);
        if (status != G2D_OK) return status;
        first = end;
    }
    return G2D_OK;
}

G2DStatus ManagedCompositor::append(const G2DCommand &command)
{
    return append_group(&command, 1);
}

G2DStatus ManagedCompositor::append_group(const G2DCommand *commands, uint32_t count)
{
    if (!active_ || !commands || !count || count > G2D_MAX_COMMANDS) return G2D_INVALID;
    if (draining_ || count_ > G2D_MAX_COMMANDS - count)
    {
        const G2DStatus status = flush();
        if (status != G2D_OK) return status;
        draining_ = false;
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        commands_[count_++] = commands[i];
        if (commands[i].type == G2D_OP_COMPOSITE && commands[i].mode == G2D_BLEND_LEGACY_SHEET_MASK)
            peek_mask_recorded_ = true;
    }
    return G2D_OK;
}

G2DStatus ManagedCompositor::fill(const G2DRect &rect, G2DColor color)
{
    return append({sizeof(G2DCommand), G2D_OP_FILL, 0, output_, nullptr, rect, 0, 0, color, 0});
}

G2DStatus ManagedCompositor::source(const G2DSurfaceView &view, Source **result)
{
    GraphicsPerfScope performance(GFXPERF_SOURCE);
    *result = nullptr;
    G2DSurfaceView checked{};
    G2DStatus      status = g2d_surface_wrap(&checked, &view.desc, view.pixels, view.bytes, G2D_ACCESS_READ);
    if (status != G2D_OK || !(view.access & G2D_ACCESS_READ)) return G2D_INVALID;
    if (view.desc.width > 8192 || view.desc.height > 8192 ||
        uint64_t(view.desc.width) * view.desc.height > 8U * 1024 * 1024)
        return G2D_UNSUPPORTED;
    // Cropped damage changes by a few pixels on every pointer report. Cache
    // bounded capacity classes rather than creating a new GPU allocation for
    // each exact crop size. The logical view is clipped before submission.
    uint32_t capacity_width  = (view.desc.width + 63U) & ~63U;
    uint32_t capacity_height = (view.desc.height + 63U) & ~63U;
    if (uint64_t(capacity_width) * capacity_height > 8U * 1024 * 1024)
    {
        capacity_width  = view.desc.width;
        capacity_height = view.desc.height;
    }
    auto same_layout = [&](const Source &entry) {
        return entry.desc.width == capacity_width && entry.desc.height == capacity_height &&
               entry.desc.format == view.desc.format && entry.desc.alpha_mode == view.desc.alpha_mode;
    };
    Source *slot = nullptr;
    for (auto &entry : sources_)
    {
        // One immutable address may describe different row selections. The
        // managed capacity layout alone cannot identify the borrowed view.
        if (entry.frame_key == view.pixels && entry.capture_index == capture_index_ && same_layout(entry) &&
            entry.view_width == view.desc.width &&
            entry.view_height == view.desc.height && entry.view_stride_bytes == view.desc.stride_bytes)
        {
            *result = &entry;
            performance.finish();
            return G2D_OK;
        }
        if (!entry.frame_key && same_layout(entry) && entry.surface &&
            (!slot || (entry.previous_key == view.pixels && entry.capture_index == capture_index_)))
            slot = &entry;
    }
    // Retain cached layouts for later frames. Choosing an occupied entry before
    // an empty one makes alternating damage sizes destroy/recreate a Surface
    // on every frame, and discards its persistent GPU allocation as well.
    if (!slot)
        for (auto &entry : sources_)
            if (!entry.frame_key && !entry.surface)
            {
                slot = &entry;
                break;
            }
    if (!slot)
        for (auto &entry : sources_)
            if (!entry.frame_key)
            {
                slot = &entry;
                break;
            }
    const uint64_t bytes = uint64_t(capacity_width) * capacity_height * 4;
    if (!slot || source_bytes_ - (slot ? slot->bytes : 0) + bytes > kSourceBytes)
    {
        // A large layer stack must not grow an unbounded set of CPU/GPU copies.
        // Drain the accepted work before retiring a pool entry referenced by it.
        status = flush();
        if (status != G2D_OK) return status;
        clear_sources();
        slot = &sources_[0];
    }
    if (!slot->surface || !same_layout(*slot))
    {
        G2DSurfaceDesc desc{capacity_width, capacity_height, uint64_t(capacity_width) * 4, view.desc.format,
                            view.desc.alpha_mode};
        G2DSurface    *replacement = nullptr;
        status                     = g2d_surface_create(&desc, &replacement);
        if (status != G2D_OK) return status;
        g2d_surface_release(slot->surface);
        source_bytes_ = source_bytes_ - slot->bytes + bytes;
        *slot         = {replacement, nullptr, nullptr, desc, bytes, 0, 0, 0, 0, false, false};
    }
    G2DSurfaceMap map{};
    status = g2d_cpu_begin(slot->surface, G2D_ACCESS_READ_WRITE, &map);
    if (status != G2D_OK) return status;
    G2DDamage dirty{};
    uint64_t  copied_bytes = 0;
    for (uint32_t y = 0; y < view.desc.height; ++y)
    {
        auto       *target = static_cast<uint8_t *>(map.view.pixels) + y * map.view.desc.stride_bytes;
        const auto *input  = static_cast<const uint8_t *>(view.pixels) + y * view.desc.stride_bytes;
        const auto  row    = copy_changed_row(target, input, view.desc.width, y);
        dirty.add(row);
        copied_bytes += uint64_t(row.width) * 4;
    }
    // Unchanged bytes with the same logical bounds retain the previous opacity
    // result. Capacity padding never participates in this decision.
    bool opaque = slot->opaque, transparent = slot->transparent;
    if (dirty.count || slot->view_width != view.desc.width || slot->view_height != view.desc.height)
    {
        opaque      = true;
        transparent = true;
        for (uint32_t y = 0; y < view.desc.height && (opaque || transparent); ++y)
        {
            const auto        *input = static_cast<const uint8_t *>(view.pixels) + y * view.desc.stride_bytes;
            uint32_t           x     = 0;
            // RGBA and BGRA share the alpha byte. Classify two pixels at a
            // time without requiring aligned caller data or touching padding.
            constexpr uint64_t mask = 0xff000000ff000000ULL;
            for (; x + 1 < view.desc.width && (opaque || transparent); x += 2)
            {
                uint64_t pair;
                __builtin_memcpy(&pair, input + uint64_t(x) * 4, sizeof(pair));
                opaque      &= (pair & mask) == mask;
                transparent &= !(pair & mask);
            }
            if (x < view.desc.width && (opaque || transparent))
            {
                opaque      &= input[x * 4 + 3] == 255;
                transparent &= input[x * 4 + 3] == 0;
            }
        }
    }
    status = g2d_cpu_end_regions(&map, dirty.regions, dirty.count);
    if (status != G2D_OK) return status;
    slot->frame_key         = view.pixels;
    slot->previous_key      = view.pixels;
    slot->view_width        = view.desc.width;
    slot->view_height       = view.desc.height;
    slot->view_stride_bytes = view.desc.stride_bytes;
    slot->capture_index     = capture_index_;
    slot->opaque            = opaque;
    slot->transparent       = transparent;
    if (dirty.count)
        ++stats_.uploads;
    else
        ++stats_.unchanged_sources;
    *result = slot;
    performance.finish(true, copied_bytes);
    return G2D_OK;
}

G2DStatus ManagedCompositor::composite(int32_t x, int32_t y, const G2DSurfaceView &view, const G2DRect &rect,
                                       uint32_t mode)
{
    const auto blend_limit = device_only_ ? G2D_BLEND_LEGACY_PEEK_RESOLVE : G2D_BLEND_LEGACY_PEEK;
    if (!active_ || mode > blend_limit) return G2D_INVALID;
    if (draining_)
    {
        G2DStatus status = flush();
        if (status != G2D_OK) return status;
        draining_ = false;
    }
    Source   *input  = nullptr;
    G2DStatus status = source(view, &input);
    if (status != G2D_OK) return status;
    // Capacity padding is not part of the borrowed input. Normalize against
    // its logical bounds and the output in signed 64-bit arithmetic, matching
    // the CPU clipping contract even for negative/overlarge source rectangles.
    int64_t sx = rect.x, sy = rect.y, dx = x, dy = y, width = rect.width, height = rect.height;
    auto    clip_axis = [](int64_t &src, int64_t &dst, int64_t &length, uint32_t source_size, uint32_t output_size) {
        if (src < 0)
        {
            length += src;
            dst    -= src;
            src     = 0;
        }
        if (dst < 0)
        {
            length += dst;
            src    -= dst;
            dst     = 0;
        }
        if (length > int64_t(source_size) - src) length = int64_t(source_size) - src;
        if (length > int64_t(output_size) - dst) length = int64_t(output_size) - dst;
    };
    clip_axis(sx, dx, width, view.desc.width, width_);
    clip_axis(sy, dy, height, view.desc.height, height_);
    if (width <= 0 || height <= 0) return G2D_OK;
    // The ordinary sheet formula preserves every destination byte at alpha 0.
    // Peek has different legacy rounding even for zero alpha, so retain its
    // dispatch. Cache only a whole logical view, never capacity padding; source
    // bytes are compared again on the next frame before reusing this result.
    const bool sheet_blend = mode == G2D_BLEND_LEGACY_SHEET || mode == G2D_BLEND_LEGACY_SHEET_MASK;
    if (sheet_blend && view.desc.alpha_mode == G2D_ALPHA_STRAIGHT && input->transparent)
    {
        ++stats_.transparent_rectangles;
        stats_.transparent_pixels += uint64_t(width) * height;
        return G2D_OK;
    }
    // LEGACY_SHEET's alpha=255 branch is an exact RGBA copy, including alpha.
    // A rounded/glass border must not force the large opaque client interior
    // into a blend dispatch. All five regions are disjoint, and the source is
    // an independent managed snapshot, so this reordering preserves pixels.
    if (native_copy_groups_ && mode == G2D_BLEND_LEGACY_SHEET && !input->opaque)
    {
        const G2DRect whole{int32_t(sx), int32_t(sy), uint32_t(width), uint32_t(height)};
        const G2DRect core = opaque_interior(view, whole);
        if (core.width)
        {
            G2DCommand group[5]{};
            uint32_t   count = 0;
            const auto add   = [&](G2DRect rect, bool copy) {
                if (!rect.width || !rect.height) return;
                group[count++] = {sizeof(G2DCommand),
                                  copy ? G2D_OP_BLIT : G2D_OP_COMPOSITE,
                                  copy ? uint32_t(G2D_COPY_RGBA) : mode,
                                  output_,
                                  input->surface,
                                  rect,
                                  int32_t(dx + rect.x - sx),
                                  int32_t(dy + rect.y - sy),
                                  {},
                                  0};
            };
            const uint32_t top = uint32_t(core.y - whole.y), left = uint32_t(core.x - whole.x);
            add({whole.x, whole.y, whole.width, top}, false);
            add({whole.x, core.y + int32_t(core.height), whole.width, whole.height - top - core.height}, false);
            add({whole.x, core.y, left, core.height}, false);
            add({core.x + int32_t(core.width), core.y, whole.width - left - core.width, core.height}, false);
            add(core, true);
            const G2DStatus result = append_group(group, count);
            if (result == G2D_OK)
            {
                ++stats_.split_rectangles;
                stats_.split_copy_pixels  += uint64_t(core.width) * core.height;
                stats_.split_blend_pixels += uint64_t(whole.width) * whole.height - uint64_t(core.width) * core.height;
            }
            return result;
        }
    }
    const bool copy = sheet_blend && input->opaque;
    return append({
        sizeof(G2DCommand),
        copy ? G2D_OP_BLIT : G2D_OP_COMPOSITE,
        copy ? uint32_t(G2D_COPY_RGBA) : mode,
        output_,
        input->surface,
        {int32_t(sx), int32_t(sy), uint32_t(width), uint32_t(height)},
        int32_t(dx),
        int32_t(dy),
        {},
        0
    });
}

G2DStatus ManagedCompositor::composite_surface(int32_t x, int32_t y, G2DSurface *surface, const G2DRect &rect,
                                               uint32_t mode)
{
    const auto blend_limit = device_only_ ? G2D_BLEND_LEGACY_PEEK_RESOLVE : G2D_BLEND_LEGACY_PEEK;
    if (mode > blend_limit) return G2D_INVALID;
    return surface_operation(x, y, surface, rect, G2D_OP_COMPOSITE, mode);
}

G2DStatus ManagedCompositor::copy_surface(int32_t x, int32_t y, G2DSurface *surface, const G2DRect &rect,
                                         bool force_opaque)
{
    return surface_operation(x, y, surface, rect, G2D_OP_BLIT, force_opaque ? G2D_COPY_RGB_OPAQUE : G2D_COPY_RGBA);
}

G2DStatus ManagedCompositor::surface_operation(int32_t x, int32_t y, G2DSurface *surface, const G2DRect &rect,
                                               uint32_t type, uint32_t mode)
{
    if (!active_ || !surface) return G2D_INVALID;
    G2DSurfaceDesc desc{};
    G2DStatus status = g2d_surface_describe(surface, &desc);
    if (status != G2D_OK) return status;
    if (rect.x < 0 || rect.y < 0 || uint64_t(rect.x) + rect.width > desc.width ||
        uint64_t(rect.y) + rect.height > desc.height) return G2D_INVALID;
    if (draining_)
    {
        status = flush();
        if (status != G2D_OK) return status;
        draining_ = false;
    }
    bool retained = false;
    for (uint32_t i = 0; i < image_count_; ++i)
        if (images_[i] == surface) retained = true;
    if (!retained && image_count_ == kSources)
    {
        // Bound retained inputs per batch, not per complete desktop frame.
        // A resumable flush keeps these references through device execution;
        // only OK proves all commands that could use them have retired. The
        // caller retries this unrecorded operation after PENDING, preserving
        // layer order without replaying an already accepted alpha operation.
        status = flush();
        if (status != G2D_OK) return status;
        clear_images();
    }
    status = append({sizeof(G2DCommand), type, mode, output_, surface, rect, x, y, {}, 0});
    if (status == G2D_OK && !retained)
    {
        g2d_surface_retain(surface);
        images_[image_count_++] = surface;
    }
    return status;
}

G2DStatus ManagedCompositor::finish(G2DSurfaceView &canvas, const G2DRect &damage)
{
    if (!active_ || device_only_) return G2D_INVALID;
    G2DStatus status = flush();
    if (status == G2D_PENDING) return status;
    if (status == G2D_OK)
    {
        GraphicsPerfScope performance(GFXPERF_CHECKPOINT);
        G2DSurfaceMap     map{};
        status = g2d_cpu_begin(output_, G2D_ACCESS_READ, &map);
        if (status == G2D_OK)
        {
            status = g2d_blit(&canvas, damage.x, damage.y, &map.view, &damage, G2D_COPY_RGBA, 0);
            g2d_cpu_end(&map, nullptr);
        }
        performance.finish(status == G2D_OK, status == G2D_OK ? uint64_t(damage.width) * damage.height * 4 : 0);
    }
    if (status == G2D_OK) ++stats_.frames;
    discard();
    return status;
}

G2DStatus ManagedCompositor::finish_gpu(G2DSurface **surface)
{
    if (!surface) return G2D_INVALID;
    *surface = nullptr;
    if (!active_ || !device_only_) return G2D_INVALID;
    const G2DStatus status = flush();
    if (status == G2D_PENDING) return status;
    if (status == G2D_OK)
    {
        *surface = output_;
        output_ = nullptr;
        width_ = height_ = format_ = 0;
        ++stats_.frames;
    }
    discard();
    return status;
}
} // namespace gpu
