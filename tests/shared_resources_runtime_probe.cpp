// Disposable QEMU image only: install this ELF as login and elfrun. Seed a
// Custom/empty account "resource-none", password "test". After WAIT_CUSTOM,
// press Win+R so the kernel launches the same probe under that login's empty set.
// Seed its settings.json with language=1 and mouse_double_click=400, plus
// /users/foreign/settings.json and /etc/os-release; use the normal login migration.
#include <x3api.h>
#include "../user/include/xj380_i18n.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>

static unsigned failures;

static unsigned mask()
{
    UserPermisson permissions = {};
    return xapi_GetCurrentPermissions(&permissions) == 0 ? user_permission_mask(permissions) : 255;
}

static void check(const char *label, bool ok)
{
    char line[256];
    snprintf(line, sizeof(line), "SHARED_RESOURCE %s %s mask=%u\n", ok ? "PASS" : "FAIL", label, mask());
    xapi_OutputSerial(line);
    if (!ok) ++failures;
}

static INT64 raw_open(const char *path, int flags)
{
    return (INT64)enter_syscall(SYS_OPEN, (UINT64)path, flags, 0600, 0, 0, 0);
}

static void verify(unsigned expected)
{
    check("baseline", mask() == expected);
    static const char *assets[] = {
        "/system/resources/icon/terminal.png", "/system/resources/icon/folder.png",
        "/system/resources/icon/calc.png", "/system/resources/icon/picviewer.png",
        "/system/resources/icon/texter.png", "/system/resources/icon/xphoton.png",
        "/system/resources/icon/xjver.png", "/system/resources/xj380.png",
        "/system/resources/image/background2.png", "/system/resources/image/fm_bg.png",
        "/system/resources/theme/skyglass/top.png", "/system/resources/foxland/peek.png",
        "/system/resources/font/XJ380F.ttf", "/system/resources/ctrlmenu.settings",
    };
    for (const char *path : assets)
    {
        check(path, xapi_QueryFileAccess(path, XFA_READ | XFA_STAT) == 0 &&
                    xapi_RequestFileAccess(path, XFA_READ) == 0);
        int fd = open(path, O_RDONLY);
        char byte;
        check("SDK-resource-read", fd >= 0 && read(fd, &byte, 1) == 1);
        if (fd >= 0) close(fd);
    }
    const char *resource = assets[0];
    struct stat info = {};
    check("resource-stat", stat(resource, &info) == 0 && info.st_size > 0);
    DIR *directory = opendir("/system/resources");
    check("resource-list", directory && readdir(directory));
    if (directory) closedir(directory);
    check("normalized-path", xapi_QueryFileAccess("/system/resources/icon/../icon/terminal.png", XFA_READ) == 0);
    check("missing-resource-is-ENOENT", xapi_QueryFileAccess("/system/resources/shared-probe-missing",
                                                           XFA_READ) == -ENOENT);
    check("write-still-needs-NV", xapi_QueryFileAccess(resource, XFA_WRITE) == XPERM_NV);
    check("read-write-still-needs-NV", xapi_QueryFileAccess(resource, XFA_READ | XFA_WRITE) == XPERM_NV);
    check("delete-still-needs-NV", xapi_QueryFileAccess(resource, XFA_REMOVE) == XPERM_NV);
    check("creation-still-needs-NV", xapi_QueryFileAccess("/system/resources/shared-probe-new",
                                                        XFA_WRITE | XFA_CREATE) == XPERM_NV);
    INT64 fd = raw_open(resource, O_RDWR);
    check("raw-write-denied", fd == -EACCES);
    if (fd >= 0) close((int)fd);
    fd = raw_open("/system/activept.cfk", O_RDONLY);
    check("system-read-still-denied", fd == -EACCES);
    if (fd >= 0) close((int)fd);
    check("parent-list-still-needs-SV", xapi_QueryFileAccess("/system", XFA_LIST) == XPERM_SV);
    check("dotdot-still-needs-SR", xapi_QueryFileAccess("/system/resources/../activept.cfk", XFA_READ) == XPERM_SR);
    check("ordinary-external-still-needs-NV", xapi_QueryFileAccess("/config/README.md", XFA_READ) == XPERM_NV);
    const char *config = "/etc/os-release";
    check("etc-read-query", xapi_QueryFileAccess(config, XFA_READ | XFA_STAT) == 0);
    check("etc-request-without-consent", xapi_RequestFileAccess(config, XFA_READ) == 0);
    int etc_fd = open(config, O_RDONLY);
    char byte;
    check("etc-SDK-read", etc_fd >= 0 && read(etc_fd, &byte, 1) == 1);
    if (etc_fd >= 0) close(etc_fd);
    directory = opendir("/etc");
    check("etc-directory-list", directory && readdir(directory));
    if (directory) closedir(directory);
    check("etc-write-still-needs-NV", xapi_QueryFileAccess(config, XFA_WRITE) == XPERM_NV);
    check("etc-delete-still-needs-NV", xapi_QueryFileAccess(config, XFA_REMOVE) == XPERM_NV);
    fd = raw_open(config, O_RDWR);
    check("etc-raw-write-denied", fd == -EACCES);
    if (fd >= 0) close((int)fd);
    UserInfo owner = {};
    xapi_GetCurrentUser(&owner);
    char path[192];
    snprintf(path, sizeof(path), "/users/%s/settings.json", owner.name);
    check("own-settings-read-query", xapi_QueryFileAccess(path, XFA_READ | XFA_STAT) == 0);
    check("own-settings-request-without-consent", xapi_RequestFileAccess(path, XFA_READ) == 0);
    check("own-language-read", xj380_read_language() == 1);
    check("own-number-setting-read", xj380_read_setting_number("mouse_double_click", 500) == 400);
    check("own-settings-write-needs-CS", xapi_QueryFileAccess(path, XFA_READ | XFA_WRITE) == XPERM_CS);
    check("own-settings-delete-needs-CS", xapi_QueryFileAccess(path, XFA_REMOVE) == XPERM_CS);
    fd = raw_open(path, O_RDWR);
    check("own-settings-raw-write-denied", fd == -EACCES);
    if (fd >= 0) close((int)fd);
    check("other-user-settings-stay-private",
          xapi_QueryFileAccess("/users/foreign/settings.json", XFA_READ) == -EACCES);
    check("reads-did-not-grant-permissions", mask() == expected);
}

extern "C" int main(int argc, char **, char **)
{
    UserInfo owner = {};
    xapi_GetCurrentUser(&owner);
    if (argc > 1)
    {
        verify(96);
        return failures ? 1 : 0;
    }
    if (!strcmp(owner.name, "resource-none"))
    {
        check("kernel-follows-empty-custom-login", owner.user_type == XUT_Custom && mask() == 0);
        verify(0);
        char line[96];
        snprintf(line, sizeof(line), "SHARED_RESOURCE COMPLETE failures=%u\n", failures);
        xapi_OutputSerial(line);
        return failures ? 1 : 0;
    }
    check("login-empty-custom", xapi_UserLogin((char *)"resource-none", (char *)"test") == 0);
    char *args[] = {(char *)"shared-resource-probe", (char *)"--visitor", NULL};
    INT64 pid = (INT64)xapi_RunArgs((char *)"/apps/system/login/login.elf", args);
    int status = -1;
    check("Visitor-child-completed", pid > 0 && waitpid((int)pid, &status, 0) == pid && status == 0);
    const char *apps[] = {"/apps/builtin/browser/browser.elf", "/apps/builtin/calc/calc.elf",
                          "/apps/builtin/picturer/picturer.elf", "/apps/system/fmanager/fmanager.elf"};
    for (const char *app : apps)
        check(app, (INT64)xapi_RunArgs((char *)app, NULL) > 0);
    char *settings_args[] = {(char *)"shortdock-open-settings", NULL};
    check("Control-Center-read-only-settings-page",
          (INT64)xapi_RunArgs((char *)"/apps/system/ctrlmenu/ctrlmenu.elf", settings_args) > 0);
    char line[96];
    snprintf(line, sizeof(line), "SHARED_RESOURCE WAIT_CUSTOM failures=%u\n", failures);
    xapi_OutputSerial(line);
    return failures ? 1 : 0;
}
