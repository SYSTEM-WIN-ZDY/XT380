#include "virgl_backend.h"
#include <graphics/diagnostic_log.h>
extern void write_serial_fmt(const char *, ...);

extern "C" void *malloc(__SIZE_TYPE__);
extern "C" void  free(void *);
extern "C" void *memcpy(void *, const void *, __SIZE_TYPE__);

namespace gpu {
namespace {
struct ContextRestore
{
    VirtioGpu &device;
    uint32_t   previous;
    ~ContextRestore()
    {
        device.select_context(previous);
    }
};

struct Region
{
    uint32_t sx, sy, dx, dy, width, height;
};

Region clip(const G2DDriverOperation &op)
{
    auto   &dst = *static_cast<VirtioResource *>(op.dst);
    auto   *src = static_cast<VirtioResource *>(op.src);
    int64_t sx = src ? op.rect.x : 0, sy = src ? op.rect.y : 0;
    int64_t dx = src ? op.dst_x : op.rect.x, dy = src ? op.dst_y : op.rect.y;
    int64_t width = op.rect.width, height = op.rect.height;
    if (src)
    {
        if (sx < 0)
        {
            width += sx;
            dx    -= sx;
            sx     = 0;
        }
        if (sy < 0)
        {
            height += sy;
            dy     -= sy;
            sy      = 0;
        }
    }
    if (dx < 0)
    {
        width += dx;
        sx    -= dx;
        dx     = 0;
    }
    if (dy < 0)
    {
        height += dy;
        sy     -= dy;
        dy      = 0;
    }
    if (width > int64_t(dst.desc.width) - dx) width = int64_t(dst.desc.width) - dx;
    if (height > int64_t(dst.desc.height) - dy) height = int64_t(dst.desc.height) - dy;
    if (src)
    {
        if (width > int64_t(src->desc.width) - sx) width = int64_t(src->desc.width) - sx;
        if (height > int64_t(src->desc.height) - sy) height = int64_t(src->desc.height) - sy;
    }
    if (width <= 0 || height <= 0) return {};
    return {uint32_t(sx), uint32_t(sy), uint32_t(dx), uint32_t(dy), uint32_t(width), uint32_t(height)};
}

uint32_t format(const VirtioResource &resource)
{
    return resource.desc.format == G2D_BGRA8888 ? 1 : 67;
}

bool pixel_program(const G2DDriverOperation &operation)
{
    return operation.type == G2D_OP_FILL || operation.type == G2D_OP_COMPOSITE ||
           (operation.type == G2D_OP_BLIT &&
            (operation.mode != G2D_COPY_RGBA || static_cast<VirtioResource *>(operation.src)->desc.format !=
                                                    static_cast<VirtioResource *>(operation.dst)->desc.format));
}

void copy_region(uint32_t *&words, VirtioResource &dst, uint32_t dx, uint32_t dy, VirtioResource &src, uint32_t sx,
                 uint32_t sy, uint32_t width, uint32_t height)
{
    const uint32_t packet[] = {17 | (13 << 16), dst.id, 0, dx, dy, 0, src.id, 0, sx, sy, 0, width, height, 1};
    memcpy(words, packet, sizeof(packet));
    words += sizeof(packet) / 4;
}

void blit(uint32_t *&words, VirtioResource &dst, const Region &rect, VirtioResource &src, uint32_t source_width,
          uint32_t source_height)
{
    // Nearest sampling, RGBA mask, no alpha blending/scissor/render condition. The renderer
    // handles synchronization between ordered copy/blit operations. All resources are UNORM.
    const uint32_t packet[] = {16 | (21 << 16),
                               15,
                               0,
                               0,
                               dst.id,
                               0,
                               format(dst),
                               rect.dx,
                               rect.dy,
                               0,
                               rect.width,
                               rect.height,
                               1,
                               src.id,
                               0,
                               format(src),
                               rect.sx,
                               rect.sy,
                               0,
                               source_width,
                               source_height,
                               1};
    memcpy(words, packet, sizeof(packet));
    words += sizeof(packet) / 4;
}
} // namespace

bool VirglBackend::format_supported(uint32_t pixel_format) const
{
    if (!device_.has_3d() || (pixel_format != G2D_RGBA8888 && pixel_format != G2D_BGRA8888)) return false;
    uint32_t wire_format    = pixel_format == G2D_BGRA8888 ? 1 : 67;
    uint32_t sampler_offset = 4 + (wire_format / 32) * 4;
    uint32_t render_offset  = sampler_offset + 64;
    if (device_.capset_bytes() < render_offset + 4) return false;
    uint32_t sampler, render;
    memcpy(&sampler, device_.capset() + sampler_offset, 4);
    memcpy(&render, device_.capset() + render_offset, 4);
    return (sampler & render & (1U << (wire_format % 32))) != 0;
}

G2DStatus VirglBackend::initialize(const GpuPciDevice &pci)
{
    G2DStatus status = device_.start(pci);
    if (status != G2D_OK) return status;
    return initialize_renderer();
}

G2DStatus VirglBackend::restart()
{
    if (checked_ || display_installed_) return G2D_BUSY;
    const G2DStatus status = device_.restart();
    if (status != G2D_OK) return status;
    return initialize_renderer();
}

G2DStatus VirglBackend::initialize_renderer()
{
    write_serial_fmt("gpu virgl: device ready width=%u height=%u\n", device_.width(), device_.height());
    display_width_  = device_.width();
    display_height_ = device_.height();
    if (!format_supported(G2D_RGBA8888)) return G2D_UNSUPPORTED; // The tiny fill palette uses RGBA.
    G2DStatus status = pixels_.initialize(device_);
    if (status != G2D_OK && status != G2D_UNSUPPORTED) return status;
    write_serial_fmt("gpu virgl: pixel pipeline status=%d\n", int(status));
    status   = self_test();
    checked_ = status == G2D_OK && device_.healthy();
    write_serial_fmt("gpu virgl: self-test status=%d\n", int(status));
    if (!checked_)
    {
        stop();
        return status == G2D_OK ? G2D_DEVICE_LOST : status;
    }
    // Rendering and presentation have independent state/object namespaces. In particular,
    // display's Y_0_TOP framebuffer must not change the render context's origin/shader keys.
    status = device_.open_context(2);
    if (status == G2D_OK) status = device_.select_context(2);
    if (status == G2D_OK) status = display_pixels_.initialize(device_);
    G2DStatus restored = device_.select_context(1);
    if (status == G2D_OK) status = restored;
    if (status != G2D_OK)
    {
        stop();
        return status;
    }
    return G2D_OK;
}

G2DStatus VirglBackend::self_test()
{
    // A SUBMIT_3D response may succeed despite an opaque shader error. Validate actual pixels
    // before registration, so a broken program never publishes a client's CPU checkpoint.
    G2DSurfaceDesc src_desc{19, 11, 19 * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    uint32_t       dst_format = format_supported(G2D_BGRA8888) ? G2D_BGRA8888 : G2D_RGBA8888;
    G2DSurfaceDesc dst_desc{23, 17, 23 * 4, dst_format, G2D_ALPHA_STRAIGHT};
    uint32_t       src_bytes = uint32_t(src_desc.stride_bytes * src_desc.height);
    uint32_t       dst_bytes = uint32_t(dst_desc.stride_bytes * dst_desc.height);
    auto          *storage   = static_cast<uint8_t *>(malloc(src_bytes + dst_bytes * 2));
    if (!storage) return G2D_NO_MEMORY;
    G2DSurfaceView source{src_desc, storage, src_bytes, G2D_ACCESS_READ};
    G2DSurfaceView expected{dst_desc, storage + src_bytes, dst_bytes, G2D_ACCESS_READ_WRITE};
    G2DSurfaceView actual{dst_desc, storage + src_bytes + dst_bytes, dst_bytes, G2D_ACCESS_READ_WRITE};
    const uint8_t  alpha[] = {0, 1, 10, 11, 127, 128, 254, 255};
    for (uint32_t y = 0; y < src_desc.height; ++y)
        for (uint32_t x = 0; x < src_desc.width; ++x)
        {
            uint8_t *p = storage + y * src_desc.stride_bytes + x * 4;
            p[0]       = 255;
            p[1]       = uint8_t(x * 37 + y * 23);
            p[2]       = uint8_t(255 - x * 13);
            p[3]       = alpha[x % 8];
        }
    for (uint32_t y = 0; y < dst_desc.height; ++y)
        for (uint32_t x = 0; x < dst_desc.width; ++x)
        {
            uint8_t *p = static_cast<uint8_t *>(expected.pixels) + y * dst_desc.stride_bytes + x * 4;
            p[0]       = dst_format == G2D_BGRA8888 ? uint8_t(x * 7 + y * 19) : 255;
            p[1]       = uint8_t(255 - x * 17);
            p[2]       = dst_format == G2D_BGRA8888 ? 255 : uint8_t(x * 7 + y * 19);
            p[3]       = alpha[y % 8];
        }
    VirtioResource *src = nullptr, *dst = nullptr;
    G2DStatus       status = device_.create(src_desc, true, 10, &src);
    if (status == G2D_OK) status = device_.create(dst_desc, true, 10, &dst);
    if (status == G2D_OK) status = device_.upload(src, source);
    if (status == G2D_OK) status = device_.upload(dst, expected);
    G2DDriverOperation operations[9]{};
    uint32_t           count = 0;
    auto append = [&](uint32_t type, uint32_t mode, VirtioResource *input, G2DRect rect, int32_t x, int32_t y) {
        auto &op = operations[count++];
        op       = {
            sizeof(op), type, mode, dst, input, rect, x, y, {1, 255, 0, 1},
                    10
        };
    };
    append(G2D_OP_FILL, 0, nullptr, {0, 16, 4, 1}, 0, 0);
    append(G2D_OP_BLIT, G2D_COPY_RGBA, src, {1, 0, 1, 11}, 10, 0);
    append(G2D_OP_BLIT, G2D_COPY_RGBA, dst, {0, 16, 8, 1}, 5, 16);
    if (pixels_.ready())
    {
        for (uint32_t mode = 0; mode <= G2D_BLEND_LEGACY_PEEK; ++mode)
            append(G2D_OP_COMPOSITE, mode, src, {0, 0, 9, 5}, 1 + int32_t(mode & 1) * 11, 1 + int32_t(mode >> 1) * 9);
        append(G2D_OP_BLIT, G2D_COPY_ALPHA_TEST, src, {0, 0, 19, 1}, 0, 6);
        append(G2D_OP_BLIT, G2D_COPY_RGB_ZERO_ALPHA, src, {0, 1, 19, 1}, 0, 7);
    }
    const auto verify_operations = [&](uint64_t sequence, bool &mismatch) {
        G2DStatus status = G2D_OK;
        for (uint32_t i = 0; i < count && status == G2D_OK; ++i)
        {
            const auto  &op = operations[i];
            G2DOperation reference{
                op.type,           op.mode,  &expected, op.src ? (op.src == src ? &source : &expected) : nullptr,
                op.rect,           op.dst_x, op.dst_y,  op.color,
                op.alpha_threshold};
            status = g2d_execute(&reference);
        }
        G2DDriverFence ticket{uint64_t(-2), checked_ ? 3 : sequence};
        if (status == G2D_OK) status = encode(operations, count, ticket);
        if (status == G2D_PENDING)
        {
            // First program compilation gets a longer deadline than steady-state rendering.
            uint64_t started = gpu_now_ns();
            do
            {
                status = device_.poll(ticket);
                if (status != G2D_PENDING) break;
                gpu_sleep_ns(100000ULL);
            } while (gpu_now_ns() - started < 5000000000ULL);
            if (status == G2D_PENDING) status = G2D_TIMED_OUT;
        }
        if (status == G2D_OK) status = device_.download(dst, {0, 0, dst_desc.width, dst_desc.height}, actual);
        if (status == G2D_OK)
            for (uint32_t i = 0; i < dst_bytes; ++i)
                if (static_cast<const uint8_t *>(expected.pixels)[i] != static_cast<const uint8_t *>(actual.pixels)[i])
                {
                    write_serial_fmt("gpu virgl: self-test byte=%u actual=%u expected=%u\n", i,
                                     unsigned(static_cast<const uint8_t *>(actual.pixels)[i]),
                                     unsigned(static_cast<const uint8_t *>(expected.pixels)[i]));
                    mismatch = true;
                    status = G2D_DEVICE_LOST;
                    break;
                }
        return status;
    };
    bool mismatch = false;
    if (status == G2D_OK) status = verify_operations(1, mismatch);
    if (status == G2D_OK && !checked_ && pixels_.ready())
    {
        count = 0;
        // Compare the encoded tags on the left, and the resolved RGB and
        // restored alpha on the right of the same private target.
        append(G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_SHEET_MASK, src, {0, 0, 9, 8}, 1, 1);
        append(G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_SHEET_MASK, src, {0, 0, 9, 8}, 12, 1);
        append(G2D_OP_BLIT, G2D_COPY_RGB_OPAQUE, src, {2, 1, 3, 8}, 14, 1);
        append(G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_PEEK_RESOLVE, src, {1, 2, 9, 8}, 12, 1);
        status = verify_operations(2, mismatch);
        peek_mask_checked_ = status == G2D_OK;
        write_serial_fmt("gpu virgl: Peek mask self-test status=%d\n", int(status));
        // A completed mismatch only rejects the optional mask path.
        if (mismatch) status = G2D_OK;
    }
    if (status != G2D_OK)
    {
        write_serial_fmt("gpu virgl: self-test status=%d\n", int(status));
        stop(); // Failed/partial GPU work must be stopped before backing can be reclaimed.
    }
    device_.release(src);
    device_.release(dst);
    free(storage);
    return status;
}

G2DStatus VirglBackend::install()
{
    if (!device_.has_3d() || !checked_) return G2D_UNSUPPORTED;
    G2DDriverDesc desc{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverDesc), "virtio-gpu-virgl",
                       G2D_CAP_FILL | G2D_CAP_BLIT | (pixels_.ready() ? G2D_CAP_COMPOSITE : 0) |
                           (peek_mask_checked_ ? G2D_CAP_PEEK_MASK : 0)};
    G2DDriverOps  single{
        G2D_DRIVER_ABI_VERSION, sizeof(G2DDriverOps), query, create, release, upload, download, submit, poll, quiesce};
    G2DDriverOps3 ops{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverOps3), single, batch, upload_region, upload_regions};
    G2DStatus status = g2d_register_driver3(&desc, &ops, this);
    if (status == G2D_OK)
    {
        // The render endpoint shares this exact device and executor. Its
        // optional registration must not disable a working desktop backend.
        G2DStatus render = gfx_render_register(&device_, VirtioGpu::render_request, &device_.pci_device(),
                                               GFX_RENDER_ABI_VERSION, sizeof(GfxRenderRequest));
        if (render == G2D_OK) device_.set_render_online(true);
        if (render == G2D_OK)
        {
            const G2DImageOps images{G2D_IMAGE_ABI_VERSION, sizeof(G2DImageOps), capture};
            G2DStatus imported = g2d_register_image_capture(this, &images);
            if (imported != G2D_OK)
                write_serial_fmt("render DRM: GPU image capture unavailable status=%d\n", int(imported));
        }
        if (render != G2D_OK) write_serial_fmt("render DRM: registration unavailable status=%d\n", int(render));
    }
    return status;
}

G2DStatus VirglBackend::query(void *context, const G2DCommand *command)
{
    auto &self = *static_cast<VirglBackend *>(context);
    if (!self.device_.healthy()) return G2D_DEVICE_LOST;
    const auto copy_limit = self.peek_mask_checked_ ? G2D_COPY_RGB_OPAQUE : G2D_COPY_RGB_ZERO_ALPHA;
    if (!command ||
        (command->type != G2D_OP_FILL && command->type != G2D_OP_BLIT && command->type != G2D_OP_COMPOSITE) ||
        (command->type == G2D_OP_BLIT &&
         (command->mode > copy_limit || (command->mode != G2D_COPY_RGBA && !self.pixels_.ready()))) ||
        (command->type == G2D_OP_COMPOSITE &&
         (!self.pixels_.ready() || command->mode > (self.peek_mask_checked_ ? G2D_BLEND_LEGACY_PEEK_RESOLVE
                                                                           : G2D_BLEND_LEGACY_PEEK))))
        return G2D_UNSUPPORTED;
    G2DSurfaceDesc dst{}, src{};
    if (g2d_surface_describe(command->dst, &dst) != G2D_OK) return G2D_INVALID;
    if (!self.format_supported(dst.format) || dst.width > 16384 || dst.height > 16384) return G2D_UNSUPPORTED;
    if (command->type != G2D_OP_FILL)
    {
        if (g2d_surface_describe(command->src, &src) != G2D_OK) return G2D_INVALID;
        if (!self.format_supported(src.format) || src.width > 16384 || src.height > 16384) return G2D_UNSUPPORTED;
        if (command->type == G2D_OP_COMPOSITE &&
            (dst.alpha_mode != G2D_ALPHA_STRAIGHT || src.alpha_mode != G2D_ALPHA_STRAIGHT))
            return G2D_UNSUPPORTED;
        if ((command->src == command->dst || command->type == G2D_OP_COMPOSITE || command->mode != G2D_COPY_RGBA) &&
            uint64_t(command->rect.width) * command->rect.height > 8U * 1024 * 1024)
            return G2D_UNSUPPORTED; // Bound additional scratch storage to 32 MiB per pixel format.
    }
    return G2D_OK;
}

G2DStatus VirglBackend::install_display()
{
    if (!display_pixels_.ready()) return G2D_UNSUPPORTED;
    const G2DDisplayRegionOps ops{
        {G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayRegionOps), present, present_damage}, present_regions};
    G2DStatus status = g2d_register_display(this, &ops.display);
    if (status == G2D_OK) display_installed_ = true;
    return status;
}

G2DStatus VirglBackend::configure_display(uint32_t width, uint32_t height)
{
    if (!checked_ || !device_.healthy()) return G2D_DEVICE_LOST;
    if (display_installed_ || scanout_[0] || scanout_[1]) return G2D_BUSY;
    if (!width || !height || width > 16384 || height > 16384 || uint64_t(width) * height > 8U * 1024 * 1024)
        return G2D_UNSUPPORTED;
    display_width_  = width;
    display_height_ = height;
    return G2D_OK;
}

G2DStatus VirglBackend::present(void *context, void *object, const G2DSurfaceDesc *desc)
{
    return present_damage(context, object, desc, nullptr);
}

G2DStatus VirglBackend::present_damage(void *context, void *object, const G2DSurfaceDesc *desc,
                                       const G2DRect *damage)
{
    return present_regions(context, object, desc, damage, 1);
}

G2DStatus VirglBackend::present_regions(void *context, void *object, const G2DSurfaceDesc *desc,
                                       const G2DRect *regions, uint32_t count)
{
    auto &self = *static_cast<VirglBackend *>(context);
    if (!self.device_.healthy()) return G2D_DEVICE_LOST;
    if (!object || !desc) return G2D_INVALID;
    if (desc->width != self.display_width_ || desc->height != self.display_height_) return G2D_UNSUPPORTED;
    if (uint64_t(desc->width) * desc->height > 8U * 1024 * 1024) return G2D_UNSUPPORTED;
    const G2DRect full{0, 0, desc->width, desc->height};
    const auto changed = g2d_display_damage(*desc, self.display_checked_ ? regions : nullptr, count);
    // The core supplies full damage after a source switch. Both private slots
    // miss the new pixels; each catches up independently before being displayed.
    for (auto &stale : self.scanout_damage_) stale.add(changed);

    ContextRestore restore{self.device_, self.device_.current_context()};
    G2DStatus      selected = self.device_.select_context(2);
    if (selected != G2D_OK) return selected;
    auto            &source = *static_cast<VirtioResource *>(object);
    VirtioResource *&back   = self.scanout_[self.scanout_slot_];
    auto            &stale  = self.scanout_damage_[self.scanout_slot_];
    if (!back || back->desc.width != desc->width || back->desc.height != desc->height ||
        back->desc.format != G2D_RGBA8888)
    {
        G2DSurfaceDesc packed       = *desc;
        packed.format               = G2D_RGBA8888;
        packed.alpha_mode           = G2D_ALPHA_OPAQUE;
        packed.stride_bytes         = uint64_t(desc->width) * 4;
        VirtioResource *replacement = nullptr;
        G2DStatus       status      = self.device_.create(packed, true, 10 | (1U << 18), &replacement);
        if (status != G2D_OK) return status;
        self.device_.release(back); // This slot is no longer bound after the previous fenced SET_SCANOUT.
        back  = replacement;
        stale = {};
        stale.add(full);
        if (!self.device_.healthy()) return G2D_DEVICE_LOST;
    }
    G2DStatus status = self.display_pixels_.create_views(self.device_, source);
    if (status == G2D_OK) status = self.display_pixels_.create_views(self.device_, *back);
    if (status != G2D_OK) return status;
    uint32_t storage[128 * G2DScanoutDamage::capacity + VirglPixelPipeline::kUnbindWords];
    uint32_t *words = storage;
    uint64_t copied_pixels = 0;
    for (uint32_t i = 0; i < stale.count; ++i)
    {
        const auto &area = stale.regions[i];
        const G2DDriverOperation operation{sizeof(G2DDriverOperation), G2D_OP_BLIT, G2D_COPY_RGBA, back, &source,
                                           area, area.x, area.y, {}, 0};
        words = self.display_pixels_.draw(words, operation, *back, source, source, area.x, area.y, area.x, area.y,
                                          area.width, area.height, true);
        copied_pixels += g2d_damage_pixels(area);
    }
    // The scanout draw and removal of its bindings retire under the same fence.
    // The core may evict the source as soon as presentation returns.
    words = VirglPixelPipeline::append_unbind(words);
    // The first presentation validates pixels and render context isolation.
    // Exclude that one-time device admission from steady-state timings.
    const bool timed = self.display_checked_;
    VirtioDrawTiming draw_timing{};
    const uint64_t draw_started = timed ? gpu_now_ns() : 0;
    status = self.device_.execute_3d(storage, uint32_t(words - storage), G2D_DEVICE_TIMEOUT_NS,
                                     timed ? &draw_timing : nullptr);
    const uint64_t draw_finished = timed ? gpu_now_ns() : 0;
    if (status != G2D_OK) return status;
    if (!self.display_checked_)
    {
        status = self.validate_display_copy(source, *back);
        if (status != G2D_OK) return status;
    }
    // Rendering completion retires the source. SET_SCANOUT/FLUSH completion establishes
    // the new binding. The frontend still receives a full flush after the
    // slot switch; only the GPU copy into that slot is restricted to damage.
    VirtioScanoutTiming timing{};
    status = self.device_.present(back, 0, timed ? &timing : nullptr);
    if (status == G2D_OK)
    {
        if (timed && draw_finished >= draw_started)
            graphics_diagnostics_printf("VIRGL_OUTPUT pixels=%llu regions=%u draw_us=%llu set_us=%llu flush_us=%llu "
                                       "fence=%llu sleeps=%u sleep_us=%llu\n",
                                       (unsigned long long)copied_pixels, stale.count,
                                       (unsigned long long)((draw_finished - draw_started) / 1000),
                                       (unsigned long long)(timing.set_ns / 1000),
                                       (unsigned long long)(timing.flush_ns / 1000),
                                       (unsigned long long)draw_timing.fence, draw_timing.sleeps,
                                       (unsigned long long)(draw_timing.sleep_ns / 1000));
        const auto &first = stale.regions[0];
        if (stale.count > 1 || first.width != full.width || first.height != full.height)
        {
            __atomic_add_fetch(&self.partial_scanout_pixels_, copied_pixels, __ATOMIC_RELAXED);
            if (!self.display_partial_reported_)
            {
                write_serial_fmt("gpu virgl: partial scanout copy x=%d y=%d width=%u height=%u display=%ux%u regions=%u\n",
                                 first.x, first.y, first.width, first.height, full.width, full.height, stale.count);
                self.display_partial_reported_ = true;
            }
        }
        stale = {};
        self.scanout_slot_ ^= 1;
        if (!self.display_checked_)
        {
            // Check render/display interoperability before executing any subsequent client
            // work. Opaque host shader/state failures need a pixel check, not just a fence.
            status = self.device_.select_context(1);
            if (status == G2D_OK) status = self.self_test();
            if (status != G2D_OK) return status;
            self.display_checked_ = true;
        }
    }
    return status;
}

G2DStatus VirglBackend::validate_display_copy(VirtioResource &source, VirtioResource &back)
{
    uint64_t bytes  = uint64_t(back.desc.width) * back.desc.height * 4;
    auto    *pixels = static_cast<uint8_t *>(malloc(bytes * 2));
    if (!pixels) return G2D_NO_MEMORY;
    G2DSurfaceDesc packed = source.desc;
    packed.stride_bytes  = uint64_t(packed.width) * 4;
    G2DSurfaceView expected{packed, pixels + bytes, bytes, G2D_ACCESS_READ_WRITE};
    G2DSurfaceView observed{back.desc, pixels, bytes, G2D_ACCESS_READ_WRITE};
    // A resident composition can be newer than its private CPU transfer backing.
    // Validate this one-time display copy against fenced GPU snapshots, not an
    // implicit CPU checkpoint. Later frames never enter this readback self-test.
    G2DStatus status = device_.download(&source, {0, 0, packed.width, packed.height}, expected);
    if (status == G2D_OK)
        status = device_.download(&back, {0, 0, back.desc.width, back.desc.height}, observed);
    if (status == G2D_OK)
    {
        // Compare RGB after format conversion; physical display output is always opaque.
        const auto *input = static_cast<const uint8_t *>(expected.pixels);
        for (uint64_t i = 0; i < bytes; i += 4)
        {
            uint32_t red  = source.desc.format == G2D_BGRA8888 ? 2 : 0;
            uint32_t blue = red ^ 2;
            if (pixels[i] != input[i + red] || pixels[i + 1] != input[i + 1] ||
                pixels[i + 2] != input[i + blue] || pixels[i + 3] != 255)
            {
                write_serial_fmt("gpu virgl: display copy self-test pixel=%u failed\n", unsigned(i / 4));
                status = G2D_DEVICE_LOST;
                break;
            }
        }
    }
    if (status == G2D_OK) write_serial_fmt("gpu virgl: display copy self-test status=0 source=gpu\n");
    free(pixels);
    return status;
}

G2DStatus VirglBackend::create(void *context, const G2DSurfaceDesc *desc, void **object)
{
    if (!desc || !object) return G2D_INVALID;
    *object                  = nullptr;
    VirtioResource *resource = nullptr;
    auto           &self     = *static_cast<VirglBackend *>(context);
    const bool desktop = desc->width == self.display_width_ && desc->height == self.display_height_;
    G2DStatus status = desktop ? self.device_.create_desktop_surface(*desc, &resource)
                               : self.device_.create(*desc, true, 10, &resource);
    if (status == G2D_OK) *object = resource;
    return status;
}

void VirglBackend::release(void *context, void *object)
{
    auto &self = *static_cast<VirglBackend *>(context);
    auto *resource = static_cast<VirtioResource *>(object);
    if (self.device_.cache_capture_target(resource)) return;
    if (resource && resource->desc.width == self.display_width_ && resource->desc.height == self.display_height_ &&
        self.device_.cache_desktop_surface(resource))
        return;
    self.device_.release(resource);
}

G2DStatus VirglBackend::capture(void *context, const G2DImageSource *source, void **object)
{
    if (!object || !source) return G2D_INVALID;
    *object = nullptr;
    auto &self = *static_cast<VirglBackend *>(context);
    if (!self.format_supported(source->desc.format)) return G2D_UNSUPPORTED;
    VirtioResource *resource = nullptr;
    G2DStatus status = self.device_.capture_image(*source, &resource);
    if (status == G2D_OK) *object = resource;
    return status;
}

G2DStatus VirglBackend::upload(void *context, void *object, const G2DSurfaceView *host)
{
    return host ? static_cast<VirglBackend *>(context)->device_.upload(static_cast<VirtioResource *>(object), *host)
                : G2D_INVALID;
}

G2DStatus VirglBackend::upload_region(void *context, void *object, const G2DSurfaceView *host, const G2DRect *rect)
{
    if (!host || !rect) return G2D_INVALID;
    auto     &self   = *static_cast<VirglBackend *>(context);
    G2DStatus status = self.device_.upload_region(static_cast<VirtioResource *>(object), *host, *rect);
    if (status == G2D_OK && !self.partial_upload_reported_ &&
        (rect->width < host->desc.width || rect->height < host->desc.height))
    {
        self.partial_upload_reported_ = true;
        write_serial_fmt("gpu virgl: partial texture upload x=%d y=%d width=%u height=%u surface=%ux%u bytes=%llu\n",
                         rect->x, rect->y, rect->width, rect->height, host->desc.width, host->desc.height,
                         (unsigned long long)rect->width * rect->height * 4);
    }
    return status;
}

G2DStatus VirglBackend::upload_regions(void *context, void *object, const G2DSurfaceView *host, const G2DRect *regions,
                                      uint32_t count)
{
    return host ? static_cast<VirglBackend *>(context)->device_.upload_regions(
                      static_cast<VirtioResource *>(object), *host, regions, count)
                : G2D_INVALID;
}

G2DStatus VirglBackend::download(void *context, void *object, const G2DRect *rect, G2DSurfaceView *host)
{
    return rect && host ? static_cast<VirglBackend *>(context)->device_.download(static_cast<VirtioResource *>(object),
                                                                                 *rect, *host)
                        : G2D_INVALID;
}

G2DStatus VirglBackend::scratch(uint32_t pixel_format, uint32_t width, uint32_t height, uint32_t slot)
{
    if (uint64_t(width) * height > 8U * 1024 * 1024) return G2D_UNSUPPORTED;
    unsigned         format_slot = pixel_format == G2D_BGRA8888 ? 1 : 0;
    VirtioResource *&resource    = scratch_[format_slot][slot];
    if (resource && resource->desc.width >= width && resource->desc.height >= height) return G2D_OK;
    // Allocate replacement before retiring the old object; no accepted render operation refers to either yet.
    G2DSurfaceDesc  desc{width, height, uint64_t(width) * 4, pixel_format, G2D_ALPHA_STRAIGHT};
    VirtioResource *replacement = nullptr;
    G2DStatus       status      = device_.create(desc, true, 10, &replacement);
    if (status != G2D_OK) return status;
    device_.release(resource);
    resource = replacement;
    return device_.healthy() ? G2D_OK : G2D_DEVICE_LOST;
}

G2DStatus VirglBackend::encode(const G2DDriverOperation *operations, uint32_t count, G2DDriverFence ticket)
{
    if (!operations || !count || count > G2D_MAX_COMMANDS) return G2D_INVALID;
    uint32_t scratch_width[2][2]{}, scratch_height[2][2]{};
    uint8_t  palette[G2D_MAX_COMMANDS * 4]{};
    bool     fills = false;
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto &op = operations[i];
        if (op.struct_size < sizeof(op) || !op.dst ||
            (op.type != G2D_OP_FILL && (!op.src || (op.type != G2D_OP_BLIT && op.type != G2D_OP_COMPOSITE))) ||
            (pixel_program(op) && !pixels_.ready()))
            return G2D_UNSUPPORTED;
        Region region = clip(op);
        if (op.type == G2D_OP_FILL)
        {
            fills              = true;
            palette[i * 4]     = op.color.r;
            palette[i * 4 + 1] = op.color.g;
            palette[i * 4 + 2] = op.color.b;
            palette[i * 4 + 3] = op.color.a;
        }
        else if ((op.src == op.dst || pixel_program(op)) && region.width && region.height)
        {
            unsigned format_slot = static_cast<VirtioResource *>(op.dst)->desc.format == G2D_BGRA8888 ? 1 : 0;
            unsigned slots       = pixel_program(op) && op.src == op.dst ? 2 : 1;
            for (unsigned slot = 0; slot < slots; ++slot)
            {
                if (scratch_width[format_slot][slot] < region.width) scratch_width[format_slot][slot] = region.width;
                if (scratch_height[format_slot][slot] < region.height)
                    scratch_height[format_slot][slot] = region.height;
            }
        }
    }
    auto *storage = static_cast<uint32_t *>(malloc(uint64_t(count) * 192 * 4));
    if (!storage) return G2D_NO_MEMORY;
    G2DStatus status = G2D_OK;
    for (unsigned f = 0; f < 2 && status == G2D_OK; ++f)
        for (unsigned slot = 0; slot < 2 && status == G2D_OK; ++slot)
            if (scratch_width[f][slot])
                status =
                    scratch(f ? G2D_BGRA8888 : G2D_RGBA8888, scratch_width[f][slot], scratch_height[f][slot], slot);
    if (fills && status == G2D_OK)
    {
        G2DSurfaceDesc desc{G2D_MAX_COMMANDS, 1, G2D_MAX_COMMANDS * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        if (!palette_) status = device_.create(desc, true, 10, &palette_);
        G2DSurfaceView view{desc, palette, sizeof(palette), G2D_ACCESS_READ};
        if (status == G2D_OK) status = device_.upload(palette_, view);
    }
    // Blits/copies need no shader views. Materialize persistent views only for operations
    // that sample in the pixel program, after every required resource/transfer is ready.
    for (uint32_t i = 0; i < count && status == G2D_OK; ++i)
    {
        const auto &op = operations[i];
        if (!pixel_program(op)) continue;
        Region region = clip(op);
        if (!region.width || !region.height) continue;
        auto    &dst = *static_cast<VirtioResource *>(op.dst);
        auto    &src = op.type == G2D_OP_FILL ? *palette_ : *static_cast<VirtioResource *>(op.src);
        unsigned f   = dst.desc.format == G2D_BGRA8888 ? 1 : 0;
        status       = pixels_.create_views(device_, dst);
        if (status == G2D_OK) status = pixels_.create_views(device_, src);
        if (status == G2D_OK && op.type != G2D_OP_FILL) status = pixels_.create_views(device_, *scratch_[f][0]);
        if (status == G2D_OK && op.src == op.dst) status = pixels_.create_views(device_, *scratch_[f][1]);
    }
    uint32_t *words = storage;
    for (uint32_t i = 0; i < count && status == G2D_OK; ++i)
    {
        const auto &op     = operations[i];
        auto       &dst    = *static_cast<VirtioResource *>(op.dst);
        auto       *src    = static_cast<VirtioResource *>(op.src);
        Region      region = clip(op);
        if (!region.width || !region.height) continue;
        if (op.type == G2D_OP_FILL)
        {
            words = pixels_.draw(words, op, dst, *palette_, *palette_, i, 0, region.dx, region.dy, region.width,
                                 region.height);
        }
        else if (pixel_program(op))
        {
            unsigned        f          = dst.desc.format == G2D_BGRA8888 ? 1 : 0;
            VirtioResource &background = *scratch_[f][0];
            copy_region(words, background, 0, 0, dst, region.dx, region.dy, region.width, region.height);
            if (src == &dst)
            {
                src = scratch_[f][1];
                copy_region(words, *src, 0, 0, dst, region.sx, region.sy, region.width, region.height);
                region.sx = region.sy = 0;
            }
            words = pixels_.draw(words, op, dst, *src, background, region.sx, region.sy, region.dx, region.dy,
                                 region.width, region.height);
        }
        else if (src == &dst)
        {
            VirtioResource &temporary = *scratch_[dst.desc.format == G2D_BGRA8888 ? 1 : 0][0];
            copy_region(words, temporary, 0, 0, dst, region.sx, region.sy, region.width, region.height);
            copy_region(words, dst, region.dx, region.dy, temporary, 0, 0, region.width, region.height);
        }
        else if (src->desc.format == dst.desc.format)
            copy_region(words, dst, region.dx, region.dy, *src, region.sx, region.sy, region.width, region.height);
        else
            blit(words, dst, region, *src, region.width, region.height);
    }
    if (status == G2D_OK)
    {
        if (words == storage) *words++ = 0; // A no-op still has a valid ordered completion ticket.
        status = device_.submit_3d(storage, uint32_t(words - storage), ticket);
    }
    free(storage);
    return status;
}

G2DStatus VirglBackend::submit(void *context, const G2DDriverOperation *operation, G2DDriverFence ticket)
{
    return static_cast<VirglBackend *>(context)->encode(operation, 1, ticket);
}

G2DStatus VirglBackend::batch(void *context, const G2DDriverOperation *operations, uint32_t count,
                              G2DDriverFence ticket)
{
    return static_cast<VirglBackend *>(context)->encode(operations, count, ticket);
}

G2DStatus VirglBackend::poll(void *context, G2DDriverFence ticket)
{
    return static_cast<VirglBackend *>(context)->device_.poll(ticket);
}

G2DStatus VirglBackend::quiesce(void *context)
{
    return static_cast<VirglBackend *>(context)->stop();
}

G2DStatus VirglBackend::stop()
{
    checked_ = peek_mask_checked_ = false;
    display_installed_ = false;
    display_checked_   = false;
    G2DStatus status   = device_.stop();
    if (status != G2D_OK) return status;
    device_.release(palette_);
    palette_ = nullptr;
    for (auto &format_slots : scratch_)
        for (auto &resource : format_slots)
        {
            device_.release(resource);
            resource = nullptr;
        }
    for (auto &resource : scanout_)
    {
        device_.release(resource);
        resource = nullptr;
    }
    scanout_damage_[0] = scanout_damage_[1] = {};
    scanout_slot_                          = 0;
    display_partial_reported_              = false;
    partial_upload_reported_               = false;
    pixels_.reset();
    display_pixels_.reset();
    return G2D_OK;
}
} // namespace gpu
