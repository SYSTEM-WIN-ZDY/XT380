// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include "xlaunch_api.inc"
#include "executable.inc"

static std::string launched, policy;
static std::vector<std::string> arguments;
struct UserInfo
{
    char name[64];
    int user_type;
};
static uint64_t record(const char *kind, char *path, char **argv)
{
    launched = path;
    policy = kind;
    arguments.clear();
    for (unsigned i = 0; argv && argv[i]; ++i) arguments.emplace_back(argv[i]);
    return 123;
}
static uint64_t xapi_RunArgs(char *path, char **argv) { return record("visitor", path, argv); }
static uint64_t xapi_SpawnInherited(char *path, char **argv) { return record("inherited", path, argv); }
static void xapi_Run(char *path) { record("document", path, nullptr); }
static void xapi_GetCurrentUser(UserInfo *user) { strcpy(user->name, "alice"); user->user_type = 2; }
static bool xj380_is_shortcut(const char *) { return false; }
static int xj380_resolve_shortcut(const char *, char *, size_t) { return -ENOENT; }
static int xj380_auto_file_access(const char *, unsigned) { return 0; }
enum { XFA_READ = 1, XJ380_SHORTCUT_PATH_MAX = 1024 };
static int runtime_error;
static mode_t runtime_mode = S_IFREG | 0755;
static int launch_stat(const char *path, struct stat *info)
{
    if (strcmp(path, "/usr/bin/xj380-wine")) return stat(path, info);
    if (runtime_error) { errno = runtime_error; return -1; }
    info->st_mode = runtime_mode;
    return 0;
}
#define stat(...) launch_stat(__VA_ARGS__)
#include "launch.inc"
#undef stat

static void test_windows(const char *cwd, int count, char **invalid)
{
    char relative[] = "测试 $(literal) 'a b'.ExE";
    std::string absolute = std::string(cwd) + "/console.exe";
    for (char *file : {relative, absolute.data()})
    {
        assert(xj380_probe_executable(file) == XLAUNCH_WINDOWS);
        char text[] = "文 档", option[] = "--foo", literal[] = "$HOME; '(arg)'", empty[] = "";
        char *args[] = {file, text, option, literal, empty, nullptr};
        std::vector<std::string> expected = {"/apps/system/linux-gui/linux-gui.elf", "--desktop", cwd,
                                            "/usr/bin/xj380-wine",
                                            file[0] == '/' ? file : std::string(cwd) + "/" + file};
        assert(xj380_launch_desktop_entry(file, nullptr) == 123);
        assert(policy == "visitor" && launched == expected[0] && arguments == expected);
        expected.insert(expected.end(), {text, option, literal, empty});
        assert(xj380_launch_desktop_entry(file, args) == 123 && arguments == expected);
        assert(xj380_launch_desktop_entry(file, args + 1) == 123 && arguments == expected);
    }
    policy.clear();
    assert(count > 0);
    for (int i = 0; i < count; ++i)
    {
        assert(xj380_probe_executable(invalid[i]) == -ENOEXEC);
        assert(xj380_launch_desktop_entry(invalid[i], nullptr) == -ENOEXEC);
    }
    assert(xj380_probe_executable("program.exe.txt") == XLAUNCH_DOCUMENT);
    assert(xj380_probe_executable("program.dll") == XLAUNCH_DOCUMENT);
    assert(xj380_probe_executable("pe-interpreter") == -ENOEXEC);
    char extra[] = "arg";
    std::vector<char *> many(256, extra);
    many.push_back(nullptr);
    assert(xj380_launch_desktop_entry(relative, many.data()) == -E2BIG);
    for (int error : {ENOENT, ENOTDIR, EACCES, EIO})
    {
        runtime_error = error;
        int expected = error == ENOENT || error == ENOTDIR ? -ENOPKG : -error;
        assert(xj380_launch_desktop_entry(relative, nullptr) == expected);
    }
    runtime_error = 0;
    for (auto mode : {S_IFDIR | 0755, S_IFREG | 0644})
    {
        runtime_mode = mode;
        assert(xj380_launch_desktop_entry(relative, nullptr) == -EACCES);
    }
    assert(policy.empty()); // No fallback through native, document or inherited launch.
}

int main(int argc, char **argv)
{
    assert(argc > 2 && chdir(argv[1]) == 0);
    test_windows(argv[1], argc - 2, argv + 2);
    char home[128];
    setenv("HOME", "/users/alice", 1);
    assert(!strcmp(linux_application_working_directory("/apps/system", home, sizeof(home)), "/users/alice"));
    assert(!strcmp(linux_application_working_directory("/apps/system/desktop", home, sizeof(home)), "/users/alice"));
    assert(!strcmp(linux_application_working_directory("/apps/builtin/launcher", home, sizeof(home)), "/users/alice"));
    assert(!strcmp(linux_application_working_directory("/apps/systematic", home, sizeof(home)), "/apps/systematic"));
    assert(!strcmp(linux_application_working_directory("/users/alice/project", home, sizeof(home)),
                   "/users/alice/project"));
    unsetenv("HOME");
    assert(!strcmp(linux_application_working_directory("/apps/system/desktop", home, sizeof(home)), "/users/alice"));
    setenv("HOME", "relative-home", 1);
    assert(!strcmp(linux_application_working_directory("/apps/system/desktop", home, sizeof(home)),
                   "/users/alice"));
    for (const char *file : {"native", "legacy", "stripped", "jump", "native-renamed.bin"})
    {
        assert(xj380_probe_executable(file) == XLAUNCH_NATIVE);
        char argument[] = "native argument";
        char *args[] = {argument, nullptr};
        assert(xj380_launch_desktop_entry(const_cast<char *>(file), args) == 123);
        assert(policy == "visitor" && launched == file && arguments.size() == 1 && arguments[0] == argument);
    }
    for (const char *file : {"linux", "linux.elf", "linux-static", "script", "env-script"})
    {
        assert(xj380_probe_executable(file) == XLAUNCH_LINUX);
        char *args[] = {const_cast<char *>(file), const_cast<char *>("文 档"), const_cast<char *>("$(literal)"), nullptr};
        assert(xj380_launch_desktop_entry(args[0], args) == 123);
        assert(policy == "visitor" && launched == "/apps/system/linux-gui/linux-gui.elf");
        assert(arguments.size() == 6 && arguments[0] == launched && arguments[1] == "--desktop");
        assert(arguments[2] == argv[1] && arguments[3] == std::string(argv[1]) + "/" + file);
        assert(arguments[4] == "文 档" && arguments[5] == "$(literal)");
        assert(xj380_launch_desktop_entry(args[0], args + 1) == 123 && arguments.size() == 6);
        assert(xj380_launch_desktop_entry(args[0], nullptr) == 123 && arguments.size() == 4);
    }
    for (const char *file : {"document", "empty", "fifo", "."})
        assert(xj380_probe_executable(file) == XLAUNCH_DOCUMENT);
    assert(xj380_launch_desktop_entry(const_cast<char *>("document"), nullptr) == 0 && policy == "document");
    char relative_audio[] = "music.MP3";
    std::string absolute_audio = std::string(argv[1]) + "/sound.WAV";
    for (char *path : {relative_audio, absolute_audio.data()})
    {
        assert(xj380_launch_desktop_entry(path, nullptr) == 123);
        assert(policy == "visitor" && launched == "/apps/builtin/audio-player/audio-player.elf");
        assert(arguments.size() == 2 && arguments[0] == launched);
        assert(arguments[1] == (path[0] == '/' ? path : std::string(argv[1]) + "/" + path));
    }
    assert(xj380_probe_executable("missing") == -ENOENT);
    assert(xj380_probe_executable("loop") == -ELOOP);
    assert(xj380_probe_executable("truncated") == -ENOEXEC);
    assert(xj380_probe_executable("shared.so") == -ENOEXEC);
    assert(xj380_probe_executable("bad-interpreter") == -ENOEXEC);
    assert(xj380_probe_executable("bad-arch") == -ENOEXEC);
    assert(xj380_launch_desktop_entry(const_cast<char *>("truncated"), nullptr) == -ENOEXEC);
    assert(xj380_launch_desktop_entry(const_cast<char *>("/apps/system/fmanager/fmanager.elf"), nullptr) == 123);
    assert(policy == "inherited");
    puts("Executable content detection, script identity, native policy and Linux/Wine argv/cwd PASS");
}
