// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/user/wayland/server.h"
#include <assert.h>
#include <initializer_list>
#include <string.h>
#include <vector>

namespace
{
constexpr uint32_t surface = 7, xdg_surface = 8, toplevel = 9, buffer = 11, decoration = 12;

struct Fixture
{
    std::vector<std::vector<uint32_t>> events;
    uint32_t pixels[8] = {1, 2, 3, 4};
    uint32_t expected[4] = {1, 2, 3, 4};
    unsigned presents = 0;
    xjwayland::Decoration mode = xjwayland::ClientSide;
    xjwayland::Session *session;

    explicit Fixture(bool server_decoration = true)
    {
        const xjwayland::Backend backend = {
            this, emit, map, unmap, close_fd, present, hide, title, milliseconds,
            1280, 768, nullptr, nullptr, -1, 0, nullptr, nullptr
        };
        session = xjwayland::create(backend);
        assert(session);
        if (server_decoration) assert(xjwayland::enable_server_decorations(session));
        assert(send(1, 1, {2})); // wl_display.get_registry
        assert(bind(1, "wl_compositor", 4, 3));
        assert(bind(2, "wl_shm", 1, 4));
        assert(bind(3, "xdg_wm_base", 1, 5));
        if (server_decoration) assert(bind(11, "zxdg_decoration_manager_v1", 1, 6));
        assert(send(3, 0, {surface}));
        assert(send(5, 2, {xdg_surface, surface}));
        assert(send(xdg_surface, 1, {toplevel}));
        assert(send(4, 0, {10, sizeof(pixels)}, 33));
        assert(send(10, 0, {buffer, 0, 2, 2, 8, 1}));
    }

    ~Fixture() { xjwayland::destroy(session); }

    static bool emit(void *context, const void *bytes, size_t size)
    {
        auto &fixture = *static_cast<Fixture *>(context);
        const auto *words = static_cast<const uint32_t *>(bytes);
        fixture.events.emplace_back(words, words + size / sizeof(*words));
        return true;
    }
    static void *map(void *context, int fd, size_t bytes)
    {
        auto &fixture = *static_cast<Fixture *>(context);
        assert(fd == 33 && bytes == sizeof(fixture.pixels));
        return fixture.pixels;
    }
    static void unmap(void *, void *, size_t) {}
    static void close_fd(void *, int fd) { assert(fd == 33); }
    static bool present(void *context, uint32_t id, const xjwayland::Frame &frame)
    {
        auto &fixture = *static_cast<Fixture *>(context);
        assert(id == surface && frame.content_width == 2 && frame.content_height == 2);
        assert(frame.stride == 8 && !memcmp(frame.pixels, fixture.expected, sizeof(fixture.expected)));
        ++fixture.presents;
        fixture.mode = frame.decoration;
        return true;
    }
    static void hide(void *, uint32_t) {}
    static void title(void *, uint32_t, const char *) {}
    static uint32_t milliseconds(void *) { return 0; }

    bool send(uint32_t object, uint32_t opcode, std::initializer_list<uint32_t> body = {}, int fd = -1)
    {
        std::vector<uint32_t> message{object, uint32_t((body.size() + 2) * 4) << 16 | opcode};
        message.insert(message.end(), body);
        return xjwayland::feed(session, message.data(), message.size() * 4, fd < 0 ? nullptr : &fd, fd >= 0);
    }
    bool bind(uint32_t global, const char *interface, uint32_t version, uint32_t id)
    {
        const size_t length = strlen(interface) + 1;
        std::vector<uint32_t> message(6 + (length + 3) / 4);
        message[0] = 2;
        message[1] = uint32_t(message.size() * 4) << 16;
        message[2] = global;
        message[3] = uint32_t(length);
        memcpy(message.data() + 4, interface, length);
        message[message.size() - 2] = version;
        message.back() = id;
        return xjwayland::feed(session, message.data(), message.size() * 4);
    }
    void decorate() { assert(send(6, 1, {decoration, toplevel})); }

    uint32_t configured_mode(xjwayland::Decoration expected)
    {
        assert(events.size() >= 3);
        assert(events[events.size() - 3][0] == toplevel);
        const auto &mode_event = events[events.size() - 2];
        assert(mode_event == std::vector<uint32_t>({decoration, 12u << 16, expected}));
        assert(events.back()[0] == xdg_surface);
        return events.back()[2];
    }
};

void negotiated_frame()
{
    Fixture fixture;
    fixture.decorate();
    assert(fixture.send(decoration, 1, {xjwayland::ServerSide}));
    assert(fixture.send(6, 0)); // The decoration survives its factory.
    assert(fixture.send(surface, 6));
    const uint32_t initial = fixture.configured_mode(xjwayland::ServerSide);
    assert(fixture.send(xdg_surface, 4, {initial}));
    assert(fixture.send(surface, 1, {buffer, 0, 0}));
    assert(fixture.send(surface, 6));
    assert(fixture.mode == xjwayland::ServerSide);

    assert(fixture.send(decoration, 1, {xjwayland::ClientSide}));
    const uint32_t custom = fixture.configured_mode(xjwayland::ClientSide);
    assert(fixture.send(surface, 6)); // A commit without the new acknowledgement keeps the old mode.
    assert(fixture.mode == xjwayland::ServerSide);
    assert(fixture.send(xdg_surface, 4, {custom}));
    assert(fixture.send(surface, 6));
    assert(fixture.mode == xjwayland::ClientSide);

    assert(fixture.send(decoration, 2));
    assert(fixture.send(xdg_surface, 4, {fixture.configured_mode(xjwayland::ServerSide)}));
    assert(fixture.send(surface, 6));
    assert(fixture.mode == xjwayland::ServerSide);
    assert(fixture.send(decoration, 0));
    assert(fixture.send(surface, 6));
    assert(fixture.mode == xjwayland::ClientSide);
    assert(fixture.send(toplevel, 0));
}

void unnegotiated_frame()
{
    Fixture fixture(false);
    assert(fixture.send(surface, 6));
    assert(fixture.events.back()[0] == xdg_surface);
    assert(fixture.send(xdg_surface, 4, {fixture.events.back()[2]}));
    assert(fixture.send(surface, 1, {buffer, 0, 0}));
    assert(fixture.send(surface, 6));
    assert(fixture.mode == xjwayland::ClientSide);
    assert(!fixture.bind(11, "zxdg_decoration_manager_v1", 1, 6));
}

void retained_shm_layouts()
{
    Fixture fixture(false);
    assert(fixture.send(surface, 6));
    assert(fixture.send(xdg_surface, 4, {fixture.events.back()[2]}));
    assert(fixture.send(surface, 1, {buffer, 0, 0}));
    assert(fixture.send(surface, 6));
    assert(fixture.events.back() == std::vector<uint32_t>({buffer, 8u << 16}));

    // A client can immediately reuse released SHM. A commit without a
    // replacement must keep the packed snapshot even after that overwrite.
    const uint32_t padded[] = {0xeeee, 5, 6, 0xffff, 7, 8, 0xffff, 0};
    memcpy(fixture.pixels, padded, sizeof(padded));
    assert(fixture.send(surface, 6));
    const uint32_t expected[] = {5, 6, 7, 8};
    memcpy(fixture.expected, expected, sizeof(expected));
    assert(fixture.send(10, 0, {13, 4, 2, 2, 12, 0})); // offset and per-row padding
    assert(fixture.send(surface, 1, {13, 0, 0}));
    assert(fixture.send(surface, 6));
    assert(fixture.events.back() == std::vector<uint32_t>({13, 8u << 16}));
    memset(fixture.pixels, 0, sizeof(fixture.pixels));
    assert(fixture.send(surface, 6));
    assert(fixture.presents == 4);
}

void decoration_lifetime_errors()
{
    {
        Fixture fixture;
        fixture.decorate();
        assert(!fixture.send(surface, 1, {buffer, 0, 0}));
        assert(fixture.events.back()[2] == decoration && fixture.events.back()[3] == 0);
    }
    {
        Fixture fixture;
        fixture.decorate();
        assert(!fixture.send(toplevel, 0));
        assert(fixture.events.back()[2] == decoration && fixture.events.back()[3] == 2);
    }
}
} // namespace

int main()
{
    negotiated_frame();
    unnegotiated_frame();
    retained_shm_layouts();
    decoration_lifetime_errors();
}
