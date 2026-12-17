#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <fcntl.h>
#include <sys/types.h>
#include "../include/user/permission_types.h"
#include "../include/user/file_access.h"
using UINT64 = uint64_t;
using INT64 = int64_t;
enum { XAPI_QUERY_FILE_ACCESS, XAPI_REQUEST_FILE_ACCESS, XAPI_REQUEST_SPECIAL_PERMISSION, SYS_GETPID, SYS_OPEN };
static std::atomic<unsigned> mask(96), session(127), approved(0), asks(0), io_calls(0), pid(42);
static std::atomic<bool> block_request(false), entered(false);
static unsigned required(const char *path, UINT64 flags)
{
    if (!strcmp(path, "/system/data"))
        return ((flags & XFA_READ) ? XPERM_SR : 0) | ((flags & XFA_WRITE) ? XPERM_SW : 0);
    return !strncmp(path, "/apps/probe/", 12) ?
        ((flags & XFA_WRITE) ? XPERM_W : XPERM_R) : XPERM_NV;
}
static UINT64 enter_syscall(UINT64 number, UINT64 a, UINT64 b, UINT64 c, UINT64, UINT64, UINT64)
{
    if (number == SYS_GETPID) return pid;
    if (number == XAPI_REQUEST_SPECIAL_PERMISSION) return a == XSPT_ReadPicture ? 0 : (UINT64)-EACCES;
    const char *path = (const char *)a;
    if (number == SYS_OPEN) { ++io_calls; return 7; }
    if (!path) return (UINT64)-EFAULT;
    if (!strcmp(path, "/missing")) return (UINT64)-ENOENT;
    if (!strcmp(path, "/exists") && (b & (XFA_CREATE | XFA_EXCLUSIVE)) == (XFA_CREATE | XFA_EXCLUSIVE))
        return (UINT64)-EEXIST;
    unsigned wanted = required(path, b);
    if (number == XAPI_REQUEST_FILE_ACCESS)
    {
        ++asks;
        entered = true;
        while (block_request) std::this_thread::yield();
        mask.fetch_or(wanted & c & session & approved);
    }
    return wanted & ~mask.load();
}
#include "permission_clients_production.inc"
static long __xposix_ret(UINT64 result)
{
    long value = (long)result;
    if (value < 0) { errno = (int)-value; return -1; }
    return value;
}
#include "permission_open_production.inc"

int main()
{
    assert(sdk_open("/apps/probe/data", O_RDONLY) == 7 && asks == 0 && io_calls == 1);
    assert(sdk_open("/other/data", O_WRONLY | O_TRUNC) == -1 && errno == EACCES);
    assert(asks == 1 && io_calls == 1); // Refusal never reaches truncating open.
    for (int i = 0; i < 100; ++i) assert(xj380_auto_file_access("/other/icon", XFA_READ) == -1);
    assert(asks == 1); // Repaints and optional resource probes never repeat it.
    approved = XPERM_NV;
    assert(xj380_ensure_file_access("/other/data", XFA_WRITE) == 0 && asks == 2 && mask == 104);
    assert(sdk_open("/other/data", O_WRONLY | O_TRUNC) == 7 && io_calls == 2);
    mask = 96; approved = 0; pid = 43;
    assert(xj380_auto_file_access("/other/data", XFA_READ) == -1 && asks == 3); // fork's new PID.
    assert(xj380_auto_file_access("/missing", XFA_READ) == -1 && errno == ENOENT && asks == 3);
    assert(sdk_open("/exists", O_WRONLY | O_CREAT | O_EXCL, 0600) == -1 && errno == EEXIST && io_calls == 2);
    xj380_set_automatic_permissions(false);
    pid = 44;
    assert(xj380_auto_file_access("/other/data", XFA_READ) == -1 && asks == 3);
    approved = XPERM_NV;
    assert(xj380_ensure_file_access("/other/data", XFA_READ) == 0 && asks == 4);
    xj380_set_automatic_permissions(true);

    mask = 96 | XPERM_SR; session = XPERM_NV; approved = XPERM_NV;
    assert(xj380_ensure_file_access("/other/data", XFA_READ) == 0 && mask == (104 | XPERM_SR));
    mask = 96; session = XPERM_SW; approved = XPERM_SW;
    xj380_reset_permission_prompts();
    assert(sdk_open("/system/data", O_RDWR | O_TRUNC) == -1 && errno == EACCES && io_calls == 2);
    assert(mask == (96 | XPERM_SW)); // Partial approval persists without starting I/O.
    assert(sdk_open("/system/data", O_WRONLY) == 7 && io_calls == 3); // SW doesn't require SR.

    mask = 96; session = 127; approved = 0; xj380_reset_permission_prompts();
    unsigned before = asks;
    entered = false; block_request = true;
    std::thread first([] { assert(xj380_auto_file_access("/other/a", XFA_READ) == -1); });
    while (!entered) std::this_thread::yield();
    assert(xj380_auto_file_access("/other/b", XFA_READ) == -1 && asks == before + 1);
    block_request = false;
    first.join();
    assert(asks == before + 1);
    assert(xapi_RequestSpecialPermission(XSPT_ReadPicture) == 0);
    assert(xapi_RequestSpecialPermission(XSPT_Zero) == -EACCES); // Wrapper forwards the full ID unchanged.
    puts("SDK consent, denial, retry, no truncation, partial grants, fork and concurrent refresh passed");
}
