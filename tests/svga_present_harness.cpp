#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define private public
#include "svga/vmware_backend.h"
#undef private

namespace {
using gpu::SvgaGuestSurface;
std::vector<SvgaGuestSurface *> objects;
std::vector<uint32_t> visible;
uint32_t target, source, constants, left, top, right, bottom;
unsigned protocol_calls, constant_uploads, draws, fail_call;
std::vector<G2DRect> last_damage;

SvgaGuestSurface *object(uint32_t id)
{
    for (auto *entry : objects)
        if (entry->id == id) return entry;
    assert(false);
    return nullptr;
}

uint32_t *pixels(SvgaGuestSurface *surface)
{
    return static_cast<uint32_t *>(surface->mob->memory.data.data);
}

G2DStatus next_call()
{
    ++protocol_calls;
    return fail_call == protocol_calls ? G2D_NO_MEMORY : G2D_OK;
}
} // namespace

namespace gpu {
// Device and allocation adapters only: the backend's present_damage and the
// constants/draw/unbind encoders below are compiled from production sources.
G2DStatus SvgaGuest::create(const G2DSurfaceDesc &desc, SvgaGuestSurface **result, bool)
{
    auto *entry = new SvgaGuestSurface{};
    entry->desc = desc;
    entry->id = entry->view = uint32_t(objects.size()) + 1;
    entry->mob = new SvgaMob{};
    entry->mob->memory.data.data = std::calloc(desc.height, desc.stride_bytes);
    assert(entry->mob->memory.data.data);
    objects.push_back(entry);
    *result = entry;
    return G2D_OK;
}

G2DStatus SvgaGuest::execute(const uint32_t *words, uint32_t count, bool context)
{
    return device_->execute_context(words, count, context ? 1 : uint32_t(-1));
}

G2DStatus VmwareSvga::execute_context(const uint32_t *words, uint32_t count, uint32_t context)
{
    const auto status = next_call();
    if (status != G2D_OK) return status;
    for (uint32_t i = 0; i < count;)
    {
        assert(i + 2 <= count && words[i + 1] % 4 == 0);
        const uint32_t length = 2 + words[i + 1] / 4;
        assert(i + length <= count);
        const auto *packet = words + i;
        switch (packet[0])
        {
        case 1102:
            assert(context == uint32_t(-1));
            ++constant_uploads;
            break;
        case 1161:
            target = packet[3];
            break;
        case 1149:
            source = packet[4];
            break;
        case 1148:
            constants = packet[4];
            break;
        case 1174:
            break;
        case 1175:
            left = packet[3];
            top = packet[4];
            right = packet[5];
            bottom = packet[6];
            break;
        case 1152:
        {
            assert(context == 1);
            auto *dst = object(target), *src = object(source);
            const auto *values = pixels(object(constants));
            assert(values[8] == G2D_OP_BLIT && values[9] == G2D_COPY_RGBA && values[11] == 1);
            assert(right <= dst->desc.width && bottom <= dst->desc.height);
            for (uint32_t y = top; y < bottom; ++y)
                for (uint32_t x = left; x < right; ++x)
                    pixels(dst)[y * dst->desc.width + x] = pixels(src)[y * src->desc.width + x] | 0xff000000U;
            ++draws;
            break;
        }
        default:
            assert(false);
        }
        i += length;
    }
    return G2D_OK;
}

G2DStatus SvgaGuest::present(SvgaGuestSurface &surface, const G2DRect *regions, uint32_t count)
{
    assert(target == uint32_t(-1) && source == uint32_t(-1) && constants == uint32_t(-1));
    const auto status = next_call();
    if (status != G2D_OK) return status;
    assert(regions && count && count <= G2D_DISPLAY_MAX_REGIONS);
    last_damage.assign(regions, regions + count);
    visible.resize(surface.desc.width * surface.desc.height);
    for (const auto &region : last_damage)
    {
        assert(g2d_damage_valid(region, surface.desc));
        for (uint32_t y = region.y; y < uint32_t(region.y) + region.height; ++y)
        {
            const auto offset = y * surface.desc.width + region.x;
            std::copy_n(pixels(&surface) + offset, region.width, visible.begin() + offset);
        }
    }
    return G2D_OK;
}
} // namespace gpu

int main()
{
    gpu::VmwareBackend backend;
    backend.transport_.healthy_ = true;
    backend.transport_.width_ = 24;
    backend.transport_.height_ = 18;
    backend.guest_.device_ = &backend.transport_;
    backend.guest_.ready_ = true;
    backend.pixels_.guest_ = &backend.guest_;
    backend.pixels_.ready_ = true;
    const G2DSurfaceDesc desc{24, 18, 24 * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc constant_desc{64, 1, 256, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    assert(backend.guest_.create(constant_desc, &backend.pixels_.constants_) == G2D_OK);
    SvgaGuestSurface *input = nullptr;
    assert(backend.guest_.create(desc, &input) == G2D_OK);
    std::vector<uint32_t> expected(desc.width * desc.height, 0xff182838);
    std::copy(expected.begin(), expected.end(), pixels(input));
    const auto check_damage = [&](const G2DRect &rect) {
        assert(last_damage.size() == 1);
        const auto &published = last_damage.front();
        assert(published.x == rect.x && published.y == rect.y &&
               published.width == rect.width && published.height == rect.height);
    };
    const auto change = [&](const G2DRect &rect, uint32_t value) {
        for (uint32_t y = rect.y; y < uint32_t(rect.y) + rect.height; ++y)
            for (uint32_t x = rect.x; x < uint32_t(rect.x) + rect.width; ++x)
                expected[y * desc.width + x] = pixels(input)[y * desc.width + x] = value;
    };
    auto check = [&]() {
        assert(visible == expected);
        const auto *front = pixels(backend.scanout_[backend.scanout_slot_ ^ 1U]);
        assert(std::equal(expected.begin(), expected.end(), front));
    };
    const G2DRect full{0, 0, desc.width, desc.height};
    const G2DRect first{2, 3, 4, 5};
    assert(backend.present_damage(&backend, input, &desc, &first) == G2D_OK);
    check_damage(full);
    assert(protocol_calls == 3 && constant_uploads == 1 && draws == 1);
    check();
    for (unsigned frame = 0; frame < 6; ++frame)
    {
        const G2DRect damage{int32_t(2 + frame * 3), int32_t(3 + frame), 2, 2};
        change(damage, 0xff010203U + frame);
        const auto before = protocol_calls;
        const auto before_draws = draws;
        assert(backend.present_damage(&backend, input, &desc, &damage) == G2D_OK);
        check_damage(damage);
        assert(protocol_calls - before == 3 && draws - before_draws == (frame == 0 ? 1U : 2U));
        check();
    }
    const G2DRect regions[]{{1, 13, 2, 2}, {20, 2, 2, 2}};
    for (const auto &rect : regions) change(rect, 0xff454647U);
    const auto before = protocol_calls;
    const auto before_draws = draws;
    assert(backend.present_regions(&backend, input, &desc, regions, 2) == G2D_OK);
    assert(last_damage.size() == 2 && protocol_calls - before == 3 && draws - before_draws == 3);
    check();
    for (unsigned failing_stage : {1U, 2U, 3U})
    {
        fail_call = protocol_calls + failing_stage;
        const auto slot = backend.scanout_slot_;
        assert(backend.present_damage(&backend, input, &desc, &first) == G2D_NO_MEMORY);
        assert(backend.scanout_damage_.count == 0 && backend.scanout_slot_ == slot);
        assert(visible == expected);
        fail_call = 0;
        // The caller has consumed damage before an admission failure. A later
        // retry must include this unrelated changed pixel through full refresh.
        expected.back() = pixels(input)[expected.size() - 1] = 0xffabcdefU + failing_stage;
        assert(backend.present_damage(&backend, input, &desc, &first) == G2D_OK);
        check_damage(full);
        check();
    }
    for (auto *entry : objects)
    {
        std::free(entry->mob->memory.data.data);
        delete entry->mob;
        delete entry;
    }
    std::puts("SVGA presentation: disjoint alternating damage, three round trips, unbound sources and retry PASS");
}
