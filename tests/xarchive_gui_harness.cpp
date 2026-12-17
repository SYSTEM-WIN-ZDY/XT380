#include <cassert>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <atomic>

#define main xarchive_app_entry
#include "../user/xarchive/xarchive.cpp"
#undef main
#include "native_text_host_adapter.h"

static std::string dialog_path, input_text;
static UINT64 now = 1000000000ULL;
static unsigned draws, refreshes, boxes;

extern "C" int xj380_ensure_file_access(const char *, uint64_t) { return 0; }

void xapi_CreateWindow(HDLE *handle, XWINDOW *) { *handle = 1; }
void xapi_CloseWindow(HDLE) {}
void xapi_SetIcon(HDLE, char *) {}
void SetMsgPrcor(HDLE, MsgPrcor) {}
int SetTimedMsgPrcor(HDLE, MsgPrcor) { return 1; }
void xapi_DrawText(HDLE, UINT32 x, UINT32 y, char *value, UINT32, UINT32)
{
    assert(x < (UINT32)g_width && y < (UINT32)g_height);
    assert(x + xapi_CalcTextWidth(value, 10) <= (UINT32)g_width);
    ++draws;
}
void xapi_DrawRect(HDLE, UINT32 x1, UINT32 y1, UINT32 x2, UINT32 y2, UINT32, bool)
{
    assert(x1 <= x2 && y1 <= y2 && x2 < (UINT32)g_width && y2 < (UINT32)g_height);
    ++draws;
}
UINT64 xapi_CalcTextWidth(char *value, UINT32) { return strlen(value) * 7; }
void xapi_RefreshWindow(HDLE) { ++refreshes; }
void xapi_Sleep(UINT64) { std::this_thread::yield(); }
UINT64 xapi_GetTimeNano() { return now; }
UINT64 xapi_FileDialog(UINT64, char *, char *, char *output, UINT64 capacity)
{
    snprintf(output, capacity, "%s", dialog_path.c_str());
    return 0;
}
UINT64 xapi_PutTextInputBox(HDLE, UINT64 x, UINT64 y, UINT64 width, char *value)
{
    assert(x + width <= (UINT64)g_width && y + 24 <= (UINT64)g_height);
    input_text = value;
    ++boxes;
    return 42;
}
void xapi_GetTextInputBox(UINT64 id, char *out)
{
    assert(id == 42);
    snprintf(out, XAPI_TEXT_INPUT_BOX_BUFFER_SIZE, "%s", input_text.c_str());
}
void xapi_DeleteTextInputBox(UINT64 id) { assert(id == 42); }

static int find_item(const char *name)
{
    for (int i = 0; i < g_item_count; ++i) if (strcmp(g_items[i].name, name) == 0) return i;
    assert(false && "missing item");
    return -1;
}

static void write_file(const std::string &path, const char *value)
{
    std::ofstream output(path, std::ios::binary);
    output << value;
    assert(output.good());
}

static std::string read_file(const std::string &path)
{
    std::ifstream input(path, std::ios::binary);
    assert(input.good());
    return std::string(std::istreambuf_iterator<char>(input), {});
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    assert(saved_percentage(100, 25) == 75);
    assert(saved_percentage(~0ULL, 1) == 99);
    assert(saved_percentage(~0ULL, 0) == 100);
    assert(saved_percentage(0, 0) == 0);
    assert(add_size(~0ULL - 1, 2) == ~0ULL);
    assert(add_size(1ULL << 32, 5) == (1ULL << 32) + 5);
    std::string root = std::string(argv[1]) + "/ui-data";
    assert(mkdir(root.c_str(), 0755) == 0);
    assert(mkdir((root + "/docs").c_str(), 0755) == 0);
    assert(mkdir((root + "/docs/nested").c_str(), 0755) == 0);
    write_file(root + "/docs/nested/中文.txt", "XJ380 native archive UI");
    write_file(root + "/one.txt", "one");
    write_file(root + "/two.txt", "two");
    assert(chdir(root.c_str()) == 0);
    g_window = 1;
    g_language = XJ380_LANGUAGE_EN_US;
    assert(load_directory(root.c_str()));
    assert(g_item_count == 3 && g_items[0].directory);
    assert(!enabled(CREATE_ZIP) && !enabled(EXTRACT));
    select_item(find_item("docs"));
    g_ctrl = true;
    select_item(find_item("one.txt"));
    g_ctrl = false;
    assert(selected_count() == 2 && enabled(CREATE_ZIP));
    action(SELECT_ALL);
    assert(selected_count() == 3);
    action(SELECT_ALL);
    assert(selected_count() == 0);
    select_item(find_item("docs"));
    int original_count = g_item_count;
    dialog_path = root + "/bundle";
    action(CREATE_ZIP);
    assert(g_archive[0] && enabled(EXTRACT) && !enabled(CREATE_ZIP));
    assert(std::string(g_archive) == root + "/bundle.zip");
    assert(g_item_count == 1 && g_items[0].directory);
    activate(0);
    assert(std::string(g_prefix) == "docs/");
    activate(find_item("nested"));
    assert(std::string(g_prefix) == "docs/nested/");
    assert(find_item("中文.txt") == 0);
    go_parent();
    assert(std::string(g_prefix) == "docs/");
    go_parent();
    assert(!g_prefix[0]);
    action(TEST);
    assert(strstr(g_status, "Test passed"));
    action(EXTRACT);
    assert(g_modal == MODAL_EXTRACT);
    redraw();
    assert(g_input_box == 42 && boxes == 1);
    input_text = root + "/chosen destination";
    process_event({MSG_KEYDOWN, 0, XKEY_ENTER, 0});
    assert(g_modal == MODAL_NONE && !g_input_box);
    assert(read_file(root + "/chosen destination/docs/nested/中文.txt") == "XJ380 native archive UI");
    // A second extraction uses a stable suffix, rather than suffixing a suffix.
    assert(mkdir((root + "/bundle").c_str(), 0755) == 0);
    assert(mkdir((root + "/bundle_1").c_str(), 0755) == 0);
    action(EXTRACT);
    assert(std::string(g_edit) == root + "/bundle_2");
    close_modal();
    // Failed loads preserve the active archive and its listing.
    std::string archive = g_archive;
    size_t count = g_entry_count;
    assert(!load_archive("missing.zip"));
    assert(std::string(g_archive) == archive && g_entry_count == count);
    go_parent();
    assert(!g_archive[0] && g_item_count > original_count);
    // Creation failure preserves a previously created archive.
    std::string bytes = read_file(archive);
    select_item(find_item("docs"));
    dialog_path = archive;
    action(CREATE_ZIP);
    assert(!g_archive[0] && read_file(archive) == bytes);
    // Click navigation is deferred to the main thread and uses event time.
    int index = find_item("docs");
    g_last_click = -1;
    now = 2000000000ULL;
    int y = LIST_TOP + index * ROW_HEIGHT + 8;
    message_proc(MSG_LBUTTON, 80, y);
    now += 200000000ULL;
    message_proc(MSG_LBUTTON, 80, y);
    assert(g_item_count > 1);
    process_events();
    assert(std::string(g_directory) == root + "/docs");
    go_parent();
    auto timed_click = [&](UINT64 captured) {
        int row = find_item("docs");
        message_proc(xpointer_message_type(MSG_LBUTTON, 1), captured,
                     xpointer_message_position(80, LIST_TOP + row * ROW_HEIGHT + 8));
    };
    timed_click(1000000000ULL); process_events();
    now += 4000000000ULL;
    timed_click(1150000000ULL); process_events();
    assert(std::string(g_directory) == root + "/docs");
    go_parent();
    timed_click(2000000000ULL); timed_click(3200000000ULL); process_events();
    assert(std::string(g_directory) == root);
    timed_click(3350000000ULL); process_events();
    assert(std::string(g_directory) == root + "/docs");
    go_parent();
    timed_click(4000000000ULL);
    message_proc(xpointer_message_type(MSG_POINTER_CANCEL, 2), 4100000000ULL, 0);
    timed_click(4150000000ULL); process_events(); assert(std::string(g_directory) == root);
    timed_click(4300000000ULL); process_events();
    assert(std::string(g_directory) == root + "/docs");
    go_parent();
    // Signed wheel input scrolls in both directions.
    g_item_count = 60;
    for (int i = 0; i < g_item_count; ++i)
    {
        g_items[i] = {};
        snprintf(g_items[i].name, sizeof(g_items[i].name), "file-%d", i);
    }
    g_scroll = 10;
    process_event({MSG_ROLLER, (UINT64)-2, 0, 0});
    assert(g_scroll == 16);
    process_event({MSG_ROLLER, 2, 0, 0});
    assert(g_scroll == 10);
    g_focus = -1;
    process_event({MSG_KEYDOWN, 0, XKEY_DOWN, 0});
    assert(g_focus == 0 && g_scroll == 0);
    // Render actual GUI code under several dimensions, including a window
    // smaller than the toolbar. No unsigned coordinates may escape the frame.
    for (const auto &dimensions : {std::pair<int, int>(960, 640), {640, 400}, {320, 250}, {80, 80}, {1, 1}})
    {
        process_event({MSG_RESIZE, (UINT64)dimensions.first, (UINT64)dimensions.second, 0});
        redraw();
    }
    g_width = 960;
    g_height = 640;
    open_modal(MODAL_LOCATION, root.c_str());
    redraw();
    input_text = root;
    process_event({MSG_RESIZE, 640, 400, 0});
    assert(!g_input_box && std::string(g_edit) == root);
    redraw();
    assert(g_input_box == 42);
    accept_modal();
    assert(g_modal == MODAL_NONE && !g_archive[0]);
    // Queue publication is exercised with the same producer/consumer split
    // as XAPI's message thread; overflow drops input without corrupting state.
    std::atomic<bool> done{false};
    std::thread producer([&]() {
        for (int i = 0; i < 10000; ++i) message_proc(MSG_ROLLER, (UINT64)-1, 0);
        done.store(true);
    });
    while (!done.load()) process_events();
    producer.join();
    process_events();
    assert(g_event_read == g_event_write);
    assert(draws > 100 && refreshes > 5);
    close_modal();
    free(g_entries);
    g_entries = NULL;
}
