"""Exercise real settings readers without implicit consent or file mutation."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from i18n_test_support import prepare_i18n

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class SettingsReadTests(unittest.TestCase):
    def test_readers_are_read_only_and_changes_still_require_consent(self):
        control = (ROOT / 'user/ctrlmenu/cm_graph.cpp').read_text()
        desktop = (ROOT / 'user/desktop/desktop.cpp').read_text()
        actions = (ROOT / 'user/ctrlmenu/cm_settings.cpp').read_text()
        appearance = (ROOT / 'user/ctrlmenu/cm_appearance.h').read_text()
        dock = (ROOT / 'user/dock/dock.cpp').read_text()
        language = (ROOT / 'user/include/xj380_i18n.h').read_text()
        declarations = control[control.index('enum CmJsonSettingType'):control.index('static void make_settings_path(')]
        declarations += dock[dock.index('struct DockSettings'):dock.index('static DockSettings g_settings')]
        helpers = function(language, 'static inline int xj380_normalize_language(') + '\n'
        for marker in [
            'static void make_settings_path(', 'static int cm_json_find_setting(',
            'static void cm_json_set_default(', 'static int cm_json_add_setting(',
            'static char *cm_read_file(', 'static bool cm_json_load()',
            'static void cm_json_escape_string(', 'static bool cm_json_append(',
            'static bool cm_json_save()\n{', 'static bool cm_prepare_settings_write(',
            'static void cm_settings_save_failed(', 'static int cm_json_ensure_setting(',
            'bool read_settings_dynamic_value(', 'static double cm_json_get_number(',
            'static bool cm_json_set_number(',
            'bool read_settings_bool(', 'int read_settings_dock_alpha(', 'bool change_settings_bool(',
            'bool change_settings_number(',
            'void change_settings_language(',
            'void change_clock_offset_minutes(', 'void change_clock_hour_offset(',
        ]:
            helpers += function(control, marker) + '\n'
        for marker in ['static void cm_set_wheel_reverse(', 'static int cm_clamp_device_number(',
                       'static void cm_apply_device_settings(']:
            helpers += function(actions, marker) + '\n'
        for marker in [
            'static void copy_cstr(', 'static void set_default_desktop_settings(',
            'static char *read_desktop_settings_file(', 'static bool load_legacy_desktop_settings(',
            'static void load_desktop_settings(DesktopSettings *settings)\n{',
        ]:
            helpers += function(desktop, marker) + '\n'
        for marker in ['static uint8_t read_dock_alpha(', 'static bool read_dock_settings(']:
            helpers += function(dock, marker) + '\n'
        for marker in ['static bool cm_dock_alpha_setting(', 'static void cm_apply_dock_alpha(']:
            helpers += function(appearance, marker) + '\n'
        program = r'''
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <fcntl.h>
#include <sys/stat.h>
#include "include/user/dock_settings.h"
#include "include/user/file_access.h"
#include "include/user/permission_types.h"
#include "include/user/settings.h"
#include "include/xapi_json.h"
#include "OpenXJ380/lib/xapi_json_impl.inc"
using UINT64 = uint64_t;
using INT64 = int64_t;
using DesktopSettings = SettingsDataFileFormat;
struct UserInfo { char name[64]; };
struct CmSettingItem { const char *fields[5]; char input_buffer[256]; bool input_reset; };
static std::map<std::string, std::string> files;
struct Reader { std::string path; size_t position; };
static std::map<int, Reader> descriptors;
static int next_fd = 3, consent_requests, writes, deletions;
static int clock_updates, device_updates, redraws, notices;
static bool grant_write, legacy_authorized = true, deny_json;
static const char *json_path = "/users/test/settings.json";
static const char *legacy_path = "/users/test/settings.dat";
static const char *DEFAULT_DESKTOP_BACKGROUND = "/system/resources/image/background2.png";
static void xapi_GetCurrentUser(UserInfo *user) { strcpy(user->name, "test"); }
static void int_to_string(int value, char *out, int size) { snprintf(out, size, "%d", value); }
static int64_t xapi_QueryFileAccess(const char *path, uint64_t access)
{
    assert(access == XFA_READ && !strcmp(path, legacy_path));
    return !legacy_authorized ? XPERM_NV : files.count(path) ? 0 : -ENOENT;
}
static int xj380_ensure_file_access(const char *path, uint64_t access)
{
    assert(!strcmp(path, json_path) && (access & XFA_WRITE));
    ++consent_requests;
    if (grant_write) return 0;
    errno = EACCES;
    return -1;
}
static int mock_open(const char *path, int flags, int = 0)
{
    if ((flags & O_ACCMODE) != O_RDONLY)
    {
        assert(grant_write);
        ++writes;
        if (flags & O_TRUNC) files[path].clear();
    }
    else if (deny_json && !strcmp(path, json_path)) { errno = EACCES; return -1; }
    if (!files.count(path)) { errno = ENOENT; return -1; }
    int fd = next_fd++;
    descriptors[fd] = {path, 0};
    return fd;
}
static ssize_t mock_read(int fd, void *buffer, size_t size)
{
    auto &reader = descriptors.at(fd);
    const auto &data = files.at(reader.path);
    size = std::min(size, data.size() - reader.position);
    memcpy(buffer, data.data() + reader.position, size);
    reader.position += size;
    return (ssize_t)size;
}
static ssize_t mock_write(int fd, const void *buffer, size_t size)
{
    assert(grant_write);
    auto &writer = descriptors.at(fd);
    files[writer.path].append((const char *)buffer, size);
    return (ssize_t)size;
}
static int mock_close(int fd) { descriptors.erase(fd); return 0; }
static int mock_fsync(int) { return 0; }
static int mock_fstat(int fd, struct stat *info)
{
    *info = {};
    info->st_size = files.at(descriptors.at(fd).path).size();
    return 0;
}
[[maybe_unused]] static UINT64 xapi_DeleteFile(const char *)
{ ++deletions; return 0; }
static void xapi_SendAppMessage(const char *, const char *) { ++notices; }
static const char *cm_text(const char *text) { return text; }
static const unsigned CM_CONTENT = 8;
static void ctrlmenu_invalidate(unsigned damage) { assert(damage == CM_CONTENT); ++redraws; }
static void xapi_FlushTime() { ++clock_updates; }
static int read_settings_language() { return 1; }
static void draw_background_body() { ++redraws; }
static int g_ctrlmenu_language = 1;
static void draw_background() { ++redraws; }
static const unsigned SXAH_SET_MOUSE_WHEEL_REVERSE = 1, SXAH_SET_INPUT_SETTINGS = 2;
static uint64_t enter_syscall(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{ ++device_updates; return 0; }
static const char *cm_device_input_value(const char *) { return "100"; }
#define open mock_open
#define read mock_read
#define write mock_write
#define close mock_close
#define fsync mock_fsync
#define fstat mock_fstat
''' + declarations + helpers + r'''
static void reset()
{
    files.clear(); descriptors.clear();
    consent_requests = writes = deletions = 0;
    clock_updates = device_updates = redraws = notices = 0;
    grant_write = deny_json = false;
    legacy_authorized = true;
    g_json_settings_loaded = false;
    g_json_setting_count = 0;
}
static void unchanged(const std::map<std::string, std::string> &before)
{
    assert(files == before && consent_requests == 0 && writes == 0 && deletions == 0 && descriptors.empty());
}
int main()
{
    reset();
    files[json_path] = "{\"language\":1,\"timezone\":6,\"custom\":\"keep\",\"show_hardware_usage\":false}";
    auto before = files;
    assert(cm_json_get_number("language", 0) == 1);
    char value[64];
    assert(read_settings_dynamic_value("keyboard_repeat_rate", value, sizeof(value)) && !strcmp(value, "40"));
    DesktopSettings settings;
    load_desktop_settings(&settings);
    assert(settings.Language == 1 && settings.ClockHourOffset == 6);
    DockSettings dock = default_dock_settings;
    for (unsigned i = 0; i < 10; ++i)
        assert(read_dock_settings(dock) && !dock.show_hardware_usage);
    assert(dock.taskbar_alpha == XJ380_DOCK_ALPHA_DEFAULT && dock.shortcut_bar_alpha == XJ380_DOCK_ALPHA_DEFAULT);
    assert(read_settings_dock_alpha(XJ380_TASKBAR_ALPHA_KEY) == XJ380_DOCK_ALPHA_DEFAULT);
    unchanged(before);
    assert(!cm_json_set_number("timezone", 7));
    assert(consent_requests == 1 && files == before && cm_json_get_number("timezone", 8) == 6);
    grant_write = true;
    assert(cm_json_set_number("timezone", 7) && writes == 1 && cm_json_get_number("timezone", 8) == 7);
    assert(files[json_path].find("\"custom\":\"keep\"") != std::string::npos);
    assert(files[json_path].find("\"timezone\":7") != std::string::npos);

    // A rejected language edit must not publish a new native display snapshot.
    grant_write = false;
    before = files;
    change_settings_language(6);
    assert(files == before && clock_updates == 0 && g_ctrlmenu_language == 1);
    grant_write = true;
    change_settings_language(6);
    assert(clock_updates == 1 && g_ctrlmenu_language == 6);
    assert(cm_json_get_number("language", 0) == 6);

    reset();
    files[json_path] = "{\"taskbar_alpha\":0,\"shortcut_bar_alpha\":255,\"show_hardware_usage\":false}";
    before = files;
    assert(read_settings_dock_alpha(XJ380_TASKBAR_ALPHA_KEY) == 0);
    assert(read_settings_dock_alpha(XJ380_SHORTCUT_BAR_ALPHA_KEY) == 255);
    assert(read_dock_settings(dock) && dock.taskbar_alpha == 0 && dock.shortcut_bar_alpha == 255);
    unchanged(before);
    CmSettingItem alpha_row = {{nullptr, "@taskbar_alpha"}, "", false};
    for (const char *text : {"", "-1", "256", "1.5", "80x", "4444444444444444444444444"})
    {
        int previous_notices = notices;
        strcpy(alpha_row.input_buffer, text);
        cm_apply_dock_alpha(&alpha_row);
        assert(notices == previous_notices + 1 && !alpha_row.input_reset);
        unchanged(before);
    }
    strcpy(alpha_row.input_buffer, "73");
    cm_apply_dock_alpha(&alpha_row);
    assert(alpha_row.input_reset && !strcmp(alpha_row.input_buffer, "0"));
    assert(consent_requests == 1 && !writes && files == before);
    grant_write = true;
    strcpy(alpha_row.input_buffer, "073");
    cm_apply_dock_alpha(&alpha_row);
    assert(!strcmp(alpha_row.input_buffer, "73") && writes == 1);
    assert(read_settings_dock_alpha(XJ380_TASKBAR_ALPHA_KEY) == 73);
    assert(read_dock_settings(dock) && dock.taskbar_alpha == 73 && dock.shortcut_bar_alpha == 255);

    reset();
    files[json_path] = "{\"taskbar_alpha\":256,\"shortcut_bar_alpha\":0.5}";
    before = files;
    assert(read_settings_dock_alpha(XJ380_TASKBAR_ALPHA_KEY) == XJ380_DOCK_ALPHA_DEFAULT);
    assert(read_settings_dock_alpha(XJ380_SHORTCUT_BAR_ALPHA_KEY) == XJ380_DOCK_ALPHA_DEFAULT);
    assert(read_dock_settings(dock) && dock.taskbar_alpha == XJ380_DOCK_ALPHA_DEFAULT &&
           dock.shortcut_bar_alpha == XJ380_DOCK_ALPHA_DEFAULT);
    unchanged(before);
    files[json_path] = "{\"taskbar_alpha\":\"0\",\"shortcut_bar_alpha\":true}";
    before = files;
    g_json_settings_loaded = false;
    assert(read_settings_dock_alpha(XJ380_TASKBAR_ALPHA_KEY) == XJ380_DOCK_ALPHA_DEFAULT);
    assert(read_settings_dock_alpha(XJ380_SHORTCUT_BAR_ALPHA_KEY) == XJ380_DOCK_ALPHA_DEFAULT);
    assert(read_dock_settings(dock) && dock.taskbar_alpha == XJ380_DOCK_ALPHA_DEFAULT &&
           dock.shortcut_bar_alpha == XJ380_DOCK_ALPHA_DEFAULT);
    unchanged(before);

    // Refusing a composite action asks once, leaves the document untouched,
    // and never reaches the CS-protected runtime update after the failed save.
    reset();
    files[json_path] = "{\"timezone\":6,\"timezone_minutes\":360,\"wheel_reverse\":false}";
    before = files;
    change_clock_offset_minutes(30);
    assert(consent_requests == 1 && files == before && !clock_updates && !redraws);
    change_clock_hour_offset(1);
    assert(consent_requests == 2 && files == before && !clock_updates && !redraws);
    cm_set_wheel_reverse(true);
    assert(consent_requests == 3 && files == before && !device_updates);
    cm_apply_device_settings();
    assert(consent_requests == 4 && files == before && !device_updates);
    assert(!writes && descriptors.empty());
    grant_write = true;
    change_clock_offset_minutes(30);
    assert(clock_updates == 1 && cm_json_get_number("timezone_minutes", 0) == 390);
    cm_set_wheel_reverse(true);
    assert(device_updates == 1 && read_settings_bool("wheel_reverse", false));
    cm_apply_device_settings();
    assert(device_updates == 2);

    reset();
    SettingsDataFileFormat legacy = {};
    strcpy(legacy.BackgroundFilePath, "/legacy-wallpaper.png");
    legacy.ClockHourOffset = 5; legacy.Language = 1;
    files[legacy_path] = std::string((const char *)&legacy, sizeof(legacy));
    before = files;
    assert(cm_json_get_number("timezone", 8) == 5);
    load_desktop_settings(&settings);
    assert(settings.ClockHourOffset == 5 && settings.Language == 1);
    assert(!strcmp(settings.BackgroundFilePath, "/legacy-wallpaper.png"));
    unchanged(before);

    reset();
    legacy_authorized = false;
    files[legacy_path] = std::string((const char *)&legacy, sizeof(legacy));
    before = files;
    assert(cm_json_get_number("timezone", 8) == 8);
    load_desktop_settings(&settings);
    assert(settings.ClockHourOffset == 8);
    unchanged(before);

    reset();
    files[json_path] = "{\"language\":1,\"timezone\":6}";
    files[legacy_path] = std::string((const char *)&legacy, sizeof(legacy));
    before = files;
    load_desktop_settings(&settings); // Valid JSON never deletes a stale legacy file.
    assert(settings.ClockHourOffset == 6 && settings.Language == 1);
    assert(cm_json_get_number("timezone", 8) == 6); // JSON wins over the fallback.
    unchanged(before);

    reset();
    files[json_path] = "{\"timezone\":6}";
    deny_json = true;
    before = files;
    assert(!read_settings_dynamic_value("timezone", value, sizeof(value)));
    assert(!g_json_settings_loaded);
    unchanged(before);
    deny_json = false;
    assert(cm_json_get_number("timezone", 8) == 6);
    unchanged(before);
    puts("Settings display, defaults and legacy fallback never request consent or mutate files; edits still authorize");
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-settings-read-') as directory:
            prepare_i18n(directory)
            source = Path(directory) / 'settings.cpp'
            binary = Path(directory) / 'settings'
            source.write_text(program)
            subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-pie', '-no-pie',
                            '-include', str(Path(directory) / 'host_i18n.h'), '-I', str(ROOT),
                            str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0', 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
