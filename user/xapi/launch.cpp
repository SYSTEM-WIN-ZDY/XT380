#include "./include/xlaunch.h"
#include "./include/xtuiapi.h"
#include "./include/string.h"
#include "./include/xposix/errno.h"
#include "./include/xshortcut.h"
#include "./include/xpermissions.h"
#include <sys/stat.h>
#include <stdlib.h>
#include <unistd.h>

static int64_t launch_shortcut(char *path, char *argv[])
{
    char target[XJ380_SHORTCUT_PATH_MAX];
    int result = xj380_resolve_shortcut(path, target, sizeof(target));
    if (result < 0) return result;
    struct stat info = {};
    if (stat(target, &info) < 0) return -errno;
    if (S_ISDIR(info.st_mode))
    {
        char *args[] = {target, NULL};
        return xj380_launch_desktop_entry((char *)"/apps/system/fmanager/fmanager.elf", args);
    }
    if (xj380_auto_file_access(target, XFA_READ) < 0) return -errno;
    const char *extension = strrchr(target, '.');
    if (extension && (!strcasecmp(extension, ".zip") || !strcasecmp(extension, ".tar")))
    {
        char *args[] = {(char *)"/apps/system/xarchive/xarchive.elf", target, NULL};
        return xj380_launch_desktop_entry(args[0], args);
    }
    char *forwarded[257] = {};
    unsigned count = 0;
    for (; argv && argv[count]; ++count)
    {
        if (count == 256) return -E2BIG;
        forwarded[count] = count == 0 && !strcmp(argv[count], path) ? target : argv[count];
    }
    return xj380_launch_desktop_entry(target, argv ? forwarded : NULL);
}

static const char *linux_application_working_directory(const char *cwd, char *home, size_t capacity)
{
    static const char *application_roots[] = {"/apps/system", "/apps/builtin"};
    home[0] = 0;
    const char *environment_home = getenv("HOME");
    if (environment_home && environment_home[0] == '/' && strlen(environment_home) < capacity)
        strcpy(home, environment_home);
    if (!home[0])
    {
        UserInfo owner = {};
        xapi_GetCurrentUser(&owner);
        if (owner.name[0] && strlen(owner.name) + 7 < capacity)
        {
            strcpy(home, "/users/");
            strcat(home, owner.name);
        }
    }
    if (home[0] == '/')
    {
        for (const char *root : application_roots)
        {
            size_t length = strlen(root);
            if (!strncmp(cwd, root, length) && (cwd[length] == '/' || cwd[length] == '\0'))
            {
                return home;
            }
        }
    }
    return cwd;
}

enum class LinuxLaunch { Application, DesktopFile, Wine };

static int64_t launch_linux_application(char *path, char *argv[], LinuxLaunch launch)
{
    char cwd[4096], absolute[4096];
    if (!getcwd(cwd, sizeof(cwd))) return -errno;
    size_t prefix = path[0] == '/' ? 0 : strlen(cwd);
    size_t length = strlen(path);
    bool separator = prefix && cwd[prefix - 1] != '/';
    if (prefix + separator + length >= sizeof(absolute)) return -ENAMETOOLONG;
    if (prefix) memcpy(absolute, cwd, prefix);
    if (separator) absolute[prefix++] = '/';
    memcpy(absolute + prefix, path, length + 1);
    char service[] = "/apps/system/linux-gui/linux-gui.elf";
    char *mode = const_cast<char *>(launch == LinuxLaunch::DesktopFile ? "--desktop-file" : "--desktop");
    char home[128];
    char *working_directory = const_cast<char *>(linux_application_working_directory(cwd, home, sizeof(home)));
    char *arguments[261] = {service, mode, working_directory};
    unsigned used = 3;
    char wine[] = "/usr/bin/xj380-wine";
    if (launch == LinuxLaunch::Wine)
    {
        // Ordinary images omit Wine. Fail before starting a display server
        // and keep access errors distinct from a missing runtime.
        struct stat info = {};
        if (stat(wine, &info) < 0) return errno == ENOENT || errno == ENOTDIR ? -ENOPKG : -errno;
        if (!S_ISREG(info.st_mode) || !(info.st_mode & 0111)) return -EACCES;
        arguments[used++] = wine;
    }
    arguments[used++] = absolute;
    // Native callers historically use both full argv and argument-only argv.
    // Construct Linux argv[0] once, without parsing a shell command string.
    unsigned first = argv && argv[0] && !strcmp(argv[0], path) ? 1 : 0;
    for (unsigned i = first; argv && argv[i]; ++i)
    {
        if (used == 260) return -E2BIG;
        arguments[used++] = argv[i];
    }
    arguments[used] = NULL;
    return (int64_t)xapi_RunArgs(service, arguments);
}

extern "C" int64_t xj380_launch_desktop_entry(char *path, char *argv[])
{
    if (!path) return -EINVAL;
    if (xj380_is_shortcut(path)) return launch_shortcut(path, argv);
    static const char *components[] = {
        "/apps/system/login/login.elf",
        "/apps/system/desktop/desktop.elf",
        "/apps/system/dock/dock.elf",
        "/apps/system/ctrlmenu/ctrlmenu.elf",
        "/apps/system/launcher/launcher.elf",
        "/apps/system/elfrun/elfrun.elf",
        "/apps/system/fmanager/fmanager.elf",
        "/apps/system/shortcutprops/shortcutprops.elf",
        "/apps/system/taskmgr/taskmgr.elf",
        "/apps/system/netcfg/netcfg.elf",
        "/apps/xingji-pinyin/settings.elf",
    };
    for (const char *component : components)
        if (!strcmp(path, component)) return (int64_t)xapi_SpawnInherited(path, argv);

    const char *extension = strrchr(path, '.');
    if (extension && !strcasecmp(extension, ".desktop"))
        return launch_linux_application(path, argv, LinuxLaunch::DesktopFile);
    if (extension && (!strcasecmp(extension, ".mp3") || !strcasecmp(extension, ".wav")))
    {
        char absolute[XJ380_SHORTCUT_PATH_MAX];
        if (path[0] != '/')
        {
            if (!getcwd(absolute, sizeof(absolute))) return -errno;
            size_t prefix = strlen(absolute);
            if (prefix > 1) ++prefix;
            size_t length = strlen(path);
            if (length >= sizeof(absolute) - prefix) return -ENAMETOOLONG;
            absolute[prefix - 1] = '/';
            memcpy(absolute + prefix, path, length + 1);
            path = absolute;
        }
        char executable[] = "/apps/builtin/audio-player/audio-player.elf";
        char *arguments[] = {executable, path, NULL};
        return (int64_t)xapi_RunArgs(executable, arguments);
    }
    int kind = xj380_probe_executable(path);
    if (kind < 0) return kind;
    if (kind == XLAUNCH_LINUX) return launch_linux_application(path, argv, LinuxLaunch::Application);
    if (kind == XLAUNCH_WINDOWS) return launch_linux_application(path, argv, LinuxLaunch::Wine);
    if (kind == XLAUNCH_NATIVE) return (int64_t)xapi_RunArgs(path, argv);
    if (extension && (!strcasecmp(extension, ".elf") || !strcasecmp(extension, ".epf")))
        return -ENOEXEC;
    xapi_Run(path); // Document association launches also always start a Visitor.
    return 0;
}
