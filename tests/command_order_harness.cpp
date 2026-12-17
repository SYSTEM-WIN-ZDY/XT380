#include <graphics/command_order.h>
#include <array>
#include <cassert>
#include <climits>
#include <cstdio>
#include <cstring>
#include <vector>

bool g2d_platform_can_run() { return true; }
static bool locked;
void g2d_state_lock() { assert(!locked); locked = true; }
void g2d_state_unlock() { assert(locked); locked = false; }

static uint32_t random_state = 0x56b87d39;
static uint32_t random_value()
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

static G2DSurface *surface(unsigned index) { return reinterpret_cast<G2DSurface *>(uintptr_t(index + 1)); }
static unsigned index_of(G2DSurface *value) { return unsigned(reinterpret_cast<uintptr_t>(value) - 1); }
using Images = std::array<std::vector<uint8_t>, 3>;

static void execute(Images &images, const std::vector<G2DCommand> &commands)
{
    std::array<G2DSurfaceView, 3> views{};
    for (unsigned i = 0; i < 3; ++i)
        assert(g2d_view_init_packed(&views[i], images[i].data(), 24, 18,
                                   i == 2 ? G2D_BGRA8888 : G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    for (const auto &command : commands)
    {
        auto &dst = views[index_of(command.dst)];
        G2DStatus status;
        if (command.type == G2D_OP_FILL)
            status = g2d_fill_rect(&dst, &command.rect, command.color);
        else if (command.type == G2D_OP_BLIT)
            status = g2d_blit(&dst, command.dst_x, command.dst_y, &views[index_of(command.src)], &command.rect,
                              command.mode, command.alpha_threshold);
        else
            status = g2d_composite(&dst, command.dst_x, command.dst_y, &views[index_of(command.src)],
                                   &command.rect, command.mode);
        assert(status == G2D_OK);
    }
}

static unsigned groups(const std::vector<G2DCommand> &commands)
{
    unsigned result = !commands.empty();
    for (size_t i = 1; i < commands.size(); ++i)
        result += gpu::command_order::render(commands[i]) != gpu::command_order::render(commands[i - 1]);
    return result;
}

int main()
{
    unsigned changed = 0;
    for (unsigned trial = 0; trial < 4000; ++trial)
    {
        Images initial;
        for (auto &image : initial)
        {
            image.resize(24 * 18 * 4);
            for (auto &byte : image) byte = uint8_t(random_value());
        }
        std::vector<G2DCommand> commands(3 + random_value() % 126);
        for (unsigned i = 0; i < commands.size(); ++i)
        {
            auto &c = commands[i];
            c.struct_size = sizeof(c);
            c.type = 1 + random_value() % 3;
            unsigned dst = random_value() % 3, src = random_value() % 3;
            if (c.type == G2D_OP_COMPOSITE && src == dst) src = (dst + 1) % 3;
            c.dst = surface(dst);
            c.src = c.type == G2D_OP_FILL ? nullptr : surface(src);
            c.mode = c.type == G2D_OP_COMPOSITE ? random_value() % 4 : 0;
            c.rect = {int(random_value() % 40) - 8, int(random_value() % 34) - 8,
                      random_value() % 32, random_value() % 26};
            c.dst_x = int(random_value() % 40) - 8;
            c.dst_y = int(random_value() % 34) - 8;
            c.color = {uint8_t(random_value()), uint8_t(random_value()), uint8_t(random_value()), uint8_t(random_value())};
            c.alpha_threshold = i; // Unique identity; these copy modes ignore it.
        }
        auto ordered = commands;
        bool regrouped = gpu::group_independent_commands(ordered.data(), uint32_t(ordered.size()));
        changed += regrouped;
        assert(regrouped ? groups(ordered) < groups(commands) : groups(ordered) == groups(commands));
        std::array<bool, G2D_MAX_COMMANDS> seen{};
        for (const auto &c : ordered)
        {
            assert(c.alpha_threshold < commands.size() && !seen[c.alpha_threshold]);
            seen[c.alpha_threshold] = true;
            assert(!memcmp(&c, &commands[c.alpha_threshold], sizeof(c)));
        }
        auto expected = initial, actual = initial;
        execute(expected, commands);
        execute(actual, ordered);
        assert(actual == expected);
    }
    assert(changed > 100);

    // Many separated borders/interiors have no cross-strip dependency. There
    // is still an initial clear and an alpha read of the cleared destination.
    std::vector<G2DCommand> strips(127);
    strips[0] = {sizeof(G2DCommand), G2D_OP_FILL, 0, surface(0), nullptr, {0, 0, 256, 64}, 0, 0, {}, 0};
    for (unsigned i = 1; i < strips.size(); ++i)
        strips[i] = {sizeof(G2DCommand), i % 2 ? G2D_OP_COMPOSITE : G2D_OP_BLIT,
                     i % 2 ? uint32_t(G2D_BLEND_LEGACY_SHEET) : 0U, surface(0), surface(1),
                     {0, 0, 2, 64}, int32_t(2 * (i - 1)), 0, {}, i};
    const auto old_groups = groups(strips);
    assert(gpu::group_independent_commands(strips.data(), uint32_t(strips.size())) && groups(strips) == 2);
    assert(strips[0].type == G2D_OP_FILL);
    G2DCommand a{}, b{};
    a.type = b.type = G2D_OP_FILL; a.dst = b.dst = surface(0);
    a.rect = {INT_MIN, INT_MIN, UINT_MAX, UINT_MAX};
    b.rect = {INT_MAX - 1, INT_MAX - 1, 8, 8};
    assert(gpu::command_order::depends(a, b));
    assert(!gpu::group_independent_commands(nullptr, 128));
    assert(!gpu::group_independent_commands(&a, 129));
    std::printf("PASS 4000 pixel differentials, aliases/clipping/alpha, permutations; regrouped=%u strips=%u->2\n",
                changed, old_groups);
}
