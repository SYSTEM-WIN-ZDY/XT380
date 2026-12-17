// Exercise the VirGL scanout adapter and its self-test with independent GPU storage.
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#define private public
#include "../kmod/gpu/virtio/virgl_backend.h"
#undef private

namespace {
std::array<std::vector<uint8_t>, 12> gpu_pixels;
std::vector<uint32_t>              downloads;
uint32_t                          failed_resource;

struct ScanoutModel
{
    std::map<uint32_t, gpu::VirtioResource> buffers;
    std::map<uint32_t, uint32_t> views;
    G2DDisplayRegionOps ops{};
    std::vector<G2DRect> drawn;
    uint32_t src{}, dst{}, front{}, next_id{3}, flips{}, draw_batches{}, scanout_submissions{};
    bool reject_draw{}, lose_flush{};
} *scanout;

void paint(const gpu::VirtioResource &source, G2DRect area, uint8_t seed)
{
    const uint32_t width = source.desc.width;
    auto &pixels = gpu_pixels[source.id];
    pixels.resize(width * source.desc.height * 4);
    for (uint32_t y = area.y; y < uint32_t(area.y) + area.height; ++y)
        for (uint32_t x = area.x; x < uint32_t(area.x) + area.width; ++x)
        {
            auto *p = &pixels[(y * width + x) * 4];
            p[0] = uint8_t(x * 17 + y + seed);
            p[1] = uint8_t(x + y * 13 - seed);
            p[2] = uint8_t(x * 3 + y * 11 + seed);
            p[3] = uint8_t(x + y * 9);
        }
}

void same_rect(G2DRect a, G2DRect b)
{
    assert(a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height);
}

void check(uint32_t format, bool stale_checkpoint)
{
    gpu::VirglBackend backend{};
    gpu::VirtioResource source{}, back{};
    source.id   = 1;
    back.id     = 2;
    source.desc = {19, 11, 19 * 4 + 12, format, G2D_ALPHA_STRAIGHT};
    back.desc   = {19, 11, 19 * 4, G2D_RGBA8888, G2D_ALPHA_OPAQUE};
    const uint64_t bytes = back.desc.stride_bytes * back.desc.height;
    std::vector<uint8_t> checkpoint(bytes, 0x6d);
    source.backing.data = checkpoint.data();
    gpu_pixels[1].resize(bytes);
    gpu_pixels[2].resize(bytes);
    const uint32_t red = format == G2D_BGRA8888 ? 2 : 0, blue = red ^ 2;
    for (uint64_t i = 0; i < bytes; i += 4)
    {
        auto *s = gpu_pixels[1].data() + i;
        auto *d = gpu_pixels[2].data() + i;
        s[red]  = d[0] = uint8_t(i * 17 + i / 76);
        s[1]    = d[1] = uint8_t(i * 23 + i / 4);
        s[blue] = d[2] = uint8_t(255 - i * 11);
        s[3]          = uint8_t(i / 4); // Source alpha is deliberately nonopaque.
        d[3]          = 255;
    }
    if (!stale_checkpoint) checkpoint = gpu_pixels[1];
    source.backing.data = checkpoint.data();
    failed_resource = 0;
    downloads.clear();
    assert(backend.validate_display_copy(source, back) == G2D_OK);
    // Both snapshots must be requested explicitly; source.backing is not authority.
    assert(downloads.size() == 2 && downloads[0] == 1 && downloads[1] == 2);
    assert(!backend.display_checked_); // present() still owns full admission.

    for (uint32_t channel = 0; channel < 4; ++channel)
    {
        gpu_pixels[2][bytes - 4 + channel] ^= 1;
        assert(backend.validate_display_copy(source, back) == G2D_DEVICE_LOST);
        gpu_pixels[2][bytes - 4 + channel] ^= 1;
    }
    for (uint32_t id : {1U, 2U})
    {
        failed_resource = id;
        downloads.clear();
        assert(backend.validate_display_copy(source, back) == G2D_TIMED_OUT);
        assert(downloads.back() == id && downloads.size() == id);
    }
    failed_resource = 0;
}

void alternating_scanouts(uint32_t format)
{
    ScanoutModel model;
    scanout = &model;
    gpu::VirglBackend backend{};
    backend.device_.healthy_ = true;
    backend.device_.context_ = 1;
    backend.display_pixels_.ready_ = true;
    backend.display_pixels_.context_index_ = 1;
    // Startup renderer interoperability is exercised by the real guest test.
    // Begin with that admission complete, but no private scanout allocation.
    backend.display_checked_ = true;
    backend.display_width_ = 19;
    backend.display_height_ = 11;
    assert(backend.install_display() == G2D_OK && model.ops.display.present_damage && model.ops.present_regions);
    auto &source = model.buffers[1];
    source.id = 1;
    source.desc = {19, 11, 19 * 4, format, G2D_ALPHA_STRAIGHT};
    auto &other = model.buffers[2];
    other.id = 2;
    other.desc = source.desc;
    const G2DRect full{0, 0, 19, 11}, a{2, 1, 2, 3}, b{7, 4, 2, 2}, c{9, 1, 2, 1};
    auto present = [&](gpu::VirtioResource &input, const std::vector<G2DRect> &changed,
                       const std::vector<G2DRect> &expected) {
        const auto last_front = model.front;
        const auto draws = model.drawn.size();
        const auto batches = model.draw_batches, flips = model.flips;
        const auto submissions = model.scanout_submissions;
        assert(model.ops.present_regions(&backend, &input, &input.desc, changed.data(), changed.size()) == G2D_OK);
        assert(backend.device_.current_context() == 1 && model.front != last_front && model.draw_batches == batches + 1 &&
               model.flips == flips + 1 && model.drawn.size() == draws + expected.size());
        assert(!model.src && !model.dst);
        assert(model.scanout_submissions == submissions + 1);
        size_t i = draws;
        for (const auto &rect : expected)
            same_rect(model.drawn[i++], rect);
        // Compare the entire newly bound scanout, including unchanged pixels.
        const auto &rgb = gpu_pixels[input.id];
        const auto &visible = gpu_pixels[model.front];
        const uint32_t red = format == G2D_BGRA8888 ? 2 : 0;
        for (size_t i = 0; i < visible.size(); i += 4)
        {
            assert(visible[i] == rgb[i + red] && visible[i + 1] == rgb[i + 1] &&
                   visible[i + 2] == rgb[i + (red ^ 2)] && visible[i + 3] == 255);
        }
    };
    paint(source, full, 25);
    present(source, {full}, {full});
    paint(source, a, 69);
    present(source, {a}, {full}); // The second slot is still uninitialized.
    paint(source, b, 157);
    present(source, {b}, {a, b});
    paint(source, c, 83);
    present(source, {c}, {b, c});

    // If an allocation fails before submitting a display draw, the scanout
    // stays where it was. The retry must include the unpresented changes.
    const auto front = model.front;
    paint(source, a, 132);
    model.reject_draw = true;
    assert(model.ops.display.present_damage(&backend, &source, &source.desc, &a) == G2D_NO_MEMORY);
    assert(model.front == front && backend.device_.current_context() == 1);
    paint(source, b, 213);
    present(source, {b}, {c, a, b});

    // The executor signals a source switch with full damage. It invalidates
    // the other slot too, even if the next frame only changes a small region.
    paint(other, full, 180);
    present(other, {full}, {full});
    paint(other, c, 44);
    present(other, {c}, {full});
    present(other, {{-1, 1, 2, 3}}, {full});
    paint(other, a, 83);
    paint(other, b, 147);
    present(other, {a, b}, {full}); // Outstanding full redraw of the other slot.
    paint(other, c, 59);
    const auto copied = backend.partial_scanout_pixels();
    present(other, {c}, {a, b, c});
    assert(backend.partial_scanout_pixels() - copied == 12);

    std::vector<G2DRect> top_row, bottom_row;
    for (uint32_t i = 0; i < G2D_DISPLAY_MAX_REGIONS; ++i)
    {
        top_row.push_back({int32_t(2 * i), 0, 1, 1});
        bottom_row.push_back({int32_t(2 * i), 10, 1, 1});
        paint(other, top_row.back(), uint8_t(47 + i));
    }
    std::vector<G2DRect> catch_up{c};
    catch_up.insert(catch_up.end(), top_row.begin(), top_row.end());
    present(other, top_row, catch_up);
    for (const auto &rect : bottom_row)
        paint(other, rect, 157);
    catch_up = top_row;
    catch_up.insert(catch_up.end(), bottom_row.begin(), bottom_row.end());
    const auto before_sparse = backend.partial_scanout_pixels();
    present(other, bottom_row, catch_up);
    assert(backend.partial_scanout_pixels() - before_sparse == 16);
    std::printf("VirGL sparse scanout: format=%u regions=16 copy_pixels=16 pixel_mismatches=0\n", format);

    // Model SET_SCANOUT accepted but FLUSH failed. Do not touch either old
    // scanout again until reset is acknowledged and the buffers are retired.
    model.lose_flush = true;
    assert(model.ops.display.present_damage(&backend, &other, &other.desc, &b) == G2D_TIMED_OUT);
    assert(model.buffers.size() == 4);
    assert(model.ops.display.present_damage(&backend, &other, &other.desc, &b) == G2D_DEVICE_LOST);
    assert(backend.stop() == G2D_OK && model.buffers.size() == 2);
    backend.device_.healthy_ = true;
    backend.device_.context_ = 1;
    backend.display_pixels_.ready_ = backend.display_checked_ = true;
    assert(backend.install_display() == G2D_OK);
    present(other, {b}, {full});
    assert(backend.stop() == G2D_OK && model.buffers.size() == 2);
    scanout = nullptr;
}
} // namespace

void write_serial_fmt(const char *, ...) {}

G2DStatus g2d_register_display(void *, const G2DDisplayOps *ops)
{
    assert(scanout && ops->abi_version == G2D_DISPLAY_ABI_VERSION && ops->struct_size == sizeof(G2DDisplayRegionOps));
    scanout->ops = *reinterpret_cast<const G2DDisplayRegionOps *>(ops);
    return G2D_OK;
}

// The host fixture provides only display wire operations. The separate GL
// run executes the real startup renderer and full shader pipeline.
G2DStatus g2d_execute(const G2DOperation *) { assert(false); return G2D_INVALID; }
uint64_t gpu_now_ns() { return 0; }
void graphics_diagnostics_printf(const char *, ...) {}
void gpu_sleep_ns(uint64_t) { assert(false); }

namespace gpu {
G2DStatus VirtioGpu::create(const G2DSurfaceDesc &desc, bool three_d, uint32_t bind, VirtioResource **out)
{
    assert(scanout && context_ == 2 && three_d && bind == (10 | (1U << 18)));
    assert(desc.format == G2D_RGBA8888 && desc.alpha_mode == G2D_ALPHA_OPAQUE);
    const auto id = scanout->next_id++;
    auto &resource = scanout->buffers[id];
    resource.id = id;
    resource.desc = desc;
    resource.top_origin = true;
    gpu_pixels.at(id).assign(desc.stride_bytes * desc.height, 0x6d);
    *out = &resource;
    return G2D_OK;
}

G2DStatus VirtioGpu::select_context(uint32_t context)
{
    context_ = context;
    return G2D_OK;
}

G2DStatus VirtioGpu::attach_context(VirtioResource *)
{
    assert(context_ == 2);
    return G2D_OK;
}

G2DStatus VirtioGpu::execute_3d(const uint32_t *words, uint32_t count, uint64_t, VirtioDrawTiming *timing)
{
    if (timing) *timing = {};
    assert(context_ == 2);
    auto &gpu = *scanout;
    const auto draws = gpu.drawn.size();
    bool unbind = false;
    G2DRect scissor{};
    for (const auto *end = words + count; words < end;)
    {
        const uint32_t header = *words++;
        const uint32_t length = header >> 16;
        assert(words + length <= end);
        switch (header & 0xff)
        {
        case 1: // create surface or sampler view
            assert(length == 5 || length == 6);
            gpu.views[words[0]] = words[1];
            break;
        case 5: // bind or release render target
            gpu.dst = words[0] ? gpu.views.at(words[2]) : 0;
            if (!words[0]) unbind = true;
            break;
        case 10: // bind or release sampler views
            gpu.src = words[2] ? gpu.views.at(words[2]) : 0;
            assert(words[2] == words[3]);
            break;
        case 12: // same source/destination coordinates, opaque alpha
            assert(length == 14 && words[2] == 0 && words[3] == 0 && words[13] == 0x3f800000);
            break;
        case 15: // raster scissor in the scanout's Y_0_TOP layout
            assert(length == 3);
            scissor.x = words[1] & 0xffff;
            scissor.y = words[1] >> 16;
            scissor.width = (words[2] & 0xffff) - scissor.x;
            scissor.height = (words[2] >> 16) - scissor.y;
            break;
        case 8: // execute the display draw in the mock texture storage
        {
            if (gpu.reject_draw)
            {
                gpu.reject_draw = false;
                return G2D_NO_MEMORY;
            }
            assert(gpu.dst != gpu.front && gpu.src != gpu.dst && scissor.width && scissor.height);
            const auto &destination = gpu.buffers.at(gpu.dst);
            const auto &input = gpu.buffers.at(gpu.src);
            const auto width = destination.desc.width, height = destination.desc.height;
            assert(scissor.x + scissor.width <= width && scissor.y + scissor.height <= height);
            assert(destination.top_origin && !input.top_origin);
            G2DRect rect = scissor;
            rect.y = height - scissor.y - scissor.height;
            gpu.drawn.push_back(rect);
            const uint32_t red = input.desc.format == G2D_BGRA8888 ? 2 : 0;
            for (uint32_t y = rect.y; y < rect.y + rect.height; ++y)
                for (uint32_t x = rect.x; x < rect.x + rect.width; ++x)
                {
                    const auto offset = (y * width + x) * 4;
                    const auto *s = &gpu_pixels[gpu.src][offset];
                    auto *d = &gpu_pixels[gpu.dst][offset];
                    d[0] = s[red];
                    d[1] = s[1];
                    d[2] = s[red ^ 2];
                    d[3] = 255;
                }
            break;
        }
        }
        words += length;
    }
    const bool drew = draws != gpu.drawn.size();
    if (drew) ++gpu.draw_batches;
    if (drew || unbind) ++gpu.scanout_submissions;
    return G2D_OK;
}

G2DStatus VirtioGpu::present(VirtioResource *resource, uint32_t output, VirtioScanoutTiming *timing)
{
    if (timing) *timing = {};
    assert(!output && !scanout->src && !scanout->dst && scanout->front != resource->id);
    scanout->front = resource->id;
    if (scanout->lose_flush)
    {
        scanout->lose_flush = healthy_ = false;
        return G2D_TIMED_OUT;
    }
    ++scanout->flips;
    return G2D_OK;
}

G2DStatus VirtioGpu::stop()
{
    healthy_ = false;
    scanout->src = scanout->dst = scanout->front = 0;
    scanout->views.clear();
    // Host view IDs no longer exist. The model reimports the source pixels
    // into the next device generation instead of reusing old bindings.
    for (auto &entry : scanout->buffers)
        entry.second.render_view[1] = entry.second.sampler_view[1] = 0;
    return G2D_OK;
}

void VirtioGpu::release(VirtioResource *resource)
{
    if (resource)
    {
        assert(resource->id != scanout->front);
        assert(scanout->buffers.erase(resource->id) == 1);
    }
}

G2DStatus VirtioGpu::upload(VirtioResource *, const G2DSurfaceView &, const DisplayPatch *)
{
    assert(false);
    return G2D_INVALID;
}
G2DStatus VirtioGpu::submit_3d(const uint32_t *, uint32_t, G2DDriverFence) { assert(false); return G2D_INVALID; }
G2DStatus VirtioGpu::poll(G2DDriverFence) { assert(false); return G2D_INVALID; }

G2DStatus VirtioGpu::download(VirtioResource *resource, const G2DRect &rect, G2DSurfaceView &host)
{
    assert(resource && resource->id < gpu_pixels.size());
    assert(rect.x == 0 && rect.y == 0 && rect.width == resource->desc.width &&
           rect.height == resource->desc.height);
    assert(host.desc.width == rect.width && host.desc.height == rect.height);
    assert(host.desc.format == resource->desc.format && host.desc.stride_bytes == uint64_t(rect.width) * 4);
    assert(host.pixels && (host.access & G2D_ACCESS_WRITE));
    downloads.push_back(resource->id);
    if (resource->id == failed_resource) return G2D_TIMED_OUT;
    assert(host.bytes >= gpu_pixels[resource->id].size());
    std::memcpy(host.pixels, gpu_pixels[resource->id].data(), gpu_pixels[resource->id].size());
    return G2D_OK;
}
} // namespace gpu

int main()
{
    for (uint32_t format : {uint32_t(G2D_RGBA8888), uint32_t(G2D_BGRA8888)})
    {
        for (bool stale : {true, false})
            check(format, stale);
        alternating_scanouts(format);
    }
    std::puts("PASS VirGL scanout damage, both formats, full pixel checks, source switch and failed flip/reset");
}
