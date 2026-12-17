#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#define main gallery_entry_main
#include "../user/gallery/main.cpp"
#undef main
#include "native_text_host_adapter.h"

using namespace gallery;

static unsigned    allowed = ACCESS_READ | ACCESS_WRITE | ACCESS_REMOVE, requests[4];
static unsigned    headers, loads, uploads, dialogs, refreshes;
static UINT32      screen_width = 1280, screen_height = 900;
static UINT32      window_width = 1040, window_height = 700;
static UINT32      image_width = 8, image_height = 6;
static UINT64      now = 1000000000ULL, free_memory = 4ULL * 1024 * 1024 * 1024;
static std::string dialog_path;
static bool        external_allowed = true, fail_load;
static XImeContext ime;
static bool        inspect_viewer_upload, transparent_checker_seen;

void xapi_GetCurrentUser(UserInfo *user)
{
    strcpy(user->name, "alice");
    user->user_type = XUT_Visitor;
}
void xapi_CreateWindow(HDLE *window, XWINDOW *definition)
{
    *window       = 1;
    window_width  = definition->width;
    window_height = definition->height;
}
void xapi_SetIcon(HDLE, char *path)
{
    assert(!strcmp(path, "/apps/builtin/gallery/icon.png"));
}
void SetMsgPrcor(HDLE, MsgPrcor) {}
void xapi_GetWindowSize(HDLE, UINT64 *width, UINT64 *height)
{
    *width  = window_width;
    *height = window_height;
}
void xapi_DrawText(HDLE, UINT32 x, UINT32 y, char *, UINT32, UINT32)
{
    assert(x < window_width && y < window_height);
}
void xapi_DrawRect(HDLE, UINT32 x, UINT32 y, UINT32 right, UINT32 bottom, UINT32, bool)
{
    assert(x <= right && y <= bottom && right < window_width && bottom < window_height);
}
UINT64 xapi_CaptureScreen(XCOLORA *pixels, UINT64, UINT32 *width, UINT32 *height)
{
    assert(!pixels);
    *width  = screen_width;
    *height = screen_height;
    return 0;
}
UINT64 xapi_CalcTextWidth(char *text, UINT32)
{
    return strlen(text) * 7;
}
void xapi_WriteBufferA(HDLE, UINT32 x, UINT32 y, UINT32 width, UINT32 height, XCOLORA *pixels)
{
    assert(pixels && width && height && x + width <= window_width && y + height <= window_height);
    ++uploads;
    if (inspect_viewer_upload)
        for (UINT32 i = 0; i < width * height; ++i)
            if (pixels[i].Red == pixels[i].Green && pixels[i].Green == pixels[i].Blue && pixels[i].Red > 150 &&
                pixels[i].Red < 250)
                transparent_checker_seen = true;
}
void xapi_RefreshWindow(HDLE)
{
    ++refreshes;
}
void xapi_Sleep(UINT64)
{
    std::this_thread::yield();
}
UINT64 xapi_GetTimeNano()
{
    now += 200000000ULL;
    return now;
}
UINT64 xapi_GetSystemStats(XapiSystemStats *stats)
{
    stats->memory_free_bytes = free_memory;
    return 0;
}
void xapi_GetPicSize(UINT32 *width, UINT32 *height, char *path)
{
    ++headers;
    *width  = strstr(path, "bad.jpg") ? 0 : image_width;
    *height = strstr(path, "bad.jpg") ? 0 : image_height;
}
bool xapi_LoadPicture(XCOLORA *pixels, UINT32 width, UINT32 height, char *)
{
    ++loads;
    if (fail_load) return false;
    for (UINT32 i = 0; i < width * height; ++i)
        pixels[i] = {(unsigned char)(i % 255), 40, 180, 255};
    pixels[0] = {250, 10, 40, 0};
    return true;
}
UINT64 xapi_FileDialog(UINT64, char *, char *, char *out, UINT64 capacity)
{
    ++dialogs;
    // A long-running picker must not deadlock its caller's callback queue.
    std::thread producer([] {
        for (unsigned i = 0; i < 10000; ++i)
            receive_message(MSG_MOVE, i, i);
    });
    producer.join();
    snprintf(out, capacity, "%s", dialog_path.c_str());
    return 0;
}
XImeResult xapi_ImeSetContext(const XImeContext *context)
{
    ime = *context;
    return 0;
}
INT64 xapi_RequestSpecialPermission(uint64_t id)
{
    assert(id > 0 && id < 4);
    ++requests[id];
    return (allowed & (1U << (id - 1))) ? 0 : -EACCES;
}
extern "C" void xj380_set_automatic_permissions(bool enabled)
{
    assert(!enabled);
}
extern "C" int xj380_ensure_file_access(const char *, uint64_t)
{
    if (external_allowed) return 0;
    errno = EACCES;
    return -1;
}

static int grant(void *app, unsigned access)
{
    return ((App *)app)->authorize(access);
}
static int source(void *, const char *path)
{
    return xj380_ensure_file_access(path, XFA_READ) == 0 ? 0 : -EACCES;
}

static void put(const std::string &path, const char *data = "photo")
{
    int fd = open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
    assert(fd >= 0 && write(fd, data, strlen(data)) == (ssize_t)strlen(data));
    close(fd);
}

static bool exists(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

static int item_named(App &app, const char *name)
{
    for (unsigned i = 0; i < app.library.count(); ++i)
        if (!strcmp(app.library.item(i).name(), name)) return (int)i;
    return -1;
}

static int tile_named(App &app, const char *name)
{
    for (unsigned i = 0; i < app.tile_count; ++i)
        if (!strcmp(app.library.item(app.tiles[i].index).name(), name)) return TILE_BASE + (int)i;
    assert(false);
    return NONE;
}

static void drain(App &app)
{
    for (unsigned i = 0; app.library.scanning(); ++i)
    {
        assert(i < 100000);
        app.tick();
    }
    app.tick();
    app.render();
}

static void click(App &app, int action)
{
    app.layout();
    for (int i = 0; i < app.control_count; ++i)
        if (app.controls[i].command == action && app.controls[i].enabled)
        {
            auto area = app.controls[i].rect;
            int  x = area.x + area.w / 2, y = area.y + area.h / 2;
            app.message(MSG_LBUTTON_PRESS, x, y);
            app.message(MSG_LBUTTONUP, x, y);
            app.message(MSG_LBUTTON, x, y);
            return;
        }
    assert(false);
}

static void character(App &app, const char *utf8)
{
    UINT64 packed = 0;
    memcpy(&packed, utf8, strlen(utf8));
    app.message(MSG_CHAR, 0, packed);
}

static void choose(App &app, const char *name)
{
    for (unsigned i = 0; i < app.library.count(); ++i)
        app.library.item(i).selected = false;
    int index = item_named(app, name);
    assert(index >= 0);
    app.library.item(index).selected = true;
    app.multi                        = true;
    app.layout();
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::string base = argv[1], root = base + "/photos";
    assert(mkdir(root.c_str(), 0700) == 0);
    put(root + "/海边2.JPG", "original");
    put(root + "/10.png");
    put(root + "/2.png");
    put(root + "/bad.jpg");

    // Initialization and refusal cannot read or decode the photo library.
    allowed = 0;
    {
        App denied;
        assert(denied.initialize());
        assert(!strcmp(denied.library.directory(), "/users/alice/picture"));
        denied.render();
        assert(headers == 0 && loads == 0 && requests[1] == 0);
        denied.request_access();
        assert(!denied.ready && denied.library.count() == 0 && denied.tile_count == 0);
        assert(headers == 0 && loads == 0 && requests[1] == 1);
        for (int i = 0; i < denied.control_count; ++i)
            assert(denied.controls[i].command != RETRY_ACCESS);
    }
    allowed = ACCESS_READ;
    App app;
    assert(app.initialize());
    assert(app.library.initialize(root.c_str(), {&app, grant, source}));
    app.request_access();
    drain(app);
    assert(app.ready && app.tile_count == 4 && !requests[2] && !requests[3]);
    unsigned previous_headers = headers;

    // Filename search accepts Chinese IME scalars and removes whole UTF-8 characters.
    app.command(SEARCH);
    assert(ime.flags & XIME_CONTEXT_ENABLED);
    character(app, "海");
    character(app, "边");
    app.tick();
    assert(!strcmp(app.query, "海边") && app.tile_count == 1);
    app.message(MSG_KEYDOWN, 0, XKEY_BACKSPACE);
    assert(!strcmp(app.query, "海"));
    character(app, "边");
    app.message(MSG_KEYDOWN, 0, '\b');
    assert(!strcmp(app.query, "海"));
    app.message(MSG_KEYDOWN, 0, XKEY_ESC);
    assert(!app.query[0] && !app.search_focus && app.tile_count == 4);
    app.command(SORT);
    assert(!strcmp(app.library.item(app.tiles[0].index).name(), "2.png"));
    assert(!strcmp(app.library.item(app.tiles[1].index).name(), "10.png"));
    assert(headers >= previous_headers);

    // A denied mutation leaves search/browse usable and the file untouched.
    app.command(NEW_ALBUM);
    strcpy(app.input, "旅行");
    app.command(ACCEPT);
    assert(app.modal == CREATE_ALBUM && !exists(root + "/旅行"));
    assert(strstr(app.status, "permission"));
    app.command(CANCEL);
    allowed = ACCESS_READ | ACCESS_WRITE | ACCESS_REMOVE;
    app.command(NEW_ALBUM);
    strcpy(app.input, "旅行");
    app.message(MSG_KEYDOWN, 0, '\n');
    drain(app);
    assert(exists(root + "/旅行") && requests[2] >= 2);
    assert(requests[3] == 0);

    choose(app, "2.png");
    app.command(RENAME);
    strcpy(app.input, "renamed.png");
    app.command(ACCEPT);
    drain(app);
    assert(!exists(root + "/2.png") && exists(root + "/renamed.png"));
    assert(requests[3] == 1);
    choose(app, "renamed.png");
    app.command(MOVE);
    int destination = item_named(app, "旅行");
    assert(destination >= 0);
    app.command(TARGET_BASE + destination);
    assert(!strcmp(app.input, "旅行"));
    click(app, ACCEPT);
    drain(app);
    assert(exists(root + "/旅行/renamed.png"));

    // Dialog queue overflow never waits for the UI or replays stale gestures.
    dialog_path = base + "/import.jpg";
    put(dialog_path, "external image");
    app.command(IMPORT);
    process_messages(app);
    drain(app);
    assert(dialogs == 1 && exists(root + "/import.jpg") && !app.ctrl && !app.dragging);

    app.multi = false;
    app.command(tile_named(app, "海边2.JPG"));
    assert(app.viewing && app.display_pixels() && app.view.image_width == 8 && app.view.image_height == 6);
    inspect_viewer_upload    = true;
    transparent_checker_seen = false;
    app.render();
    inspect_viewer_upload = false;
    assert(transparent_checker_seen);
    app.command(ROTATE);
    assert(app.history.dirty() && app.view.image_width == 6 && app.view.image_height == 8);
    app.command(UNDO);
    assert(!app.history.dirty() && app.view.image_width == 8);
    app.command(REDO);
    assert(app.history.dirty() && app.view.image_width == 6);
    app.command(BACK);
    assert(app.modal == UNSAVED && app.viewing);
    app.message(MSG_KEYDOWN, 0, XKEY_ENTER);
    assert(app.modal == UNSAVED);
    click(app, CANCEL);
    assert(app.viewing && app.history.dirty());
    app.command(SAVE_COPY);
    assert(!app.history.dirty() && exists(root + "/海边2_edited.png"));
    assert(exists(root + "/海边2.JPG"));
    {
        int           fd = open((root + "/海边2_edited.png").c_str(), O_RDONLY);
        unsigned char signature[8];
        assert(fd >= 0 && read(fd, signature, sizeof(signature)) == 8);
        assert(!memcmp(signature, "\x89PNG\r\n\x1a\n", 8));
        close(fd);
    }
    app.command(CROP);
    int x0 = app.body.x + (int)app.view.x + 1, y0 = app.body.y + (int)app.view.y + 1;
    app.message(MSG_LBUTTON_PRESS, x0, y0);
    app.message(MSG_MOVE, x0 + 3, y0 + 4);
    app.message(MSG_LBUTTONUP, x0 + 3, y0 + 4);
    assert(!app.crop_rect.empty());
    app.command(APPLY_CROP);
    assert(app.history.dirty() && !app.cropping && app.view.image_width <= 6 && app.view.image_height <= 8);
    app.command(BACK);
    click(app, DISCARD);
    drain(app);
    assert(!app.viewing);

    // Soft deletion, explicit permanent confirmation, and restore all use actual files.
    choose(app, "10.png");
    app.command(DELETE_ITEMS);
    assert(app.modal == CONFIRM_DELETE && exists(root + "/10.png"));
    app.message(MSG_KEYDOWN, 0, XKEY_ENTER);
    assert(exists(root + "/10.png"));
    click(app, ACCEPT);
    drain(app);
    assert(!exists(root + "/10.png"));
    app.command(SHOW_DELETED);
    drain(app);
    assert(app.tile_count == 1 && !strcmp(app.library.item(app.tiles[0].index).name(), "10.png"));
    app.command(TILE_BASE);
    assert(app.selected_count() == 1);
    app.command(RESTORE);
    drain(app);
    assert(app.tile_count == 0 && exists(root + "/10.png"));
    app.command(ALL_PHOTOS);
    drain(app);

    // Broken images and insufficient memory remain navigable, without huge allocations.
    app.command(tile_named(app, "bad.jpg"));
    assert(app.viewing && !app.display_pixels());
    app.command(BACK);
    drain(app);
    free_memory = 1;
    app.command(tile_named(app, "10.png"));
    assert(app.viewing && !app.display_pixels());
    free_memory = 4ULL * 1024 * 1024 * 1024;
    app.command(BACK);
    drain(app);
    app.command(tile_named(app, "10.png"));
    app.command(FLIP);
    app.command(SAVE_COPY);
    assert(exists(root + "/10_edited.png"));

    // Visible uploads and clipping remain bounded at small and large window sizes.
    for (auto size : {
             std::pair<unsigned, unsigned>{420,  360},
              {1,    1  },
              {1040, 700}
    })
    {
        window_width  = size.first;
        window_height = size.second;
        app.message(MSG_RESIZE, size.first, size.second);
        app.render();
        assert(app.view.width > 0 && app.view.height > 0);
    }
    app.command(BACK);
    drain(app);
    assert(uploads > 0 && refreshes > 0);

    // A pressed grid position cannot open a different file after a re-sort.
    app.layout();
    assert(app.tile_count >= 2);
    auto first = app.tiles[0].rect;
    int  x = app.body.x + first.x + 10, y = app.body.y + first.y + 10 - app.scroll;
    app.message(MSG_LBUTTON_PRESS, x, y);
    auto swapped       = app.tiles[0].index;
    app.tiles[0].index = app.tiles[1].index;
    app.tiles[1].index = swapped;
    app.message(MSG_LBUTTONUP, x, y);
    app.message(MSG_LBUTTON, x, y);
    assert(!app.viewing);

    std::thread producer([] {
        for (unsigned i = 0; i < 20000; ++i)
            receive_message(MSG_MOVE, i, i);
    });
    producer.join();
    app.ctrl = true;
    process_messages(app);
    assert(!app.ctrl && !app.dragging);
    puts("Gallery native consent, UTF-8 search, editing, dialogs and input checks passed");
}
