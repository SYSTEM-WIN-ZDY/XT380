// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/user/x11/xwm.h"
#include "../include/xwindow_control.h"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using Packet = std::vector<uint8_t>;
static xjx11::Manager *manager;
static std::vector<Packet> requests;
static std::map<std::string, uint32_t> atoms;
static uint32_t focused, last_mapped, activated;
static unsigned focus_count, take_focus_count;
static bool completion_checked;

static void put(Packet &packet, size_t offset, uint32_t value, size_t size = 4)
{
    memcpy(&packet[offset], &value, size);
}

static uint32_t get(const Packet &packet, size_t offset)
{
    uint32_t value;
    memcpy(&value, packet.data() + offset, sizeof(value));
    return value;
}

static bool emit(void *, const void *bytes, size_t size)
{
    const auto *data = static_cast<const uint8_t *>(bytes);
    requests.emplace_back(data, data + size);
    if (data[0] == 42) // SetInputFocus
    {
        memcpy(&focused, data + 4, 4);
        ++focus_count;
    }
    if (data[0] == 25 && get(requests.back(), 24) == atoms["WM_TAKE_FOCUS"])
        ++take_focus_count;
    return true;
}

static bool window(void *, uint32_t surface, const char *, bool mapped, bool)
{
    if (mapped && surface == 24 && !completion_checked)
    {
        int32_t x = 0, y = 0;
        assert(xjx11::popup_offset(manager, surface, 21, x, y) && x == 53 && y == 113);
        completion_checked = true;
    }
    if (mapped) last_mapped = surface;
    return true;
}

static bool action(void *, uint32_t surface, xjx11::WindowAction operation, xjx11::WindowState &)
{
    if (operation == xjx11::Activate) activated = surface;
    return true;
}

static void property(Packet &reply, uint32_t type, std::initializer_list<uint32_t> values)
{
    reply.resize(32 + values.size() * 4);
    reply[1] = 32;
    put(reply, 4, values.size());
    put(reply, 8, type);
    put(reply, 16, values.size());
    size_t offset = 32;
    for (uint32_t value : values) { put(reply, offset, value); offset += 4; }
}

// Respond to the real manager's setup, intern and property requests. The
// initial 12-byte authentication packet does not consume a sequence number.
static void feed(const Packet &packet)
{
    assert(xjx11::feed(manager, packet.data(), packet.size()));
    static size_t next = 1;
    while (next < requests.size())
    {
        const Packet request = requests[next];
        Packet reply(32);
        reply[0] = 1;
        put(reply, 2, next++, 2);
        if (request[0] == 16)
        {
            put(reply, 8, 100 + next);
            const char *name = reinterpret_cast<const char *>(request.data() + 8);
            atoms[std::string(name, get(request, 4) & 0xffff)] = 100 + next;
        }
        else if (request[0] == 98) { reply[8] = 1; reply[9] = 150; }
        else if (request[0] == 20)
        {
            const uint32_t id = get(request, 4), atom = get(request, 8);
            if (id >= 1100)
            {
                // Wine's file dialog and completion list both request the
                // globally active input model. Their Motif decorations differ.
                if (atom == atoms["WM_HINTS"]) property(reply, atom, {1, id == 1102 ? 1U : 0U});
                if (atom == atoms["WM_PROTOCOLS"] && id != 1104) property(reply, 4, {atoms["WM_TAKE_FOCUS"]});
                if (atom == atoms["WM_TRANSIENT_FOR"]) property(reply, 33, {id == 1103 ? 1000U : 1002U});
                if (atom == atoms["_NET_WM_WINDOW_TYPE"] && id != 1106)
                    property(reply, 4, {atoms["_NET_WM_WINDOW_TYPE_DIALOG"]});
                if (atom == atoms["_MOTIF_WM_HINTS"])
                    property(reply, atom, {3, 0x26, id == 1100 ? 0x1aU : id == 1105 ? 0U : 6U});
            }
        }
        else if (request[0] != 43) continue;
        assert(xjx11::feed(manager, reply.data(), reply.size()));
    }
}

static void map(uint32_t id, uint32_t surface, int x, int y, bool redirect, bool early_commit = false)
{
    Packet create(32);
    create[0] = 16; put(create, 4, 1); put(create, 8, id);
    put(create, 12, x, 2); put(create, 14, y, 2); create[22] = redirect;
    feed(create);
    Packet mapped(32);
    mapped[0] = 19; put(mapped, 4, 1); put(mapped, 8, id); mapped[12] = redirect;
    Packet associate(32);
    associate[0] = 33; associate[1] = 32; put(associate, 4, id);
    put(associate, 8, atoms.at("WL_SURFACE_ID")); put(associate, 12, surface);
    if (early_commit)
    {
        // If Xwayland committed the first frame already, the backend's
        // first mapped notification can synchronously create a native window.
        assert(xjx11::feed(manager, mapped.data(), mapped.size()));
        assert(xjx11::feed(manager, associate.data(), associate.size()));
        assert(last_mapped != surface);
        feed({});
        assert(last_mapped == surface);
        return;
    }
    feed(mapped);
    feed(associate);
}

static void x11_focus()
{
    manager = xjx11::create({nullptr, emit, window, action, nullptr, nullptr});
    Packet setup(80);
    setup[0] = 1; setup[28] = 1; put(setup, 6, 18, 2);
    put(setup, 12, 0x10000); put(setup, 16, 0xffff); put(setup, 40, 1);
    feed(setup);
    assert(atoms.at("WL_SURFACE_ID") && xjx11::ready(manager));
    int32_t x = 0, y = 0;
    map(1000, 16, -100, 12, true);
    assert(!xjx11::popup_offset(manager, 16, 0, x, y));
    assert(xjx11::focus(manager, 16) && focused == 1000 && focus_count == 1);
    map(1001, 21, -80, 42, true);
    assert(xjx11::popup_offset(manager, 21, 16, x, y) && x == 20 && y == 30);
    Packet configure(32);
    configure[0] = 22; put(configure, 8, 1001); put(configure, 12, 0x7fff);
    put(configure, 16, -110, 2); put(configure, 18, 52, 2);
    feed(configure);
    assert(xjx11::popup_offset(manager, 21, 16, x, y) && x == -10 && y == 40);
    Packet unmap(32);
    unmap[0] = 18; put(unmap, 8, 1001); feed(unmap);
    assert(!xjx11::popup_offset(manager, 21, 16, x, y));
    assert(focused == 1000 && focus_count == 1);
    // A managed dialog reusing the surface ID must be activatable.
    map(1002, 21, 0, 0, false);
    assert(!xjx11::popup_offset(manager, 21, 16, x, y));
    assert(xjx11::focus(manager, 21) && focused == 1002 && focus_count == 2);
    map(1003, 22, 20, 30, true);
    assert(!xjx11::popup_offset(manager, 22, 16, x, y));
    assert(xjx11::popup_offset(manager, 22, 21, x, y));
    map(1101, 24, 53, 113, false, true);
    assert(completion_checked && focused == 1002 && !take_focus_count);
    // The first Wayland commit can also arrive after XWM association, in
    // between a PropertyNotify and the reply to the new GetProperty.
    Packet hints(32);
    hints[0] = 28; put(hints, 4, 1101); put(hints, 8, atoms.at("WM_HINTS"));
    assert(xjx11::feed(manager, hints.data(), hints.size()));
    assert(xjx11::popup_offset(manager, 24, 21, x, y));
    feed({});
    // Direct input, another owner, missing protocols, frameless CSD, and
    // non-dialog roles must not be demoted merely for lacking a title bar.
    for (uint32_t id = 1102; id <= 1106; ++id)
    {
        const uint32_t surface = 25 + (id - 1102);
        map(id, surface, 30, 50, false, true);
        assert(!xjx11::popup_offset(manager, surface, 21, x, y));
    }
    // Globally active ICCCM clients decline direct SetInputFocus but handle
    // WM_TAKE_FOCUS themselves. Their managed dialogs must remain usable.
    map(1100, 23, 10, 20, false, true);
    assert(!xjx11::popup_offset(manager, 23, 21, x, y));
    assert(!xjx11::restore_transient_parent(manager, 23) && !activated);
    assert(xjx11::focus(manager, 23) && take_focus_count == 1 && focus_count == 2);
    assert(xjx11::restore_transient_parent(manager, 23) && activated == 21);
    activated = 0;
    assert(xjx11::focus(manager, 16));
    assert(!xjx11::restore_transient_parent(manager, 23) && !activated);
    assert(xjx11::focus(manager, 23));
    put(unmap, 8, 1002); feed(unmap);
    map(1002, 21, 10, 20, false);
    assert(!xjx11::restore_transient_parent(manager, 23) && !activated);
    xjx11::destroy(manager);
}

enum { XWIN_NORMAL, DEATH, OUT };
struct Process { int status; };
struct Task { Process *parent_group; int status, window_count; };
using tcb_t = Task *;
struct SHEET { int bx, by; void *buffer; };
struct WINDOWLS
{
    SHEET *w_sheet;
    Task *w_task;
    unsigned type, width, height;
    bool wayland_input, client_decorated;
    uint64_t ime_user_handle;
};
struct XWM_INFO { WINDOWLS *active; };
struct Screen { int vertical_resolution; };
struct SHEET_INFO { unsigned scrx, scry; Screen *fbc; };
struct Dock { int icon; };
using TDB_t = Dock *;
static struct { SHEET *sht_now; } ms_dec;
static int window_create_offest_xy = 64, docked, published;
static void release_task_dock_icon(int) {}
static WINDOWLS *sht_found_win(XWM_INFO *wm, SHEET_INFO *, SHEET *sheet)
{
    return wm->active->w_sheet == sheet ? wm->active : nullptr;
}
static void publish_sheet(SHEET_INFO *, SHEET *sheet, int x, int y, int, SHEET **)
{
    sheet->bx = x;
    sheet->by = y;
}
static void publish_window_node(XWM_INFO *, WINDOWLS *, WINDOWLS **) { ++published; }
static void register_task_dock(WINDOWLS *, Dock *) { ++docked; }
static void restore_and_focus_window(XWM_INFO *wm, SHEET_INFO *, WINDOWLS *w)
{
    wm->active = w;
    ms_dec.sht_now = w->w_sheet;
}
#include "publication.inc"

int main()
{
    x11_focus();
    Process group = {}, foreign = {};
    Task task = {&group, 0, 0};
    Screen screen = {600};
    SHEET_INFO desktop = {800, 600, &screen};
    SHEET first = {40, 30, nullptr}, second = {}, third = {};
    WINDOWLS editor = {&first, &task, XWIN_NORMAL, 500, 400, true, false, 88};
    WINDOWLS menu = {&second, &task, XWIN_NORMAL, 160, 100, true, true, 89};
    XWM_INFO wm = {&editor};
    ms_dec.sht_now = &first;
    XWindowPopupPlacement placement = {88, 20, 30};
    assert(publish_normal_window(&wm, &desktop, &menu, nullptr, &placement));
    assert(second.bx == 72 && second.by == 87 && menu.type == XWIN_WAYLAND_POPUP);
    assert(!window_can_alt_tab(&menu) && wm.active == &editor && ms_dec.sht_now == &first);
    assert(!docked && published == 1 && window_create_offest_xy == 64);
    assert(popup_origin(80, 12, INT32_MIN, 80, 800) == 0);
    assert(popup_origin(80, 12, INT32_MAX, 80, 800) == 720);
    assert(popup_origin(80, 12, INT32_MAX, 900, 800) == 0);
    for (bool wrong_handle : {false, true})
    {
        Task other = {wrong_handle ? &group : &foreign, 0, 0};
        auto *stale = static_cast<WINDOWLS *>(malloc(sizeof(WINDOWLS)));
        *stale = menu;
        stale->w_sheet = static_cast<SHEET *>(calloc(1, sizeof(SHEET)));
        stale->w_task = &other;
        placement.owner = wrong_handle ? 98 : 88;
        assert(!publish_normal_window(&wm, &desktop, stale, nullptr, &placement));
        assert(wm.active == &editor && published == 1 && !docked);
    }
    WINDOWLS dialog = {&third, &task, XWIN_NORMAL, 300, 200, true, true, 90};
    assert(publish_normal_window(&wm, &desktop, &dialog, nullptr, nullptr));
    assert(window_can_alt_tab(&dialog) && wm.active == &dialog && ms_dec.sht_now == &third);
    assert(docked == 1 && published == 2 && window_create_offest_xy == 96);
}
