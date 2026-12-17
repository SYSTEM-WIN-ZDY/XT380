// Run only in a disposable GUI test image. Accounts: permtest (Custom/all) and
// another (Admin), password "test". Stage /users/permtest/visitor-refusal.txt="untouched"
// and /system/permission-refusal.txt="original system document\n".
// Responses: deny NV, approve NV, accept picker, deny SR, approve SR, approve SW,
// approve NV. No existing file is intentionally modified by this probe.
#include <x3api.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

static const char *SELF = "/apps/visitor-probe/visitor-probe.elf";
static unsigned failures;

static unsigned mask()
{
    UserPermisson p = {};
    return xapi_GetCurrentPermissions(&p) == 0 ? user_permission_mask(p) : 255;
}

static void check(const char *name, bool ok)
{
    if (!ok) ++failures;
    char line[192];
    snprintf(line, sizeof(line), "VISITOR_PROBE %s %s mask=%u\n", ok ? "PASS" : "FAIL", name, mask());
    xapi_OutputSerial(line);
}

static void waiting(const char *name)
{
    char line[128];
    snprintf(line, sizeof(line), "VISITOR_PROBE WAIT_%s mask=%u\n", name, mask());
    xapi_OutputSerial(line);
}

static INT64 raw_open(const char *path, int flags)
{
    return (INT64)enter_syscall(SYS_OPEN, (UINT64)path, flags, 0600, 0, 0, 0);
}

static bool contents(const char *path, const char *expected)
{
    int fd = (int)raw_open(path, O_RDONLY);
    if (fd < 0) return false;
    char buffer[128] = {};
    INT64 count = (INT64)enter_syscall(SYS_READ, fd, (UINT64)buffer, sizeof(buffer) - 1, 0, 0, 0);
    enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
    return count == (INT64)strlen(expected) && !strcmp(buffer, expected);
}

extern "C" int main(int argc, char **argv, char **)
{
    if (argc > 1 && (!strcmp(argv[1], "--child") || !strcmp(argv[1], "--inherit")))
    {
        UserInfo user = {};
        xapi_GetCurrentUser(&user);
        bool inherit = !strcmp(argv[1], "--inherit");
        check(inherit ? "fork-exec-keeps-parent-grants" : "RunArgs-resets-to-Visitor",
              mask() == (inherit ? 105 : 96) &&
              user.user_type == (inherit ? XUT_Custom : XUT_Visitor) &&
              !strcmp(user.name, inherit ? "permtest" : "another"));
        return failures ? 1 : 0;
    }
    check("default-Visitor", mask() == 96);
    xj380_set_automatic_permissions(false);
    int shared = (int)raw_open("/system/resources/icon/folder.png", O_RDONLY);
    check("raw-shared-public-without-grants", shared >= 0 && mask() == 96);
    if (shared >= 0) close(shared);
    check("raw-system-denied", raw_open("/system/permission-refusal.txt", O_RDONLY) == -EACCES);
    check("installer-worker-denied", (INT64)enter_syscall(128956723895689221ULL, 0, 0, 0, 0, 0, 0) == -EACCES);
    xj380_set_automatic_permissions(true);
    const char *ordinary = "/users/permtest/visitor-refusal.txt";
    waiting("DENY_NV");
    int fd = open(ordinary, O_WRONLY | O_TRUNC);
    check("deny-before-truncation", fd < 0 && errno == EACCES && mask() == 96);
    if (fd >= 0) close(fd);
    for (unsigned i = 0; i < 10; ++i)
        check("refresh-does-not-prompt-again", xj380_auto_file_access(ordinary, XFA_READ) < 0 && errno == EACCES);
    waiting("APPROVE_NV_RETRY");
    check("explicit-retry-approved", xj380_ensure_file_access(ordinary, XFA_READ) == 0 && mask() == 104);
    check("denied-truncate-kept-file", contents(ordinary, "untouched"));
    check("foreign-settings-still-denied", xapi_RequestFileAccess("/users/another/settings.json", XFA_READ) == -EACCES);
    check("reset-for-picker", xapi_LiftPermissions(XUT_Visitor) == 0 && mask() == 96);
    xj380_set_automatic_permissions(false);
    char selected[512] = {};
    waiting("PICKER");
    INT64 picked = (INT64)xapi_FileDialog(XAPI_FILE_DIALOG_SAVE, (char *)"Permission probe: select only",
                                         (char *)"/system/permission-refusal.txt", selected, sizeof(selected));
    check("picker-can-browse-system-without-grants", picked >= 0 && !strcmp(selected, "/system/permission-refusal.txt") &&
                                                   mask() == 96);
    check("selected-path-does-not-authorize-read", raw_open(selected, O_RDONLY) == -EACCES);
    check("query-selected-read-only", xapi_QueryFileAccess(selected, XFA_READ) == XPERM_SR);
    waiting("DENY_SR");
    check("selected-read-refused", xj380_ensure_file_access(selected, XFA_READ) < 0 && errno == EACCES && mask() == 96);
    waiting("APPROVE_SR_RETRY");
    check("selected-read-retry-approved", xj380_ensure_file_access(selected, XFA_READ) == 0 && mask() == 98);
    check("SR-alone-reads-selected-file", contents(selected, "original system document\n"));
    check("SV-remains-independent", xapi_QueryFileAccess("/system", XFA_LIST) == XPERM_SV);
    check("reset-for-SW", xapi_LiftPermissions(XUT_Visitor) == 0 && mask() == 96);
    waiting("APPROVE_SW");
    check("grant-only-SW", xapiRequestPermissions(user_permissions_from_mask(XPERM_SW)) == 0 && mask() == 97);
    char output[256];
    snprintf(output, sizeof(output), "/system/visitor-probe-%d-%llu.txt", getpid(),
             (unsigned long long)xapi_GetTimeNano());
    check("new-probe-does-not-exist", xapi_QueryFileAccess(output, XFA_WRITE | XFA_CREATE | XFA_EXCLUSIVE) == 0);
    // Exercise the actual FILE writer: write-only streams must never load the
    // existing file through xapi_OpenFile (which would additionally require SR).
    xj380_set_automatic_permissions(true);
    FILE *stream = fopen(output, "wb");
    bool saved = stream && fwrite("write-only", 1, 10, stream) == 10 && ftell(stream) == 10;
    if (stream) saved = fclose(stream) == 0 && saved;
    check("SW-only-stdio-write", saved && mask() == 97);
    check("SW-does-not-add-SR", raw_open(output, O_RDONLY) == -EACCES);
    check("login-ceiling-downgraded", xapi_UserLogin((char *)"another", (char *)"test") == 0);
    waiting("APPROVE_NV_AFTER_LOGIN");
    check("new-grant-keeps-old-SW", xj380_ensure_file_access(ordinary, XFA_READ) == 0 && mask() == 105);
    check("session-without-SW-keeps-existing-grant", xapiRequestPermissions(user_permissions_from_mask(XPERM_SW)) == 0 && mask() == 105);
    check("unavailable-SR-skips-dialog", xapiRequestPermissions(user_permissions_from_mask(XPERM_SR)) == XPERM_SR && mask() == 105);
    char *args[] = {(char *)SELF, (char *)"--child", NULL};
    INT64 pid = (INT64)xapi_RunArgs((char *)SELF, args);
    int status = -1;
    check("ordinary-child-created", pid > 0);
    check("ordinary-child-result", pid > 0 && waitpid((int)pid, &status, 0) == pid && status == 0);
    pid = fork();
    if (pid == 0)
    {
        args[1] = (char *)"--inherit";
        execve(SELF, args, environ);
        xapi_Exit(1);
    }
    status = -1;
    check("fork-exec-child-result", pid > 0 && waitpid((int)pid, &status, 0) == pid && status == 0);
    check("remove-only-created-system-probe", (INT64)enter_syscall(SYS_UNLINK, (UINT64)output, 0, 0, 0, 0, 0) == 0);
    check("restore-fixture-login", xapi_UserLogin((char *)"permtest", (char *)"test") == 0);
    char complete[128];
    snprintf(complete, sizeof(complete), "VISITOR_PROBE COMPLETE failures=%u mask=%u\n", failures, mask());
    xapi_OutputSerial(complete);
    return failures ? 1 : 0;
}
