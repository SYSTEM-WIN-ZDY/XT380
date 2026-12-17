#include <atomic>
#include <cassert>
#include <stdexcept>
#include <string>
#include <thread>
#include "../user/picturer/picturer.cpp"
#include "native_text_host_adapter.h"

struct StopViewer {};
static bool mock_permission_denied;
extern "C" int xj380_ensure_file_access(const char *, uint64_t)
{
    if (!mock_permission_denied) return 0;
    errno = EACCES;
    return -1;
}
static bool mock_stop;
static UINT64 mock_now = 1000000000ULL;
static int mock_loads, mock_headers, mock_uploads, mock_dialogs;
static UINT32 mock_width = 400, mock_height = 300;
static bool mock_fail_load;
static std::string mock_dialog_path;
static UINT64 mock_free_memory = 4ULL * 1024 * 1024 * 1024;

void xapi_CreateWindow(HDLE *window, XWINDOW *) { *window = 1; }
void xapi_SetIcon(HDLE, char *) {}
void SetMsgPrcor(HDLE, MsgPrcor) {}
int SetTimedMsgPrcor(HDLE, MsgPrcor) { return 1; }
void xapi_SetWindowTitle(HDLE, char *) {}
void xapi_DrawText(HDLE, UINT32, UINT32, char *, UINT32, UINT32) {}
void xapi_DrawRect(HDLE, UINT32, UINT32, UINT32, UINT32, UINT32, bool) {}
void xapi_DrawLine(HDLE, UINT32, UINT32, UINT32, UINT32, UINT32) {}
UINT64 xapi_CalcTextWidth(char *text, UINT32) { return std::strlen(text) * 7; }
void xapi_WriteBufferA(HDLE, UINT32, UINT32, UINT32 width, UINT32 height, XCOLORA *pixels)
{
    assert(width > 0 && height > 0 && pixels);
    ++mock_uploads;
}
void xapi_RefreshWindow(HDLE) {}
UINT64 xapi_GetTimeNano() { mock_now += 20000000ULL; return mock_now; }
void xapi_Sleep(UINT64)
{
    if (mock_stop) throw StopViewer();
    std::this_thread::yield();
}
void xapi_GetPicSize(UINT32 *width, UINT32 *height, char *path)
{
    ++mock_headers;
    *width = std::strstr(path, "bad.jpg") ? 0 : mock_width;
    *height = std::strstr(path, "bad.jpg") ? 0 : mock_height;
}
bool xapi_LoadPicture(XCOLORA *pixels, UINT32 width, UINT32 height, char *)
{
    ++mock_loads;
    if (mock_fail_load) return false;
    for (UINT32 i = 0; i < width * height; ++i) pixels[i] = {255, 80, 20, 255};
    return true;
}
UINT64 xapi_GetSystemStats(XapiSystemStats *stats)
{
    stats->memory_free_bytes = mock_free_memory;
    return 0;
}
UINT64 xapi_FileDialog(UINT64, char *, char *, char *output, UINT64 capacity)
{
    ++mock_dialogs;
    std::snprintf(output, capacity, "%s", mock_dialog_path.c_str());
    return 0;
}

static void reset()
{
    free(g_image);
    free(g_canvas);
    g_image = g_canvas = nullptr;
    clear_files();
    g_canvas_capacity = 0;
    g_path[0] = g_directory[0] = g_status[0] = 0;
    g_width = 880;
    g_height = 600;
    g_view = {0, 0, 880, 520, 1, 0, 0, true};
    g_image_drag = g_slider_drag = g_drag_moved = g_pointer_down = g_ctrl = false;
    g_canvas_dirty = g_toolbar_dirty = true;
    g_load_requested = g_scan_requested = false;
    g_message_read = g_message_write = 0;
    g_last_click_ns = 0;
    g_last_click_valid = false;
    g_double_click_ns = 500000000;
    mock_stop = false;
    mock_width = 400;
    mock_height = 300;
    mock_fail_load = false;
    mock_free_memory = 4ULL * 1024 * 1024 * 1024;
    layout_toolbar();
}

static void startup(int argc, char **argv)
{
    mock_stop = true;
    try { picturer_main_impl(argc, argv, nullptr); assert(false); }
    catch (const StopViewer &) {}
    mock_stop = false;
}

static void message(UINT64 type, int x, int y)
{
    handle_message({type, (UINT64)x, (UINT64)y, xapi_GetTimeNano()});
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::string directory = argv[1];
    std::string first = directory + "/2.JPG";
    char executable[] = "/apps/builtin/picturer/picturer.elf";
    char *empty[] = {executable, nullptr};
    startup(1, empty);
    assert(!g_image && !g_path[0] && mock_loads == 0 && mock_uploads > 0);
    reset();

    char *legacy[] = {const_cast<char *>(first.c_str()), nullptr};
    startup(1, legacy);
    assert(g_image && first == g_path && g_file_index == 1 && g_file_count == 5);
    assert(mock_loads == 1);
    int loads = mock_loads, headers = mock_headers;
    zoom_at(4, 440, 260);
    redraw();
    assert(mock_loads == loads && mock_headers == headers);
    message(MSG_LBUTTON_PRESS, 440, 260);
    double before_x = g_view.x, before_y = g_view.y;
    message(MSG_MOVE, 500, 240);
    assert(g_image_drag && g_drag_moved && g_view.x == before_x + 60 && g_view.y == before_y - 20);
    message(MSG_LBUTTONUP, -30, 700);
    assert(!g_image_drag && !g_slider_drag);
    before_x = g_view.x;
    before_y = g_view.y;
    message(MSG_MOVE, 520, 250);
    assert(g_view.x == before_x && g_view.y == before_y);

    execute_command(CommandFit);
    message(MSG_RESIZE, 640, 480);
    assert(g_view.fit && g_view.width == 640 && g_view.height == 400);
    redraw();
    assert(mock_loads == loads);
    execute_command(CommandNext);
    assert(g_file_index == 2 && std::string(g_path) == directory + "/10.jpg");
    load_requested_image();
    assert(g_image);
    execute_command(CommandNext);
    load_requested_image();
    assert(!g_image && g_file_index == 3 && can_navigate(-1));
    execute_command(CommandPrevious);
    load_requested_image();
    assert(g_image && g_file_index == 2);
    std::string old_path = g_path;
    auto old_image = g_image;
    int old_index = g_file_index;
    mock_permission_denied = true;
    request_open((directory + "/1.png").c_str());
    assert(g_image == old_image && g_path == old_path && !g_load_requested);
    execute_command(CommandNext);
    assert(g_image == old_image && g_path == old_path && g_file_index == old_index && !g_load_requested);
    assert(strstr(g_status, "kept"));
    mock_permission_denied = false;
    mock_dialog_path.clear();
    execute_command(CommandOpen);
    assert(old_path == g_path && g_image && !g_load_requested);
    message(MSG_KEYDOWN, 0, XKEY_CTRL);
    message(MSG_KEYDOWN, 0, 'o');
    assert(mock_dialogs == 2 && !g_ctrl);

    request_open((directory + "/missing.jpg").c_str());
    load_requested_image();
    assert(!g_image && g_file_index >= 0 && g_file_count == 6);
    assert(std::strstr(g_status, "missing") != nullptr);

    request_open(first.c_str());
    mock_width = 40000;
    loads = mock_loads;
    load_requested_image();
    assert(!g_image && mock_loads == loads);
    mock_width = 400;
    request_open(first.c_str());
    mock_free_memory = 1024;
    load_requested_image();
    assert(!g_image && mock_loads == loads);
    mock_free_memory = 4ULL * 1024 * 1024 * 1024;
    mock_fail_load = true;
    request_open(first.c_str());
    load_requested_image();
    assert(!g_image && mock_loads == loads + 1);
    reset();

    char *conventional[] = {executable, const_cast<char *>(first.c_str()), nullptr};
    startup(2, conventional);
    assert(g_image && first == g_path);
    // A click activates only the button on which the press began.
    layout_toolbar();
    int toolbar = g_view.height + 20;
    message(MSG_LBUTTON_PRESS, 12, toolbar);
    message(MSG_MOVE, 30, toolbar);
    message(MSG_LBUTTONUP, 30, toolbar);
    int dialogs = mock_dialogs;
    message(MSG_LBUTTON, 30, toolbar);
    assert(mock_dialogs == dialogs + 1);
    assert(g_slider_width > 0);
    message(MSG_LBUTTON_PRESS, g_slider_x + g_slider_width / 2, toolbar);
    assert(g_slider_drag);
    message(MSG_MOVE, g_slider_x + g_slider_width, toolbar);
    assert(g_view.scale == 8);
    message(MSG_LBUTTONUP, g_width + 40, toolbar);
    assert(!g_slider_drag);

    execute_command(CommandFit);
    message(MSG_LBUTTON_PRESS, 440, 260);
    message(MSG_LBUTTONUP, 440, 260);
    message(MSG_LBUTTON, 440, 260);
    message(MSG_LBUTTON_PRESS, 440, 260);
    message(MSG_LBUTTONUP, 440, 260);
    message(MSG_LBUTTON, 440, 260);
    assert(!g_view.fit && g_view.scale == 1);

    auto timed_click = [](UINT64 captured) {
        for (UINT64 type : {UINT64(MSG_LBUTTON_PRESS), UINT64(MSG_LBUTTONUP), UINT64(MSG_LBUTTON)})
            picturer_message_proc(xpointer_message_type(type, 1), captured,
                                  xpointer_message_position(440, 260));
    };
    execute_command(CommandFit);
    timed_click(0); process_messages();
    mock_now += 3000000000ULL;
    timed_click(150000000ULL); process_messages();
    assert(!g_view.fit && g_view.scale == 1); // Capture time survives both delivery and main-loop delay.
    timed_click(300000000ULL); process_messages();
    assert(!g_view.fit); // A third click cannot toggle fit again.
    execute_command(CommandFit);
    timed_click(1000000000ULL); timed_click(2200000000ULL); process_messages();
    assert(g_view.fit); // Batched slow clicks stay single.
    timed_click(2350000000ULL); process_messages(); assert(!g_view.fit);
    execute_command(CommandFit);
    timed_click(3000000000ULL);
    picturer_message_proc(xpointer_message_type(MSG_POINTER_CANCEL, 2), 3100000000ULL, 0);
    timed_click(3150000000ULL); process_messages(); assert(g_view.fit);
    timed_click(3300000000ULL); process_messages(); assert(!g_view.fit);

    // Exercise the actual callback ring under backpressure; the final release
    // must survive a stream longer than the queue capacity.
    std::atomic<bool> done(false);
    std::thread producer([&] {
        picturer_message_proc(MSG_LBUTTON_PRESS, 440, 260);
        for (int i = 0; i < 3000; ++i) picturer_message_proc(MSG_MOVE, 440 + i % 20, 260);
        picturer_message_proc(MSG_LBUTTONUP, (UINT64)-10, 700);
        done.store(true);
    });
    while (!done.load()) process_messages();
    producer.join();
    process_messages();
    assert(g_message_read == g_message_write && !g_image_drag && !g_slider_drag);

    request_open((directory + "/many/015.png").c_str());
    load_requested_image();
    assert(g_image && g_file_count == 300 && g_file_index == 15);
    message(MSG_RESIZE, 1, 1);
    redraw();
    assert(g_view.width == 1 && g_view.height == 1);
    message(MSG_RESIZE, 32768, 32768);
    redraw();
    assert(!g_canvas);
    reset();
}
