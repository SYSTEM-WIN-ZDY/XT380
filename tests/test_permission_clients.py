"""Execute production SDK consent paths and document refusal handling."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from i18n_test_support import prepare_i18n

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class PermissionClientTests(unittest.TestCase):
    def compile_run(self, tmp, source, output):
        binary = tmp / output
        prepare_i18n(tmp)
        subprocess.run(['g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-pthread', '-include', str(tmp / 'host_i18n.h'), '-I', str(tmp),
                        str(source), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, timeout=30,
                       env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0', 'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_sdk_consent_and_mutation_boundary(self):
        sdk = (ROOT / 'user/xapi/permissions.cpp').read_text()
        fs = (ROOT / 'user/xapi/posix_fs.cpp').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-permission-clients-') as directory:
            tmp = Path(directory)
            (tmp / 'permission_clients_production.inc').write_text(re.sub(r'^#include.*$', '', sdk, flags=re.M))
            opening = function(fs, 'static uint64_t file_open_access(') + '\n'
            opening += function(fs, 'extern "C" int open(').replace('int open(', 'int sdk_open(')
            (tmp / 'permission_open_production.inc').write_text(opening)
            self.compile_run(tmp, ROOT / 'tests/permission_clients_harness.cpp', 'sdk-consent')

    def test_texter_refusal_preserves_document_and_target(self):
        source = (ROOT / 'user/texter/texter.cpp').read_text()
        shell = (ROOT / 'user/shell/shell_editor.cpp').read_text()
        program = r'''
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "file_access.h"
static bool grant;
static int requests;
static int xj380_ensure_file_access(const char *path, unsigned access)
{
    ++requests;
    if (!grant) { errno = EACCES; return -1; }
    if ((access & XFA_READ) && strstr(path, "new.txt")) { errno = ENOENT; return -1; }
    return 0;
}
static const char *txr_tr(const char *key) { return xj380_translate(1, key, nullptr); }
static char storage[4096] = "unsaved edits", *g_text = storage, g_file_path[256] = "/old.txt";
static int g_length = 13, g_capacity = sizeof(storage), g_cursor = 5, g_select_anchor = 2, g_scroll_x = 7, g_scroll_y = 8;
static bool dirty = true, g_need_text_redraw;
static const char *status;
static void set_status(const char *message) { status = message; }
static void mark_dirty(bool value) { dirty = value; }
static bool ensure_capacity(int size) { return size <= (int)sizeof(storage); }
''' + function(source, 'static bool save_to_path(') + '\n' + function(source, 'static bool load_from_path(') + r'''
static char editor_buffer[8192] = "shell draft", current_path[512];
static int editor_cursor = 5;
static const char *shell_tr(const char *key, const char *, const char *en) { return xj380_translate(1, key, en); }
static void print_to_console(const char *) {}
static int xapi_ReadFile(char *path, char *buffer, size_t length, unsigned)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    int result = read(fd, buffer, length);
    close(fd);
    return result;
}
''' + function(shell, 'char *editor_read_file(') + r'''
int main()
{
    char directory[] = "/tmp/xj380-refused-save-XXXXXX";
    assert(mkdtemp(directory));
    char path[256]; snprintf(path, sizeof(path), "%s/document.txt", directory);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, "original", 8) == 8); close(fd);
    assert(!save_to_path(path) && dirty && !strcmp(g_text, "unsaved edits"));
    assert(!load_from_path(path) && dirty && !strcmp(g_file_path, "/old.txt"));
    assert(g_cursor == 5 && g_select_anchor == 2 && g_scroll_x == 7 && g_scroll_y == 8);
    fd = open(path, O_RDONLY); char bytes[32] = {}; assert(read(fd, bytes, 32) == 8); close(fd);
    assert(!strcmp(bytes, "original") && requests == 2 && strstr(status, "kept"));
    grant = true;
    assert(save_to_path(path) && !dirty && !strcmp(g_file_path, path));
    assert(load_from_path(path) && !strcmp(g_text, "unsaved edits"));
    strcpy(current_path, directory);
    grant = false;
    assert(!editor_read_file(path) && !strcmp(editor_buffer, "shell draft") && editor_cursor == 5);
    char new_name[] = "new.txt";
    assert(!editor_read_file(new_name) && !strcmp(editor_buffer, "shell draft"));
    grant = true;
    assert(editor_read_file(new_name) == editor_buffer && !editor_buffer[0] && editor_cursor == 0);
    unlink(path); rmdir(directory);
    puts("Texter and shell preserve refused documents, retry and create new writable documents");
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-texter-permissions-') as directory:
            tmp = Path(directory)
            (tmp / 'file_access.h').write_bytes((ROOT / 'user/xapi/include/file_access.h').read_bytes())
            cpp = tmp / 'texter.cpp'; cpp.write_text(program)
            self.compile_run(tmp, cpp, 'texter-consent')


    def test_installer_checks_before_publishing_a_privileged_worker(self):
        source = (ROOT / 'special/xinstaller.cpp').read_text()
        start = source.index('static uint64_t installer_start_internal(')
        guard = source.index('    if (!permissions_have(', start)
        end = source.index('\n', guard)
        start_guard = source[start:end] + '\n    ++writes; return 0;\n}\n'
        start = source.index('uint64_t do_xapi_InstallerRescue(')
        guard = source.index('        if (!permissions_have(', start)
        end = source.index('\n', guard)
        rescue_guard = source[start:end] + '\n    }\n    (void)disk_id; (void)out; ++writes; return 0;\n}\n'
        # Keep the real public dispatch wrappers: all start variants must reach
        # the check before any allocation, filesystem call or worker publication.
        wrappers = function(source, 'uint64_t do_xapi_InstallerStartEx(')
        wrappers += '\n' + function(source, 'uint64_t do_xapi_InstallerStart(')
        program = r'''
#include <cassert>
#include <cstdint>
#include <cerrno>
#include <cstdio>
#include "permission_types.h"
static unsigned owned, writes;
static bool permissions_have(unsigned required) { return (owned & required) == required; }
static const uint64_t XJ380_INSTALLER_MODE_FRESH = 0, XJ380_INSTALLER_COMPONENT_DEFAULT = 1,
                      XJ380_INSTALLER_RESCUE_REBUILD_BOOT = 1;
''' + start_guard + wrappers + '\n' + rescue_guard + r'''
int main()
{
    for (owned = 0; owned < 128; ++owned)
    {
        unsigned before = writes;
        bool allowed = (owned & 124) == 124;
        assert((int64_t)do_xapi_InstallerStart(0) == (allowed ? 0 : -EACCES));
        assert((int64_t)do_xapi_InstallerStartEx(0, 0) == (allowed ? 0 : -EACCES));
        assert((int64_t)do_xapi_InstallerRescue(1, 0, 1) == (allowed ? 0 : -EACCES));
        assert(writes == before + (allowed ? 3 : 0));
    }
    puts("Installer entry points require Admin capabilities before any privileged work");
}
'''
        # Parameters belong to the real installer worker; the host sink uses
        # only the authorization boundary rather than executing disk writes.
        program = program.replace('    ++writes; return 0;',
                                  '    (void)disk_id; (void)mode; (void)components; (void)language; ++writes; return 0;', 1)
        with tempfile.TemporaryDirectory(prefix='xj380-installer-permissions-') as directory:
            tmp = Path(directory)
            (tmp / 'permission_types.h').write_bytes((ROOT / 'include/user/permission_types.h').read_bytes())
            cpp = tmp / 'installer.cpp'; cpp.write_text(program)
            self.compile_run(tmp, cpp, 'installer-consent')


    def test_alarm_denial_reload_and_failed_save_rollback(self):
        source = (ROOT / 'user/alarmclock/alarmclock.cpp').read_text()
        structs = source[source.index('struct Alarm\n'):source.index('struct UiEvent\n')]
        funcs = '\n'.join(function(source, signature) for signature in [
            'static bool save_alarms()', 'static void load_alarms()', 'static bool prepare_alarm_edit()',
            'static void two_digits(', 'static void format_hhmm(', 'static void save_alarm_form()',
            'static void delete_alarm('])
        program = r'''
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#include "file_access.h"
using UINT8 = uint8_t; using UINT32 = uint32_t;
#define MAX_ALARMS 8
#define ALARM_STORAGE_MAGIC 0x58434c4bU
#define ALARM_STORAGE_VERSION 1U
''' + structs + r'''
static Alarm g_alarms[MAX_ALARMS];
static int g_alarm_count, g_edit_index = -1, g_edit_hour = 9, g_edit_minute = 30;
static UINT8 g_edit_repeat_mask = 127;
static char g_status[160], storage_path[256];
static bool g_storage_loaded, granted, deny_read = true, fail_write;
static void redraw() {}
static const char *tr(const char *key) { return xj380_translate(1, key, nullptr); }
static void status(const char *key) { snprintf(g_status, sizeof(g_status), "%s", tr(key)); }
static void current_user_path(char *path, size_t size) { snprintf(path, size, "%s", storage_path); }
static int xj380_ensure_file_access(const char *, unsigned) { if (granted) return 0; errno = EACCES; return -1; }
static int checked_open(const char *path, int flags, ...)
{
    if (deny_read && !(flags & O_WRONLY)) { errno = EACCES; return -1; }
    if (fail_write && (flags & O_WRONLY)) { errno = EIO; return -1; }
    return ::open(path, flags, 0600);
}
#define open checked_open
''' + funcs + r'''
#undef open
int main()
{
    char directory[] = "/tmp/xj380-alarm-refusal-XXXXXX";
    assert(mkdtemp(directory));
    snprintf(storage_path, sizeof(storage_path), "%s/alarms.dat", directory);
    AlarmStorage original = {ALARM_STORAGE_MAGIC, ALARM_STORAGE_VERSION, 2, {{1, 7, 10, 127}, {1, 8, 20, 0}}};
    int fd = open(storage_path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, &original, sizeof(original)) == sizeof(original)); close(fd);
    load_alarms(); assert(!g_storage_loaded && g_alarm_count == 0);
    save_alarm_form(); assert(!g_storage_loaded && g_alarm_count == 0);
    fd = open(storage_path, O_RDONLY); AlarmStorage disk{};
    assert(read(fd, &disk, sizeof(disk)) == sizeof(disk)); close(fd);
    assert(!memcmp(&disk, &original, sizeof(disk))); // Refusal did not overwrite unread alarms.
    granted = true; deny_read = false;
    save_alarm_form();
    assert(g_storage_loaded && g_alarm_count == 3 && g_alarms[0].hour == 7 && g_alarms[1].hour == 8);
    Alarm saved[MAX_ALARMS]; memcpy(saved, g_alarms, sizeof(saved));
    granted = false; delete_alarm(0);
    assert(g_alarm_count == 3 && !memcmp(saved, g_alarms, sizeof(saved)));
    granted = true; fail_write = true; g_edit_index = 1; delete_alarm(0);
    assert(g_alarm_count == 3 && g_edit_index == 1 && !memcmp(saved, g_alarms, sizeof(saved)));
    save_alarm_form();
    assert(g_alarm_count == 3 && g_edit_index == 1 && !memcmp(saved, g_alarms, sizeof(saved)));
    unlink(storage_path); rmdir(directory);
    puts("Alarm refusal preserves disk data; later grants reload existing alarms; failed saves roll back edits");
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-alarm-permissions-') as directory:
            tmp = Path(directory)
            (tmp / 'file_access.h').write_bytes((ROOT / 'include/user/file_access.h').read_bytes())
            cpp = tmp / 'alarms.cpp'; cpp.write_text(program)
            self.compile_run(tmp, cpp, 'alarm-consent')


    def test_desktop_widget_refusal_does_not_replace_unread_settings(self):
        source = (ROOT / 'user/desktop/desktop.cpp').read_text()
        declarations = source[source.index('enum DesktopWidgetFlags'):source.index('static int g_widget_area_x1')]
        functions = '\n'.join(function(source, marker) for marker in (
            'static void set_default_widget_settings(', 'static bool save_widget_settings(',
            'static bool load_widget_settings(', 'static bool desktop_widgets_visible(',
            'static void handle_widget_command(',
        ))
        program = r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include "file_access.h"
using UINT64 = uint64_t; using UINT32 = uint32_t;
static char storage_path[256];
static bool grant, fail_read, fail_write, g_needs_redraw;
static unsigned requests, writes, notices;
static int xj380_read_language() { return 0; }
static int g_desktop_language = 1;
static void current_widget_settings_path(char *path, size_t size) { snprintf(path, size, "%s", storage_path); }
static void xapi_SendAppMessage(const char *, const char *) { ++notices; }
static int xj380_ensure_file_access(const char *path, uint64_t access)
{
    assert(!strcmp(path, storage_path) && access == (XFA_READ | XFA_WRITE | XFA_CREATE));
    ++requests;
    if (grant) return 0;
    errno = EACCES;
    return -1;
}
static int mock_open(const char *path, int flags, int mode = 0)
{
    if (!grant) { errno = EACCES; return -1; }
    if (flags & O_WRONLY)
    {
        if (fail_write) { errno = EIO; return -1; }
        ++writes;
    }
    return ::open(path, flags, mode);
}
static ssize_t mock_read(int fd, void *data, size_t size)
{
    if (fail_read) { errno = EIO; return -1; }
    return ::read(fd, data, size);
}
#define open mock_open
#define read mock_read
''' + declarations + functions + r'''
#undef open
#undef read
static DesktopWidgetSettings disk()
{
    DesktopWidgetSettings value = {};
    int fd = open(storage_path, O_RDONLY);
    assert(fd >= 0 && read(fd, &value, sizeof(value)) == sizeof(value));
    close(fd);
    return value;
}
int main()
{
    char directory[] = "/tmp/xj380-widget-permissions-XXXXXX";
    assert(mkdtemp(directory));
    snprintf(storage_path, sizeof(storage_path), "%s/widgets.dat", directory);
    DesktopWidgetSettings original = {DESKTOP_WIDGET_MAGIC, DESKTOP_WIDGET_VERSION,
                                     DESKTOP_WIDGET_NOTE, 2, "preserve this note"};
    int fd = open(storage_path, O_CREAT | O_WRONLY | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, &original, sizeof(original)) == sizeof(original));
    close(fd);
    assert(!load_widget_settings());
    auto stored = disk();
    assert(!memcmp(&stored, &original, sizeof(stored)) && !writes && !requests);
    auto displayed = g_widget_settings;
    handle_widget_command(DESKTOP_CMD_NEXT_WIDGET_LAYOUT);
    assert(requests == 1 && !writes && !g_needs_redraw && notices == 1);
    assert(!memcmp(&displayed, &g_widget_settings, sizeof(displayed)));
    grant = true;
    handle_widget_command(DESKTOP_CMD_NEXT_WIDGET_LAYOUT);
    stored = disk();
    assert(requests == 2 && writes == 1 && stored.layout == 0 && g_needs_redraw);
    assert(stored.enabled_flags == DESKTOP_WIDGET_NOTE && !strcmp(stored.note, original.note));
    displayed = g_widget_settings;
    fail_read = true;
    handle_widget_command(DESKTOP_CMD_TOGGLE_WIDGETS);
    assert(requests == 3 && writes == 1 && !memcmp(&displayed, &g_widget_settings, sizeof(displayed)));
    fail_read = false; fail_write = true;
    handle_widget_command(DESKTOP_CMD_TOGGLE_WIDGETS);
    assert(requests == 4 && writes == 1 && !memcmp(&displayed, &g_widget_settings, sizeof(displayed)));
    stored = disk();
    assert(stored.enabled_flags == DESKTOP_WIDGET_NOTE && !strcmp(stored.note, original.note));
    handle_widget_command(DESKTOP_CMD_REFRESH_WIDGETS);
    assert(requests == 4 && writes == 1);
    unlink(storage_path);
    assert(load_widget_settings() && writes == 1);
    assert(access(storage_path, F_OK) == -1); // Defaults remain in memory until an explicit edit.
    rmdir(directory);
    puts("Desktop widget refusal preserves unread data; explicit edits reload after a later grant");
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-widget-permissions-') as directory:
            tmp = Path(directory)
            (tmp / 'file_access.h').write_bytes((ROOT / 'include/user/file_access.h').read_bytes())
            cpp = tmp / 'widgets.cpp'; cpp.write_text(program)
            self.compile_run(tmp, cpp, 'widget-consent')

    def test_xapi_errno_and_global_settings_consent(self):
        source = (ROOT / 'user/xapi/xtuiapi.cpp').read_text()
        wrappers = function(source, 'extern "C" UINT64 xapi_RenameFile(')
        wrappers += '\n' + function(source, 'extern "C" UINT64  xapi_Execve(')
        wrappers += '\n' + function(source, 'extern "C" UINT64 xapi_PowerAction(')
        audio = (ROOT / 'user/xapi/xaudio.cpp').read_text()
        wrappers += '\n' + function(audio, 'extern "C" XAudioResult xapi_AudioSetDeviceSettings(')
        wrappers = wrappers.replace('rename(old_path, new_path)', 'mock_rename(old_path, new_path)')
        wrappers = wrappers.replace('execve(filename, argv, envp)', 'mock_execve(filename, argv, envp)')
        program = r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include "permission_types.h"
using UINT64 = uint64_t; using WSTR = char *;
static const unsigned XPOWER_REBOOT = 1, XPOWER_SHUTDOWN = 2, XAPI_POWER_ACTION = 9;
using XAudioResult = int64_t; using XAudioU64 = uint64_t;
struct XAudioDeviceSettings { unsigned volume; };
static const unsigned XAUDIO_OP_SET_SETTINGS = 20;
static int error, request_result, power_calls, audio_calls;
static XAudioResult call(UINT64 op, UINT64 value)
{ assert(op == XAUDIO_OP_SET_SETTINGS && value); ++audio_calls; return -error; }
static int xapiRequestPermissions(UserPermisson p) { assert(user_permission_mask(p) == XPERM_CS); return request_result; }
static UINT64 enter_syscall(UINT64 nr, UINT64, UINT64, UINT64, UINT64, UINT64, UINT64)
{ assert(nr == XAPI_POWER_ACTION); ++power_calls; return (UINT64)-error; }
static int mock_rename(char *, char *) { if (!error) return 0; errno = error; return -1; }
static int mock_execve(char *, char **, char **) { errno = error; return -1; }
''' + wrappers + r'''
int main()
{
    error = EXDEV; assert((int64_t)xapi_RenameFile(nullptr, nullptr) == -EXDEV);
    error = EACCES; assert((int64_t)xapi_RenameFile(nullptr, nullptr) == -EACCES);
    assert((int64_t)xapi_Execve(nullptr, nullptr, nullptr) == -EACCES);
    error = ENOENT; assert((int64_t)xapi_Execve(nullptr, nullptr, nullptr) == -ENOENT);
    error = 0; assert(xapi_RenameFile(nullptr, nullptr) == 0);
    assert((int64_t)xapi_PowerAction(0) == -EINVAL && power_calls == 0);
    request_result = XPERM_CS;
    assert((int64_t)xapi_PowerAction(XPOWER_REBOOT) == -EACCES && power_calls == 0);
    request_result = 0; error = EIO;
    assert((int64_t)xapi_PowerAction(XPOWER_SHUTDOWN) == -EIO && power_calls == 1);
    error = 0;
    assert(xapi_PowerAction(XPOWER_REBOOT) == 0 && power_calls == 2);
    XAudioDeviceSettings settings{};
    request_result = XPERM_CS;
    assert(xapi_AudioSetDeviceSettings(nullptr) == -EINVAL && audio_calls == 0);
    assert(xapi_AudioSetDeviceSettings(&settings) == -EACCES && audio_calls == 0);
    request_result = 0; error = EIO;
    assert(xapi_AudioSetDeviceSettings(&settings) == -EIO && audio_calls == 1);
    error = 0;
    assert(xapi_AudioSetDeviceSettings(&settings) == 0 && audio_calls == 2);
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-xapi-errors-') as directory:
            tmp = Path(directory); cpp = tmp / 'xapi-errors.cpp'; cpp.write_text(program)
            (tmp / 'permission_types.h').write_bytes((ROOT / 'include/user/permission_types.h').read_bytes())
            self.compile_run(tmp, cpp, 'xapi-errors')


if __name__ == '__main__':
    unittest.main()
