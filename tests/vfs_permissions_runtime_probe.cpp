// QEMU fixture: install as /apps/system/elfrun/elfrun.elf and log in as
// Custom(all rights) permtest. Seed /system/vfs-probe.dat and another account's
// settings.json. Approve NV, SW, then SR when asked. All output goes to serial.
#include <x3api.h>
#include <dirent.h>
#include <errno.h>

static int failures;

static void check(const char *name, bool passed)
{
    char line[256];
    snprintf(line, sizeof(line), "VFS_PROBE %s %s errno=%d\n", passed ? "PASS" : "FAIL", name, errno);
    xapi_OutputSerial(line);
    if (!passed) ++failures;
}

static unsigned mask()
{
    UserPermisson permissions = {};
    return xapi_GetCurrentPermissions(&permissions) ? 255 : user_permission_mask(permissions);
}

static bool can_read(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    char byte;
    bool ok = read(fd, &byte, 1) == 1;
    close(fd);
    return ok;
}

static bool denied(const char *path, int flags)
{
    int fd = open(path, flags);
    int error = errno;
    if (fd >= 0) close(fd);
    return fd < 0 && error == EACCES;
}

static void request(const char *name, unsigned bits)
{
    char line[128];
    snprintf(line, sizeof(line), "VFS_PROBE WAIT_%s mask=%u\n", name, mask());
    xapi_OutputSerial(line);
    check(name, xapiRequestPermissions(user_permissions_from_mask(bits)) == 0);
}

extern "C" int main(int, char **, char **)
{
    const char *own = "/apps/system/elfrun/owned.dat";
    const char *other = "/tmp/vfs-other.dat";
    const char *system = "/system/vfs-probe.dat";
    const char *resource = "/system/resources/font/XJ380F.ttf";
    char byte = 'v';
    check("initial-custom-all", mask() == XPERM_ALL);
    int association_fd = open("/users/permtest/runfile.dat", O_RDONLY);
    char association[256] = {};
    bool migrated = association_fd >= 0 && lseek(association_fd, 138, SEEK_SET) == 138 &&
        read(association_fd, association, sizeof(association) - 1) > 0 &&
        !strcmp(association, "/apps/builtin/texter/texter.elf");
    check("persisted-file-association-migrated", migrated);
    if (association_fd >= 0) close(association_fd);
    int fd = open(own, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    check("create-own-file", fd >= 0 && write(fd, &byte, 1) == 1);
    if (fd >= 0) close(fd);
    fd = open(other, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    check("create-other-file", fd >= 0 && write(fd, &byte, 1) == 1);
    if (fd >= 0) close(fd);
    check("foreign-settings-denied-even-all", denied("/users/another/settings.json", O_RDONLY));
    int system_fd = open(system, O_RDONLY);
    int ordinary_fd = open(other, O_RDONLY);
    int directory_fd = open("/system", O_RDONLY | O_DIRECTORY);
    check("open-before-downgrade", system_fd >= 0 && ordinary_fd >= 0 && directory_fd >= 0);
    check("create-link-without-writing-target", symlink(system, "/apps/system/elfrun/system-link") == 0);

    check("switch-admin", xapi_LiftPermissions(XUT_Admin) == 0 && mask() == 124);
    check("admin-resource-readable", can_read(resource));
    check("admin-user-settings-cs", can_read("/users/permtest/settings.json"));
    check("admin-module-protected", denied("/system/mod/graphics.sys", O_RDONLY));
    check("admin-system-read-denied", denied(system, O_RDONLY));
    check("admin-system-write-denied", denied(system, O_WRONLY));
    check("resolved-link-read-denied", denied("/apps/system/elfrun/system-link", O_RDONLY));
    check("open-descriptor-rechecked", read(system_fd, &byte, 1) < 0 && errno == EACCES);
    struct dirent entries[4];
    check("sv-can-list-system", getdents(directory_fd, entries, sizeof(entries)) >= 0);
    const char *programs[] = {"/apps/system/fmanager/fmanager.elf", "/apps/system/fmanager/fmanager.elf",
                              "/apps/builtin/texter/texter.elf", "/apps/builtin/calc/calc.elf"};
    for (const char *program : programs)
        check(program, (INT64)xapi_RunArgs((char *)program, NULL) > 0);
    xapi_Sleep(1500);

    check("switch-visitor", xapi_LiftPermissions(XUT_Visitor) == 0 && mask() == 96);
    check("r-reads-only-own-tree", can_read(own));
    fd = open(own, O_WRONLY);
    check("w-writes-own-tree", fd >= 0 && write(fd, &byte, 1) == 1);
    if (fd >= 0) close(fd);
    fd = open("/apps/system/elfrun/new-without-nv.dat", O_CREAT | O_WRONLY, 0644);
    check("w-creates-without-nv", fd >= 0 && write(fd, &byte, 1) == 1);
    if (fd >= 0) close(fd);
    check("rw-cannot-replace-nv", denied(other, O_RDONLY));
    check("resource-public-without-nv", can_read(resource) && mask() == 96);
    check("settings-read-without-cs", can_read("/users/permtest/settings.json") && mask() == 96);
    check("settings-write-still-needs-cs", denied("/users/permtest/settings.json", O_WRONLY));
    check("efi-needs-system-permission", denied("/EFI/BOOT/BOOTX64.efi", O_RDONLY));
    check("old-nv-descriptor-rechecked", read(ordinary_fd, &byte, 1) < 0 && errno == EACCES);
    check("old-sv-descriptor-rechecked", getdents(directory_fd, entries, sizeof(entries)) < 0 && errno == EACCES);
    check("chdir-does-not-expand-tree", chdir("/tmp") < 0 && errno == EACCES);
    check("own-cwd-accessible", chdir("/apps/system/elfrun") == 0);
    check("dotdot-cannot-escape", denied("../../../system/vfs-probe.dat", O_RDONLY));
    int pipes[2];
    bool ipc = pipe(pipes) == 0;
    if (ipc)
    {
        ipc = write(pipes[1], &byte, 1) == 1 && read(pipes[0], &byte, 1) == 1;
        close(pipes[0]);
        close(pipes[1]);
    }
    check("anonymous-ipc-without-nv", ipc);

    request("NV", XPERM_NV);
    check("nv-additive-mask", mask() == 104);
    check("resource-still-readable-with-nv", can_read(resource));
    check("nv-other-read-write", can_read(other) && access(other, R_OK | W_OK) == 0);
    check("nv-does-not-replace-cs-write", denied("/users/permtest/settings.json", O_WRONLY));
    request("SW", XPERM_SW);
    check("sw-does-not-add-sr", mask() == 105 && denied(system, O_RDONLY));
    fd = open(system, O_WRONLY);
    check("sw-only-open-and-write", fd >= 0 && write(fd, &byte, 1) == 1);
    if (fd >= 0) close(fd);
    check("sw-only-cannot-open-read-write", denied(system, O_RDWR));
    check("sw-cannot-export-system-data", rename(system, "/tmp/exported-system.dat") < 0 && errno == EACCES);
    check("denied-rename-preserves-destination", rename(system, other) < 0 && errno == EACCES && can_read(other));
    request("SR", XPERM_SR);
    check("sr-retains-sw-and-rw-nv", mask() == 107);
    check("sr-reads-system-without-sv", can_read(system));
    check("sr-does-not-add-sv", denied("/system", O_RDONLY | O_DIRECTORY));
    check("hardlink-cannot-cross-categories", link(system, "/tmp/system-hardlink") < 0 && errno == EACCES);
    if (system_fd >= 0) close(system_fd);
    if (ordinary_fd >= 0) close(ordinary_fd);
    if (directory_fd >= 0) close(directory_fd);
    char line[128];
    snprintf(line, sizeof(line), "VFS_PROBE COMPLETE failures=%d mask=%u\n", failures, mask());
    xapi_OutputSerial(line);
    return failures ? 1 : 0;
}
