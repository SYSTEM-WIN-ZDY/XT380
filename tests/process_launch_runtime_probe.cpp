// QEMU fixture: compile three variants (BOOT, CHILD, default main). Install BOOT
// as login, main as elfrun, CHILD as /apps/launch-probe/child.elf and calendar.
// Accounts/password test: permtest=Custom/all, another=Admin, guest=Visitor,
// restricted=Custom/R+SR. A separate CONSOLE_DRIVER build launches CHILD linked
// with constart as /apps/launch-probe/console.elf. Approve the two save pickers, cancel the open picker,
// then press Win+R three more times for Admin, Visitor and limited Custom births.
#include <x3api.h>
#include <xlaunch.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static const char *CHILD = "/apps/launch-probe/child.elf";

static unsigned current_mask()
{
    UserPermisson permissions = {};
    return xapi_GetCurrentPermissions(&permissions) == 0 ? user_permission_mask(permissions) : 255;
}

static void record(const char *label, bool passed)
{
    UserInfo owner = {};
    xapi_GetCurrentUser(&owner);
    char message[256];
    snprintf(message, sizeof(message), "LAUNCH_PROBE %s %s type=%d mask=%u owner=%s\n",
             passed ? "PASS" : "FAIL", label, owner.user_type, current_mask(), owner.name);
    xapi_OutputSerial(message);
    if (!passed) ++failures;
}

static bool identity(UserType type, unsigned mask, const char *name)
{
    UserInfo owner = {};
    xapi_GetCurrentUser(&owner);
    return owner.user_type == type && current_mask() == mask && !strcmp(owner.name, name);
}

static bool wait_child(long pid)
{
    int status = -1;
    return pid > 0 && waitpid((int)pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

#if defined(XJ380_LAUNCH_PROBE_BOOT)
extern "C" int main(int, char **, char **)
{
    record("kernel-before-login-admin", identity(XUT_Admin, 124, "Root"));
    record("authenticate-custom", (long)xapi_UserLogin((char *)"permtest", (char *)"test") == 0);
    record("login-does-not-replace-live-process", identity(XUT_Admin, 124, "Root"));
    return failures ? 1 : 0;
}
#elif defined(XJ380_LAUNCH_PROBE_CHILD)
extern "C" int main(int argc, char **argv, char **)
{
    const char *label = argc >= 4 ? argv[0] : "ordinary-run-or-calendar";
    unsigned mask = argc >= 4 ? (unsigned)atoi(argv[1]) : 96;
    UserType type = argc >= 4 ? (UserType)atoi(argv[2]) : XUT_Visitor;
    const char *owner = argc >= 4 ? argv[3] : "permtest";
    record(label, identity(type, mask, owner));
    if (!strcmp(label, "visitor-args"))
    {
        long pid = (long)xapi_Fork();
        if (pid == 0)
        {
            record("visitor-fork", identity(XUT_Visitor, 96, "permtest"));
            char *args[] = {(char *)"visitor-exec", (char *)"96", (char *)"3", (char *)"permtest", NULL};
            xapi_Execve((char *)CHILD, args, NULL);
            xapi_Exit(1);
        }
        record("visitor-fork-exec-exit", wait_child(pid));
    }
    return failures ? 1 : 0;
}
#else
static void launch_child(const char *label, bool inherit, const char *mask, const char *type, const char *owner,
                         const char *path = CHILD)
{
    char *args[] = {(char *)label, (char *)mask, (char *)type, (char *)owner, NULL};
    long pid = (long)(inherit ? xapi_SpawnInherited((char *)path, args) : xapi_RunArgs((char *)path, args));
    record(label, wait_child(pid));
}

static void choose_protected_path(const char *label, const char *path)
{
    char selected[256] = {};
    char message[160];
    snprintf(message, sizeof(message), "LAUNCH_PROBE WAIT_PICKER %s\n", label);
    xapi_OutputSerial(message);
    long result = (long)xapi_FileDialog(XAPI_FILE_DIALOG_SAVE, (char *)label, (char *)path, selected, sizeof(selected));
    record(label, result == 0 && !strcmp(selected, path));
    int fd = open(selected, O_RDONLY);
    record("selection-does-not-grant-read", fd < 0 && errno == EACCES);
    if (fd >= 0) close(fd);
    record("picker-retains-caller-mask", identity(XUT_Visitor, 96, "permtest"));
}

extern "C" int main(int, char **, char **)
{
#if defined(XJ380_LAUNCH_PROBE_CONSOLE_DRIVER)
    record("console-driver-custom", identity(XUT_Custom, 127, "permtest"));
    char *args[] = {(char *)"visitor-console", (char *)"96", (char *)"3", (char *)"permtest", NULL};
    long pid = (long)xapi_RunArgs((char *)"/apps/launch-probe/console.elf", args);
    record("visitor-console-launch", pid > 0);
    xapi_Sleep(5000); // The terminal intentionally stays open after its child exits.
    char console_complete[96];
    snprintf(console_complete, sizeof(console_complete), "LAUNCH_PROBE CONSOLE_COMPLETE failures=%d\n", failures);
    xapi_OutputSerial(console_complete);
    return failures ? 1 : 0;
#endif
    UserInfo owner = {};
    xapi_GetCurrentUser(&owner);
    if (!strcmp(owner.name, "another"))
    {
        record("kernel-login-admin", identity(XUT_Admin, 124, "another"));
        record("authenticate-visitor", (long)xapi_UserLogin((char *)"guest", (char *)"test") == 0);
        return failures ? 1 : 0;
    }
    if (!strcmp(owner.name, "guest"))
    {
        record("kernel-login-visitor", identity(XUT_Visitor, 96, "guest"));
        record("authenticate-limited-custom", (long)xapi_UserLogin((char *)"restricted", (char *)"test") == 0);
        return failures ? 1 : 0;
    }
    if (!strcmp(owner.name, "restricted"))
    {
        record("kernel-login-custom", identity(XUT_Custom, XPERM_R | XPERM_SR, "restricted"));
        xapi_OutputSerial((char *)"LAUNCH_PROBE KERNEL_MATRIX_COMPLETE\n");
        return failures ? 1 : 0;
    }
    record("kernel-login-custom-all", identity(XUT_Custom, 127, "permtest"));
    launch_child("visitor-args", false, "96", "3", "permtest");
    launch_child("inherited-spawn", true, "127", "4", "permtest");
    long forked = (long)xapi_Fork();
    if (forked == 0)
    {
        record("custom-fork", identity(XUT_Custom, 127, "permtest"));
        char *args[] = {(char *)"custom-exec", (char *)"127", (char *)"4", (char *)"permtest", NULL};
        xapi_Execve((char *)CHILD, args, NULL);
        xapi_Exit(1);
    }
    record("custom-fork-exec-exit", wait_child(forked));
    xapi_Run((char *)CHILD);
    long calendar = (long)xj380_launch_desktop_entry((char *)"/apps/system/calendar/calendar.elf", NULL);
    record("functional-calendar-launch", wait_child(calendar));
    xapi_Sleep(500);
    record("switch-login-admin", (long)xapi_UserLogin((char *)"another", (char *)"test") == 0);
    record("account-switch-keeps-existing-grants", identity(XUT_Custom, 127, "permtest"));
    launch_child("new-visitor-owner", false, "96", "3", "another");
    launch_child("inherited-old-owner", true, "127", "4", "permtest");
    record("explicit-visitor", xapi_LiftPermissions(XUT_Visitor) == 0);
    choose_protected_path("system-selection", "/system/kernel.krl");
    choose_protected_path("foreign-settings-selection", "/users/another/settings.json");
    xapi_OutputSerial((char *)"LAUNCH_PROBE WAIT_CANCEL\n");
    char selected[256] = "unchanged";
    record("cancel-picker", (long)xapi_FileDialog(XAPI_FILE_DIALOG_OPEN, (char *)"Cancel", (char *)"/EFI",
                                                  selected, sizeof(selected)) == 0 && !selected[0]);
    record("cancel-retains-caller-mask", identity(XUT_Visitor, 96, "permtest"));
    char complete[96];
    snprintf(complete, sizeof(complete), "LAUNCH_PROBE COMPLETE failures=%d mask=%u\n", failures, current_mask());
    xapi_OutputSerial(complete);
    return failures ? 1 : 0;
}
#endif
