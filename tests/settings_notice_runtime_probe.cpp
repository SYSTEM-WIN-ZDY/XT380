// Disposable image only: install as login and /apps/settings-probe/settings-probe.elf.
// Account notice-test is Custom/all, password "test"; seed its settings.json.
// Approve the single CS request. The writer saves a changed copy, then restores
// the exact original after three seconds. No other installation may run this probe.
#include <x3api.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

static const char *SELF = "/apps/settings-probe/settings-probe.elf";
static unsigned failures;

static void check(const char *label, bool ok)
{
    char line[200];
    snprintf(line, sizeof(line), "SETTINGS_NOTICE %s %s\n", ok ? "PASS" : "FAIL", label);
    xapi_OutputSerial(line);
    if (!ok) ++failures;
}

static unsigned mask()
{
    UserPermisson permissions = {};
    return xapi_GetCurrentPermissions(&permissions) == 0 ? user_permission_mask(permissions) : 255;
}

static int raw_open(const char *path, int flags)
{
    return (int)(INT64)enter_syscall(SYS_OPEN, (UINT64)path, flags, 0600, 0, 0, 0);
}

static INT64 read_contents(const char *path, char *out, size_t capacity)
{
    int fd = raw_open(path, O_RDONLY);
    if (fd < 0) return fd;
    INT64 count = (INT64)enter_syscall(SYS_READ, fd, (UINT64)out, capacity - 1, 0, 0, 0);
    enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
    if (count >= 0) out[count] = 0;
    return count;
}

static bool write_contents(const char *path, const char *text, size_t length)
{
    int fd = raw_open(path, O_WRONLY | O_TRUNC);
    if (fd < 0) return false;
    size_t first = length > 13 ? 13 : length;
    bool ok = (INT64)enter_syscall(SYS_WRITE, fd, (UINT64)text, first, 0, 0, 0) == (INT64)first;
    if (ok && first < length)
        ok = (INT64)enter_syscall(SYS_WRITE, fd, (UINT64)(text + first), length - first, 0, 0, 0) ==
             (INT64)(length - first);
    ok = (INT64)enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0) == 0 && ok;
    return ok;
}

extern "C" int main(int argc, char **, char **)
{
    if (argc == 1)
    {
        check("authenticate-fixture", xapi_UserLogin((char *)"notice-test", (char *)"test") == 0);
        char *args[] = {(char *)SELF, (char *)"--writer", NULL};
        INT64 pid = (INT64)xapi_RunArgs((char *)SELF, args);
        int status = -1;
        check("Visitor-writer-completed", pid > 0 && waitpid((int)pid, &status, 0) == pid && status == 0);
        char line[96];
        snprintf(line, sizeof(line), "SETTINGS_NOTICE COMPLETE failures=%u\n", failures);
        xapi_OutputSerial(line);
        return failures ? 1 : 0;
    }
    UserInfo owner = {};
    xapi_GetCurrentUser(&owner);
    check("Visitor-baseline", mask() == 96 && !strcmp(owner.name, "notice-test"));
    char path[160];
    snprintf(path, sizeof(path), "/users/%s/settings.json", owner.name);
    char original[4096] = {}, changed[4096] = {}, observed[4096] = {};
    INT64 length = read_contents(path, original, sizeof(original));
    check("settings-readable-without-CS", length > 0 && length < (INT64)sizeof(original) - 1 && mask() == 96);
    if (length <= 0 || length >= (INT64)sizeof(original) - 1) return 1;
    int fd = raw_open(path, O_WRONLY);
    check("denied-write-does-not-change-settings", fd == -EACCES);
    if (fd >= 0) close(fd);
    xapi_OutputSerial((char *)"SETTINGS_NOTICE WAIT_CS\n");
    check("grant-CS", xapiRequestPermissions(user_permissions_from_mask(XPERM_CS)) == 0 && mask() == 112);
    if (!(mask() & XPERM_CS)) return 1;
    FILE *stream = fopen(path, "rb");
    check("read-only-stream-does-not-write-back",
          stream && fread(observed, 1, (size_t)length, stream) == (size_t)length &&
          !memcmp(original, observed, (size_t)length));
    if (stream) check("read-only-stream-close", fclose(stream) == 0);
    xapi_OutputSerial((char *)"SETTINGS_NOTICE READ_ONLY_COMPLETE\n");
    memcpy(changed, original, (size_t)length + 1);
    char *value = strstr(changed, "\"notice_probe\":0");
    check("fixture-has-editable-key", value != NULL);
    if (!value) return 1;
    value[strlen("\"notice_probe\":")] = '1';
    check("truncate-and-two-chunks-saved", write_contents(path, changed, (size_t)length));
    check("changed-settings-read-back", read_contents(path, observed, sizeof(observed)) == length &&
                                        !memcmp(changed, observed, (size_t)length));
    xapi_OutputSerial((char *)"SETTINGS_NOTICE FIRST_SAVE_COMPLETE\n");
    xapi_Sleep(3000);
    check("restore-original", write_contents(path, original, (size_t)length));
    check("restored-settings-read-back", read_contents(path, observed, sizeof(observed)) == length &&
                                         !memcmp(original, observed, (size_t)length));
    check("explicit-downgrade", xapi_LiftPermissions(XUT_Visitor) == 0 && mask() == 96);
    fd = raw_open(path, O_WRONLY | O_TRUNC);
    check("rejected-truncate-keeps-original", fd == -EACCES);
    if (fd >= 0) close(fd);
    check("original-survives-denial", read_contents(path, observed, sizeof(observed)) == length &&
                                      !memcmp(original, observed, (size_t)length));
    return failures ? 1 : 0;
}
