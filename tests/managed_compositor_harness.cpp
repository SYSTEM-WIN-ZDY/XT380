// Run the real managed compositor, queue and CPU fallback against direct legacy
// drawing. GPU execution is covered by the separate real-device guest probes.
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <graphics/managed_compositor.h>
#include <vector>

namespace {
uint64_t clock_ns{1};
bool     locked{};
uint64_t surface_creates{};
} // namespace

extern "C" G2DStatus __real_g2d_surface_create(const G2DSurfaceDesc *, G2DSurface **);
extern "C" G2DStatus __wrap_g2d_surface_create(const G2DSurfaceDesc *desc, G2DSurface **surface)
{
    const G2DStatus status = __real_g2d_surface_create(desc, surface);
    if (status == G2D_OK) ++surface_creates;
    return status;
}

bool g2d_platform_can_run()
{
    return !locked;
}
bool g2d_platform_is_worker()
{
    return true;
}
void g2d_state_lock()
{
    assert(!locked);
    locked = true;
}
void g2d_state_unlock()
{
    assert(locked);
    locked = false;
}
uint64_t g2d_platform_now()
{
    assert(!locked);
    return clock_ns;
}
void g2d_platform_sleep(uint64_t duration)
{
    assert(!locked);
    clock_ns += duration;
}

bool g2d_platform_wait_completion(uint32_t *, uint32_t, uint64_t)
{
    return false;
}

void g2d_platform_notify_completion(uint32_t *event)
{
    __atomic_fetch_add(event, 1U, __ATOMIC_RELEASE);
}

void g2d_platform_notify_worker()
{
    assert(!locked);
}

G2DStatus g2d_platform_start_worker()
{
    return G2D_OK;
}

void alternating_damage_source_sizes()
{
    constexpr uint32_t width = 47, height = 31, pitch = width * 4 + 20;
    for (uint32_t shapes : {2U, 4U})
    {
        gpu::ManagedCompositor compositor;
        std::array<uint8_t, pitch * height> actual{}, expected{};
        actual.fill(0x73);
        expected = actual;
        const G2DSurfaceDesc desc{width, height, pitch, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        G2DSurfaceView canvas{desc, actual.data(), actual.size(), G2D_ACCESS_READ_WRITE};
        G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
        std::array<std::vector<uint8_t>, 4> pixels;
        std::array<G2DSurfaceView, 4> views{};
        for (uint32_t i = 0; i < shapes; ++i)
        {
            const G2DSurfaceDesc layer{11U + i * 64, 7U + i * 64, uint64_t(11 + i * 64) * 4 + 8,
                                       i & 1 ? G2D_BGRA8888 : G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
            pixels[i].resize(layer.stride_bytes * layer.height);
            for (uint32_t b = 0; b < pixels[i].size(); ++b)
                pixels[i][b] = uint8_t(b * 37 + i * 13 + 19);
            views[i] = {layer, pixels[i].data(), pixels[i].size(), G2D_ACCESS_READ};
        }
        const uint64_t before = surface_creates;
        const G2DRect full{0, 0, width, height};
        for (uint32_t frame = 0; frame < 64; ++frame)
        {
            const auto &view = views[frame % shapes];
            const G2DRect area{0, 0, view.desc.width, view.desc.height};
            const G2DColor color{uint8_t(frame), 71, 173, 19};
            assert(compositor.begin(width, height) == G2D_OK);
            assert(compositor.fill(full, color) == G2D_OK);
            assert(compositor.composite(3, 2, view, area, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
            assert(compositor.finish(canvas, full) == G2D_OK);
            assert(g2d_fill_rect(&reference, &full, color) == G2D_OK);
            assert(g2d_composite(&reference, 3, 2, &view, &area, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
            assert(actual == expected);
        }
        assert(surface_creates - before == shapes + 1); // One output, one persistent snapshot per size.
        assert(compositor.stats().uploads == shapes && compositor.stats().unchanged_sources == 64 - shapes);
        assert(compositor.close() == G2D_OK);
    }
}

void changing_damage_within_capacity()
{
    gpu::ManagedCompositor                  compositor;
    constexpr uint32_t                      width = 79, height = 73;
    std::array<uint8_t, width * height * 4> actual{}, expected{};
    G2DSurfaceView                          canvas{}, reference{};
    assert(g2d_view_init_packed(&canvas, actual.data(), width, height, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_view_init_packed(&reference, expected.data(), width, height, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) ==
           G2D_OK);
    const uint64_t before = surface_creates;
    for (unsigned frame = 0; frame < 128; ++frame)
    {
        const uint32_t       w = 1 + frame % 63, h = 1 + frame * 17 % 63;
        std::vector<uint8_t> pixels(w * h * 4);
        for (unsigned i = 0; i < pixels.size(); ++i)
            pixels[i] = uint8_t(i * 37 + frame * 13);
        G2DSurfaceView source{};
        assert(g2d_view_init_packed(&source, pixels.data(), w, h, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
        const G2DRect full{0, 0, width, height}, area{-1, -2, 100, 100};
        const int     x = int(frame % 13) - 6, y = int(frame % 11) - 5;
        assert(compositor.begin(width, height) == G2D_OK);
        assert(compositor.fill(full, {11, 37, 73, 19}) == G2D_OK);
        assert(compositor.composite(x, y, source, area, frame % 4) == G2D_OK);
        assert(compositor.finish(canvas, full) == G2D_OK);
        assert(g2d_fill_rect(&reference, &full, {11, 37, 73, 19}) == G2D_OK);
        assert(g2d_composite(&reference, x, y, &source, &area, frame % 4) == G2D_OK);
        assert(actual == expected); // No stale capacity padding enters the logical image.
    }
    assert(surface_creates - before == 2); // One output and one reusable 64x64 source.
    assert(compositor.close() == G2D_OK);
}

void reordered_equal_layout_sources()
{
    gpu::ManagedCompositor compositor;
    constexpr uint32_t width = 93, height = 85, layer_width = 23, layer_height = 17;
    std::vector<uint8_t> actual(width * height * 4), expected(actual.size());
    G2DSurfaceView canvas{}, reference{};
    assert(g2d_view_init_packed(&canvas, actual.data(), width, height, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_view_init_packed(&reference, expected.data(), width, height, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    std::array<std::vector<uint8_t>, 3> pixels;
    std::array<G2DSurfaceView, 3> source{};
    for (uint32_t i = 0; i < 3; ++i)
    {
        pixels[i].resize(layer_width * layer_height * 4);
        for (uint32_t p = 0; p < pixels[i].size(); ++p) pixels[i][p] = uint8_t(i * 79 + p * 13);
        assert(g2d_view_init_packed(&source[i], pixels[i].data(), layer_width, layer_height, G2D_RGBA8888,
                                    G2D_ACCESS_READ) == G2D_OK);
    }
    const G2DRect full{0, 0, width, height}, area{0, 0, layer_width, layer_height};
    for (uint32_t frame = 0; frame < 18; ++frame)
    {
        assert(compositor.begin(width, height) == G2D_OK);
        assert(compositor.fill(full, {31, 53, 79, 29}) == G2D_OK);
        assert(g2d_fill_rect(&reference, &full, {31, 53, 79, 29}) == G2D_OK);
        for (uint32_t layer = 0; layer < 3; ++layer)
        {
            const uint32_t i = (frame + layer) % 3;
            assert(compositor.composite(7, 9, source[i], area, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
            assert(g2d_composite(&reference, 7, 9, &source[i], &area, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        }
        assert(compositor.finish(canvas, full) == G2D_OK && actual == expected);
    }
    assert(compositor.stats().uploads == 3 && compositor.stats().unchanged_sources == 51);
    // Reuse the same address while changing only one row and its alpha endpoints.
    // Pointer preference must never be treated as proof that pixels are unchanged.
    for (uint32_t frame = 0; frame < 3; ++frame)
    {
        const uint32_t row = 2 + frame;
        for (uint32_t x = 0; x < layer_width; ++x)
        {
            pixels[0][(row * layer_width + x) * 4] ^= 0xa7;
            pixels[0][(row * layer_width + x) * 4 + 3] = frame == 1 ? 255 : 0;
        }
        assert(compositor.begin(width, height) == G2D_OK);
        assert(compositor.fill(full, {13, 29, 97, 31}) == G2D_OK);
        assert(g2d_fill_rect(&reference, &full, {13, 29, 97, 31}) == G2D_OK);
        assert(compositor.composite(3, 4, source[0], area, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(g2d_composite(&reference, 3, 4, &source[0], &area, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(compositor.finish(canvas, full) == G2D_OK && actual == expected);
    }
    assert(compositor.stats().uploads == 6);
    assert(compositor.close() == G2D_OK);
}

int main()
{
    reordered_equal_layout_sources();
    alternating_damage_source_sizes();
    changing_damage_within_capacity();
    gpu::ManagedCompositor              compositor;
    constexpr uint32_t                  width = 47, height = 31, pitch = width * 4 + 20;
    std::array<uint8_t, pitch * height> actual{}, expected{};
    actual.fill(0x73);
    expected = actual;
    G2DSurfaceDesc canvas_desc{width, height, pitch, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    G2DSurfaceView canvas{}, reference{};
    assert(g2d_surface_wrap(&canvas, &canvas_desc, actual.data(), actual.size(), G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_surface_wrap(&reference, &canvas_desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE) ==
           G2D_OK);
    std::vector<std::vector<uint8_t>> storage(40, std::vector<uint8_t>(17 * 13 * 4 + 16));
    std::array<G2DSurfaceView, 40>    layers{};
    for (uint32_t i = 0; i < layers.size(); ++i)
    {
        const G2DSurfaceDesc desc{17, 13, 17 * 4 + 1, i & 1 ? G2D_BGRA8888 : G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        assert(g2d_surface_wrap(&layers[i], &desc, storage[i].data(), storage[i].size(), G2D_ACCESS_READ) == G2D_OK);
        for (uint32_t y = 0; y < 13; ++y)
            for (uint32_t x = 0; x < 17; ++x)
            {
                auto *pixel = storage[i].data() + y * desc.stride_bytes + x * 4;
                pixel[0]    = uint8_t(x * 29 + i);
                pixel[1]    = uint8_t(y * 17 + i * 11);
                pixel[2]    = uint8_t(255 - x * 3 - y);
                pixel[3]    = i % 3 == 0 ? 255 : uint8_t((x + y + i) * 43);
            }
    }
    for (uint32_t frame = 0; frame < 64; ++frame)
    {
        assert(compositor.begin(width, height) == G2D_OK);
        const G2DRect damage{0, 0, width, height};
        assert(compositor.fill(damage, {0, 0, 0, 0}) == G2D_OK);
        assert(g2d_fill_rect(&reference, &damage, {0, 0, 0, 0}) == G2D_OK);
        for (uint32_t i = 0; i < layers.size(); ++i)
        {
            const int32_t  x = int32_t((i * 7 + frame) % 48) - 4, y = int32_t((i * 5 + frame) % 33) - 3;
            const G2DRect  rect{-1, -2, 19, 16};
            const uint32_t mode = (i + frame) % 4;
            assert(compositor.composite(x, y, layers[i], rect, mode) == G2D_OK);
            assert(g2d_composite(&reference, x, y, &layers[i], &rect, mode) == G2D_OK);
        }
        // Many disjoint peek runs share one copied snapshot and cross the
        // command cap without publishing a partial native command sequence.
        for (uint32_t i = 0; i < 180; ++i)
        {
            const G2DRect rect{int32_t(i % 17), int32_t(i % 13), 1, 1};
            assert(compositor.composite(i % width, i % height, layers[0], rect, G2D_BLEND_LEGACY_PEEK) == G2D_OK);
            assert(g2d_composite(&reference, i % width, i % height, &layers[0], &rect, G2D_BLEND_LEGACY_PEEK) ==
                   G2D_OK);
        }
        assert(compositor.finish(canvas, damage) == G2D_OK);
        assert(actual == expected); // Includes untouched row padding.
    }
    // A view is a synchronous borrow. Mutation after recording cannot change
    // the copied input used by the eventual batch.
    assert(compositor.begin(width, height) == G2D_OK);
    const G2DRect full{0, 0, width, height}, area{0, 0, 17, 13};
    assert(compositor.fill(full, {0, 0, 0, 0}) == G2D_OK);
    assert(g2d_fill_rect(&reference, &full, {0, 0, 0, 0}) == G2D_OK);
    assert(compositor.composite(1, 1, layers[0], area, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
    assert(g2d_composite(&reference, 1, 1, &layers[0], &area, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
    std::memset(storage[0].data(), 0, storage[0].size());
    assert(compositor.finish(canvas, full) == G2D_OK && actual == expected);
    const auto before = compositor.stats();
    for (uint32_t frame = 0; frame < 3; ++frame)
    {
        assert(compositor.begin(width, height) == G2D_OK);
        assert(compositor.fill(full, {0, 0, 0, 0}) == G2D_OK);
        assert(compositor.composite(1, 1, layers[0], area, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(compositor.finish(canvas, full) == G2D_OK);
    }
    const auto after = compositor.stats();
    assert(after.uploads == before.uploads + 1 && after.unchanged_sources >= before.unchanged_sources + 2);
    assert(after.gpu_commands == 0 && after.cpu_commands > 14000 && after.frames == 68);
    assert(compositor.begin(width, height) == G2D_OK);
    assert(compositor.fill(full, {1, 2, 3, 4}) == G2D_OK);
    compositor.discard();
    assert(compositor.finish(canvas, full) == G2D_INVALID);
    assert(compositor.close() == G2D_OK && compositor.close() == G2D_OK);
    std::puts("Managed desktop compositor: layer/damage pixels, batching, snapshot lifetime and source reuse passed");
}
