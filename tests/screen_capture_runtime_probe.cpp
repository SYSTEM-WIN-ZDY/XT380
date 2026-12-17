// Manual QEMU probe: link with the ordinary GUI XAPI startup and runtime objects.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <x3api.h>

static UINT32 width, height;
static UINT64 pixel_count;
static XCOLORA *pixels;
static bool has_fbdev;

static void report(const char *name, INT64 result)
{
    char text[160];
    snprintf(text, sizeof(text), "[screen-security] %s=%lld\n", name, result);
    xapi_OutputSerial(text);
}

static bool transfer(int fd, void *data, size_t size, bool sending)
{
    char *cursor = (char *)data;
    while (size)
    {
        ssize_t count = sending ? write(fd, cursor, size) : read(fd, cursor, size);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        cursor += count;
        size -= (size_t)count;
    }
    return true;
}

static bool prepare()
{
    if (xapi_CaptureScreen(NULL, 0, &width, &height) || !width || !height) return false;
    pixel_count = (UINT64)width * height;
    pixels = (XCOLORA *)malloc(pixel_count * sizeof(XCOLORA));
    return pixels != NULL;
}

static INT64 capture()
{
    return (INT64)xapi_CaptureScreen(pixels, pixel_count, &width, &height);
}

static bool await_capture()
{
    for (int retry = 0; retry < 100; ++retry)
    {
        INT64 result = capture();
        if (!result) return true;
        if (result != -EACCES && result != -EAGAIN) { report("unexpected-capture", result); return false; }
        xapi_Sleep(20);
    }
    return false;
}

static int child_wait(int command, int ready, int result)
{
    if (!transfer(ready, &result, sizeof(result), true) || result) return 1;
    int release = 0;
    return transfer(command, &release, sizeof(release), false) ? 0 : 2;
}

static bool protected_child(const char *program, char **envp, bool use_exec)
{
    int command[2], ready[2];
    if (pipe(command) || pipe(ready)) return false;
    int pid = fork();
    if (pid < 0) return false;
    if (!pid)
    {
        close(command[1]); close(ready[0]);
        int result = (int)xapi_SetSecret();
        if (!result && use_exec)
        {
            char command_fd[16], ready_fd[16];
            snprintf(command_fd, sizeof(command_fd), "%d", command[0]);
            snprintf(ready_fd, sizeof(ready_fd), "%d", ready[1]);
            char *args[] = {(char *)program, (char *)"--exec", command_fd, ready_fd, NULL};
            execve(program, args, envp);
            result = -errno;
        }
        exit(child_wait(command[0], ready[1], result));
    }
    close(command[0]); close(ready[1]);
    int result = -1;
    if (!transfer(ready[0], &result, sizeof(result), false) || result) return false;
    memset(pixels, 0x5a, pixel_count * sizeof(XCOLORA));
    result = (int)capture();
    report(use_exec ? "exec-protected-capture" : "protected-capture", result);
    if (result != -EACCES || pixels[0].Red != 0x5a) return false;
    result = (int)xapi_CaptureScreen(NULL, 0, &width, &height);
    report("protected-dimension-query", result);
    if (result) return false;
    if (has_fbdev)
    {
        int fd = open("/dev/fb0", O_RDONLY);
        unsigned char byte = 0;
        if (fd < 0 || read(fd, &byte, 1) != -1 || errno != EACCES) return false;
        void *map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
        if (map != MAP_FAILED || errno != EACCES) return false;
        close(fd);
    }
    if (use_exec)
    {
        int release = 1;
        if (!transfer(command[1], &release, sizeof(release), true)) return false;
    }
    else
    {
        result = (int)xapi_KillProcess((UINT64)pid);
        report("kill-request", result);
        if (result < 0) return false;
    }
    // Resume before waitpid: an unreaped terminal child must not keep the ban.
    if (!await_capture()) { report("capture-did-not-resume", -1); return false; }
    int status = -1;
    int waited = waitpid(pid, &status, 0);
    report("wait-result", waited);
    report("wait-status", status);
    // The native task-manager kill transfers teardown to the kernel reaper.
    if (use_exec ? (waited != pid || status) : (waited != -1 || errno != ECHILD)) return false;
    close(command[1]); close(ready[0]);
    report(use_exec ? "exec-exit-restored" : "kill-restored", 0);
    return true;
}

static bool mapped_child()
{
    if (!has_fbdev) return true;
    int command[2], ready[2];
    if (pipe(command) || pipe(ready)) return false;
    int pid = fork();
    if (pid < 0) return false;
    if (!pid)
    {
        close(command[1]); close(ready[0]);
        int fd = open("/dev/fb0", O_RDWR);
        void *map = fd < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        int result = map == MAP_FAILED || map == NULL ? -1 : 0;
        exit(child_wait(command[0], ready[1], result));
    }
    close(command[0]); close(ready[1]);
    int result = -1;
    if (!transfer(ready[0], &result, sizeof(result), false) || result) return false;
    result = (int)xapi_SetSecret();
    report("raw-mapping-prevents-false-success", result);
    if (result != -EBUSY) return false;
    int release = 1;
    if (!transfer(command[1], &release, sizeof(release), true)) return false;
    int status = -1;
    if (waitpid(pid, &status, 0) != pid || status) return false;
    close(command[1]); close(ready[0]);
    return await_capture();
}

extern "C" int main(int argc, char **argv, char **envp)
{
    if (!prepare()) { report("prepare-FAIL", -1); return 1; }
    if (argc == 4 && !strcmp(argv[1], "--exec"))
    {
        int result = capture() == -EACCES && !xapi_SetSecret() ? 0 : -1;
        report("exec-preserved", result);
        return child_wait(atoi(argv[2]), atoi(argv[3]), result);
    }
    int framebuffer = open("/dev/fb0", O_RDONLY);
    has_fbdev = framebuffer >= 0;
    if (has_fbdev) close(framebuffer);
    else
    {
        report("fbdev-not-registered", -errno);
        if (errno != ENOENT) return 4;
    }
    const char *program = argc && argv[0] ? argv[0] : "/apps/system/capprobe/capprobe.elf";
    HDLE window_handle = 0;
    XWINDOW window = {640, 360, (char *)"Screen privacy test", XWIN_NORMAL};
    xapi_CreateWindow(&window_handle, &window);
    if (!window_handle) return 2;
    xapi_DrawRect(window_handle, 0, 0, 615, 312, 0x123456ff, true);
    xapi_DrawSWText(window_handle, 30, 60, (char *)"Checking capture privacy and kernel ALERT...", 0xffffffff);
    xapi_RefreshWindow(window_handle);
    INT64 forbidden_notice = xapi_HighlightNotice(XHIGHLIGHT_ALERT, "Application cannot spoof ALERT");
    report("application-alert", forbidden_notice);
    if (forbidden_notice != -EPERM || !await_capture() ||
        !protected_child(program, envp, true) || !protected_child(program, envp, false) ||
        !mapped_child() || !protected_child(program, envp, false))
    {
        report("FAIL", -1);
        return 3;
    }
    xapi_DrawSWText(window_handle, 30, 100, (char *)"PASS: process lifetime, exec, kill, kernel ALERT", 0xffffffff);
    xapi_RefreshWindow(window_handle);
    report("ALL-PASS", 0);
    xapi_Sleep(20000);
    return 0;
}
