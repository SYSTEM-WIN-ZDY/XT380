// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/user/wayland/server.h"
#include <assert.h>
#include <string.h>
#include <string>
#include <vector>

namespace
{
using Words = std::vector<uint32_t>;
constexpr uint32_t compositor = 3, seat = 4, manager = 5, surface = 6, other = 7, input = 8, second = 9;
constexpr char manager_name[] = "zwp_text_input_manager_v3";

void append_string(Words &words, const char *text)
{
    const size_t length = strlen(text) + 1;
    words.push_back(uint32_t(length));
    const size_t offset = words.size();
    words.resize(offset + (length + 3) / 4);
    memcpy(words.data() + offset, text, length);
}

struct Fixture
{
    struct Update
    {
        uint32_t surface;
        xjwayland::TextInputState state;
    };
    xjwayland::Session *session;
    std::vector<Words> events;
    std::vector<Update> updates;

    static bool emit(void *context, const void *data, size_t size)
    {
        const auto *words = static_cast<const uint32_t *>(data);
        static_cast<Fixture *>(context)->events.emplace_back(words, words + size / 4);
        return true;
    }
    static void update(void *context, uint32_t target, const xjwayland::TextInputState &state)
    {
        static_cast<Fixture *>(context)->updates.push_back({target, state});
    }
    bool send(uint32_t id, unsigned opcode, const Words &body = {})
    {
        Words request{id, uint32_t((body.size() + 2) * 4) << 16 | opcode};
        request.insert(request.end(), body.begin(), body.end());
        return xjwayland::feed(session, request.data(), request.size() * 4);
    }
    bool bind(uint32_t name, const char *interface, uint32_t id)
    {
        Words body{name};
        append_string(body, interface);
        body.insert(body.end(), {1, id});
        return send(2, 0, body);
    }
    bool surrounding(const char *text, uint32_t cursor, uint32_t anchor)
    {
        Words body;
        append_string(body, text);
        body.insert(body.end(), {cursor, anchor});
        const bool accepted = send(input, 3, body);
        const auto info = xjwayland::last_request(session);
        assert(!strcmp(info.interface, "zwp_text_input_v3") && !info.argument_count);
        for (auto value : info.arguments) assert(!value);
        return accepted;
    }
    explicit Fixture(bool enabled = true, bool has_seat = true)
    {
        const xjwayland::Backend backend = {
            this, emit, [](void *, int, size_t) -> void * { return nullptr; }, [](void *, void *, size_t) {},
            [](void *, int) {}, [](void *, uint32_t, const xjwayland::Frame &) { return true; },
            [](void *, uint32_t) {}, [](void *, uint32_t, const char *) {}, [](void *) { return 0U; },
            1280, 768, [](void *, const void *, size_t, int) { return true; }, [](void *) { return true; },
            has_seat ? 12 : -1, 256, nullptr, nullptr
        };
        session = xjwayland::create(backend);
        assert(session && !xjwayland::enable_text_input(session, {}));
        if (enabled) assert(xjwayland::enable_text_input(session, {update}) == has_seat);
        assert(send(1, 1, {2}));
        assert(!xjwayland::enable_text_input(session, {update}));
        bool advertised = false;
        for (const auto &event : events)
        {
            if (strcmp(reinterpret_cast<const char *>(event.data() + 4), manager_name)) continue;
            assert(event[2] == 12 && event.back() == 1);
            advertised = true;
        }
        assert(advertised == (enabled && has_seat));
        if (!advertised)
        {
            assert(!bind(12, manager_name, manager));
            return;
        }
        assert(bind(1, "wl_compositor", compositor) && bind(5, "wl_seat", seat) && bind(12, manager_name, manager));
        assert(send(compositor, 0, {surface}) && send(compositor, 0, {other}));
        assert(send(manager, 1, {input, seat}));
        events.clear();
        assert(xjwayland::keyboard_focus(session, surface));
        assert(events == std::vector<Words>({{input, 12u << 16, surface}}));
        events.clear();
    }
    ~Fixture() { xjwayland::destroy(session); }

    void enable(uint32_t id = input) { assert(send(id, 1) && send(id, 7)); }
    void expect_text(uint32_t id, uint32_t target, uint32_t serial)
    {
        events.clear();
        assert(xjwayland::commit_text(session, target, "你"));
        Words text{id, (16u << 16) | 3};
        append_string(text, "你");
        assert(events == std::vector<Words>({text, {id, (12u << 16) | 5, serial}}));
    }
    void expect_ignored(uint32_t target = surface)
    {
        events.clear();
        assert(xjwayland::commit_text(session, target, "好") && events.empty());
    }
};

void buffered_editor()
{
    Fixture f;
    assert(f.send(input, 1) && f.send(input, 6, {uint32_t(-12), 23, 1, 18}));
    assert(f.surrounding("a你", 4, 1) && f.send(input, 4, {1}));
    assert(f.updates.empty());
    f.expect_ignored();
    assert(f.send(input, 7) && f.updates.size() == 1);
    const auto editor = f.updates.back().state;
    assert(f.updates.back().surface == surface && editor.control && editor.enabled && !editor.password);
    assert(editor.x == -12 && editor.y == 23 && editor.width == 1 && editor.height == 18);
    f.expect_text(input, surface, 1);
    f.expect_ignored(other);
    assert(f.send(input, 6, {21, 44, 0, 1}) && f.send(input, 7));
    assert(f.updates.back().state.control == editor.control && f.updates.back().state.x == 21);
    assert(f.send(input, 7)); // A no-op commit still counts toward done.
    f.expect_text(input, surface, 3);
    assert(f.send(input, 2));
    f.expect_text(input, surface, 3);
    assert(f.send(input, 7) && !f.updates.back().state.enabled);
    f.expect_ignored();
    f.enable();
    const auto next = f.updates.back().state;
    assert(next.enabled && next.control && next.control != editor.control && !next.x && !next.y);
    f.enable();
    assert(f.updates.back().state.control != next.control);
    f.expect_text(input, surface, 6);
    assert(!xjwayland::commit_text(f.session, surface, "\xed\xa0\x80"));
    assert(!xjwayland::commit_text(f.session, surface, std::string(4096, 'a').c_str()));
}

void private_fields()
{
    Fixture f;
    f.enable();
    unsigned serial = 1;
    for (const auto &type : std::vector<Words>{{0, 8}, {0, 9}, {0x40, 0}, {0x80, 0}})
    {
        assert(f.send(input, 5, type));
        f.expect_text(input, surface, serial);
        assert(f.send(input, 7) && f.updates.back().state.enabled && f.updates.back().state.password);
        f.expect_ignored();
        assert(f.send(input, 5, {0, 0}));
        f.expect_ignored();
        assert(f.send(input, 7) && !f.updates.back().state.password);
        serial += 2;
    }
    f.expect_text(input, surface, serial);
}

void focus_and_lifetime()
{
    Fixture f;
    f.enable();
    assert(f.send(manager, 1, {second, seat}) && f.events == std::vector<Words>({{second, 12u << 16, surface}}));
    assert(f.send(manager, 0)); // Factory destruction does not retire its children.
    f.enable(second);
    f.expect_text(input, surface, 1);
    f.events.clear();
    assert(f.send(input, 1) && xjwayland::keyboard_focus(f.session, other));
    assert(f.events == std::vector<Words>({{input, (12u << 16) | 1, surface}, {second, (12u << 16) | 1, surface},
                                          {input, 12u << 16, other}, {second, 12u << 16, other}}));
    assert(f.updates.back().surface == surface && !f.updates.back().state.enabled);
    assert(f.send(input, 7)); // An enable from the previous focus must not apply.
    f.expect_ignored(other);
    f.enable(second);
    f.expect_text(second, other, 2);
    assert(f.send(second, 0) && f.updates.back().surface == other && !f.updates.back().state.enabled);
    f.expect_ignored(other);
    assert(xjwayland::keyboard_focus(f.session, 0));
    f.enable();
    assert(xjwayland::keyboard_focus(f.session, surface));
    f.expect_ignored();
    f.enable();
    f.expect_text(input, surface, 4);
    assert(f.send(surface, 0) && !f.updates.back().state.enabled);
    f.expect_ignored();
    assert(xjwayland::keyboard_focus(f.session, other));
    f.enable();
    xjwayland::destroy(f.session);
    f.session = nullptr;
    assert(f.updates.back().surface == other && !f.updates.back().state.enabled);
}

void invalid_requests()
{
    Fixture invalid_seat;
    assert(!invalid_seat.send(manager, 1, {second, surface}));
    Fixture split;
    split.enable();
    assert(!split.surrounding("你", 1, 3) && !split.updates.back().state.enabled);
    Fixture invalid_utf8;
    assert(!invalid_utf8.surrounding("\xc0\x80", 0, 0));
    Fixture too_long;
    assert(too_long.surrounding(std::string(4000, 'z').c_str(), 4000, 4000));
    assert(!too_long.surrounding(std::string(4001, 'z').c_str(), 4001, 4001));
    Fixture incomplete;
    assert(!incomplete.send(input, 6, {10, 20, 30}));
}
} // namespace

int main()
{
    Fixture disabled(false), no_seat(true, false);
    buffered_editor();
    private_fields();
    focus_and_lifetime();
    invalid_requests();
}
