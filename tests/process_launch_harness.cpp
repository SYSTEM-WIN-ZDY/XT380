#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <sys/stat.h>
#include <unistd.h>
#include "xlaunch.h"
#include "../user/xapi/include/xshortcut.h"

extern "C" int xj380_is_shortcut(const char *path)
{
    size_t length = strlen(path);
    return length > 4 && !strcasecmp(path + length - 4, ".jlo");
}
extern "C" int xj380_resolve_shortcut(const char *, char *, size_t) { return -ENOENT; }
struct UserInfo { char name[64]; };
static void xapi_GetCurrentUser(UserInfo *) {}
extern "C" int xj380_probe_executable(const char *path)
{
    return !strncmp(path, "/apps/", 6) ? XLAUNCH_NATIVE : XLAUNCH_DOCUMENT;
}
enum { XFA_READ = 1 };
static int xj380_auto_file_access(const char *, uint64_t) { return 0; }

static int ordinary_calls, inherited_calls, document_calls;
static uint64_t result = 41;
static char **last_argv;
static uint64_t xapi_SpawnInherited(char *, char **argv)
{ ++inherited_calls; last_argv = argv; return result; }
static uint64_t xapi_RunArgs(char *, char **argv)
{ ++ordinary_calls; last_argv = argv; return result; }
static void xapi_Run(char *) { ++document_calls; }
#include "production.inc"

int main()
{
    char *args[] = {(char *)"settings-panel", nullptr};
    for (const char *path : {"/apps/system/ctrlmenu/ctrlmenu.elf", "/apps/system/desktop/desktop.elf",
                            "/apps/system/dock/dock.elf", "/apps/system/login/login.elf",
                            "/apps/system/launcher/launcher.elf", "/apps/system/elfrun/elfrun.elf",
                            "/apps/system/fmanager/fmanager.elf", "/apps/system/taskmgr/taskmgr.elf",
                            "/apps/system/shortcutprops/shortcutprops.elf",
                            "/apps/system/netcfg/netcfg.elf", "/apps/xingji-pinyin/settings.elf"})
    {
        int before = inherited_calls;
        assert(xj380_launch_desktop_entry((char *)path, args) == 41);
        assert(inherited_calls == before + 1 && last_argv == args);
        assert(!ordinary_calls && !document_calls);
    }
    int inherited = inherited_calls;
    for (const char *path : {"/apps/system/calendar/calendar.elf", "/apps/system/shell/shell.elf",
                            "/apps/system/xjver/xjver.elf", "/apps/system/snippingtool/snippingtool.elf",
                            "/apps/system/xarchive/xarchive.elf", "/apps/builtin/calc/calc.elf",
                            "/apps/system/another/another.elf", "/apps/custom/custom.epf",
                            "/apps/system/ctrlmenu/ctrlmenu.elf.extra.elf"})
    {
        int before = ordinary_calls;
        assert(xj380_launch_desktop_entry((char *)path, nullptr) == 41);
        assert(ordinary_calls == before + 1 && !last_argv);
        assert(inherited_calls == inherited && !document_calls);
    }
    assert(xj380_launch_desktop_entry((char *)"/users/user/document.txt", nullptr) == 0);
    assert(document_calls == 1 && inherited_calls == inherited);
    result = (uint64_t)-ENOENT;
    assert(xj380_launch_desktop_entry((char *)"/apps/custom/tool.elf", args) == -ENOENT);
    assert(xj380_launch_desktop_entry(nullptr, args) == -EINVAL);
    puts("core components inherit; calendar, terminal and functional apps use Visitor launch");
}
