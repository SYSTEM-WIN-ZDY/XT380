// SPDX-License-Identifier: Apache-2.0
// Ordinary functional application: desktop policy starts this as Visitor.
// Uses existing file-access consent; never requests a privileged role.
#include "runtime.h"
#include "error.h"
#include "output.h"
#include "x11.h"
#include "desktop_entry.h"
#include "../shell/command_parse.h"
#include <xpermissions.h>
#include <unistd.h>
#include <sys/wait.h>
#include <stdlib.h>

extern "C" int main(int argc, char **argv, char **)
{
    char selected[1024] = {};
    char *chosen[] = {selected, nullptr};
    char **arguments = argc > 1 ? argv + 1 : chosen;
    const char *directory = nullptr;
    bool descriptor = argc > 1 && !strcmp(argv[1], "--desktop-file");
    bool terminal = false;
    if (argc > 1 && (!strcmp(argv[1], "--desktop") || descriptor))
    {
        if (argc < 4 || argv[2][0] != '/')
            return linuxgui::failure("linux_gui.absolute_path", "Choose an application with an absolute path.");
        directory = argv[2];
        arguments = argv + 3;
    }
    if (argc < 2)
    {
        int language = xj380_read_language();
        const char *title = xapi_Translate(language, "linux_gui.choose", "Choose a Linux application");
        long result = long(xapi_FileDialog(XAPI_FILE_DIALOG_OPEN, const_cast<char *>(title),
                                          const_cast<char *>("/apps"), selected, sizeof(selected)));
        if (result < 0)
            return linuxgui::failure("linux_gui.picker_failed", "The application chooser could not open.");
        if (result != 0 || !selected[0]) return 0;
    }
    if (!arguments[0] || arguments[0][0] != '/')
        return linuxgui::failure("linux_gui.absolute_path", "Choose an application with an absolute path.");

    if (descriptor)
    {
        struct Metadata
        {
            linuxgui::DesktopEntry entry;
            char text[16385], storage[16384], resolved[4096], trial[4096];
            char *argv[128];
        };
        // Kept through exec: argv and cwd point into this allocation. Every
        // failure exits this short-lived launcher and releases its address space.
        auto *metadata = static_cast<Metadata *>(calloc(1, sizeof(Metadata)));
        if (!metadata || xj380_ensure_file_access(arguments[0], XFA_READ) < 0)
            return linuxgui::failure("linux_gui.access_denied", "The requested file access was not granted.");
        int fd = open(arguments[0], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        struct stat info = {}; bool valid = fd >= 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
                                         info.st_size > 0 && info.st_size <= 16384;
        size_t used = 0;
        while (valid && used < size_t(info.st_size))
        {
            ssize_t count = read(fd, metadata->text + used, size_t(info.st_size) - used);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { valid = false; break; }
            used += size_t(count);
        }
        if (fd >= 0) close(fd);
        if (!valid || !metadata->entry.parse(metadata->text, used) ||
            !metadata->entry.arguments(arguments[0], arguments + 1, metadata->storage,
                                        sizeof(metadata->storage), metadata->argv, 128))
            return linuxgui::failure("linux_gui.desktop_invalid", "The application shortcut is invalid or unsupported.");
        if (metadata->entry.directory[0]) directory = metadata->entry.directory;
        auto exists = [](const char *path, void *) -> bool
        { struct stat value = {}; return stat(path, &value) == 0 && S_ISREG(value.st_mode); };
        if (!shell_resolve_command(metadata->argv[0], getenv("PATH"), directory,
                                    metadata->resolved, sizeof(metadata->resolved), exists, nullptr) ||
            (metadata->entry.try_exec[0] &&
             !shell_resolve_command(metadata->entry.try_exec, getenv("PATH"), directory,
                                      metadata->trial, sizeof(metadata->trial), exists, nullptr)))
            return linuxgui::failure("linux_gui.exec_failed", "The application could not be opened.");
        metadata->argv[0] = metadata->resolved;
        arguments = metadata->argv;
        terminal = metadata->entry.terminal;
    }

    // Follow the ordinary native file-access workflow. Do not request a role
    // upgrade. All prompts finish before deriving the UID and runtime paths.
    const bool wine = !strcmp(arguments[0], "/usr/bin/xj380-wine");
    if (wine && (!arguments[1] || arguments[1][0] != '/'))
        return linuxgui::failure("linux_gui.absolute_path", "Choose an application with an absolute path.");
    if (xj380_ensure_file_access(arguments[0], XFA_READ) < 0 ||
        (wine && xj380_ensure_file_access(arguments[1], XFA_READ) < 0) ||
        (directory && xj380_ensure_file_access(directory, XFA_READ) < 0) ||
        xj380_ensure_file_access("/tmp", XFA_READ | XFA_WRITE) < 0)
        return linuxgui::failure("linux_gui.access_denied", "The requested file access was not granted.");
    linuxgui::Runtime runtime(uint32_t(linuxgui::call(102)));
    if (runtime.prepare() < 0)
        return linuxgui::failure("linux_gui.runtime_failed", "The private display directory is unavailable.");
    long ready = runtime.probe();
    if (ready != 0)
    {
        if (ready == -13)
            return linuxgui::failure("linux_gui.peer_failed", "The local display service has a different owner.");
        char service[] = "/apps/system/wayland/wayland.elf";
        char *service_arguments[] = {service, runtime.socket_path, nullptr};
        long child = long(xapi_SpawnInherited(service, service_arguments));
        if (child <= 0)
            return linuxgui::failure("linux_gui.display_failed", "The local display service could not start.");
        for (unsigned attempt = 0; attempt < 500; ++attempt)
        {
            ready = runtime.probe();
            if (!ready || ready == -13) break;
            int status = 0;
            if (child > 0 && waitpid(int(child), &status, WNOHANG) == child) child = -1;
            xapi_Sleep(20);
        }
        // A concurrent launcher may have won the bind after this child's exit.
        // Recheck the actual endpoint; never kill a shared service on failure.
        ready = runtime.probe();
        if (ready < 0)
            return linuxgui::failure("linux_gui.display_failed", "The local display service is unavailable.");
    }
    if (setenv("XDG_RUNTIME_DIR", runtime.directory, 1) < 0 ||
        setenv("WAYLAND_DISPLAY", "wayland-0", 1) < 0 ||
        setenv("XDG_SESSION_TYPE", "wayland", 1) < 0 || unsetenv("WAYLAND_SOCKET") < 0)
        return linuxgui::failure("linux_gui.environment_failed", "The application environment could not be prepared.");

    // Electron uses this hint to choose Wayland when launched without an
    // explicit --ozone-platform argument. Other Linux applications ignore it.
    if (setenv("ELECTRON_OZONE_PLATFORM_HINT", "wayland", 1) < 0)
        return linuxgui::failure("linux_gui.environment_failed", "The application environment could not be prepared.");

    // Let GTK match the cached input modules to the display backend.
    // Explicit GTK_IM_MODULE and GTK_IM_MODULE_FILE overrides still win.
    const char *im_cache = "/usr/lib/gtk-3.0/3.0.0/immodules.cache";
    if (!getenv("GTK_IM_MODULE_FILE") && access(im_cache, R_OK) == 0 &&
        setenv("GTK_IM_MODULE_FILE", im_cache, 0) < 0)
        return linuxgui::failure("linux_gui.environment_failed", "The application environment could not be prepared.");

    // Xwayland is an optional, separately staged Linux runtime. Never inherit
    // an unrelated desktop's DISPLAY or authority into this private session.
    if (unsetenv("DISPLAY") < 0 || unsetenv("XAUTHORITY") < 0)
        return linuxgui::failure("linux_gui.environment_failed", "The application environment could not be prepared.");
    const bool has_x11 = access("/usr/bin/Xwayland", F_OK) == 0;
    if (wine && !has_x11)
        return linuxgui::failure("linux_gui.x11_failed", "The X11 display service could not start.");
    if (has_x11)
    {
        linuxgui::X11Ready status = {};
        long available = linuxgui::x11_probe(runtime, status);
        if (available && available != -13)
        {
            char service[] = "/apps/system/x11/x11.elf";
            char *args[] = {service, nullptr};
            long child = long(xapi_SpawnInherited(service, args));
            if (child > 0)
            {
                linuxgui::X11StartupProbe probe;
                available = linuxgui::wait_for_x11_startup(
                    [&]() { return probe.check(runtime, status); },
                    [&]() {
                        int exited = 0;
                        if (child > 0 && waitpid(int(child), &exited, WNOHANG) == child) child = -1;
                    },
                    [](unsigned delay_ms) { xapi_Sleep(delay_ms); });
            }
        }
        if (available)
            return linuxgui::failure("linux_gui.x11_failed", "The X11 display service could not start.");
        char display[24], authority[128];
        snprintf(display, sizeof(display), ":%u", status.display);
        snprintf(authority, sizeof(authority), "%s/xauth-%u", runtime.directory, status.pid);
        if (setenv("DISPLAY", display, 1) < 0 || setenv("XAUTHORITY", authority, 1) < 0 ||
            !linuxgui::x11_render_environment(status))
            return linuxgui::failure("linux_gui.environment_failed", "The application environment could not be prepared.");
    }

    UserInfo owner = {};
    xapi_GetCurrentUser(&owner);
    owner.name[sizeof(owner.name) - 1] = 0;
    if (!owner.name[0])
        return linuxgui::failure("linux_gui.environment_failed", "The application environment could not be prepared.");
    if (!getenv("HOME") || !getenv("HOME")[0])
    {
        char home[128];
        int length = snprintf(home, sizeof(home), "/users/%s", owner.name);
        if (length < 0 || size_t(length) >= sizeof(home) || setenv("HOME", home, 1) < 0)
            return linuxgui::failure("linux_gui.environment_failed", "The application environment could not be prepared.");
    }
    if (setenv("USER", owner.name, 0) < 0 || setenv("LOGNAME", owner.name, 0) < 0 ||
        (!getenv("PATH") && setenv("PATH", "/usr/bin:/bin", 1) < 0))
        return linuxgui::failure("linux_gui.environment_failed", "The application environment could not be prepared.");
    linuxgui::redirect_output(runtime, getenv("HOME"));
    if (chdir(directory ? directory : getenv("HOME")) < 0)
        return linuxgui::failure("linux_gui.directory_failed", "The application's working directory could not be opened.");
    if (terminal)
    {
        char path[] = "/apps/busyterm/busyterm.elf";
        char *args[132] = {path, const_cast<char *>("--execute"), nullptr};
        unsigned count = 2;
        for (unsigned i = 0; arguments[i]; ++i) args[count++] = arguments[i];
        args[count] = nullptr;
        execve(path, args, environ);
        return linuxgui::failure("linux_gui.exec_failed", "The application could not be opened.");
    }
    // Replace the Visitor launcher in place so the application keeps its
    // credentials and the explicitly redirected standard descriptors.
    execve(arguments[0], arguments, environ);
    return linuxgui::failure("linux_gui.exec_failed", "The application could not be opened.");
}
