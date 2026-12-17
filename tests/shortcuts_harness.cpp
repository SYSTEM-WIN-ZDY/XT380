#include "xapi_json.h"
#include "xlaunch.h"
#include "xshortcut.h"

#include "shortcut_field.h"
#include <cassert>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using UINT32 = uint32_t;

struct XCOLOR
{
    uint8_t r, g, b;
};
struct XCOLORA
{
    uint8_t Red, Green, Blue, Alpha;
};
static unsigned                 decoded_icons, default_icons, written_icons, parsed_links;
static XCOLORA                  background_color = {20, 40, 60, 255};
static std::vector<XCOLORA>     drawn_pixels;
static std::string              decoded_path, launch_path, launch_kind;
static std::vector<std::string> launch_args;
static int                      denied_read;
static int                      shortcut_write_error, shortcut_sync_error;
static size_t                   shortcut_write_chunk;
static bool                     shortcut_write_interrupt;
static int                      shortcut_rename_error;
static std::string              temporary_shortcut;
static std::string              desktop_fixture;
struct DesktopIconPosition
{
    char name[256];
    int  slot;
};
static struct
{
    uint32_t            count;
    DesktopIconPosition positions[8];
} g_icon_settings;

static void copy_cstr(char *out, size_t capacity, const char *value)
{
    assert(strlen(value) < capacity);
    strcpy(out, value);
}

static int shortcut_test_open(const char *path, int flags, unsigned mode = 0)
{
    if (strstr(path, "/.jlo-edit-")) temporary_shortcut = path;
    return open(path, flags, mode);
}

static int shortcut_test_rename(const char *from, const char *to)
{
    if (shortcut_rename_error)
    {
        errno = shortcut_rename_error;
        return -1;
    }
    return rename(from, to);
}

static void current_desktop_path(char *out, size_t capacity)
{
    assert(desktop_fixture.size() < capacity);
    strcpy(out, desktop_fixture.c_str());
}

static void current_user_base_path(char *out, size_t capacity)
{
    std::string base = desktop_fixture.substr(0, desktop_fixture.find_last_of('/'));
    assert(base.size() < capacity);
    strcpy(out, base.c_str());
}

static int xapi_Mkdir(char *path)
{
    return mkdir(path, 0755);
}

static ssize_t shortcut_test_write(int fd, const void *data, size_t length)
{
    if (shortcut_write_interrupt)
    {
        shortcut_write_interrupt = false;
        errno                    = EINTR;
        return -1;
    }
    if (shortcut_write_error)
    {
        errno = shortcut_write_error;
        return -1;
    }
    if (shortcut_write_chunk && length > shortcut_write_chunk) length = shortcut_write_chunk;
    return write(fd, data, length);
}

static int shortcut_test_fsync(int fd)
{
    if (shortcut_sync_error)
    {
        errno = shortcut_sync_error;
        return -1;
    }
    return fsync(fd);
}
enum
{
    XFA_READ = 1
};

static int xj380_auto_file_access(const char *, uint64_t)
{
    errno = EACCES;
    return denied_read ? -1 : 0;
}
static unsigned icon_stat_calls;

static int host_stat(const char *path, struct stat *info)
{
    ++icon_stat_calls;
    if (!strncmp(path, "/apps/", 6))
    {
        memset(info, 0, sizeof(*info));
        info->st_mode = S_IFREG;
        return 0;
    }
    return stat(path, info);
}

static bool xapi_LoadPicture(XCOLORA *pixels, uint32_t w, uint32_t h, char *path)
{
    ++decoded_icons;
    decoded_path = path;
    if (strstr(path, "bad-icon")) return false;
    for (size_t i = 0; i < (size_t)w * h; ++i)
        pixels[i] = {200, 100, 50, 128};
    pixels[0].Alpha = 0;
    pixels[1].Alpha = 255;
    return true;
}

static void xapi_ReadBufferA(uint64_t, int, int, uint32_t w, uint32_t h, XCOLOR *pixels)
{
    XCOLORA *rgba = (XCOLORA *)pixels;
    for (size_t i = 0; i < (size_t)w * h; ++i)
        rgba[i] = background_color;
}

static void xapi_WriteBufferA(uint64_t, int, int, uint32_t w, uint32_t h, XCOLORA *pixels)
{
    ++written_icons;
    drawn_pixels.assign(pixels, pixels + (size_t)w * h);
}

static int xapi_DrawFA(uint64_t, int, int, uint32_t, char *, bool)
{
    ++default_icons;
    return 16;
}
static uint64_t record_launch(const char *kind, char *path, char **argv)
{
    launch_kind = kind;
    launch_path = path;
    launch_args.clear();
    for (unsigned i = 0; argv && argv[i]; ++i)
        launch_args.emplace_back(argv[i]);
    return 42;
}

static uint64_t xapi_SpawnInherited(char *path, char **argv)
{
    return record_launch("inherited", path, argv);
}
static uint64_t xapi_RunArgs(char *path, char **argv)
{
    return record_launch("visitor", path, argv);
}
static void xapi_Run(char *path)
{
    record_launch("document", path, nullptr);
}
struct UserInfo { char name[32]; };
static void xapi_GetCurrentUser(UserInfo *) {}

extern "C" int xj380_probe_executable(const char *path)
{
    // The separate executable-launch harness checks ELF and script detection.
    return !strncmp(path, "/apps/", 6) ? XLAUNCH_NATIVE : XLAUNCH_DOCUMENT;
}
#define stat(...)   host_stat(__VA_ARGS__)
#define write(...)  shortcut_test_write(__VA_ARGS__)
#define fsync(...)  shortcut_test_fsync(__VA_ARGS__)
#define open(...)   shortcut_test_open(__VA_ARGS__)
#define rename(...) shortcut_test_rename(__VA_ARGS__)
#include "desktop_seed.inc"
#include "shortcut_production.inc"
#undef stat
#undef write
#undef fsync
#undef open
#undef rename

static void write_file(const std::string &path, const std::string &contents)
{
    FILE *file = fopen(path.c_str(), "wb");
    assert(file && fwrite(contents.data(), 1, contents.size(), file) == contents.size());
    assert(fclose(file) == 0);
}

static int read_link(const std::string &path, const std::string &contents, XShortcutInfo *info)
{
    ++parsed_links;
    write_file(path, contents);
    return xj380_read_shortcut(path.c_str(), info);
}

static void check_arrow_badge(const XCOLORA *pixels, unsigned size, unsigned badge)
{
    unsigned white = 0, blue = 0, antialiased = 0;
    for (unsigned y = size - badge; y < size; ++y)
        for (unsigned x = 0; x < badge; ++x)
        {
            const XCOLORA &pixel = pixels[y * size + x];
            assert(pixel.Alpha == 255);
            if (pixel.Red > 180 && pixel.Green > 180 && pixel.Blue > 180)
                ++white;
            else if (pixel.Blue > pixel.Red + 80 && pixel.Blue > pixel.Green + 50)
                ++blue;
            else
                ++antialiased;
        }
    assert(white && blue && antialiased);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::string root = argv[1];
    assert(chdir(root.c_str()) == 0);
    assert(mkdir("links", 0700) == 0 && mkdir("icons", 0700) == 0 && mkdir("folder.JLO", 0700) == 0);
    write_file("文 档.txt", "document");
    write_file("icons/custom.png", "image");
    write_file("icons/bad-icon.png", "broken");
    XShortcutInfo created;
    shortcut_write_chunk     = 3;
    shortcut_write_interrupt = true;
    assert(xj380_create_shortcut("created.JLO", "文 档.txt", "icons/custom.png") == 0);
    shortcut_write_chunk = 0;
    assert(xj380_read_shortcut("created.JLO", &created) == 0);
    assert(created.path == root + "/文 档.txt" && created.icon == root + "/icons/custom.png");
    assert(xj380_create_shortcut("created.JLO", "icons/custom.png", "") == -EEXIST);
    assert(xj380_read_shortcut("created.JLO", &created) == 0 && created.path == root + "/文 档.txt");
    assert(xj380_create_shortcut("directory.jlo", "folder.JLO", "") == 0);
    write_file("escaped\"\\\t\n.txt", "quoted target");
    assert(xj380_create_shortcut("escaped.jlo", "escaped\"\\\t\n.txt", "icons/custom.png") == 0);
    assert(xj380_read_shortcut("escaped.jlo", &created) == 0 && created.path == root + "/escaped\"\\\t\n.txt");
    assert(symlink("文 档.txt", "existing-symlink.jlo") == 0);
    assert(xj380_create_shortcut("existing-symlink.jlo", "icons/custom.png", "") == -EEXIST);
    shortcut_write_error = ENOSPC;
    assert(xj380_create_shortcut("partial.jlo", "文 档.txt", "") == -ENOSPC);
    shortcut_write_error = 0;
    assert(access("partial.jlo", F_OK) < 0 && errno == ENOENT);
    shortcut_sync_error = EIO;
    assert(xj380_create_shortcut("unsynced.jlo", "文 档.txt", "") == -EIO);
    shortcut_sync_error = 0;
    assert(access("unsynced.jlo", F_OK) < 0 && errno == ENOENT);
    assert(xj380_create_shortcut("wrong.txt", "文 档.txt", "") == -EINVAL);
    assert(xj380_create_shortcut("missing.jlo", "no-such-target", "") == -ENOENT);
    puts("shortcut writer: escaping, partial writes, EINTR, collision/symlink protection and cleanup PASS");
    std::string   edit_link = root + "/links/edit.jlo";
    XShortcutInfo initial;
    assert(read_link(edit_link, R"({"Path":"../文 档.txt","Icon":"../icons/custom.png"})", &initial) == 0);
    assert(xj380_update_shortcut(edit_link.c_str(), "./new/../下一份.txt", "../icons/custom.png", &initial) == 0);
    XShortcutInfo edited;
    assert(xj380_read_shortcut(edit_link.c_str(), &edited) == 0);
    assert(edited.path == root + "/links/下一份.txt" && edited.icon == root + "/icons/custom.png");
    assert(access(temporary_shortcut.c_str(), F_OK) < 0);
    assert(xj380_update_shortcut(edit_link.c_str(), "../folder.JLO", "", &initial) == -EAGAIN);
    for (int failure : {ENOSPC, EIO, EXDEV})
    {
        shortcut_write_error  = failure == ENOSPC ? failure : 0;
        shortcut_sync_error   = failure == EIO ? failure : 0;
        shortcut_rename_error = failure == EXDEV ? failure : 0;
        assert(xj380_update_shortcut(edit_link.c_str(), "../folder.JLO", "", &edited) == -failure);
        XShortcutInfo preserved;
        assert(xj380_read_shortcut(edit_link.c_str(), &preserved) == 0);
        assert(!strcmp(preserved.path, edited.path) && !strcmp(preserved.icon, edited.icon));
        assert(access(temporary_shortcut.c_str(), F_OK) < 0);
    }
    shortcut_write_error = shortcut_sync_error = shortcut_rename_error = 0;
    assert(xj380_update_shortcut(edit_link.c_str(), "../folder.JLO", "", &edited) == 0);
    assert(xj380_read_shortcut(edit_link.c_str(), &edited) == 0 && !edited.icon[0]);
    assert(edited.path == root + "/folder.JLO");
    assert(xj380_update_shortcut("existing-symlink.jlo", "icons/custom.png", "", NULL) == -EINVAL);
    assert(xj380_update_shortcut("folder.JLO", "icons/custom.png", "", NULL) == -EINVAL);
    assert(xj380_update_shortcut("absent.jlo", "icons/custom.png", "", NULL) == -ENOENT);
    assert(xj380_update_shortcut(edit_link.c_str(), "", "", &edited) == -EINVAL);
    std::string too_long(1024, 'x');
    assert(xj380_update_shortcut(edit_link.c_str(), too_long.c_str(), "", &edited) == -ENAMETOOLONG);
    puts("shortcut editing: relative paths, default icon, conflict detection and failed-save preservation PASS");
    ShortcutField input = {};
    assert(input.set("/中文/文件.txt"));
    input.move(7, false); // Just after /中文.
    input.erase(true);
    assert(!strcmp(input.text, "/中/文件.txt"));
    assert(input.insert("文", 3) && !strcmp(input.text, "/中文/文件.txt"));
    input.anchor = 0;
    input.cursor = (unsigned)strlen(input.text);
    assert(input.insert("../new target", 13) && !strcmp(input.text, "../new target"));
    assert(!input.insert("\n", 1) && !strcmp(input.text, "../new target"));
    assert(!input.insert("\xc0\xaf", 2));
    std::string long_path(1023, 'a');
    assert(input.set(long_path.c_str()) && !input.insert("b", 1));
    assert(!input.set(too_long.c_str()) && !strcmp(input.text, long_path.c_str()));
    puts("property path fields: UTF-8 editing, selection, long paths and rejected paste remain intact PASS");
    desktop_fixture = root + "/desktop";
    seed_desktop_shortcuts();
    std::string browser_link = desktop_fixture + "/浏览器.jlo";
    std::string marker       = root + "/desktop_shortcuts.dat";
    assert(xj380_read_shortcut(browser_link.c_str(), &created) == 0);
    assert(!strcmp(created.path, "/apps/builtin/browser/browser.elf"));
    assert(!strcmp(created.icon, "/system/resources/icon/browser.png"));
    assert(access(marker.c_str(), F_OK) == 0);
    assert(unlink(browser_link.c_str()) == 0);
    seed_desktop_shortcuts();
    assert(access(browser_link.c_str(), F_OK) < 0 && errno == ENOENT);
    assert(unlink(marker.c_str()) == 0);
    write_file(browser_link, "user-owned contents");
    seed_desktop_shortcuts();
    assert(xj380_read_shortcut(browser_link.c_str(), &created) == -EINVAL);
    assert(access(marker.c_str(), F_OK) == 0);
    std::string legacy_link = desktop_fixture + "/xmuon.jlo";
    assert(xj380_create_shortcut(legacy_link.c_str(), "/apps/builtin/browser/browser.elf",
                                 "/system/resources/icon/browser.png") == 0);
    assert(!seed_desktop_shortcuts()); // A conflicting localized name is not overwritten.
    assert(access(legacy_link.c_str(), F_OK) == 0 && xj380_read_shortcut(browser_link.c_str(), &created) == -EINVAL);
    assert(unlink(browser_link.c_str()) == 0);
    g_icon_settings.count = 1;
    strcpy(g_icon_settings.positions[0].name, "xmuon.jlo");
    g_icon_settings.positions[0].slot = 17;
    assert(seed_desktop_shortcuts());
    assert(access(legacy_link.c_str(), F_OK) < 0 && errno == ENOENT);
    assert(xj380_read_shortcut(browser_link.c_str(), &created) == 0);
    assert(!strcmp(g_icon_settings.positions[0].name, "浏览器.jlo") && g_icon_settings.positions[0].slot == 17);
    assert(xj380_create_shortcut(legacy_link.c_str(), "/apps/builtin/browser/browser.elf", "icons/custom.png") == 0);
    assert(!seed_desktop_shortcuts() && access(legacy_link.c_str(), F_OK) == 0);
    puts("browser desktop seed: localized name, safe migration, saved slot and user files preserved PASS");

    std::string game_link = desktop_fixture + "/GTAVC.jlo";
    assert(access(game_link.c_str(), F_OK) < 0 && errno == ENOENT);
    write_file("templates/GTAVC.jlo", R"({"Path":"/apps/gtavc.desktop","Icon":"/system/resources/icon/gtavc.png"})");
    write_file("templates/invalid.jlo", "{}");
    write_file("templates/.hidden.jlo", R"({"Path":"/apps/hidden.desktop"})");
    assert(symlink("GTAVC.jlo", "templates/alias.jlo") == 0);
    assert(!seed_desktop_shortcuts()); // Adding a template alone does not reset an existing desktop.
    assert(access(game_link.c_str(), F_OK) < 0 && errno == ENOENT);
    assert(unlink(marker.c_str()) == 0);
    assert(!seed_desktop_shortcuts());
    assert(access(marker.c_str(), F_OK) == 0);
    assert(xj380_read_shortcut(game_link.c_str(), &created) == 0);
    assert(!strcmp(created.path, "/apps/gtavc.desktop") && !strcmp(created.icon, "/system/resources/icon/gtavc.png"));
    assert(xj380_launch_desktop_entry((char *)game_link.c_str(), nullptr) == 42);
    assert(launch_kind == "visitor" && launch_path == "/apps/system/linux-gui/linux-gui.elf");
    assert(launch_args.size() == 4 && launch_args[1] == "--desktop-file" && launch_args[3] == "/apps/gtavc.desktop");
    for (const char *name : {"invalid.jlo", ".hidden.jlo", "alias.jlo"})
        assert(access((desktop_fixture + "/" + name).c_str(), F_OK) < 0 && errno == ENOENT);
    assert(unlink(game_link.c_str()) == 0 && !seed_desktop_shortcuts());
    assert(access(game_link.c_str(), F_OK) < 0 && errno == ENOENT);
    write_file(game_link, R"({"Path":"/apps/user-choice.desktop"})");
    assert(unlink(marker.c_str()) == 0 && !seed_desktop_shortcuts());
    assert(xj380_read_shortcut(game_link.c_str(), &created) == 0 && !strcmp(created.path, "/apps/user-choice.desktop"));
    puts("optional desktop templates: first login, no overwrite, deletion, and Linux GUI dispatch PASS");

    std::string   link = root + "/links/中文.jlo";
    XShortcutInfo info;
    assert(read_link(link, R"({"Path":"../文 档.txt","Icon":"../icons/custom.png"})", &info) == 0);
    assert(info.path == root + "/文 档.txt" && info.icon == root + "/icons/custom.png");
    char resolved[1024];
    assert(xj380_resolve_shortcut(link.c_str(), resolved, sizeof(resolved)) == 0 && !strcmp(resolved, info.path));
    assert(xj380_resolve_shortcut("links/中文.jlo", resolved, sizeof(resolved)) == 0 && !strcmp(resolved, info.path));
    char small[2];
    assert(xj380_resolve_shortcut(link.c_str(), small, sizeof(small)) == -ENAMETOOLONG);
    assert(xj380_is_shortcut("Calc.JlO") && !xj380_is_shortcut(".jlo") && !xj380_is_shortcut("a.jlo.txt"));
    assert(!xj380_is_shortcut("dir.jlo/file") && !xj380_is_shortcut(nullptr));
    char label[256];
    assert(xj380_shortcut_label("中文.jlo", label, sizeof(label)) == 0 && !strcmp(label, "中文"));
    assert(xj380_shortcut_label("a.jlo.jlo", label, sizeof(label)) == 0 && !strcmp(label, "a.jlo"));
    assert(xj380_shortcut_label("abc.jlo", small, sizeof(small)) == -ENAMETOOLONG);

    assert(read_link(link, R"({"Path":"../\u6587 \u6863.txt","Icon":"../icons/custom.png"})", &info) == 0);
    assert(info.path == root + "/文 档.txt");
    assert(read_link(link, R"({"Path":"../\ud83d\ude80.txt"})", &info) == 0 && info.path == root + "/🚀.txt");
    assert(read_link(link, R"({"Path":"./a/../b//../文 档.txt","Icon":true,"Extra":[1,false]})", &info) == 0);
    assert(info.path == root + "/links/文 档.txt" && !info.icon[0]);
    assert(read_link(link, R"({"Path":"/absolute/file","Icon":"/icons/icon.png"})", &info) == 0);
    assert(!strcmp(info.path, "/absolute/file") && !strcmp(info.icon, "/icons/icon.png"));
    const char *invalid[] = {"{}",
                             "null",
                             "[]",
                             R"({"path":"/wrong-case"})",
                             R"({"Path":""})",
                             R"({"Path":false})",
                             R"({"Path":"a","Path":"b"})",
                             R"({"Path":"a","Icon":"b","Icon":"c"})",
                             R"({"Path":"a\u0000b"})",
                             R"({"Path":"\ud800"})",
                             R"({"Path":"\udc00"})",
                             R"({"Path":"\ud800\u0041"})",
                             R"({"Path":"\u1"})",
                             R"({"Path":"a"} trailing)",
                             "{\"Path\":\"\\"};
    for (const char *text : invalid)
        assert(read_link(link, text, &info) == -EINVAL && !info.path[0]);
    for (unsigned i = 0; i < 8; ++i)
        assert(read_link(link, std::string("{\"Path\":\"\\u").append(i, '1'), &info) == -EINVAL);
    assert(read_link(link, std::string(16385, ' '), &info) == -EFBIG);
    assert(read_link(link, "", &info) == -EFBIG);
    assert(read_link(link, "{\"Path\":\"" + std::string(1024, 'a') + "\"}", &info) == -ENAMETOOLONG);
    assert(read_link(link, "{\"Path\":\"/ok\",\"Icon\":\"" + std::string(1024, 'a') + "\"}", &info) == 0 &&
           !info.icon[0]);
    std::string deep = "{\"Path\":\"/ok\",\"Extra\":" + std::string(80, '[') + "0" + std::string(80, ']') + "}";
    assert(read_link(link, deep, &info) == -EINVAL);
    std::string embedded = "{\"Path\":\"a\"}";
    embedded.push_back('\0');
    embedded += "garbage";
    assert(read_link(link, embedded, &info) == -EINVAL);
    assert(mkfifo("fifo.jlo", 0600) == 0 && xj380_read_shortcut("fifo.jlo", &info) == -EINVAL);

    write_file(link, R"({"Path":"./中文.jlo"})");
    assert(xj380_resolve_shortcut(link.c_str(), resolved, sizeof(resolved)) == -ELOOP);
    write_file(link, R"({"Path":"other.JLO"})");
    write_file("links/other.JLO", R"({"Path":"../links/中文.jlo"})");
    assert(xj380_resolve_shortcut(link.c_str(), resolved, sizeof(resolved)) == -ELOOP);
    for (int i = 0; i < 9; ++i)
        write_file("chain" + std::to_string(i) + ".jlo",
                   "{\"Path\":\"" + (i == 8 ? "文 档.txt" : "chain" + std::to_string(i + 1) + ".jlo") + "\"}");
    assert(xj380_resolve_shortcut("chain0.jlo", resolved, sizeof(resolved)) == -ELOOP);
    assert(xj380_resolve_shortcut("chain1.jlo", resolved, sizeof(resolved)) == 0);
    write_file(link, R"({"Path":"missing","Icon":"../icons/custom.png"})");
    assert(xj380_resolve_shortcut(link.c_str(), resolved, sizeof(resolved)) == -ENOENT);

    assert(xj380_draw_shortcut_icon(1, 10, 20, 16, link.c_str()) == 1);
    assert(decoded_icons == 1 && decoded_path == root + "/icons/custom.png" && written_icons == 1);
    assert(drawn_pixels[0].Red == 20 && drawn_pixels[0].Green == 40 && drawn_pixels[0].Blue == 60);
    assert(drawn_pixels[1].Red == 200 && drawn_pixels[1].Green == 100 && drawn_pixels[1].Blue == 50);
    assert(drawn_pixels[2].Red == 110 && drawn_pixels[2].Green == 70 && drawn_pixels[2].Blue == 55);
    check_arrow_badge(drawn_pixels.data(), 16, 6);
    background_color = {100, 150, 200, 255};
    xj380_draw_shortcut_icon(1, 20, 30, 16, link.c_str());
    assert(decoded_icons == 1 && drawn_pixels[0].Red == 100 && drawn_pixels[2].Red == 150);
    xj380_draw_shortcut_icon(1, 20, 30, 74, link.c_str());
    assert(decoded_icons == 2);
    check_arrow_badge(drawn_pixels.data(), 74, 14);
    assert(!xj380_shortcut_icons_changed() && decoded_icons == 2);
    write_file(link, R"({"Path":"missing","Icon":"../icons/bad-icon.png"})");
    assert(xj380_shortcut_icons_changed() && decoded_icons == 2);
    unsigned before_cached_draw = icon_stat_calls;
    assert(xj380_draw_cached_shortcut_icon(1, 20, 30, 16, link.c_str()) == 1);
    assert(icon_stat_calls == before_cached_draw && decoded_icons == 2 && drawn_pixels[1].Red == 200);
    xj380_draw_shortcut_icon(1, 20, 30, 16, link.c_str());
    assert(decoded_icons == 3 && default_icons == 1);
    check_arrow_badge(drawn_pixels.data(), 16, 6);
    xj380_draw_shortcut_icon(1, 20, 30, 16, link.c_str());
    assert(decoded_icons == 3 && default_icons == 2);
    unsigned previous_writes = written_icons;
    assert(xj380_draw_shortcut_icon(1, 0, 0, 16, "plain.txt") == 0 && written_icons == previous_writes);
    xj380_clear_shortcut_icons();
    for (unsigned size : {1U, 8U, 16U, 74U, 128U})
    {
        std::vector<XCOLORA> bounds(size * size + 2, XCOLORA{20, 40, 60, 255});
        shortcut_overlay_arrow(bounds.data() + 1, size);
        assert(bounds.front().Red == 20 && bounds.back().Red == 20);
    }
    XCOLORA glyph[32 * 32];
    shortcut_make_badge(glyph, 32);
    unsigned transparent = 0, shadow = 0;
    unsigned min_green = 255, max_green = 0;
    for (const XCOLORA &pixel : glyph)
    {
        if (!pixel.Alpha) ++transparent;
        if (pixel.Alpha > 0 && pixel.Alpha < 100) ++shadow;
        if (pixel.Alpha == 255 && pixel.Blue > pixel.Red + 80 && pixel.Blue > pixel.Green + 50)
        {
            if (pixel.Green < min_green) min_green = pixel.Green;
            if (pixel.Green > max_green) max_green = pixel.Green;
        }
    }
    assert(!glyph[0].Alpha && !glyph[31].Alpha && !glyph[31 * 32].Alpha && !glyph[32 * 32 - 1].Alpha);
    assert(transparent > 32 * 32 / 2 && shadow && max_green > min_green + 15);
    puts("curved shortcut arrows: transparent silhouette, gradient, white contour, shadow and size boundaries PASS");
    assert(!xj380_shortcut_icons_changed());
    write_file("icons/otherx.png", "image");
    assert(xj380_update_shortcut(link.c_str(), "/missing/target", "../icons/custom.png", NULL) == 0);
    xj380_draw_shortcut_icon(1, 0, 0, 16, link.c_str());
    struct stat before_edit = {}, after_edit = {};
    assert(stat(link.c_str(), &before_edit) == 0);
    unsigned before_poll = decoded_icons;
    assert(!xj380_shortcut_icons_changed());
    assert(xj380_update_shortcut(link.c_str(), "/missing/target", "../icons/otherx.png", NULL) == 0);
    assert(stat(link.c_str(), &after_edit) == 0 && before_edit.st_size == after_edit.st_size);
    assert(xj380_shortcut_icons_changed() && decoded_icons == before_poll);
    xj380_clear_shortcut_icons();
    puts("property save refresh: unchanged sources stay cached; equal-length replacements are detected without "
         "decoding PASS");
    write_file(link, R"({"Path":"/apps/builtin/calc/calc.elf"})");
    assert(xj380_launch_desktop_entry((char *)link.c_str(), nullptr) == 42);
    assert(launch_kind == "visitor" && launch_path == "/apps/builtin/calc/calc.elf");
    char *arguments[] = {(char *)link.c_str(), (char *)"argument with spaces", nullptr};
    assert(xj380_launch_desktop_entry((char *)link.c_str(), arguments) == 42);
    assert(launch_args.size() == 2 && launch_args[1] == "argument with spaces");
    write_file(link, R"({"Path":"/apps/system/ctrlmenu/ctrlmenu.elf"})");
    assert(xj380_launch_desktop_entry((char *)link.c_str(), nullptr) == 42 && launch_kind == "inherited");
    write_file(link, R"({"Path":"../folder.JLO"})");
    assert(xj380_launch_desktop_entry((char *)link.c_str(), nullptr) == 42 && launch_kind == "inherited");
    assert(launch_path == "/apps/system/fmanager/fmanager.elf" && launch_args.size() == 1 &&
           launch_args[0] == root + "/folder.JLO");
    write_file("test.zip", "archive");
    write_file(link, R"({"Path":"../test.zip"})");
    assert(xj380_launch_desktop_entry((char *)link.c_str(), nullptr) == 42 && launch_kind == "visitor");
    assert(launch_path == "/apps/system/xarchive/xarchive.elf" && launch_args.size() == 2 &&
           launch_args[1] == root + "/test.zip");
    write_file(link, R"({"Path":"../文 档.txt"})");
    assert(xj380_launch_desktop_entry((char *)link.c_str(), nullptr) == 0 && launch_kind == "document");
    assert(launch_path == root + "/文 档.txt");
    assert(xj380_launch_desktop_entry((char *)link.c_str(), arguments) == 0 && launch_kind == "document");
    assert(launch_args.empty());
    denied_read = 1;
    assert(xj380_launch_desktop_entry((char *)link.c_str(), nullptr) == -EACCES);
    write_file(link, "{}");
    assert(xj380_launch_desktop_entry((char *)link.c_str(), nullptr) == -EINVAL);
    printf("shortcut parser, resolution, launch policy and RGBA cache passed (%u malformed/valid inputs)\n",
           parsed_links);
}
