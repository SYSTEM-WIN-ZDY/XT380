#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>
#include <xmount.h>
#include "../include/user/file_access.h"
#include <xshortcut.h>
#include "../include/xpointer.h"

static std::string shortcut_target;
static std::vector<std::string> shortcut_paints;
static bool shortcut_error_expected;
static unsigned shortcut_errors;
static std::map<std::string, std::pair<std::string, std::string>> created_shortcuts;
static std::string picker_result, picker_initial_path, created_directory;
static bool valid_shortcut_icon = true;
static int create_shortcut_error, picker_error;

extern "C" int xj380_is_shortcut(const char *path)
{
    size_t length = strlen(path);
    return length > 4 && !strcasecmp(path + length - 4, ".jlo");
}
extern "C" int xj380_resolve_shortcut(const char *, char *out, size_t capacity)
{
    if (shortcut_target.empty()) return -ENOENT;
    assert(shortcut_target.size() < capacity);
    strcpy(out, shortcut_target.c_str());
    return 0;
}
extern "C" const char *xj380_shortcut_error(int) { return "shortcut.error.invalid"; }
extern "C" int xj380_create_shortcut(const char *path, const char *target, const char *icon)
{
    if (create_shortcut_error) return create_shortcut_error;
    if (created_shortcuts.count(path)) return -EEXIST;
    created_shortcuts[path] = {target, icon};
    return 0;
}
extern "C" void xj380_clear_shortcut_icons() { shortcut_paints.clear(); }
extern "C" int xj380_draw_shortcut_icon(uint64_t, int32_t, int32_t, uint32_t, const char *path)
{
    shortcut_paints.emplace_back(path);
    return 1;
}

using UINT64 = uint64_t;
using INT64 = int64_t;
using INT32 = int32_t;
#include "../user/xapi/include/xtext.h"
struct XTextRect { INT32 x, y, width, height; };
using UINT32 = uint32_t;
using HDLE = uint64_t;
struct XCOLOR { uint8_t r, g, b; };
struct XCOLORA { uint8_t r, g, b, a; };
struct RightMenuItem { char *text; UINT64 CRLid; };
struct DirNode { char filename[256]; uint64_t length; uint8_t filetype; };
struct UserInfo { char name[64]; int user_type; };
constexpr UINT64 XAPI_FILE_DIALOG_OPEN = 1;
static void xapi_GetCurrentUser(UserInfo *user) { memset(user, 0, sizeof(*user)); strcpy(user->name, "test"); }
static UINT64 xapi_FileDialog(UINT64 mode, char *, char *initial, char *result, UINT64 capacity)
{
    assert(mode == XAPI_FILE_DIALOG_OPEN && picker_result.size() < capacity);
    picker_initial_path = initial;
    strcpy(result, picker_result.c_str());
    return (UINT64)picker_error;
}
static bool xapi_LoadPicture(XCOLORA *, unsigned, unsigned, char *) { return valid_shortcut_icon; }
static int fm_test_mkdir(const char *path, unsigned) { created_directory = path; return 0; }
enum { MSG_MOVE, MSG_RESIZE, MSG_ROLLER, MSG_LBUTTON, MSG_PASTE, MSG_EDIT, MSG_RBUTTON, MSG_CRL,
       MSG_SPCHAR, MSG_KEYDOWN, MSG_LBUTTON_PRESS, MSG_LBUTTONUP, XKEY_ENTER = 13, XKEY_F5 = 0x105 };
constexpr int SYS_CLOCK_GETTIME = 1;

constexpr int XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS = 500, XJ380_MOUSE_DOUBLE_CLICK_MIN_MS = 100,
              XJ380_MOUSE_DOUBLE_CLICK_MAX_MS = 1000;
constexpr int XCLIP_EDIT_COPY = 1, XCLIP_EDIT_CUT = 2;
constexpr unsigned XAPI_TEXT_INPUT_BOX_BUFFER_SIZE = 256;
struct XClipInfo { HDLE window; };
#include "../user/fmanager/fm_proto.h"
static void xapi_Sleep(unsigned);
#include "../user/fmanager/fm_events.h"

char current_path[1024] = "/", path_his[20][1024];
int path_p, path_r, fmr_width = FMR_X, fmr_height = FMR_Y;
HDLE handle = 1;
static FmEventQueue events{};
static bool permission_denied;
static void xj380_reset_permission_prompts() {}
static unsigned permission_errors;
static int xj380_ensure_file_access(const char *, uint64_t)
{
    if (!permission_denied) return 0;
    errno = EACCES;
    return -1;
}
static int cached_language = 1;
static UINT64 double_click_timeout;
static bool g_inline_rename_active;
static UINT64 g_inline_rename_box;
static char g_inline_rename_old_name[256];
static std::map<std::string, std::vector<DirNode>> directories;
static std::map<std::string, XMountInfo> mounted_filesystems;
static std::map<std::string, int> mount_errors;
static std::vector<std::string> mount_inventory;
static int enumeration_error;
static std::vector<std::string> drawn_text;
struct PaintedRect { int x1, y1, x2, y2; UINT32 color; bool fill; };
static std::vector<PaintedRect> painted_rects;
static UINT64 now_ns;
static unsigned window_width = FMR_X, window_height = FMR_Y;
static bool inject_scroll, reject_begin, reject_commit;
static unsigned native_boxes;
static bool native_visible;
static std::string native_text, renamed_from, renamed_to;
static std::string launched_path;
static std::vector<std::string> launched_args;
static int launch_result = 1;
static std::string launch_error;
static unsigned gear_icons;
static std::vector<unsigned> context_commands;
struct Counters { unsigned search, png, fa, text, rect, line, reads, begin, commit, mount, enumeration; };
static Counters counts;

static void xapi_Sleep(unsigned) { std::this_thread::yield(); }
static UINT64 enter_syscall(UINT64 number, UINT64 path, UINT64 address, UINT64, UINT64, UINT64, UINT64)
{
    if (number == XAPI_ENUM_MOUNT_POINTS)
    {
        ++counts.enumeration;
        if (enumeration_error) return (UINT64)enumeration_error;
        assert(address == XMOUNT_MAX_POINTS && mount_inventory.size() <= address);
        XMountPoint *points = (XMountPoint *)path;
        for (size_t i = 0; i < mount_inventory.size(); ++i) strcpy(points[i].path, mount_inventory[i].c_str());
        return mount_inventory.size();
    }
    if (number == XAPI_QUERY_MOUNT_INFO)
    {
        ++counts.mount;
        const char *name = (const char *)path;
        if (mount_errors.count(name)) return (UINT64)mount_errors[name];
        if (!mounted_filesystems.count(name)) return (UINT64)-ENODEV;
        *(XMountInfo *)address = mounted_filesystems[name];
        return 0;
    }
    assert(number == SYS_CLOCK_GETTIME);
    UINT64 *time = (UINT64 *)address;
    time[0] = now_ns / 1000000000;
    time[1] = now_ns % 1000000000;
    return 0;
}
static int xj380_read_language() { ++counts.reads; return 1; }
static UINT64 xj380_read_setting_number(const char *, unsigned value) { ++counts.reads; return value; }

int xapi_GetPasteInfo(UINT64, XClipInfo *) { return -EBADF; }
void xapi_FinishPaste(UINT64, UINT64) {}
void fm_receive_paste(UINT64) {}
void fm_copy_selected(bool) {}
static void refresh_fmanager_language() { fm_invalidate(FM_LAYOUT); }
void fm_show_error(const char *, const char *detail)
{
    if (launch_result < 0) { assert(launch_error.empty()); launch_error = detail; return; }
    if (shortcut_error_expected) { ++shortcut_errors; return; }
    assert(permission_denied && "Unexpected file-operation error");
    ++permission_errors;
}
static unsigned shortcut_notices;
void fm_show_info(const char *, const char *) { ++shortcut_notices; }
static INT64 xj380_launch_desktop_entry(char *path, char **args)
{
    launched_path = path;
    launched_args.clear();
    for (unsigned i = 0; args != nullptr && args[i] != nullptr; ++i) launched_args.emplace_back(args[i]);
    return launch_result;
}
static void xapi_GetWindowSize(HDLE window, UINT64 *w, UINT64 *h)
{
    assert(window == handle);
    *w = window_width; *h = window_height;
}
static void xapi_RegisterRightButtonMenu(HDLE window, RightMenuItem *items, int count)
{
    assert(window == handle);
    context_commands.clear();
    for (int i = 0; i < count; ++i) context_commands.push_back(items[i].CRLid);
}
static INT64 xapi_BeginPaint(HDLE window, UINT32 w, UINT32 h)
{
    ++counts.begin;
    assert(window == handle && w == window_width && h == window_height);
    return reject_begin ? -EAGAIN : 77;
}
static INT64 xapi_EndPaint(HDLE window, HDLE surface)
{
    ++counts.commit;
    assert(window == handle && surface == 77);
    return reject_commit ? -EAGAIN : 0;
}
static void drawing(HDLE surface) { assert(surface == 77); }
static void xapi_DrawRect(HDLE surface, int x1, int y1, int x2, int y2, UINT32 color, bool fill)
{
    drawing(surface); ++counts.rect;
    painted_rects.push_back({x1, y1, x2, y2, color, fill});
}
static void xapi_DrawLine(HDLE surface, int, int, int, int, UINT32) { drawing(surface); ++counts.line; }
static void xapi_DrawText(HDLE surface, int, int, char *text, int, UINT32)
{
    drawing(surface); ++counts.text; drawn_text.emplace_back(text);
}
static INT64 xapi_GetTextMetrics(const XTextStyle *style, const char *text, XTextMetrics *metrics)
{
    *metrics = {};
    metrics->ascent = style->size;
    metrics->descent = style->size / 3;
    metrics->reference_top = -(INT32)style->size;
    metrics->line_height = style->size * 2;
    metrics->advance_x = text ? strlen(text) * style->size / 2 : 0;
    metrics->ink_right = metrics->advance_x;
    metrics->ink_bottom = style->size;
    return 0;
}
static INT64 xapi_GetTextPosition(const XTextStyle *style, const char *, UINT32 offset, INT32 *position)
{
    *position = offset * style->size / 2;
    return 0;
}
static INT64 xapi_DrawTextEx(HDLE surface, INT32 x, INT32 y, const char *text, const XTextStyle *style,
                            UINT32 color, const XTextRect *)
{
    xapi_DrawText(surface, x, y, const_cast<char *>(text), style->size, color);
    return 0;
}
static void xapi_DrawTextTop(HDLE surface, INT32 x, INT32 y, char *text, UINT32 size, UINT32 color)
{
    xapi_DrawText(surface, x, y, text, size, color);
}
static void xapi_DrawMonoTextTop(HDLE surface, INT32 x, INT32 y, char *text, UINT32 color)
{
    xapi_DrawText(surface, x, y, text, 10, color);
}
static int xapi_DrawFA(HDLE surface, int, int, int, char *name)
{
    drawing(surface);
    ++counts.fa;
    if (!strcmp(name, "gear")) ++gear_icons;
    return 16;
}
static void xapi_DrawPNG(HDLE surface, int, int, int, int, char *) { drawing(surface); ++counts.png; }
static void xapi_WriteBufferA(HDLE surface, int, int, int, int, XCOLORA *) { drawing(surface); }
static void xapi_ReadBufferA(HDLE surface, int, int, int w, int h, XCOLOR *pixels)
{
    drawing(surface);
    memset(pixels, 0, (size_t)w * h * sizeof(XCOLORA));
}
void fmanager_MessagePrcor(UINT64, UINT64, UINT64);
static void xapi_RefreshPartWindow(HDLE surface, int, int, int, int)
{
    drawing(surface);
    if (inject_scroll)
    {
        inject_scroll = false;
        fmanager_MessagePrcor(MSG_ROLLER, (UINT64)-1, 0);
    }
}
static void xapi_SearchFile(char *path, int32_t *count, DirNode **out)
{
    ++counts.search;
    auto &entries = directories[path];
    *count = (int32_t)entries.size();
    *out = entries.empty() ? nullptr : (DirNode *)malloc(entries.size() * sizeof(DirNode));
    if (*out) memcpy(*out, entries.data(), entries.size() * sizeof(DirNode));
}
static void xapi_SearchFile_freem(DirNode *entries, int32_t) { free(entries); }
static UINT64 xapi_PutTextInputBox(HDLE window, int, int, int, char *text)
{
    assert(window == handle && !need_paint && !native_boxes);
    native_visible = false;
    native_text = text;
    ++native_boxes;
    return 99;
}
static void xapi_DeleteTextInputBox(UINT64 box) { assert(box == 99 && native_boxes == 1); --native_boxes; }
static void xapi_RefreshWindow(HDLE window)
{
    if (window == 77) return;
    assert(window == handle && native_boxes == 1);
    native_visible = true;
}
static void xapi_GetTextInputBox(UINT64 box, char *text)
{
    assert(box == 99 && native_boxes == 1 && native_text.size() < XAPI_TEXT_INPUT_BOX_BUFFER_SIZE);
    strcpy(text, native_text.c_str());
}
static INT64 xapi_RenameFile(char *old_path, char *new_path)
{
    renamed_from = old_path;
    renamed_to = new_path;
    for (auto &file : directories[current_path])
    {
        if (file.filename == renamed_from.substr(renamed_from.find_last_of('/') + 1))
        {
            strcpy(file.filename, new_path + renamed_to.find_last_of('/') + 1);
            return 0;
        }
    }
    return -ENOENT;
}
static bool fm_path_exists(const char *) { return false; }
static INT64 xapi_Mkdir(char *path)
{
    const char *name = strrchr(path, '/');
    assert(name);
    DirNode entry{};
    strcpy(entry.filename, name + 1);
    entry.filetype = 1;
    directories[current_path].push_back(entry);
    return 0;
}

#include "../user/fmanager/fm_pathp.cpp"
#include "../user/fmanager/fm_processp.cpp"
#include "../user/fmanager/fm_paint.cpp"
#define mkdir(...) fm_test_mkdir(__VA_ARGS__)
#include <fmanager_functions.inc>
#undef mkdir
void process_crl(int id, UINT64)
{
    if (id == FM_CMD_NEW_FOLDER) fm_new_folder();
    else if (id == FM_CMD_RENAME) fm_rename_selected();
    else if (id == FM_CMD_CREATE_SHORTCUT) fm_create_shortcut();
}

static void test_paths()
{
    char extension[32];
    assert(!get_file_type("README", extension, sizeof(extension)) && !extension[0]);
    assert(!get_file_type(".profile", extension, sizeof(extension)));
    assert(!get_file_type("file.", extension, sizeof(extension)));
    assert(!get_file_type("dir.ext/README", extension, sizeof(extension)));
    assert(!get_file_type(nullptr, extension, sizeof(extension)));
    assert(!get_file_type("file.txt", nullptr, 32));
    assert(!get_file_type("file.txt", extension, 0));
    assert(get_file_type("dir.ext/.config.JsOn", extension, sizeof(extension)) && !strcmp(extension, "json"));
    std::string long_name = "file." + std::string(40, 'A');
    assert(!get_file_type(long_name.c_str(), extension, sizeof(extension)) && !extension[0]);
    assert(get_file_type(("file." + std::string(31, 'B')).c_str(), extension, sizeof(extension)));
    assert(strlen(extension) == 31 && extension[0] == 'b');
    strcpy(current_path, "/");
    assert(cat_path("home") && !strcmp(current_path, "/home"));
    assert(cat_path("user") && !strcmp(current_path, "/home/user"));
    revert_path(current_path); assert(!strcmp(current_path, "/home"));
    revert_path(current_path); assert(!strcmp(current_path, "/"));
    revert_path(current_path); assert(!strcmp(current_path, "/"));
    strcpy(current_path, "/home/user///");
    revert_path(current_path); assert(!strcmp(current_path, "/home"));
    memset(current_path, 'x', sizeof(current_path) - 1); current_path[1023] = 0;
    const std::string old_path = current_path;
    assert(!cat_path("a") && current_path == old_path);
    strcpy(current_path, "/");
}

static void test_startup_paths()
{
    char directory[] = "/tmp/xj380-fmanager-startup-XXXXXX";
    assert(mkdtemp(directory));
    std::string executable = std::string(directory) + "/fmanager.elf";
    std::string target = std::string(directory) + "/Folder with spaces";
    std::string named_target = target + "/fmanager.elf";
    FILE *file = fopen(executable.c_str(), "wb");
    assert(file && fclose(file) == 0);
    assert(mkdir(target.c_str(), 0700) == 0 && mkdir(named_target.c_str(), 0700) == 0);

    fm_set_initial_path(0, nullptr);
    assert(!strcmp(current_path, "/"));
    char *self_args[] = {const_cast<char *>(executable.c_str()), nullptr};
    fm_set_initial_path(1, self_args);
    assert(!strcmp(current_path, "/"));

    char *desktop_args[] = {const_cast<char *>(target.c_str()), nullptr};
    fm_set_initial_path(1, desktop_args);
    assert(current_path == target);
    char *shell_args[] = {self_args[0], desktop_args[0], nullptr};
    fm_set_initial_path(2, shell_args);
    assert(current_path == target);
    char *named_args[] = {const_cast<char *>(named_target.c_str()), nullptr};
    fm_set_initial_path(1, named_args);
    assert(current_path == named_target);

    fm_set_initial_path(0, nullptr);
    assert(!strcmp(current_path, "/"));
    fm_set_initial_path(1, nullptr);
    assert(!strcmp(current_path, "/"));
    char *empty_args[] = {self_args[0], (char *)"", nullptr};
    fm_set_initial_path(2, empty_args);
    assert(!strcmp(current_path, "/"));
    std::string long_path(sizeof(current_path), 'x');
    char *long_args[] = {self_args[0], const_cast<char *>(long_path.c_str()), nullptr};
    fm_set_initial_path(2, long_args);
    assert(!strcmp(current_path, "/"));

    assert(unlink(executable.c_str()) == 0 && rmdir(named_target.c_str()) == 0);
    assert(rmdir(target.c_str()) == 0 && rmdir(directory) == 0);
}

static void test_queue()
{
    FmEventQueue queue{};
    FmEvent event{};
    assert(queue.push({MSG_MOVE, 1, 2, 0}) && queue.push({MSG_MOVE, 3, 4, 0}));
    assert(queue.pop(&event) && event.high == 3 && event.low == 4 && !queue.pop(&event));
    assert(queue.push({MSG_RESIZE, 800, 450, 0}) && queue.push({MSG_RESIZE, 900, 550, 0}));
    assert(queue.pop(&event) && event.high == 900);
    assert(queue.push({MSG_ROLLER, 1, 0, 0}) && queue.push({MSG_ROLLER, 2, 0, 0}));
    assert(queue.push({MSG_ROLLER, (UINT64)-1, 0, 0}));
    assert(queue.pop(&event) && event.high == 3);
    assert(queue.pop(&event) && (INT64)event.high == -1);
    for (unsigned i = 0; i < FmEventQueue::Capacity; ++i) assert(queue.push({MSG_CRL, i, 0, 0}));
    assert(!queue.push({MSG_LBUTTON, 55, 0, 0}));
    for (unsigned i = 0; i < FmEventQueue::Capacity; ++i) assert(queue.pop(&event) && event.high == i);
    assert(!queue.pop(&event));
    constexpr unsigned total = 100000;
    std::thread producer([&] {
        for (unsigned i = 0; i < total; ++i)
            while (!queue.push({MSG_CRL, i, 0, 0})) std::this_thread::yield();
    });
    for (unsigned i = 0; i < total; ++i)
    {
        while (!queue.pop(&event)) std::this_thread::yield();
        assert(event.high == i);
    }
    producer.join();
}

static DirNode entry(const char *name, bool directory)
{
    DirNode result{};
    strcpy(result.filename, name);
    result.filetype = directory;
    return result;
}
static void click(int x, int y)
{
    now_ns += 100000000;
    fmanager_MessagePrcor(MSG_LBUTTON, x, y);
}

static bool has_text(const char *text)
{
    for (const auto &item : drawn_text) if (item == text) return true;
    return false;
}

static void test_windows_application()
{
    char directory[] = "/tmp/xj380-fmanager-wine-XXXXXX";
    assert(mkdtemp(directory));
    const char *name = "测试 $(literal).ExE";
    std::string path = std::string(directory) + "/" + name;
    FILE *file = fopen(path.c_str(), "wb");
    assert(file && fclose(file) == 0);
    strcpy(current_path, directory);
    directories[current_path] = {entry(name, false)};
    drawn_text.clear();
    fm_invalidate(FM_RELOAD | FM_LAYOUT);
    fm_render_pending();
    const char *type = fm_tr("fmanager.ui.windows_application", "Windows 应用程序");
    assert(has_text(type) && gear_icons && fm_select_file_by_name(name));
    for (int result : {1, -ENOPKG, -ENOEXEC, -EACCES})
    {
        launch_result = result;
        launch_error.clear();
        launched_path.clear();
        fm_reset_click();
        click(fm_item_name_x() + 5, fm_list_top() + 8);
        click(fm_item_name_x() + 5, fm_list_top() + 8);
        fm_process_pending_events();
        fm_render_pending();
        assert(launched_path == path && launched_args.empty() && !strcmp(current_path, directory));
        if (result == -ENOPKG)
            assert(launch_error == fm_tr("fmanager.ui.wine_missing", "未安装 Wine，无法打开 Windows 程序。"));
        else if (result == -ENOEXEC)
            assert(launch_error == fm_tr("fmanager.ui.wine_invalid", "请选择有效的 64 位 Windows 应用程序。"));
        else if (result == -EACCES) assert(launch_error == fm_error_text(result));
        else assert(launch_error.empty());
    }
    launch_result = 1;
    drawn_text.clear();
    unsigned before = gear_icons;
    fm_show_properties();
    char label[128];
    snprintf(label, sizeof(label), fm_tr("fmanager.ui.type", "类型：%s"), type);
    assert(has_text(label) && gear_icons > before);
    assert(unlink(path.c_str()) == 0 && rmdir(directory) == 0);
}

static void test_mount_view()
{
    for (const char *path : {"/mnt", "/mnt/", "/mnt///"})
    {
        strcpy(current_path, path);
        assert(fm_is_mount_view());
    }
    for (const char *path : {"/", "/mnt/data", "/mnt-other", "/other/mnt"})
    {
        strcpy(current_path, path);
        assert(!fm_is_mount_view());
    }
    constexpr UINT64 gib = 1024ULL * 1024 * 1024;
    // The overview must work when the physical /mnt directory is empty.
    directories["/mnt"].clear();
    for (int i = 0; i < 9; ++i)
    {
        char name[32], path[64];
        snprintf(name, sizeof(name), "disk%d", i);
        snprintf(path, sizeof(path), "/mnt/%s", name);
        if (i == 0) { strcpy(path, "/"); strcpy(name, "/"); }
        if (i == 1) { strcpy(path, "/media/data"); strcpy(name, "data"); }
        XMountInfo mount{};
        strcpy(mount.name, name);
        strcpy(mount.filesystem, i ? "fatfs" : "ext4");
        mount.flags = XMOUNT_CAPACITY_VALID;
        mount.total_bytes = 64 * gib;
        mount.free_bytes = mount.available_bytes = 16 * gib;
        mounted_filesystems[path] = mount;
        mount_inventory.insert(mount_inventory.begin(), path); // Exercise unsorted snapshots.
    }
    mounted_filesystems["/media/data"].flags |= XMOUNT_READ_ONLY;
    strcpy(mounted_filesystems["/media/data"].filesystem, "ext4ro");
    mounted_filesystems["/media/data"].free_bytes = 32 * gib;
    mounted_filesystems["/media/data"].available_bytes = 0;
    strcpy(mounted_filesystems["/mnt/disk2"].name, "data"); // Duplicate display names have distinct paths.
    mounted_filesystems["/mnt/disk2"].total_bytes = 0;
    mounted_filesystems["/mnt/disk2"].free_bytes = mounted_filesystems["/mnt/disk2"].available_bytes = 0;
    mounted_filesystems["/mnt/disk3"].free_bytes = mounted_filesystems["/mnt/disk3"].available_bytes = gib;
    mounted_filesystems["/mnt/disk4"].flags = 0;
    mount_errors["/mnt/disk5"] = -EACCES;
    mounted_filesystems["/mnt/disk6"].total_bytes = UINT64_MAX;
    mounted_filesystems["/mnt/disk6"].free_bytes = mounted_filesystems["/mnt/disk6"].available_bytes = UINT64_MAX / 2;
    mounted_filesystems["/mnt/disk7"].free_bytes = mounted_filesystems["/mnt/disk7"].available_bytes = 0;
    mounted_filesystems["/mnt/disk8"].free_bytes = mounted_filesystems["/mnt/disk8"].available_bytes = 64 * gib;
    directories["/media/data"] = {entry("inside.txt", false)};
    mount_inventory.push_back("/vanished"); mount_errors["/vanished"] = -ENOENT;
    mount_inventory.push_back("/not-mounted"); mount_errors["/not-mounted"] = -ENODEV;

    strcpy(current_path, "/mnt");
    drawn_text.clear(); painted_rects.clear(); counts = {};
    fm_invalidate(FM_RELOAD | FM_LAYOUT); fm_render_pending();
    assert(file_count == 9 && counts.mount == 11 && counts.enumeration == 1 && !counts.search);
    assert(fm_tile_columns() == 2 && fm_visible_rows() == 4);
    assert(need_duopage && fm_max_scroll_base() == 6);
    assert(context_commands == std::vector<unsigned>({FM_CMD_REFRESH, FM_CMD_PROPERTIES}));
    assert(!strcmp(file_dir_cache[0].filename, "/") && !strcmp(mount_cache[0].filesystem, "ext4"));
    assert(!strcmp(file_dir_cache[5].filename, "disk5") && !mount_cache[5].flags);
    assert(has_text("Devices and drives (9)") && has_text("System drive") && has_text("Mount: /"));
    assert(has_text("Mount: /media/data"));
    assert(has_text("16.0 GiB free of 64.0 GiB") && has_text("File system: ext4 (read-only)"));
    XTextRect first{}, second{}, third{};
    assert(fm_mount_item_rect(0, &first) && fm_mount_item_rect(1, &second) && fm_mount_item_rect(3, &third));
    assert(second.y == first.y && second.x > first.x + first.width);
    assert(fm_mount_item_at(first.x + 2, first.y + 2) == 0);
    assert(fm_mount_item_at(first.x + first.width + 1, first.y + 2) == -1);
    assert(fm_mount_item_at(first.x + 2, first.y + first.height + 1) == -1);
    assert(fm_mount_item_at(20, first.y + 2) == -1 && fm_mount_item_at(first.x + 2, fm_list_top() - 1) == -1);
    bool normal_bar = false, low_space_bar = false;
    for (const auto &rect : painted_rects)
    {
        if (!rect.fill) continue;
        if (rect.color == 0x2488d8ff && rect.y1 == first.y + 83 && rect.x1 == first.x + 13)
        {
            assert(rect.x2 - rect.x1 + 1 == (first.width - 26) * 3 / 4);
            normal_bar = true;
        }
        if (rect.color == 0xd83b3bff && rect.y1 == third.y + 83) low_space_bar = true;
    }
    assert(normal_bar && low_space_bar);

    // Opening the system disk uses /, never /mnt/ or a synthesized /mnt/name.
    click(first.x + 10, first.y + 10); fm_process_pending_events(); fm_render_pending();
    char selected_path[1024];
    assert(fm_selected_path(selected_path, sizeof(selected_path), nullptr) && !strcmp(selected_path, "/"));
    click(first.x + 10, first.y + 10); fm_process_pending_events(); fm_render_pending();
    assert(!strcmp(current_path, "/") && !fm_is_mount_view() && file_count > 0);
    click(37, 12); fm_process_pending_events(); fm_render_pending();
    assert(!strcmp(current_path, "/mnt") && fm_is_mount_view());

    counts = {};
    click(second.x + 10, second.y + 10); fm_process_pending_events(); fm_render_pending();
    assert(choosing_index == 1 && !counts.search && !counts.mount && !counts.enumeration);
    assert(fm_item_name_x() == second.x + 58 && fm_item_name_y(1) == second.y + 8);
    assert(fm_selected_path(selected_path, sizeof(selected_path), nullptr) && !strcmp(selected_path, "/media/data"));
    click(second.x + 10, second.y + 10); fm_process_pending_events(); fm_render_pending();
    assert(!strcmp(current_path, "/media/data") && !fm_is_mount_view() && file_count == 1);
    assert(fm_row_height() == 24 && !strcmp(file_dir_cache[0].filename, "inside.txt"));
    assert(context_commands.size() == 8 && context_commands[0] == FM_CMD_NEW_FOLDER);
    assert(context_commands[6] == FM_CMD_CREATE_SHORTCUT);
    click(37, 12); fm_process_pending_events(); fm_render_pending();
    assert(!strcmp(current_path, "/mnt") && fm_is_mount_view());

    counts = {}; drawn_text.clear();
    fmanager_MessagePrcor(MSG_ROLLER, (UINT64)-1, 0); fm_process_pending_events(); fm_render_pending();
    assert(file_count_base == 2 && !counts.search && !counts.mount && !counts.enumeration);
    assert(has_text("Capacity unavailable"));
    register_scrollbar_position(100000); fm_render_pending();
    assert(file_count_base == 6);
    assert(fm_mount_item_rect(3, &third) && fm_mount_item_at(third.x + 1, third.y + 1) == -1);
    file_count_base = 0;
    assert(fm_select_file_by_name("disk8") && file_count_base == 6 && choosing_index == 2);

    window_width = 460;
    fmanager_MessagePrcor(MSG_RESIZE, window_width, window_height); fm_process_pending_events(); fm_render_pending();
    assert(fm_tile_columns() == 1 && fm_visible_rows() == 2 && choosing_index == -1);
    assert(file_count_base % fm_tile_columns() == 0);
    window_width = 1100; window_height = 620;
    fmanager_MessagePrcor(MSG_RESIZE, window_width, window_height); fm_process_pending_events(); fm_render_pending();
    assert(fm_tile_columns() == 3 && fm_visible_rows() == 9 && file_count_base == 0 && !need_duopage);

    mounted_filesystems["/"].available_bytes = 8 * gib;
    mounted_filesystems.erase("/mnt/disk8");
    // Keep the selected path when several cards share the same display name.
    assert(fm_select_file_by_name("data"));
    assert(!strcmp(fm_mount_path(choosing_index + file_count_base), "/media/data"));
    counts = {}; drawn_text.clear();
    fmanager_MessagePrcor(MSG_KEYDOWN, 0, XKEY_F5); fm_process_pending_events(); fm_render_pending();
    assert(!counts.search && counts.enumeration == 1 && counts.mount == 11 && file_count == 8);
    assert(has_text("8.0 GiB free of 64.0 GiB") && has_text("Devices and drives (8)"));
    assert(!strcmp(fm_mount_path(choosing_index + file_count_base), "/media/data"));
    for (UINT64 total : {0ULL, 1ULL, 100ULL, (unsigned long long)UINT64_MAX})
        for (UINT64 free : {UINT64(0), total / 2, total})
            for (unsigned width : {0U, 1U, 100U, 10000U})
                assert(fm_usage_scaled(total - free, total, width) <= width);
    assert(fm_usage_scaled(UINT64_MAX / 2, UINT64_MAX, 100) == 49);
    assert(fm_usage_scaled(0, 100, 100) == 0 && fm_usage_scaled(100, 100, 100) == 100);
    char size[32];
    fm_format_capacity(UINT64_MAX, size, sizeof(size)); assert(!strcmp(size, "15.9 EiB"));

    enumeration_error = -EIO; drawn_text.clear();
    fm_invalidate(FM_RELOAD | FM_LAYOUT); fm_render_pending();
    assert(!file_count && has_text("Cannot read mounted filesystems. Refresh to retry."));
    assert(!has_text("No mounted filesystems"));
    enumeration_error = 0;
    mount_inventory = {"/"}; drawn_text.clear();
    fm_invalidate(FM_RELOAD | FM_LAYOUT); fm_render_pending();
    assert(file_count == 1 && has_text("System drive") && !strcmp(fm_mount_path(0), "/"));
    mount_inventory.clear(); drawn_text.clear();
    fm_invalidate(FM_RELOAD | FM_LAYOUT); fm_render_pending();
    assert(!file_count && !need_duopage && has_text("No mounted filesystems"));
    puts("mount_view: metadata, real mounts, navigation, grid hit testing, resize, scroll, refresh, "
         "capacity edges PASS");
}

int main()
{
    test_paths();
    test_startup_paths();
    test_queue();
    for (unsigned i = 0; i < 40; ++i)
    {
        char name[32]; snprintf(name, sizeof(name), "folder%03u", i);
        directories["/"].push_back(entry(name, true));
    }
    directories["/apps"] = {entry("zeta.txt", false), entry("README", false)};
    directories["/folder000"] = {entry("child.txt", false)};
    load_preferences();
    paint_dir(current_path);
    assert(file_count == 40 && counts.search == 1 && counts.png == 1 && counts.reads == 2);
    counts = {};
    fmanager_MessagePrcor(MSG_ROLLER, (UINT64)-1, 0);
    fm_process_pending_events(); fm_render_pending();
    assert(file_count_base == 3 && !counts.search && !counts.png && !counts.fa && !counts.reads);
    printf("cached_scroll: search=%u png=%u svg=%u settings=%u commits=%u\n",
           counts.search, counts.png, counts.fa, counts.reads, counts.commit);
    counts = {};
    inject_scroll = true;
    fm_invalidate(FM_LIST); fm_render_pending();
    assert(file_count_base == 3); // Callback only publishes; the current frame's state is stable.
    fm_process_pending_events(); fm_render_pending();
    assert(file_count_base == 6 && counts.commit == 2 && !need_paint);
    reject_commit = true; fm_invalidate(FM_LIST); fm_render_pending();
    assert(need_paint); reject_commit = false; fm_render_pending(); assert(!need_paint);
    reject_begin = true; fm_invalidate(FM_LIST); fm_render_pending();
    assert(need_paint); reject_begin = false; fm_render_pending(); assert(!need_paint);

    // Directory navigation and row selection in the same batch must use the new cache.
    click(20, 148 + 2 * 34); click(180, 150);
    fm_process_pending_events(); fm_render_pending();
    assert(!strcmp(current_path, "/apps") && file_count == 2 && choosing_index == 0 && !need_duopage);
    assert(!strcmp(file_dir_cache[0].filename, "README"));
    click(20, 150); click(180, 150); click(180, 150); click(180, 150);
    fm_process_pending_events(); fm_render_pending();
    assert(!strcmp(current_path, "/folder000") && file_count == 1 && choosing_index == 0);
    click(180, 150); fm_process_pending_events();
    assert(launched_path == "/folder000/child.txt");

    // A pending selection is painted before installation of the native rename box.
    fm_invalidate(FM_SELECTION);
    fmanager_MessagePrcor(MSG_CRL, FM_CMD_RENAME, 0);
    fm_process_pending_events(); fm_render_pending();
    assert(g_inline_rename_active && native_boxes == 1 && !need_paint);
    assert(native_visible && native_text == "child.txt" && !strcmp(g_inline_rename_old_name, "child.txt"));
    fmanager_MessagePrcor(MSG_KEYDOWN, 0, XKEY_F5);
    fm_process_pending_events(); fm_render_pending();
    assert(!g_inline_rename_active && !native_boxes && !need_paint);
    fmanager_MessagePrcor(MSG_CRL, FM_CMD_NEW_FOLDER, 0);
    fm_process_pending_events(); fm_render_pending();
    assert(g_inline_rename_active && native_boxes == 1 && !need_paint);
    assert(!strcmp(file_dir_cache[choosing_index + file_count_base].filename, "folder0"));
    assert(native_visible && native_text == "folder0" && !strcmp(g_inline_rename_old_name, "folder0"));
    native_text = "menu-regression";
    fmanager_MessagePrcor(MSG_KEYDOWN, 0, '\n');
    fm_process_pending_events(); fm_render_pending();
    assert(!g_inline_rename_active && !native_boxes && !need_paint);
    assert(renamed_from == "/folder000/folder0" && renamed_to == "/folder000/menu-regression");
    assert(fm_select_file_by_name("menu-regression"));
    fm_invalidate(FM_SELECTION);
    fmanager_MessagePrcor(MSG_CRL, FM_CMD_RENAME, 0);
    fm_process_pending_events(); fm_render_pending();
    assert(native_text == "menu-regression" && g_inline_rename_active);
    fm_invalidate(FM_LAYOUT); fm_render_pending();
    assert(!g_inline_rename_active && !native_boxes && !need_paint);
    test_windows_application();
    // Archive associations pass the full document path as a distinct argument,
    // including spaces and uppercase suffixes.
    strcpy(current_path, "/archive-tests");
    directories[current_path] = {entry("bundle.TAR", false), entry("my files.ZIP", false)};
    fm_invalidate(FM_RELOAD | FM_LAYOUT);
    fm_render_pending();
    for (const char *name : {"bundle.TAR", "my files.ZIP"})
    {
        assert(fm_select_file_by_name(name));
        fm_reset_click();
        int y = 148 + choosing_index * 24 + 8;
        click(180, y);
        click(180, y);
        fm_process_pending_events();
        fm_render_pending();
        assert(launched_path == "/apps/system/xarchive/xarchive.elf");
        assert(launched_args.size() == 2 && launched_args[0] == launched_path);
        assert(launched_args[1] == std::string("/archive-tests/") + name);
    }

    unsigned previous_count = file_count;
    permission_denied = true;
    strcpy(current_path, "/system");
    fm_invalidate(FM_RELOAD | FM_LAYOUT);
    fm_render_pending();
    assert(!strcmp(current_path, "/archive-tests") && (unsigned)file_count == previous_count && permission_errors == 1);
    fm_render_pending();
    assert(permission_errors == 1); // A rejected reload must not prompt every frame.
    permission_denied = false;
    test_mount_view();
    // Shortcut rows retain their actual filename; a directory target navigates
    // this window, while a failed resolution must leave the directory intact.
    strcpy(current_path, "/shortcut-tests");
    directories[current_path] = {entry("folder.JLO", false)};
    directories["/tmp"] = {entry("reached.txt", false)};
    fm_invalidate(FM_RELOAD | FM_LAYOUT); fm_render_pending();
    assert(shortcut_paints.size() == 1 && shortcut_paints[0] == "/shortcut-tests/folder.JLO");
    assert(has_text("folder.JLO") && has_text("Shortcut"));
    shortcut_target = "/tmp";
    std::string previous_launch = launched_path;
    click(fm_item_name_x() + 5, fm_list_top() + 8);
    click(fm_item_name_x() + 5, fm_list_top() + 8);
    fm_process_pending_events(); fm_render_pending();
    assert(!strcmp(current_path, "/tmp") && file_count == 1 && launched_path == previous_launch);
    strcpy(current_path, "/shortcut-tests");
    fm_invalidate(FM_RELOAD | FM_LAYOUT); fm_render_pending();
    shortcut_target.clear(); shortcut_error_expected = true;
    click(fm_item_name_x() + 5, fm_list_top() + 8);
    click(fm_item_name_x() + 5, fm_list_top() + 8);
    fm_process_pending_events(); fm_render_pending();
    assert(shortcut_errors == 1 && !strcmp(current_path, "/shortcut-tests") && launched_path == previous_launch);
    shortcut_error_expected = false;
    puts("shortcut rows: custom icon, full filename, directory navigation and failed resolution PASS");
    strcpy(current_path, "/shortcut-create");
    directories[current_path] = {entry("Folder", true), entry("my app.elf", false)};
    fm_invalidate(FM_RELOAD | FM_LAYOUT); fm_render_pending();
    assert(fm_select_file_by_name("my app.elf"));
    picker_result = "/icons/selected.png";
    process_crl(FM_CMD_CREATE_SHORTCUT, 0);
    assert(picker_initial_path == "/system/resources/icon");
    assert(created_directory == "/users/test/desktop" && shortcut_notices == 1);
    assert(created_shortcuts.at("/users/test/desktop/my app.jlo").first == "/shortcut-create/my app.elf");
    assert(created_shortcuts.at("/users/test/desktop/my app.jlo").second == picker_result);
    fm_render_pending(); assert(fm_select_file_by_name("my app.elf"));
    process_crl(FM_CMD_CREATE_SHORTCUT, 0);
    assert(created_shortcuts.count("/users/test/desktop/my app (1).jlo") == 1);
    fm_render_pending(); assert(fm_select_file_by_name("Folder"));
    process_crl(FM_CMD_CREATE_SHORTCUT, 0);
    assert(created_shortcuts.at("/users/test/desktop/Folder.jlo").first == "/shortcut-create/Folder");
    fm_render_pending(); assert(fm_select_file_by_name("my app.elf"));
    size_t before_creation = created_shortcuts.size();
    picker_result.clear();
    process_crl(FM_CMD_CREATE_SHORTCUT, 0);
    assert(created_shortcuts.size() == before_creation);
    picker_result = "/icons/corrupt.png"; valid_shortcut_icon = false; shortcut_error_expected = true;
    unsigned previous_errors = shortcut_errors;
    process_crl(FM_CMD_CREATE_SHORTCUT, 0);
    assert(shortcut_errors == previous_errors + 1 && created_shortcuts.size() == before_creation);
    valid_shortcut_icon = true; create_shortcut_error = -ENOSPC;
    process_crl(FM_CMD_CREATE_SHORTCUT, 0);
    assert(shortcut_errors == previous_errors + 2 && created_shortcuts.size() == before_creation);
    create_shortcut_error = 0; shortcut_error_expected = false;
    puts("shortcut creation: menu, files/folders, selected icon, collisions, cancel and failures PASS");
    yicixing_lock = first_click = double_click = true;
    double_click_file_index = 0;
    char property_path[] = "/users/alice/desktop/浏览器.JLO";
    fm_open_shortcut_properties(property_path);
    assert(!yicixing_lock && !first_click && !double_click && double_click_file_index == -1);
    assert(launched_path == "/apps/system/shortcutprops/shortcutprops.elf");
    assert(launched_args.size() == 1 && launched_args[0] == property_path);
    puts("shortcut properties: captured path, inherited editor and clean click state PASS");
    auto load_root = [] {
        strcpy(current_path, "/");
        fm_invalidate(FM_RELOAD | FM_LAYOUT); fm_render_pending();
        yicixing_lock = false;
        fm_reset_click();
        assert(fm_select_file_by_name("folder000"));
    };
    auto timed_click = [](UINT64 captured) {
        int y = fm_list_top() + choosing_index * fm_row_height() + 8;
        fmanager_MessagePrcor(xpointer_message_type(MSG_LBUTTON, 1), captured,
                             xpointer_message_position(fm_item_name_x() + 5, y));
    };
    load_root();
    timed_click(1000000000ULL); fm_process_pending_events();
    now_ns += 4000000000ULL;
    timed_click(1150000000ULL); fm_process_pending_events();
    assert(!strcmp(current_path, "/folder000"));
    load_root();
    timed_click(2000000000ULL); timed_click(3200000000ULL); fm_process_pending_events();
    assert(!strcmp(current_path, "/"));
    timed_click(3350000000ULL); fm_process_pending_events();
    assert(!strcmp(current_path, "/folder000"));
    load_root();
    timed_click(4000000000ULL);
    fmanager_MessagePrcor(xpointer_message_type(MSG_POINTER_CANCEL, 2), 4100000000ULL, 0);
    timed_click(4150000000ULL); fm_process_pending_events(); assert(!strcmp(current_path, "/"));
    timed_click(4300000000ULL); fm_process_pending_events();
    assert(!strcmp(current_path, "/folder000"));
    puts("timed pointer: delayed callback, batched slow clicks and cancellation PASS");
    puts("event_fifo=100000 paths=passed startup_paths=passed deferred_input=passed navigation=passed rename=passed");
}
