// Disposable GUI image only. Install this ELF at SELF and at OTHER. Stage
// /users/permtest/picture/read.txt="picture fixture\n", delete-me.txt, and
// /users/another/picture/read.txt. Login as permtest (Custom/all, password test).
// First launch: approve special Read, deny Write, approve Delete, approve Root.
// After normal QEMU quit/restart, login and launch the SAME path again: no
// consent dialog may appear and both approval and refusal must survive reboot.
#include <x3api.h>
#include <xpermissions.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/wait.h>
#include <errno.h>

static const char *SELF = "/apps/system/probe/probe";
// Same ordinary R/W directory, different executable identity. This isolates
// special-permission inheritance from the unrelated NV image-load check.
static const char *OTHER = "/apps/system/probe/probe-other";
static const char *MARKER = "/apps/system/probe/phase-complete";
static const char *PHOTO = "/users/permtest/picture/read.txt";
static unsigned failures;

static void check(const char *name, bool passed)
{
    if (!passed) ++failures;
    char line[160];
    snprintf(line, sizeof(line), "SPECIAL_PROBE %s %s\n", passed ? "PASS" : "FAIL", name);
    xapi_OutputSerial(line);
}

static INT64 raw_open(const char *path, int flags)
{
    return (INT64)enter_syscall(SYS_OPEN, (UINT64)path, flags, 0600, 0, 0, 0);
}

static bool read_photo()
{
    INT64 fd = raw_open(PHOTO, O_RDONLY);
    if (fd < 0) return false;
    char bytes[64] = {};
    INT64 count = (INT64)enter_syscall(SYS_READ, fd, (UINT64)bytes, sizeof(bytes) - 1, 0, 0, 0);
    enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
    return count == 16 && !strcmp(bytes, "picture fixture\n");
}

static void existing_decisions()
{
    check("remembered-read-no-dialog", xapi_RequestSpecialPermission(XSPT_ReadPicture) == 0);
    check("remembered-write-refusal-no-dialog", xapi_RequestSpecialPermission(XSPT_WritePicture) == -EACCES);
    check("remembered-delete-no-dialog", xapi_RequestSpecialPermission(XSPT_DeletePicture) == 0);
    check("data-readable", read_photo());
    check("write-still-denied", raw_open(PHOTO, O_WRONLY | O_TRUNC) == -EACCES);
    check("foreign-album-denied", xapi_QueryFileAccess("/users/another/picture/read.txt", XFA_READ) == -EACCES);
}

static void child(const char *path, const char *mode)
{
    char *args[] = {(char *)path, (char *)mode, NULL};
    INT64 pid = (INT64)enter_syscall(XAPI_RUN_ARGS, (UINT64)path, (UINT64)args, 0, 0, 0, 0);
    int status = -1;
    check("visitor-child-start", pid > 0);
    if (pid > 0) check("visitor-child-exit", waitpid((pid_t)pid, &status, 0) == pid && status == 0);
}

extern "C" int main(int argc, char **argv, char **)
{
    xj380_set_automatic_permissions(false);
    UserPermisson permissions = {};
    xapi_GetCurrentPermissions(&permissions);
    check("ordinary-Visitor-baseline", user_permission_mask(permissions) == 96);
    if (argc > 1)
    {
        if (!strcmp(argv[1], "--other"))
            check("different-executable-does-not-inherit-special", xapi_QueryFileAccess(PHOTO, XFA_READ) == -EACCES);
        else existing_decisions();
        return failures ? 1 : 0;
    }
    INT64 marker = raw_open(MARKER, O_RDONLY);
    bool second_boot = marker >= 0;
    if (marker >= 0) enter_syscall(SYS_CLOSE, marker, 0, 0, 0, 0, 0);
    if (!second_boot)
    {
        check("reserved-id-rejected", xapi_RequestSpecialPermission(0) == -EINVAL);
        check("unknown-id-rejected", xapi_RequestSpecialPermission(~0ULL) == -EINVAL);
        check("no-implicit-album-read", raw_open(PHOTO, O_RDONLY) == -EACCES);
        xapi_OutputSerial((char *)"SPECIAL_PROBE WAIT_APPROVE_READ\n");
        check("approve-read", xapi_RequestSpecialPermission(XSPT_ReadPicture) == 0);
        check("read-without-NV", read_photo());
        xapi_OutputSerial((char *)"SPECIAL_PROBE WAIT_DENY_WRITE\n");
        check("deny-write", xapi_RequestSpecialPermission(XSPT_WritePicture) == -EACCES);
        check("denied-truncate-preserves-data", raw_open(PHOTO, O_WRONLY | O_TRUNC) == -EACCES && read_photo());
        check("write-does-not-imply-delete", (INT64)enter_syscall(SYS_UNLINK,
              (UINT64)"/users/permtest/picture/delete-me.txt", 0, 0, 0, 0, 0) == -EACCES);
        xapi_OutputSerial((char *)"SPECIAL_PROBE WAIT_APPROVE_DELETE\n");
        check("approve-delete", xapi_RequestSpecialPermission(XSPT_DeletePicture) == 0);
        check("delete-without-write", (INT64)enter_syscall(SYS_UNLINK,
              (UINT64)"/users/permtest/picture/delete-me.txt", 0, 0, 0, 0, 0) == 0);
        xapi_OutputSerial((char *)"SPECIAL_PROBE WAIT_APPROVE_ROOT\n");
        check("ordinary-Root", xapi_LiftPermissions(XUT_Root) == 0);
        check("Root-cannot-override-special-refusal", raw_open(PHOTO, O_WRONLY | O_TRUNC) == -EACCES);
        check("Root-cannot-read-permission-database", raw_open(
              "/system/config/user/permtest/permission.dat", O_RDONLY) == -EACCES);
        existing_decisions();
        child(SELF, "--same");
        child(OTHER, "--other");
        if (!failures)
        {
            marker = raw_open(MARKER, O_CREAT | O_EXCL | O_WRONLY);
            check("save-reboot-marker", marker >= 0);
            if (marker >= 0) enter_syscall(SYS_CLOSE, marker, 0, 0, 0, 0, 0);
        }
    }
    else
    {
        check("login-preloads-persisted-read", xapi_QueryFileAccess(PHOTO, XFA_READ) == 0);
        existing_decisions();
        child(SELF, "--same");
        child(OTHER, "--other");
    }
    char line[128];
    snprintf(line, sizeof(line), "SPECIAL_PROBE COMPLETE phase=%u failures=%u\n", second_boot ? 2 : 1, failures);
    xapi_OutputSerial(line);
    return failures ? 1 : 0;
}
