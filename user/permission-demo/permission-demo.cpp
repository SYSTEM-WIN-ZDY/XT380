#include <x3api.h>
#include <xtext_layout.h>
#include <xpermissions.h>
#include <xi18n.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <errno.h>

// Keep all probes below the SDK's permission helpers. Otherwise an automatic
// retry could hide the difference between selecting a path and authorizing I/O.
static const char *SELF = "/apps/permission-demo/permission-demo.elf";
static const char *SHARED = "/system/resources/icon/folder.png";
static const char *SYSTEM_DATA = "/system/activept.cfk";
static HDLE window;
static char selected[512];
static char lines[64][144];
static char display_lines[64][144];
static int language;

static const char *tr(const char *key, const char *fallback = NULL)
{
    return xapi_Translate(language, key, fallback);
}
static unsigned line_count;
static unsigned event_read, event_write;
struct Click { int x, y; };
static Click events[32];
static bool redraw = true;

static unsigned current_mask()
{
    UserPermisson p = {};
    return xapi_GetCurrentPermissions(&p) == 0 ? user_permission_mask(p) : 255;
}

static void binary(unsigned mask, char out[8])
{
    for (unsigned i = 0; i < 7; ++i) out[i] = mask & (XPERM_R >> i) ? '1' : '0';
    out[7] = 0;
}

static const char *role(UserType type)
{
    static const char *names[] = {"Root", "System", "Admin", "Visitor", "Custom"};
    return type >= XUT_Root && type <= XUT_Custom ? names[type] : "Invalid";
}

static void log(const char *message, const char *display = NULL)
{
    unsigned slot = line_count++ % 64;
    snprintf(lines[slot], sizeof(lines[0]), "%s", message);
    snprintf(display_lines[slot], sizeof(display_lines[0]), "%s", display ? display : message);
    char serial[208];
    snprintf(serial, sizeof(serial), "PERMISSION_DEMO pid=%d mask=%u %s\n", getpid(), current_mask(), message);
    xapi_OutputSerial(serial);
    redraw = true;
}

static void result(const char *operation, INT64 value)
{
    char message[144], bits[8];
    binary(value > 0 && value <= XPERM_ALL ? (unsigned)value : 0, bits);
    const char *state = value > 0 || value == -EACCES ? " (denied/unavailable)" :
                        value < 0 ? " (error)" : " (OK)";
    snprintf(message, sizeof(message), "%s: result=%lld missing=%s mask=%u%s", operation, (long long)value, bits,
             current_mask(), state);
    log(message);
}

static int raw_open(const char *path, int flags)
{
    return (int)(INT64)enter_syscall(SYS_OPEN, (UINT64)path, flags, 0600, 0, 0, 0);
}

static INT64 raw_read(const char *path)
{
    int fd = raw_open(path, O_RDONLY);
    if (fd < 0) return fd;
    char data[64];
    INT64 amount = (INT64)enter_syscall(SYS_READ, fd, (UINT64)data, sizeof(data), 0, 0, 0);
    enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
    return amount;
}

static void probe_read(const char *name, const char *path)
{
    INT64 access = xapi_RequestFileAccess(path, XFA_READ);
    result(name, access);
    if (access != 0) return;
    INT64 amount = raw_read(path);
    char message[144];
    snprintf(message, sizeof(message), "%s: raw read returned %lld bytes (contents are not logged)", name,
             (long long)amount);
    log(message);
}

static void create_probe(const char *path, bool remove_after)
{
    log("Write probe: exclusive creation; an existing file will never be replaced.", tr("permission_demo.history.exclusive_creation"));
    INT64 access = xapi_RequestFileAccess(path, XFA_WRITE | XFA_CREATE | XFA_EXCLUSIVE);
    result("authorize new file", access);
    if (access != 0) return;
    int fd = raw_open(path, O_CREAT | O_EXCL | O_WRONLY);
    if (fd < 0) { result("exclusive open", fd); return; }
    static const char data[] = "XJ380 permission demo: disposable test data.\n";
    INT64 amount = (INT64)enter_syscall(SYS_WRITE, fd, (UINT64)data, sizeof(data) - 1, 0, 0, 0);
    INT64 closed = (INT64)enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
    result("write test data", amount == (INT64)sizeof(data) - 1 && closed == 0 ? 0 : -EIO);
    if (remove_after)
        result("remove only our new probe", (INT64)enter_syscall(SYS_UNLINK, (UINT64)path, 0, 0, 0, 0, 0));
    else log(path);
}

static void baseline()
{
    unsigned before = current_mask();
    char path[256];
    snprintf(path, sizeof(path), "/apps/permission-demo/baseline-%d-%llu.txt", getpid(),
             (unsigned long long)xapi_GetTimeNano());
    log("Baseline performs raw I/O without permission prompts.", tr("permission_demo.history.baseline_raw"));
    int fd = raw_open(path, O_CREAT | O_EXCL | O_RDWR);
    bool own = fd >= 0;
    if (own)
    {
        char written = 'p', readback = 0;
        own = (INT64)enter_syscall(SYS_WRITE, fd, (UINT64)&written, 1, 0, 0, 0) == 1 &&
              (INT64)enter_syscall(SYS_LSEEK, fd, 0, SEEK_SET, 0, 0, 0) == 0 &&
              (INT64)enter_syscall(SYS_READ, fd, (UINT64)&readback, 1, 0, 0, 0) == 1 && readback == written;
        enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
        enter_syscall(SYS_UNLINK, (UINT64)path, 0, 0, 0, 0, 0);
    }
    log(own ? "PASS: own directory R/W create, write and read" : "FAIL: own directory R/W");
    INT64 shared = raw_read(SHARED), system = raw_read(SYSTEM_DATA);
    char message[144];
    snprintf(message, sizeof(message), "Raw shared read=%lld; system read=%lld (Visitor expects >0, -13)",
             (long long)shared, (long long)system);
    log(message);
    UserInfo user = {};
    xapi_GetCurrentUser(&user);
    snprintf(path, sizeof(path), "/users/%s/settings.json", user.name);
    snprintf(message, sizeof(message), "Own settings read=%lld (Visitor expects >0; no CS needed)",
             (long long)raw_read(path));
    log(message);
    log(before == current_mask() ? "PASS: probes did not change permissions" : "FAIL: mask changed during raw probes");
}

static void spawn(const char *mode, bool inherit)
{
    char *args[] = {(char *)SELF, (char *)mode, NULL};
    INT64 pid = (INT64)enter_syscall(inherit ? XAPI_SPAWN_INHERITED : XAPI_RUN_ARGS,
                                   (UINT64)SELF, (UINT64)args, 0, 0, 0, 0);
    char message[144];
    snprintf(message, sizeof(message), "Spawn %s: pid/result=%lld; parent mask=%u", mode, (long long)pid,
             current_mask());
    log(message);
}

static void export_report()
{
    char path[256];
    snprintf(path, sizeof(path), "/apps/permission-demo/report-%d-%llu.txt", getpid(),
             (unsigned long long)xapi_GetTimeNano());
    INT64 access = xapi_RequestFileAccess(path, XFA_WRITE | XFA_CREATE | XFA_EXCLUSIVE);
    if (access != 0) { result("report access", access); return; }
    log("Exporting the visible history plus earlier entries (up to 64); no file contents are included.", tr("permission_demo.history.exporting"));
    int fd = raw_open(path, O_CREAT | O_EXCL | O_WRONLY);
    if (fd < 0) { result("report create", fd); return; }
    UserInfo user = {};
    xapi_GetCurrentUser(&user);
    char heading[256], bits[8];
    binary(current_mask(), bits);
    int length = snprintf(heading, sizeof(heading), "XJ380 permission demo\nPID=%d PPID=%d owner=%s type=%s mask=%s\n",
                          getpid(), getppid(), user.name, role(user.user_type), bits);
    bool ok = (INT64)enter_syscall(SYS_WRITE, fd, (UINT64)heading, length, 0, 0, 0) == length;
    unsigned first = line_count > 64 ? line_count - 64 : 0;
    for (unsigned i = first; ok && i < line_count; ++i)
    {
        length = snprintf(heading, sizeof(heading), "%s\n", lines[i % 64]);
        ok = (INT64)enter_syscall(SYS_WRITE, fd, (UINT64)heading, length, 0, 0, 0) == length;
    }
    INT64 closed = (INT64)enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
    result("export report", ok && closed == 0 ? 0 : -EIO);
    log(path);
}

static void action(unsigned id)
{
    if (id < 7)
    {
        result("request one bit", xapiRequestPermissions(user_permissions_from_mask(XPERM_R >> id)));
        return;
    }
    char path[512];
    switch (id - 7)
    {
    case 0: baseline(); break;
    case 1:
        probe_read("shared resource / public read", SHARED);
        if (xapi_QueryFileAccess(SHARED, XFA_READ) == 0) xapi_SetIcon(window, (char *)SHARED);
        break;
    case 2:
    {
        UserInfo user = {};
        xapi_GetCurrentUser(&user);
        snprintf(path, sizeof(path), "/users/%s/settings.json", user.name);
        probe_read("own settings / public read", path);
        result("own settings write query / CS", xapi_QueryFileAccess(path, XFA_WRITE));
        break;
    }
    case 3:
    {
        INT64 access = xapi_RequestFileAccess("/system", XFA_LIST);
        result("system listing / SV", access);
        if (access != 0) break;
        int fd = raw_open("/system", O_RDONLY | O_DIRECTORY);
        struct dirent entries[4];
        INT64 got = fd < 0 ? fd : (INT64)enter_syscall(SYS_GETDENTS64, fd, (UINT64)entries, sizeof(entries), 0, 0, 0);
        if (fd >= 0) enter_syscall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
        result("list directory entries", got < 0 ? got : 0);
        break;
    }
    case 4: probe_read("system data / SR", SYSTEM_DATA); break;
    case 5:
        snprintf(path, sizeof(path), "/system/permission-demo-%d-%llu.txt", getpid(),
                 (unsigned long long)xapi_GetTimeNano());
        create_probe(path, true);
        break;
    case 6:
    {
        unsigned before = current_mask();
        path[0] = 0;
        INT64 value = (INT64)xapi_FileDialog(XAPI_FILE_DIALOG_OPEN, (char *)tr("permission_demo.picker_open"),
                                           selected[0] ? selected : (char *)SYSTEM_DATA, path, sizeof(path));
        if (value < 0) result("picker", value);
        else if (path[0])
        {
            snprintf(selected, sizeof(selected), "%s", path);
            log("Selected a path; no file data has been read.", tr("permission_demo.history.path_selected"));
            result("selected read query", xapi_QueryFileAccess(selected, XFA_READ));
        }
        else log("Picker cancelled; the previous selection was kept.", tr("permission_demo.history.picker_cancelled"));
        log(before == current_mask() ? "PASS: picker did not grant any permission" : "FAIL: picker changed the mask");
        break;
    }
    case 7:
        if (!selected[0]) log("Choose a file first.", tr("permission_demo.history.choose_first"));
        else probe_read("selected file read", selected);
        break;
    case 8:
    {
        char initial[256];
        snprintf(initial, sizeof(initial), "/apps/permission-demo/save-%d-%llu.txt", getpid(),
                 (unsigned long long)xapi_GetTimeNano());
        path[0] = 0;
        INT64 value = (INT64)xapi_FileDialog(XAPI_FILE_DIALOG_SAVE, (char *)tr("permission_demo.picker_save"), initial,
                                           path, sizeof(path));
        if (value < 0) result("save picker", value);
        else if (path[0]) create_probe(path, false);
        else log("Save picker cancelled; no file was created.", tr("permission_demo.history.save_cancelled"));
        break;
    }
    case 9:
        result("request all (R W CS NV SV SR SW)", xapiRequestPermissions(user_permissions_from_mask(XPERM_ALL)));
        break;
    case 10: result("lift Admin", xapi_LiftPermissions(XUT_Admin)); break;
    case 11:
        result("switch Visitor", xapi_LiftPermissions(XUT_Visitor));
        xj380_reset_permission_prompts();
        break;
    case 12: spawn("--child", false); break;
    case 13:
        spawn("--queue-cs", false);
        spawn("--queue-nv", false);
        log("Two children request independently; compare PID and the single visible dialog.", tr("permission_demo.history.queue_children"));
        break;
    case 14:
    {
        pid_t pid = fork();
        if (pid == 0)
        {
            char *args[] = {(char *)SELF, (char *)"--inherit", NULL};
            execve(SELF, args, environ);
            xapi_Exit(1);
        }
        result("fork child launched (see child mask)", pid < 0 ? pid : 0);
        break;
    }
    case 15: export_report(); break;
    case 16:
        if (!selected[0]) log("Choose a file first.", tr("permission_demo.history.choose_first"));
        else result("query only; no consent", xapi_QueryFileAccess(selected, XFA_READ));
        break;
    case 17: spawn("--inherit-spawn", true); break;
    case 18: result("special: read pictures", xapi_RequestSpecialPermission(XSPT_ReadPicture)); break;
    case 19: result("special: write pictures", xapi_RequestSpecialPermission(XSPT_WritePicture)); break;
    case 20: result("special: delete pictures", xapi_RequestSpecialPermission(XSPT_DeletePicture)); break;
    case 21:
    {
        UserInfo user = {};
        xapi_GetCurrentUser(&user);
        snprintf(path, sizeof(path), "/users/%s/picture", user.name);
        log("Album queries do not request permissions; expected 0 or -13 for each independent operation.", tr("permission_demo.history.album_queries"));
        result("album read/list query", xapi_QueryFileAccess(path, XFA_READ | XFA_LIST));
        result("album write query", xapi_QueryFileAccess(path, XFA_WRITE));
        result("album delete query", xapi_QueryFileAccess(path, XFA_REMOVE));
        log("Ordinary Visitor/Root masks do not override album decisions. Picker selection never grants them.", tr("permission_demo.history.album_policy"));
        break;
    }
    case 22:
        spawn("--queue-special-read", false);
        spawn("--queue-special-write", false);
        log("Special children share this executable's persisted decisions; only undecided items display.", tr("permission_demo.history.special_children"));
        break;
    case 23: spawn("--recheck-special", false); break;
    }
    // Pointer/key events queued during a synchronous prompt belong to the old
    // view. They must not trigger another operation after consent or refusal.
    __atomic_store_n(&event_read, __atomic_load_n(&event_write, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
}

static const char *button_keys[] = {
    "permission_demo.button.baseline",
    "permission_demo.button.shared",
    "permission_demo.button.settings",
    "permission_demo.button.list_system",
    "permission_demo.button.read_system",
    "permission_demo.button.write_system",
    "permission_demo.button.choose_file",
    "permission_demo.button.read_selected",
    "permission_demo.button.save_new",
    "permission_demo.button.request_all",
    "permission_demo.button.admin",
    "permission_demo.button.visitor",
    "permission_demo.button.new_child",
    "permission_demo.button.queue_children",
    "permission_demo.button.fork_exec",
    "permission_demo.button.export_report",
    "permission_demo.button.query_selected",
    "permission_demo.button.spawn_inherited",
    "permission_demo.button.album_read",
    "permission_demo.button.album_write",
    "permission_demo.button.album_delete",
    "permission_demo.button.album_probe",
    "permission_demo.button.queue_special",
    "permission_demo.button.reuse_special",
};

static void draw_text(int x, int y, const char *text, UINT32 color = 0x233247ff)
{
    xtext_draw_ui_rect(window, x, y, 944 - x, 18, text, 11, color, XTEXT_ALIGN_LEFT, 9);
}

static void paint()
{
    xapi_DrawRect(window, 0, 26, 960, 580, 0xf3f6fbff, true);
    UserInfo user = {};
    xapi_GetCurrentUser(&user);
    char header[256], bits[8];
    binary(current_mask(), bits);
    snprintf(header, sizeof(header), tr("permission_demo.identity"), getpid(), getppid(),
             user.name, role(user.user_type), bits, current_mask());
    draw_text(20, 42, header);
    xtext_draw_ui_wrapped_rect(window, 20, 64, 920, 30, tr("permission_demo.bits_help"), 10, 0x233247ff, 8);
    static const char *names[] = {"permission_demo.bit.0", "permission_demo.bit.1", "permission_demo.bit.2", "permission_demo.bit.3", "permission_demo.bit.4", "permission_demo.bit.5", "permission_demo.bit.6"};
    for (unsigned i = 0; i < 7; ++i)
    {
        int x = 20 + i * 132;
        xapi_DrawRect(window, x, 98, x + 120, 132, current_mask() & (XPERM_R >> i) ? 0xd6edddff : 0xe2e7efff, true);
        xtext_draw_ui_wrapped_rect(window, x + 4, 98, 112, 34, tr(names[i]), 11, 0x233247ff, 9);
    }
    for (unsigned i = 0; i < sizeof(button_keys) / sizeof(button_keys[0]); ++i)
    {
        int x = 20 + (i % 4) * 230, y = 150 + (i / 4) * 40;
        xapi_DrawRect(window, x, y, x + 218, y + 32, 0xdde7f6ff, true);
        xtext_draw_ui_wrapped_rect(window, x + 6, y, 206, 32, tr(button_keys[i]), 11, 0x233247ff, 8);
    }
    snprintf(header, sizeof(header), tr("permission_demo.selected"), selected[0] ? selected : tr("permission_demo.none"));
    draw_text(20, 398, header);
    xapi_DrawRect(window, 16, 422, 944, 546, 0xffffffff, true);
    unsigned first = line_count > 6 ? line_count - 6 : 0;
    for (unsigned i = first; i < line_count; ++i) draw_text(24, 430 + (i - first) * 18, display_lines[i % 64]);
    xtext_draw_ui_wrapped_rect(window, 20, 548, 920, 30, tr("permission_demo.footer"), 10, 0x596b82ff, 8);
    xapi_RefreshWindow(window);
    redraw = false;
}

static void on_message(UINT64 type, UINT64 high, UINT64 low)
{
    if (type != MSG_LBUTTON) return;
    unsigned write = __atomic_load_n(&event_write, __ATOMIC_RELAXED), next = (write + 1) % 32;
    if (next == __atomic_load_n(&event_read, __ATOMIC_ACQUIRE)) return;
    events[write] = {(int)high, (int)low};
    __atomic_store_n(&event_write, next, __ATOMIC_RELEASE);
}

extern "C" int main(int argc, char **argv, char **)
{
    // The language snapshot performs no I/O; do not load settings/icons. A fresh test must still
    // expose the exact Visitor baseline before its first user action.
    xj380_set_automatic_permissions(false);
    language = xapi_GetLanguage();
    const char *mode = argc > 1 && argv[1] ? argv[1] : "";
    XWINDOW info = {};
    info.width = 960;
    info.height = 580;
    info.title = (char *)tr("permission_demo.title");
    info.sets = XWIN_NORMAL;
    xapi_CreateWindow(&window, &info);
    if (!window) return 1;
    SetMsgPrcor(window, on_message);
    UserInfo user = {};
    xapi_GetCurrentUser(&user);
    char message[144];
    snprintf(message, sizeof(message), "Started %s: type=%s mask=%u", mode[0] ? mode : "normally", role(user.user_type),
             current_mask());
    log(message);
    paint();
    if (!strcmp(mode, "--queue-cs") || !strcmp(mode, "--queue-nv"))
    {
        unsigned bit = !strcmp(mode, "--queue-cs") ? XPERM_CS : XPERM_NV;
        log("Queue child: sending one request now. See PID in the trusted prompt.", tr("permission_demo.history.queue_child"));
        result("queue child request", xapiRequestPermissions(user_permissions_from_mask(bit)));
    }
    if (!strcmp(mode, "--queue-special-read") || !strcmp(mode, "--queue-special-write"))
        result("special queue child", xapi_RequestSpecialPermission(!strcmp(mode, "--queue-special-read") ?
                                                                   XSPT_ReadPicture : XSPT_WritePicture));
    if (!strcmp(mode, "--recheck-special"))
        for (uint64_t id = XSPT_ReadPicture; id <= XSPT_DeletePicture; ++id)
            result("new process special decision", xapi_RequestSpecialPermission(id));
    for (;;)
    {
        unsigned read = __atomic_load_n(&event_read, __ATOMIC_RELAXED);
        if (read != __atomic_load_n(&event_write, __ATOMIC_ACQUIRE))
        {
            Click click = events[read];
            __atomic_store_n(&event_read, (read + 1) % 32, __ATOMIC_RELEASE);
            if (click.y >= 98 && click.y <= 132 && click.x >= 20)
            {
                unsigned index = (click.x - 20) / 132;
                if (index < 7 && (click.x - 20) % 132 <= 120) action(index);
            }
            else if (click.y >= 150 && click.y < 382 && click.x >= 20)
            {
                unsigned column = (click.x - 20) / 230, row = (click.y - 150) / 40;
                unsigned index = row * 4 + column;
                if (column < 4 && (click.x - 20) % 230 <= 218 && (click.y - 150) % 40 <= 32 &&
                    index < sizeof(button_keys) / sizeof(button_keys[0])) action(7 + index);
            }
        }
        if (redraw) paint();
        xapi_Sleep(10);
    }
}
