#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <map>
#include <unistd.h>

// Include the real callback and queue as well as testing the GUI controller.
#define main xphoton_application_entry
#include "../user/xphoton/main.cpp"
#undef main
#include "native_text_host_adapter.h"

namespace xphoton {
extern const Pixel PALETTE[24];
}
using namespace xphoton;
static int                screen_width = 1024, screen_height = 720, uploads = 0, loads = 0, dialogs = 0;
static UINT32             image_width = 20, image_height = 12;
static bool               decode_ok = true, flood_dialog_queue = false;
static std::string        dialog_path, dialog_initial_path, last_title;
static std::vector<Pixel> screen;
static std::vector<unsigned char>                     shared_clipboard;
static std::map<XClipU64, std::vector<unsigned char>> paste_tickets;
static std::map<XClipU64, XClipU64> paste_windows;
static XClipU64                                       last_paste;
static bool                                           clipboard_failed;
static bool permission_denied;
extern "C" int xj380_ensure_file_access(const char *, uint64_t)
{
    if (!permission_denied) return 0;
    errno = EACCES;
    return -1;
}

extern "C" XClipResult xapi_ClipboardAttach(XClipU64, XClipU32, XClipU32)
{
    return 0;
}
extern "C" XClipResult xapi_ClipboardSetData(const XClipOffer *offer)
{
    if (clipboard_failed) return -1;
    const auto &data  = offer->entries[0];
    const auto *bytes = reinterpret_cast<const unsigned char *>(data.data);
    shared_clipboard.assign(bytes, bytes + data.bytes);
    return 1;
}
extern "C" XClipResult xapi_ClipboardQuery(XClipInfo *info)
{
    if (shared_clipboard.empty()) return -1;
    *info            = {};
    info->count      = 1;
    info->entries[0] = {XCLIP_RGBA8, 0, shared_clipboard.size()};
    return 0;
}
extern "C" XClipResult xapi_RequestPaste(XClipU64 window, XClipU64)
{
    if (shared_clipboard.empty()) return -1;
    paste_tickets[++last_paste] = shared_clipboard;
    paste_windows[last_paste] = window;
    return last_paste;
}
extern "C" XClipResult xapi_GetPasteInfo(XClipU64 id, XClipInfo *info)
{
    if (!paste_tickets.count(id)) return -1;
    *info            = {};
    info->window = paste_windows[id];
    info->count      = 1;
    info->entries[0] = {XCLIP_RGBA8, 0, paste_tickets[id].size()};
    return 0;
}
extern "C" XClipResult xapi_ReadPaste(XClipU64 id, XClipU32, void *buffer, XClipU64 capacity)
{
    if (!paste_tickets.count(id) || capacity < paste_tickets[id].size()) return -1;
    memcpy(buffer, paste_tickets[id].data(), paste_tickets[id].size());
    return paste_tickets[id].size();
}
extern "C" XClipResult xapi_FinishPaste(XClipU64 id, XClipU32)
{
    paste_tickets.erase(id);
    paste_windows.erase(id);
    return 0;
}

void xapi_CreateWindow(HDLE *handle, XWINDOW *)
{
    *handle = 1;
}
void xapi_SetIcon(HDLE, char *) {}
void SetMsgPrcor(HDLE, MsgPrcor) {}
void xapi_SetWindowTitle(HDLE, char *title)
{
    last_title = title;
}
void xapi_GetWindowSize(HDLE, UINT64 *w, UINT64 *h)
{
    *w = screen_width;
    *h = screen_height;
}
int xapi_ImeSetContext(const XImeContext *)
{
    return 0;
}
void   xapi_Sleep(UINT64) {}
void   xapi_RefreshWindow(HDLE) {}
UINT64 xapi_CaptureScreen(XCOLORA *, UINT64, UINT32 *w, UINT32 *h)
{
    *w = screen_width;
    *h = screen_height;
    return 0;
}
void xapi_GetCurrentUser(UserInfo *user)
{
    memset(user, 0, sizeof(*user));
}
UINT64 xapi_CalcTextWidth(char *value, UINT32 size)
{
    unsigned width = 0;
    for (const unsigned char *p = (unsigned char *)value; *p; ++p)
        if ((*p & 0xc0) != 0x80) width += *p < 128 ? size / 2 : size;
    return width;
}
void xapi_DrawText(HDLE, UINT32 x, UINT32 y, char *value, UINT32 size, UINT32)
{
    assert(x + xapi_CalcTextWidth(value, size) <= (unsigned)screen_width && y + size <= (unsigned)screen_height);
}
void xapi_DrawRect(HDLE, UINT32 x1, UINT32 y1, UINT32 x2, UINT32 y2, UINT32 color, bool filled)
{
    assert(x1 <= x2 && y1 <= y2 && x2 < (unsigned)screen_width && y2 < (unsigned)screen_height);
    Pixel pixel = rgba(color >> 24, color >> 16, color >> 8);
    for (unsigned y = y1; y <= y2; ++y)
        for (unsigned x = x1; x <= x2; ++x)
            if (filled || x == x1 || x == x2 || y == y1 || y == y2) screen[(size_t)y * screen_width + x] = pixel;
}
void xapi_WriteBufferA(HDLE, UINT32 x, UINT32 y, UINT32 w, UINT32 h, XCOLORA *data)
{
    assert(w && h && x + w <= (unsigned)screen_width && y + h <= (unsigned)screen_height);
    for (unsigned row = 0; row < h; ++row)
        memcpy(screen.data() + (size_t)(y + row) * screen_width + x, data + (size_t)row * w, (size_t)w * 4);
    ++uploads;
}
void xapi_GetPicSize(UINT32 *w, UINT32 *h, char *)
{
    *w = image_width;
    *h = image_height;
}
bool xapi_LoadPicture(XCOLORA *data, UINT32 w, UINT32 h, char *)
{
    ++loads;
    if (!decode_ok) return false;
    for (size_t i = 0; i < (size_t)w * h; ++i)
        ((Pixel *)data)[i] = rgba((unsigned)i, 8, 9);
    return true;
}
UINT64 xapi_FileDialog(UINT64, char *, char *initial, char *out, UINT64 size)
{
    ++dialogs;
    dialog_initial_path = initial;
    snprintf(out, size, "%s", dialog_path.c_str());
    if (flood_dialog_queue)
        for (int i = 0; i < 10000; ++i)
            receive_message(MSG_KEYDOWN, 0, 'b');
    return 0;
}

static void screen_size(App &app, int w = 1024, int h = 720)
{
    screen_width  = w;
    screen_height = h;
    screen.resize((size_t)w * h);
    app.message(MSG_RESIZE, w, h);
}

static void setup(App &app)
{
    assert(app.initialize());
    app.window = 1;
    assert(app.canvas.create(100, 80));
    screen_size(app);
    app.view.zoom     = 100;
    app.view.scroll_x = app.view.scroll_y = 0;
    app.layout();
    app.render();
}

static std::vector<Pixel> pixels(const Canvas &canvas)
{
    return {canvas.pixels, canvas.pixels + (size_t)canvas.width * canvas.height};
}

static Point position(App &app, int x, int y)
{
    Point origin = app.view.origin(app.canvas);
    return {origin.x + x * app.view.zoom / 100, origin.y + y * app.view.zoom / 100};
}

static void send_point(App &app, UINT64 type, Point p)
{
    app.message(type, (UINT64)(INT64)p.x, (UINT64)(INT64)p.y);
}

static void stroke(App &app, Point a, Point b, bool right = false)
{
    send_point(app, right ? MSG_RBUTTON_PRESS : MSG_LBUTTON_PRESS, position(app, a.x, a.y));
    send_point(app, MSG_MOVE, position(app, b.x, b.y));
    if (!right) send_point(app, MSG_LBUTTONUP, position(app, b.x, b.y));
    send_point(app, right ? MSG_RBUTTON : MSG_LBUTTON, position(app, b.x, b.y));
}

static void click(App &app, int id, bool right = false)
{
    app.layout();
    for (int i = app.control_count - 1; i >= 0; --i)
    {
        Control item = app.controls[i];
        if (item.id != id) continue;
        Point p = {item.rect.x + item.rect.w / 2, item.rect.y + item.rect.h / 2};
        send_point(app, right ? MSG_RBUTTON_PRESS : MSG_LBUTTON_PRESS, p);
        if (!right) send_point(app, MSG_LBUTTONUP, p);
        send_point(app, right ? MSG_RBUTTON : MSG_LBUTTON, p);
        return;
    }
    assert(false && "Expected control was not laid out");
}

static void drawing_selection_tests()
{
    App app;
    setup(app);
    auto original = pixels(app.canvas);
    app.command(CMD_TOOL + PENCIL);
    stroke(app, {1, 1}, {98, 70});
    assert(app.history.dirty() && app.canvas.get(1, 1) == app.primary && app.canvas.get(98, 70) == app.primary);
    assert(last_title.find('*') != std::string::npos && app.drag == DRAG_NONE);
    auto drawn = pixels(app.canvas);
    app.command(CMD_UNDO);
    assert(pixels(app.canvas) == original && !app.history.dirty());
    app.command(CMD_REDO);
    assert(pixels(app.canvas) == drawn);

    app.command(CMD_TOOL + LINE);
    send_point(app, MSG_LBUTTON_PRESS, position(app, 12, 24));
    send_point(app, MSG_MOVE, position(app, 80, 24));
    assert(app.history.active());
    app.message(MSG_KEYDOWN, 0, XKEY_ESC);
    assert(!app.history.active() && pixels(app.canvas) == drawn);
    send_point(app, MSG_LBUTTON, position(app, 80, 24));

    app.command(CMD_TOOL + SELECT);
    stroke(app, {10, 10}, {30, 30});
    assert(app.selection.w == 21 && app.selection.h == 21);
    app.command(CMD_COPY);
    assert(app.clipboard.width == 21);
    auto before_move = pixels(app.canvas);
    stroke(app, {12, 12}, {22, 22});
    assert(app.selection.x == 20 && app.selection.y == 20);
    app.command(CMD_UNDO);
    assert(pixels(app.canvas) == before_move);
    app.command(CMD_PASTE);
    app.message(MSG_PASTE, last_paste, 0);
    assert(!app.selection.empty() && app.tool == SELECT);
    app.command(CMD_CROP);
    assert(app.canvas.width == 21 && app.canvas.height == 21);
    app.command(CMD_UNDO);
    assert(app.canvas.width == 100 && app.canvas.height == 80);
    app.command(CMD_TOOL + BRUSH);
    app.secondary = rgba(240, 100, 20);
    stroke(app, {30, 30}, {70, 70}, true);
    assert(app.canvas.get(30, 30) == app.secondary && app.drag == DRAG_NONE);

    // A captured release over a toolbar must finish a stroke without invoking
    // the command underneath the release point.
    int old_dialogs = dialogs;
    send_point(app, MSG_LBUTTON_PRESS, position(app, 50, 30));
    send_point(app, MSG_MOVE, {100, 50});
    send_point(app, MSG_LBUTTONUP, {100, 50});
    send_point(app, MSG_LBUTTON, {100, 50});
    assert(app.drag == DRAG_NONE && dialogs == old_dialogs);
    drawn = pixels(app.canvas);
    send_point(app, MSG_MOVE, position(app, 70, 30));
    assert(pixels(app.canvas) == drawn);
    send_point(app, MSG_LBUTTON_PRESS, position(app, 40, 40));
    send_point(app, MSG_MOVE, position(app, 60, 60));
    app.message(MSG_RESIZE, 800, 600);
    screen_width  = 800;
    screen_height = 600;
    screen.resize(800 * 600);
    assert(app.drag == DRAG_NONE && !app.history.active() && pixels(app.canvas) == drawn);
    app.render();
}

static void dialog_and_save_tests(const std::string &directory)
{
    App app;
    setup(app);
    stroke(app, {10, 10}, {20, 20});
    auto original = pixels(app.canvas);
    click(app, CMD_NEW);
    assert(app.modal == MODAL_UNSAVED);
    click(app, CMD_MODAL_CANCEL);
    assert(app.modal == MODAL_NONE && pixels(app.canvas) == original && app.history.dirty());
    app.command(CMD_NEW);
    click(app, CMD_MODAL_DISCARD);
    assert(app.modal == MODAL_NEW);
    app.message(MSG_KEYDOWN, 0, '3');
    app.message(MSG_KEYDOWN, 0, '2');
    app.message(MSG_KEYDOWN, 0, XKEY_TAB);
    app.message(MSG_KEYDOWN, 0, '2');
    app.message(MSG_KEYDOWN, 0, '4');
    app.message(MSG_KEYDOWN, 0, XKEY_ENTER);
    assert(app.modal == MODAL_NONE && app.canvas.width == 32 && app.canvas.height == 24 && !app.history.dirty());
    app.command(CMD_CUSTOM_COLOR);
    strcpy(app.input[0], "1234AB");
    click(app, CMD_MODAL_OK);
    assert(app.primary == rgba(0x12, 0x34, 0xab));
    app.command(CMD_TOOL + PENCIL);
    stroke(app, {4, 4}, {18, 18});
    dialog_path.clear();
    assert(!app.save(false) && app.history.dirty());
    assert(dialog_initial_path[0] == '/' && dialog_initial_path.find("/xPhoton.png") != std::string::npos);
    dialog_path        = directory + "/saved.png";
    permission_denied = true;
    auto refused_canvas = pixels(app.canvas);
    std::string refused_path = app.path;
    assert(!app.save(false) && app.history.dirty() && pixels(app.canvas) == refused_canvas);
    assert(app.path == refused_path && access(dialog_path.c_str(), F_OK) < 0);
    assert(!app.load("another.png") && app.history.dirty() && pixels(app.canvas) == refused_canvas);
    permission_denied = false;
    flood_dialog_queue = true;
    assert(app.save(false) && !app.history.dirty());
    flood_dialog_queue = false;
    assert(!__atomic_load_n(&overflow, __ATOMIC_ACQUIRE));
    assert(read_index == write_index);
    app.command(CMD_UNDO);
    assert(app.history.dirty());
    app.command(CMD_REDO);
    assert(!app.history.dirty());
    stroke(app, {2, 2}, {20, 15});
    assert(app.history.dirty());
    assert(!app.save(true) && app.modal == MODAL_OVERWRITE);
    click(app, CMD_MODAL_CANCEL);
    assert(app.history.dirty() && app.modal == MODAL_NONE);
    assert(!app.save(true) && app.modal == MODAL_OVERWRITE);
    click(app, CMD_MODAL_SAVE);
    assert(!app.history.dirty() && app.modal == MODAL_NONE);
    stroke(app, {7, 2}, {7, 20});
    dialog_path = directory + "/missing/failed.png";
    assert(!app.save(true) && app.history.dirty());
    app.command(CMD_EXIT);
    assert(app.running && app.modal == MODAL_UNSAVED);
    click(app, CMD_MODAL_CANCEL);
    assert(app.running);
    app.command(CMD_EXIT);
    click(app, CMD_MODAL_SAVE); // existing current path, normal save
    assert(!app.running && !app.history.dirty());
}

static void loading_rendering_and_input_tests()
{
    App app;
    setup(app);
    auto original = pixels(app.canvas);
    decode_ok     = false;
    assert(!app.load("bad.png") && pixels(app.canvas) == original);
    decode_ok     = true;
    image_width   = 8192;
    image_height  = 8192;
    int old_loads = loads;
    assert(!app.load("too-big.png") && loads == old_loads && pixels(app.canvas) == original);
    image_width  = 20;
    image_height = 12;
    assert(app.load("good.png") && !app.history.dirty() && app.canvas.width == 20);
    assert(app.path[0] == '/' && strstr(app.path, "/good.png"));
    original = pixels(app.canvas);
    app.command(CMD_ZOOM_IN);
    app.command(CMD_FIT);
    app.command(CMD_ACTUAL_SIZE);
    assert(pixels(app.canvas) == original && loads == old_loads + 1);
    click(app, CMD_MENU + 1);
    assert(app.menu == 1);
    app.render();
    app.message(MSG_KEYDOWN, 0, XKEY_ESC);
    assert(app.menu == -1);
    click(app, CMD_PALETTE + 4, true);
    assert(app.secondary == PALETTE[4]);
    app.command(CMD_SELECT_ALL);
    auto before_render = pixels(app.canvas);
    app.render();
    assert(pixels(app.canvas) == before_render && uploads > 0);
    for (Point size : {
             Point{640,  480},
             Point{320,  240},
             Point{150,  100},
             Point{1,    1  },
             Point{1024, 720}
    })
    {
        screen_size(app, size.x, size.y);
        app.render();
        assert(pixels(app.canvas) == before_render);
    }
    app.command(CMD_RESIZE_IMAGE);
    strcpy(app.input[0], "8192");
    strcpy(app.input[1], "8192");
    app.message(MSG_KEYDOWN, 0, XKEY_ENTER);
    assert(app.modal == MODAL_IMAGE_SIZE && pixels(app.canvas) == before_render);
    app.message(MSG_KEYDOWN, 0, XKEY_ESC);
    app.command(CMD_TOOL + LINE);
    send_point(app, MSG_LBUTTON_PRESS, position(app, 5, 5));
    assert(app.history.active());
    // Queue pressure cannot strand an active stroke or a modifier key.
    app.ctrl = app.shift = app.space = true;
    for (int i = 0; i < 10000; ++i)
        receive_message(MSG_MOVE, 200, 300);
    process_messages(app);
    assert(app.drag == DRAG_NONE && !app.history.active() && !app.ctrl && !app.shift && !app.space);
    assert(pixels(app.canvas) == before_render);
    discard_input();
    receive_message(MSG_KEYDOWN, 0, 'b');
    receive_message(MSG_CHAR, 0, 'e');
    process_messages(app);
    assert(app.tool == BRUSH); // No duplicate legacy character dispatch.
    std::atomic<bool> done(false);
    std::thread       producer([&done]() {
        for (int i = 0; i < 10000; ++i)
            receive_message(MSG_MOVE, 250, 300);
        done.store(true);
    });
    while (!done.load())
        process_messages(app);
    producer.join();
    while (read_index != write_index)
        process_messages(app);
    assert(!app.history.active());
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    drawing_selection_tests();
    dialog_and_save_tests(argv[1]);
    loading_rendering_and_input_tests();
    puts("xPhoton GUI gestures/dialogs/render bounds/queue recovery checks passed");
}
