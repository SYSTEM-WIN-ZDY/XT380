#include <xtext_layout.h>
#include <x3api.h>
#include <xlaunch.h>
#include <xshortcut.h>
#include <xpermissions.h>
#include <krlibc.h>
#include "fm_proto.h"
#include <libsys.h>
#include <xposix/errno.h>
#include <xposix/sys/stat.h>
#include "fm_events.h"

char current_path[1024] = "/";
char path_his[20][1024];
int path_p = 0;
int path_r = 0;

HDLE handle;
int fmr_width = FMR_X;
int fmr_height = FMR_Y;

static FmEventQueue events;
static int cached_language = XJ380_LANGUAGE_ZH_CN;
static UINT64 double_click_timeout;

UINT64 fm_double_click_timeout_ns() { return double_click_timeout; }

static void load_preferences()
{
    cached_language = xj380_read_language();
    UINT64 timeout = xj380_read_setting_number("mouse_double_click", XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS);
    if (timeout < XJ380_MOUSE_DOUBLE_CLICK_MIN_MS) timeout = XJ380_MOUSE_DOUBLE_CLICK_MIN_MS;
    if (timeout > XJ380_MOUSE_DOUBLE_CLICK_MAX_MS) timeout = XJ380_MOUSE_DOUBLE_CLICK_MAX_MS;
    double_click_timeout = timeout * 1000000ULL;
}

char *fm_tr(const char *key, const char *fallback)
{
    return (char *)xapi_Translate(cached_language, key, fallback);
}

void fm_refresh_context_menu()
{
    RightMenuItem rmi[8];
    if (fm_is_mount_view())
    {
        rmi[0].text = fm_tr("fmanager.ui.refresh", "刷新");
        rmi[0].CRLid = FM_CMD_REFRESH;
        rmi[1].text = fm_tr("fmanager.ui.properties", "属性");
        rmi[1].CRLid = FM_CMD_PROPERTIES;
        xapi_RegisterRightButtonMenu(handle, rmi, 2);
        return;
    }
    rmi[0].text = fm_tr("fmanager.ui.new_folder", "新建文件夹");
    rmi[0].CRLid = FM_CMD_NEW_FOLDER;
    rmi[1].text = fm_tr("fmanager.ui.rename", "重命名");
    rmi[1].CRLid = FM_CMD_RENAME;
    rmi[2].text = fm_tr("fmanager.ui.delete", "删除");
    rmi[2].CRLid = FM_CMD_DELETE;
    rmi[3].text = fm_tr("fmanager.ui.copy", "复制");
    rmi[3].CRLid = FM_CMD_COPY;
    rmi[4].text = fm_tr("fmanager.ui.cut", "剪切");
    rmi[4].CRLid = FM_CMD_CUT;
    rmi[5].text = fm_tr("fmanager.ui.paste", "粘贴");
    rmi[5].CRLid = FM_CMD_PASTE;
    rmi[6].text = fm_tr("shortcut.ui.create", "创建快捷方式");
    rmi[6].CRLid = FM_CMD_CREATE_SHORTCUT;
    rmi[7].text = fm_tr("fmanager.ui.properties", "属性");
    rmi[7].CRLid = FM_CMD_PROPERTIES;
    xapi_RegisterRightButtonMenu(handle, rmi, 8);
}

static void refresh_fmanager_language()
{
    xapi_SetWindowTitle(handle, fm_tr("fmanager.ui.file_manager", "文件管理器"));
    fm_refresh_context_menu();
    need_paint = true;
}

void fmanager_MessagePrcor(UINT64 type, UINT64 high, UINT64 low)
{
    UINT64 timestamp_ns = 0;
    bool timed = xapi_DecodePointerMessage(&type, &high, &low, &timestamp_ns, 0);
    if (type != MSG_PASTE && type != MSG_EDIT && type != MSG_LBUTTON && type != MSG_ROLLER &&
        type != MSG_RBUTTON && type != MSG_CRL && type != MSG_SPCHAR && type != MSG_KEYDOWN &&
        type != MSG_RESIZE && type != MSG_LBUTTON_PRESS && type != MSG_LBUTTONUP && type != MSG_MOVE &&
        type != MSG_POINTER_CANCEL) return;
    if (!timed && type == MSG_LBUTTON) timestamp_ns = fm_clock_ns();
    FmEvent event = {type, high, low, timestamp_ns};
    while (!events.push(event)) xapi_Sleep(1); // Backpressure preserves clicks and commands.
}

static void process_event(const FmEvent &event)
{
    UINT64 Type = event.type, hData = event.high, lData = event.low;
    switch (Type)
    {
    case MSG_POINTER_CANCEL:
        fm_scrollbar_release();
        fm_reset_click();
        yicixing_lock = false;
        break;
    case MSG_PASTE: fm_receive_paste(hData); break;
    case MSG_EDIT: {
        XClipInfo request;
        if (xapi_GetPasteInfo(lData, &request) < 0 || request.window != handle)
        {
            xapi_FinishPaste(lData, 0);
            break;
        }
        if (hData == XCLIP_EDIT_COPY) fm_copy_selected(false);
        if (hData == XCLIP_EDIT_CUT) fm_copy_selected(true);
        xapi_FinishPaste(lData, 0);
        break;
    }
    case MSG_LBUTTON:
        register_click((int)hData, (int)lData, event.timestamp);
        break;
    case MSG_LBUTTON_PRESS: fm_scrollbar_press((int)hData, (int)lData); break;
    case MSG_LBUTTONUP: fm_scrollbar_release(); break;
    case MSG_MOVE: fm_scrollbar_move((int)hData, (int)lData); break;
    case MSG_ROLLER:
        register_scroll_wheel((int)hData);
        break;
    case MSG_RBUTTON:
        fm_select_item_at((int)hData, (int)lData);
        yicixing_lock = true;
        break;
    case MSG_CRL:
        process_crl(hData, lData);
        break;
    case MSG_SPCHAR:
        if ((char)(lData) == '\n') { fm_finish_inline_rename(); }
        break;
    case MSG_KEYDOWN:
        if (lData == XKEY_ENTER || lData == '\n') fm_finish_inline_rename();
        else if (lData == XKEY_F5)
        {
            load_preferences();
            refresh_fmanager_language();
            fm_cancel_inline_rename();
            fm_invalidate(FM_RELOAD | FM_LAYOUT);
        }
        break;
    case MSG_RESIZE:
        fm_cancel_inline_rename();
        fm_scrollbar_release();
        fm_reset_click();
        if (fm_is_mount_view()) choosing_index = -1;
        fmr_width = (int)hData;
        fmr_height = (int)lData;
        fm_clamp_scroll_base();
        need_duopage = file_count > fm_visible_rows();
        fm_invalidate(FM_LAYOUT);
        break;
    }
    return;
}

static const char *fm_error_text(INT64 ret);

static void fm_launch_file(char *path, const char *shortcut_target = NULL)
{
    INT64 result = xj380_launch_desktop_entry(path, NULL);
    if (result >= 0) return;
    char extension[32];
    if (get_file_type(shortcut_target ? shortcut_target : path, extension, sizeof(extension)) &&
        !strcmp(extension, "exe"))
    {
        const char *message;
        if (result == -ENOPKG)
            message = fm_tr("fmanager.ui.wine_missing", "未安装 Wine，无法打开 Windows 程序。");
        else if (result == -ENOEXEC)
            message = fm_tr("fmanager.ui.wine_invalid", "请选择有效的 64 位 Windows 应用程序。");
        else
            message = fm_error_text(result);
        fm_show_error(fm_tr("fmanager.ui.open_failed", "打开失败"), message);
    }
    else if (shortcut_target)
        fm_show_error(fm_tr("shortcut.ui.open_failed", "无法打开快捷方式"),
                      fm_tr(xj380_shortcut_error((int)result), "快捷方式无效。"));
}

static void fm_process_pending_events()
{
    FmEvent event;
    // Bound one batch so a continuous input stream cannot starve rendering.
    for (unsigned i = 0; i < FmEventQueue::Capacity && events.pop(&event); ++i)
    {
        // Navigation from the preceding event must be reflected before
        // this event resolves a row index or a file-operation target.
        fm_sync_directory();
        process_event(event);
        // Open immediately after the matching second click, before later
        // navigation events can change the directory behind its index.
        if (double_click)
        {
            double_click = false;
            int index = double_click_file_index;
            double_click_file_index = -1;
            if (index < 0 || index >= file_count) continue;
            if (file_dir_cache[index].filetype == 1)
            {
                const char *mount_path = fm_mount_path(index);
                record_current_path();
                if (mount_path) strcpy(current_path, mount_path);
                else if (!cat_path(file_dir_cache[index].filename))
                    fm_show_error(fm_tr("fmanager.ui.path_error", "路径错误"), fm_tr("fmanager.ui.the_path_is_too_long", "路径太长。"));
                file_count_base = 0;
                fm_invalidate(FM_RELOAD | FM_LAYOUT);
                // Later clicks belong to the newly opened directory.
                fm_reload_directory();
            }
            else
            {
                char file_path[1024];
                int length = snprintf(file_path, sizeof(file_path), "%s%s%s", current_path,
                                      strcmp(current_path, "/") == 0 ? "" : "/", file_dir_cache[index].filename);
                if (length > 0 && (size_t)length < sizeof(file_path))
                {
                    if (xj380_is_shortcut(file_path))
                    {
                        char target[XJ380_SHORTCUT_PATH_MAX];
                        int status = xj380_resolve_shortcut(file_path, target, sizeof(target));
                        struct stat info = {};
                        if (!status && stat(target, &info) < 0) status = -errno;
                        if (status < 0)
                        {
                            fm_show_error(fm_tr("shortcut.ui.open_failed", "无法打开快捷方式"),
                                          fm_tr(xj380_shortcut_error(status), "快捷方式无效。"));
                            continue;
                        }
                        if (S_ISDIR(info.st_mode))
                        {
                            record_current_path();
                            strcpy(current_path, target);
                            file_count_base = 0;
                            fm_invalidate(FM_RELOAD | FM_LAYOUT);
                            fm_reload_directory();
                            continue;
                        }
                        fm_launch_file(file_path, target);
                        continue;
                    }
                    char extension[32];
                    if (get_file_type(file_path, extension, sizeof(extension)) &&
                        (strcmp(extension, "zip") == 0 || strcmp(extension, "tar") == 0))
                    {
                        char *args[] = {(char *)"/apps/system/xarchive/xarchive.elf", file_path, NULL};
                        if ((INT64)xj380_launch_desktop_entry(args[0], args) < 0)
                            fm_show_error(fm_tr("fmanager.ui.open_failed", "打开失败"),
                                          fm_tr("fmanager.ui.cannot_start_the_archive_manager", "无法启动压缩文件管理器。"));
                    }
                    else fm_launch_file(file_path);
                }
            }
        }
    }
}

static void fm_set_initial_path(int argc, char *argv[])
{
    strcpy(current_path, "/");
    if (argc <= 0 || argv == NULL) return;

    // Shell launches include the executable in argv[0]; desktop directory
    // launches use the older XAPI convention of passing only the directory.
    const char *initial_path = argc > 1 ? argv[1] : argv[0];
    if (initial_path == NULL || initial_path[0] == '\0' || strlen(initial_path) >= sizeof(current_path)) return;
    if (argc == 1)
    {
        // A no-argument launch may supply the executable itself as argv[0].
        struct stat info = {};
        if (stat(initial_path, &info) < 0 || !S_ISDIR(info.st_mode)) return;
    }
    strcpy(current_path, initial_path);
}

static void fm_poll_shortcut_updates()
{
    static UINT64 next_poll;
    UINT64 now = fm_clock_ns();
    if (now < next_poll) return;
    next_poll = now + 1000000000ULL;
    if (fm_is_mount_view()) return;
    if (xj380_shortcut_icons_changed())
    {
        xj380_clear_shortcut_icons();
        fm_invalidate(FM_RELOAD | FM_LAYOUT);
    }
}

static int fmanager_main_impl(int argc, char *argv[], char *envp[])
{
    (void)envp;

    load_preferences();
    fm_set_initial_path(argc, argv);

    XWINDOW Winfo;
    Winfo.title  = fm_tr("fmanager.ui.file_manager", "文件管理器");
    Winfo.width  = FMR_X;
    Winfo.height = FMR_Y;
    Winfo.sets = XWIN_NORMAL | XWIN_SUPPORT_RESIZEABLE;
    xapi_CreateWindow(&handle, &Winfo);
    xapi_SetIcon(handle, "/system/resources/icon/folder.png");
    SetTimedMsgPrcor(handle, fmanager_MessagePrcor);
    xapi_ClipboardAttach(handle, XCLIP_STANDARD, XCLIP_FORMAT_BIT(XCLIP_FILES));
    memset(file_ti_index, 0, 2048 * sizeof(FILE_TYPEINFO_INDEX));

    paint_dir(current_path);

    // 初始化路径历史
    for (int i = 0; i < 20; i++) {
        memset(path_his[i], 0, 1024);
    }
    strcpy(path_his[0], "/");  // 初始路径为根目录
    path_p = 0;  // 当前位置指针
    path_r = 0;  // 最早位置指针

    fm_refresh_context_menu();

    while (1)
    {
        fm_process_pending_events();
        fm_poll_shortcut_updates();
        fm_render_pending();
        xapi_Sleep(1);
    }
}

extern "C" int fmanager_main_cpp(int argc, char *argv[], char *envp[]) asm("_Z4mainiPPcS0_");
extern "C" int fmanager_main_cpp(int argc, char *argv[], char *envp[])
{
    return fmanager_main_impl(argc, argv, envp);
}

static bool   g_transfer_cut         = false;
static bool g_inline_rename_active = false;
static UINT64 g_inline_rename_box = 0;
static char g_inline_rename_old_name[256];

static bool fm_copy_string(char *out, int out_size, const char *src)
{
    if (out == NULL || out_size <= 0) return false;
    out[0] = '\0';
    if (src == NULL) return false;

    int i = 0;
    while (src[i] != '\0' && i < out_size - 1)
    {
        out[i] = src[i];
        i++;
    }
    out[i] = '\0';
    return src[i] == '\0';
}

static bool fm_append_string(char *out, int out_size, const char *src)
{
    if (out == NULL || src == NULL || out_size <= 0) return false;
    int len = strlen(out);
    if (len >= out_size) return false;

    int i = 0;
    while (src[i] != '\0' && len + i < out_size - 1)
    {
        out[len + i] = src[i];
        i++;
    }
    out[len + i] = '\0';
    return src[i] == '\0';
}

static bool fm_join_path_checked(char *out, int out_size, const char *base, const char *name)
{
    if (out == NULL || out_size <= 0) return false;
    out[0] = '\0';
    if (base == NULL || name == NULL || name[0] == '\0') return false;
    if (!fm_copy_string(out, out_size, base)) return false;
    if (strcmp(out, "/") != 0 && !fm_append_string(out, out_size, "/")) return false;
    return fm_append_string(out, out_size, name);
}

static bool fm_name_is_valid(const char *name)
{
    if (name == NULL || name[0] == '\0') return false;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return false;
    return strchr(name, '/') == NULL && strchr(name, '\\') == NULL;
}

static bool fm_is_path_prefix(const char *path, const char *prefix)
{
    if (path == NULL || prefix == NULL) return false;
    int len = strlen(prefix);
    if (len <= 0) return false;
    return strcmp(path, prefix) == 0 || (strncmp(path, prefix, len) == 0 && path[len] == '/');
}

static bool fm_path_exists(const char *path)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    return stat(path, &st) == 0;
}

void fm_cancel_inline_rename()
{
    if (g_inline_rename_box != 0)
    {
        xapi_DeleteTextInputBox(g_inline_rename_box);
        fm_invalidate(FM_LIST); // Remove the native editor's pixels in the next completed frame.
    }
    g_inline_rename_box = 0;
    g_inline_rename_old_name[0] = '\0';
    g_inline_rename_active = false;
}

static INT64 fm_create_empty_file(const char *path)
{
    INT64 fd = (INT64)xapi_CreateFile((char *)path);
    if (fd < 0) return fd;
    enter_syscall(SYS_CLOSE, (UINT64)fd, 0, 0, 0, 0, 0);
    return 0;
}

static const char *fm_error_text(INT64 ret)
{
    if (ret == 0) return fm_tr("fmanager.ui.operation_completed", "操作成功。");
    if (ret < 0) ret = -ret;
    switch (ret)
    {
    case ENOENT: return fm_tr("fmanager.ui.path_does_not_exist", "路径不存在。");
    case EACCES: return fm_tr("fmanager.ui.permission_denied", "权限不足。");
    case EPERM: return fm_tr("fmanager.ui.permission_denied_or_file_system_rejected_the_operation", "权限不足或文件系统拒绝操作。");
    case EISDIR: return fm_tr("fmanager.ui.target_is_a_folder_and_cannot_be_handled_as_a_file", "目标是文件夹，不能按文件处理。");
    case ENOTDIR: return fm_tr("fmanager.ui.a_path_component_is_not_a_folder", "路径中的某一项不是文件夹。");
    case ENOTEMPTY: return fm_tr("fmanager.ui.folder_is_not_empty", "文件夹不是空的。");
    case EEXIST: return fm_tr("fmanager.ui.target_already_exists", "目标已经存在。");
    case ENOSPC: return fm_tr("fmanager.ui.not_enough_disk_space", "磁盘空间不足。");
    case EROFS: return fm_tr("fmanager.ui.target_file_system_is_read_only", "目标文件系统是只读的。");
    case EINVAL: return fm_tr("fmanager.ui.the_name_or_path_is_invalid", "输入的名称或路径无效。");
    case ENAMETOOLONG: return fm_tr("fmanager.ui.path_is_too_long", "路径太长。");
    case EIO: return fm_tr("fmanager.ui.disk_read_write_failed", "磁盘读写失败。");
    default: return fm_tr("fmanager.ui.the_file_system_returned_an_error", "文件系统返回了错误。");
    }
}

static bool fm_make_selected_path(char *out, int out_size, DirNode *out_node)
{
    DirNode selected_file;
    if (!fm_get_selected_file(&selected_file))
    {
        fm_show_error(fm_tr("fmanager.ui.no_item_selected", "未选择项目"), fm_tr("fmanager.ui.select_a_file_or_folder_first", "请先选择一个文件或文件夹。"));
        return false;
    }
    const char *mount_path = fm_mount_path(file_count_base + choosing_index);
    if (mount_path ? !fm_copy_string(out, out_size, mount_path) :
                     !fm_join_path_checked(out, out_size, current_path, selected_file.filename))
    {
        fm_show_error(fm_tr("fmanager.ui.path_error", "路径错误"), fm_tr("fmanager.ui.the_file_path_is_too_long_or_invalid", "文件路径过长或名称无效。"));
        return false;
    }
    if (out_node != NULL) *out_node = selected_file;
    return true;
}

bool fm_selected_path(char *out, int out_size, DirNode *out_node)
{
    return fm_make_selected_path(out, out_size, out_node);
}

static int fm_save_desktop_shortcut(const DirNode &node, const char *target, const char *icon)
{
    UserInfo user = {};
    xapi_GetCurrentUser(&user);
    user.name[sizeof(user.name) - 1] = '\0';
    char desktop[256];
    snprintf(desktop, sizeof(desktop), "/users/%s/desktop", user.name[0] ? user.name : "Root");
    if (xj380_ensure_file_access(desktop, XFA_WRITE | XFA_CREATE) < 0) return -errno;
    if (mkdir(desktop, 0755) < 0 && errno != EEXIST) return -errno;

    size_t base_length = strlen(node.filename);
    const char *extension = strrchr(node.filename, '.');
    if (node.filetype != 1 && extension && extension != node.filename &&
        (!strcasecmp(extension, ".elf") || !strcasecmp(extension, ".epf") || !strcasecmp(extension, ".exe") ||
         !strcasecmp(extension, ".jlo")))
        base_length = (size_t)(extension - node.filename);
    for (unsigned attempt = 0; attempt < 1000; ++attempt)
    {
        char name[256], suffix[32], path[XJ380_SHORTCUT_PATH_MAX];
        if (!attempt) strcpy(suffix, ".jlo");
        else snprintf(suffix, sizeof(suffix), " (%u).jlo", attempt);
        size_t length = base_length, suffix_length = strlen(suffix);
        if (length + suffix_length >= sizeof(name)) length = sizeof(name) - suffix_length - 1;
        // A long translated/Unicode filename must be shortened at a UTF-8 boundary.
        while (length && ((unsigned char)node.filename[length] & 0xc0) == 0x80) --length;
        memcpy(name, node.filename, length);
        memcpy(name + length, suffix, suffix_length + 1);
        if (!fm_join_path_checked(path, sizeof(path), desktop, name)) return -ENAMETOOLONG;
        int result = xj380_create_shortcut(path, target, icon);
        if (result != -EEXIST) return result;
    }
    return -EEXIST;
}

static void fm_create_shortcut()
{
    char target[XJ380_SHORTCUT_PATH_MAX], icon[XJ380_SHORTCUT_PATH_MAX] = {};
    DirNode node;
    if (!fm_selected_path(target, sizeof(target), &node)) return;
    fm_cancel_inline_rename();
    fm_reset_click();
    fm_render_pending();
    INT64 result = (INT64)xapi_FileDialog(XAPI_FILE_DIALOG_OPEN,
                                        fm_tr("shortcut.ui.choose_icon", "选择快捷方式图标"),
                                        (char *)"/system/resources/icon", icon, sizeof(icon));
    if (result >= 0 && !icon[0]) return; // Cancel leaves the desktop untouched.
    if (result >= 0 && xj380_ensure_file_access(icon, XFA_READ | XFA_STAT) < 0) result = -errno;
    if (result >= 0)
    {
        XCOLORA preview[16 * 16];
        if (!xapi_LoadPicture(preview, 16, 16, icon))
        {
            fm_show_error(fm_tr("shortcut.ui.create_failed", "无法创建快捷方式"),
                          fm_tr("shortcut.ui.invalid_icon", "请选择可读取的 PNG、JPEG 或 BMP 图片。"));
            return;
        }
        result = fm_save_desktop_shortcut(node, target, icon);
    }
    if (result < 0)
        fm_show_error(fm_tr("shortcut.ui.create_failed", "无法创建快捷方式"), fm_error_text(result));
    else
    {
        fm_invalidate(FM_RELOAD | FM_LAYOUT);
        fm_show_info(fm_tr("shortcut.ui.create", "创建快捷方式"),
                     fm_tr("shortcut.ui.created_on_desktop", "快捷方式已保存到桌面。"));
    }
}

static bool fm_draw_modal_base(const char *title, int w, int h, int *out_x, int *out_y)
{
    if (!fm_begin_frame())
    {
        fm_invalidate(FM_LAYOUT);
        return false;
    }
    int x = fmr_width / 2 - w / 2;
    int y = fmr_height / 2 - h / 2;
    if (x < 16) x = 16;
    if (y < 40) y = 40;
    xapi_DrawRect(fm_draw_handle(), x, y, x + w, y + h, 0xf8fbffff, true);
    xapi_DrawRect(fm_draw_handle(), x, y, x + w, y + h, 0x7aa7d9ff, false);
    xapi_DrawRect(fm_draw_handle(), x, y, x + w, y + 30, 0x0f5fb8ff, true);
    xtext_draw_ui_rect(fm_draw_handle(), x + 12, y, w - 24, 30, title, 10, 0xffffffff);
    if (out_x != NULL) *out_x = x;
    if (out_y != NULL) *out_y = y;
    return true;
}

static void fm_wait_modal()
{
    xapi_RefreshWindow(fm_draw_handle());
    fm_end_frame();
    xapi_Sleep(1200);
}

void fm_show_error(const char *title, const char *detail)
{
    int x, y;
    if (!fm_draw_modal_base(title == NULL ? fm_tr("fmanager.ui.error", "错误") : title, 420, 126, &x, &y)) return;
    xtext_draw_ui_wrapped_rect(fm_draw_handle(), x + 18, y + 36, 384, 40,
                               detail == NULL ? fm_tr("fmanager.ui.operation_failed", "操作失败。") : detail,
                               10, 0x333333ff, 9);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18, y + 80, 384, 28,
                       fm_tr("fmanager.ui.this_window_will_close_automatically", "窗口会自动关闭。"), 10, 0x777777ff);
    fm_wait_modal();
    need_paint = true;
}

void fm_show_info(const char *title, const char *detail)
{
    int x, y;
    if (!fm_draw_modal_base(title == NULL ? fm_tr("fmanager.ui.info", "提示") : title, 420, 126, &x, &y)) return;
    xtext_draw_ui_wrapped_rect(fm_draw_handle(), x + 18, y + 36, 384, 40,
                               detail == NULL ? fm_tr("fmanager.ui.operation_completed_c018a6de", "操作完成。") : detail,
                               10, 0x333333ff, 9);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18, y + 80, 384, 28,
                       fm_tr("fmanager.ui.this_window_will_close_automatically", "窗口会自动关闭。"), 10, 0x777777ff);
    fm_wait_modal();
    need_paint = true;
}

static void fm_show_progress(const char *title, const char *path, UINT64 done, UINT64 total)
{
    int x, y;
    if (!fm_draw_modal_base(title == NULL ? fm_tr("fmanager.ui.processing", "正在处理") : title, 500, 140, &x, &y)) return;
    char line[512];
    snprintf(line, sizeof(line), "%s", path == NULL ? "" : path);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18, y + 40, 464, 28, line, 10, 0x333333ff);
    UINT64 percent = total == 0 ? 0 : (done * 100ULL) / total;
    if (percent > 100) percent = 100;
    xapi_DrawRect(fm_draw_handle(), x + 18, y + 82, x + 482, y + 104, 0xe5eef8ff, true);
    xapi_DrawRect(fm_draw_handle(), x + 18, y + 82, x + 482, y + 104, 0x9cc7f4ff, false);
    int fill = x + 18 + (int)((464ULL * percent) / 100ULL);
    if (fill > x + 18) xapi_DrawRect(fm_draw_handle(), x + 18, y + 82, fill, y + 104, 0x136fdcff, true);
    snprintf(line, sizeof(line), "%llu / %llu KB  %llu%%", done / 1024ULL, total / 1024ULL, percent);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18, y + 108, 464, 24, line, 10, 0x555555ff);
    xapi_RefreshWindow(fm_draw_handle());
    fm_end_frame();
}

static void fm_show_copy_progress(const char *path, UINT64 done, UINT64 total)
{
    fm_show_progress(g_transfer_cut ? fm_tr("fmanager.ui.moving", "正在移动") : fm_tr("fmanager.ui.copying", "正在复制"), path, done, total);
}

static bool fm_select_file_by_name(const char *name)
{
    if (name == NULL) return false;
    for (int i = 0; i < file_count; i++)
    {
        if (strcmp(file_dir_cache[i].filename, name) != 0) continue;

        int visible_rows = fm_visible_rows();
        if (i < file_count_base)
        {
            file_count_base = i;
        }
        else if (i >= file_count_base + visible_rows)
        {
            file_count_base = i - visible_rows + 1;
            if (fm_is_mount_view())
            {
                int columns = fm_tile_columns();
                file_count_base = ((file_count_base + columns - 1) / columns) * columns;
            }
        }
        fm_clamp_scroll_base();
        choosing_index = i - file_count_base;
        return true;
    }
    return false;
}

static bool fm_start_inline_rename(const char *old_name)
{
    if (old_name == NULL || old_name[0] == '\0') return false;

    char name[sizeof(g_inline_rename_old_name)];
    if (!fm_copy_string(name, sizeof(name), old_name))
    {
        fm_show_error(fm_tr("fmanager.ui.rename_failed", "重命名失败"), fm_tr("fmanager.ui.the_file_name_is_too_long", "文件名太长。"));
        return false;
    }

    fm_cancel_inline_rename();
    // A queued selection may still need painting before the native edit
    // control is installed. Rendering cancels the old editor and clears its
    // original name, so publish the new name only after the frame completes.
    fm_render_pending();
    if (need_paint) return false; // A resize can reject the frame; retry after a completed repaint.
    fm_copy_string(g_inline_rename_old_name, sizeof(g_inline_rename_old_name), name);
    XTextMetrics metrics = xtext_metrics(XTEXT_FONT_UI, 10, name);
    int inset = 6 + metrics.ink_left;
    int x = fm_item_name_x() - inset;
    int y = fm_item_name_y(choosing_index);
    int width = fm_item_name_width() + inset;
    g_inline_rename_box = xapi_PutTextInputBox(handle, x, y, width, g_inline_rename_old_name);
    if (g_inline_rename_box == 0)
    {
        g_inline_rename_old_name[0] = '\0';
        fm_show_error(fm_tr("fmanager.ui.rename_failed", "重命名失败"), fm_tr("fmanager.ui.could_not_create_the_input_box", "无法创建输入框。"));
        return false;
    }

    g_inline_rename_active = true;
    xapi_RefreshWindow(handle); // Native controls draw outside the application's paint transaction.
    return true;
}

static void fm_rename_selected()
{
    DirNode selected_file;
    if (!fm_get_selected_file(&selected_file))
    {
        fm_show_error(fm_tr("fmanager.ui.rename_failed", "重命名失败"), fm_tr("fmanager.ui.select_a_file_or_folder_first", "请先选择一个文件或文件夹。"));
        return;
    }

    fm_start_inline_rename(selected_file.filename);
}

static void fm_new_folder()
{
    char folder_name[256];
    char folder_path[1024];

    for (int i = 0; i < 1000; i++)
    {
        snprintf(folder_name, sizeof(folder_name), "folder%d", i);
        if (!fm_join_path_checked(folder_path, sizeof(folder_path), current_path, folder_name))
        {
            fm_show_error(fm_tr("fmanager.ui.new_folder_failed", "新建文件夹失败"), fm_tr("fmanager.ui.the_path_is_too_long_or_invalid", "路径太长或名称无效。"));
            return;
        }
        if (xj380_ensure_file_access(folder_path, XFA_WRITE | XFA_CREATE) < 0)
        {
            fm_show_error(fm_tr("fmanager.ui.create_failed", "新建失败"), fm_tr("fmanager.ui.write_permission_denied", "写入权限被拒绝。"));
            return;
        }
        if (fm_path_exists(folder_path)) continue;

        INT64 ret = (INT64)xapi_Mkdir(folder_path);
        if (ret < 0)
        {
            char detail[256];
            snprintf(detail, sizeof(detail), fm_tr("fmanager.ui.error_code", "%s 错误码：%lld"), fm_error_text(ret), (long long)ret);
            fm_show_error(fm_tr("fmanager.ui.new_folder_failed", "新建文件夹失败"), detail);
            return;
        }

        paint_dir(current_path);
        if (fm_select_file_by_name(folder_name))
        {
            fm_invalidate(FM_LIST);
            fm_start_inline_rename(folder_name);
        }
        return;
    }

    fm_show_error(fm_tr("fmanager.ui.new_folder_failed", "新建文件夹失败"), fm_tr("fmanager.ui.no_default_folder_name_is_available", "可用的默认文件夹名称已用完。"));
}

static INT64 fm_authorize_tree(const char *source, const char *destination, bool removing, unsigned depth = 0)
{
    if (depth >= 64) return -ELOOP;
    if (xj380_ensure_file_access(source, XFA_STAT | (removing ? XFA_REMOVE : XFA_READ)) < 0) return -errno;
    if (destination && xj380_ensure_file_access(destination, XFA_WRITE | XFA_CREATE) < 0) return -errno;
    struct stat st;
    if (stat(source, &st) < 0) return -errno;
    if (!S_ISDIR(st.st_mode)) return 0;
    if (xj380_ensure_file_access(source, XFA_LIST) < 0) return -errno;
    DirNode *entries = NULL;
    int32_t count = 0;
    xapi_SearchFile((char *)source, &count, &entries);
    if (count < 0) return count;
    if (count && !entries) return -ENOMEM;
    INT64 result = 0;
    for (int32_t i = 0; i < count && result == 0; ++i)
    {
        if (!strcmp(entries[i].filename, ".") || !strcmp(entries[i].filename, "..")) continue;
        char child_source[1024], child_destination[1024];
        if (!fm_join_path_checked(child_source, sizeof(child_source), source, entries[i].filename) ||
            (destination && !fm_join_path_checked(child_destination, sizeof(child_destination), destination,
                                                  entries[i].filename))) result = -ENAMETOOLONG;
        else result = fm_authorize_tree(child_source, destination ? child_destination : NULL, removing, depth + 1);
    }
    xapi_SearchFile_freem(entries, count);
    return result;
}

static INT64 fm_copy_file(const char *src, const char *dst, UINT64 *done, UINT64 total)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    if (stat(src, &st) != 0) return -ENOENT;
    if (st.st_size == 0) return fm_create_empty_file(dst);

    static char buffer[65536];
    UINT64 offset = 0;
    while (offset < (UINT64)st.st_size)
    {
        UINT64 chunk = (UINT64)sizeof(buffer);
        if (chunk > (UINT64)st.st_size - offset) chunk = (UINT64)st.st_size - offset;
        INT64 read_ret = (INT64)xapi_ReadFile((char *)src, buffer, chunk, offset);
        if (read_ret < 0) return read_ret;
        if (read_ret == 0 && chunk != 0) return -EIO;
        INT64 write_ret = (INT64)xapi_WriteFile((char *)dst, buffer, (UINT64)read_ret, offset);
        if (write_ret < 0) return write_ret;
        if (write_ret != read_ret) return -EIO;
        offset += (UINT64)read_ret;
        if (done != NULL)
        {
            *done += (UINT64)read_ret;
            if ((offset & ((1ULL << 20) - 1)) == 0 || offset == (UINT64)st.st_size)
                fm_show_copy_progress(src, *done, total);
        }
    }
    return 0;
}

static INT64 fm_copy_tree(const char *src, const char *dst, UINT64 *done, UINT64 total)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    if (stat(src, &st) != 0) return -ENOENT;
    if (!S_ISDIR(st.st_mode)) return fm_copy_file(src, dst, done, total);

    INT64 ret = (INT64)xapi_Mkdir((char *)dst);
    if (ret < 0 && ret != -EEXIST) return ret;

    DirNode *children = NULL;
    int32_t count = 0;
    xapi_SearchFile((char *)src, &count, &children);
    if (count < 0) return -ENOENT;
    int32_t allocated_count = count;
    if (count != 0 && children == NULL) return -ENOMEM;
    for (int32_t i = 0; i < count; i++)
    {
        char child_src[1024];
        char child_dst[1024];
        if (!fm_join_path_checked(child_src, sizeof(child_src), src, children[i].filename))
        {
            xapi_SearchFile_freem(children, allocated_count);
            return -ENAMETOOLONG;
        }
        if (!fm_join_path_checked(child_dst, sizeof(child_dst), dst, children[i].filename))
        {
            xapi_SearchFile_freem(children, allocated_count);
            return -ENAMETOOLONG;
        }
        ret = fm_copy_tree(child_src, child_dst, done, total);
        if (ret < 0)
        {
            xapi_SearchFile_freem(children, allocated_count);
            return ret;
        }
    }
    xapi_SearchFile_freem(children, allocated_count);
    return 0;
}

static UINT64 fm_tree_size(const char *path)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    if (stat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return st.st_size < 0 ? 0 : (UINT64)st.st_size;

    UINT64 total = 0;
    DirNode *children = NULL;
    int32_t count = 0;
    xapi_SearchFile((char *)path, &count, &children);
    if (count < 0) return 0;
    int32_t allocated_count = count;
    if (count != 0 && children == NULL) return 0;
    for (int32_t i = 0; i < count; i++)
    {
        char child[1024];
        if (!fm_join_path_checked(child, sizeof(child), path, children[i].filename))
        {
            xapi_SearchFile_freem(children, allocated_count);
            return total;
        }
        total += fm_tree_size(child);
    }
    xapi_SearchFile_freem(children, allocated_count);
    return total;
}

static INT64 fm_delete_tree(const char *path)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    if (stat(path, &st) != 0) return -ENOENT;
    if (!S_ISDIR(st.st_mode)) return (INT64)xapi_DeleteFile((char *)path);

    DirNode *children = NULL;
    int32_t count = 0;
    xapi_SearchFile((char *)path, &count, &children);
    if (count < 0) return -ENOENT;
    int32_t allocated_count = count;
    if (count != 0 && children == NULL) return -ENOMEM;
    for (int32_t i = 0; i < count; i++)
    {
        char child[1024];
        if (!fm_join_path_checked(child, sizeof(child), path, children[i].filename))
        {
            xapi_SearchFile_freem(children, allocated_count);
            return -ENAMETOOLONG;
        }
        INT64 ret = fm_delete_tree(child);
        if (ret < 0)
        {
            xapi_SearchFile_freem(children, allocated_count);
            return ret;
        }
    }
    xapi_SearchFile_freem(children, allocated_count);
    return (INT64)xapi_Rmdir((char *)path);
}

void fm_copy_selected(bool cut)
{
    if (cut && fm_is_mount_view()) return;
    char path[1024];
    if (!fm_make_selected_path(path, sizeof(path), NULL)) return;
    size_t      path_bytes = strlen(path) + 1;
    size_t      bytes      = sizeof(XClipFiles) + sizeof(XClipPath) + path_bytes;
    XClipFiles *files      = (XClipFiles *)malloc(bytes);
    if (!files) return;
    *files          = {sizeof(*files), XCLIP_ABI_VERSION, 1, cut ? XCLIP_FILE_MOVE : XCLIP_FILE_COPY};
    XClipPath entry = {(XClipU32)(sizeof(*files) + sizeof(XClipPath)), (XClipU32)path_bytes};
    memcpy(files + 1, &entry, sizeof(entry));
    memcpy((char *)files + entry.offset, path, path_bytes);
    XClipOffer offer   = {};
    offer.size         = sizeof(offer);
    offer.version      = XCLIP_ABI_VERSION;
    offer.count        = 2;
    offer.entries[0]   = {XCLIP_FILES, 0, (XClipU64)files, bytes};
    offer.entries[1]   = {XCLIP_TEXT, 0, (XClipU64)path, path_bytes - 1};
    XClipResult result = xapi_ClipboardSetData(&offer);
    free(files);
    if (result < 0)
        fm_show_error(fm_tr("fmanager.ui.clipboard_failed", "无法记录剪贴板"),
                      fm_tr("fmanager.ui.the_system_clipboard_is_unavailable", "系统剪贴板暂不可用。"));
}

void fm_paste_clipboard()
{
    if (xapi_RequestPaste(handle, 0) < 0)
        fm_show_error(fm_tr("fmanager.ui.paste_failed", "无法粘贴"),
                      fm_tr("fmanager.ui.the_clipboard_has_no_file_or_folder", "剪贴板中没有文件或文件夹。"));
}

void fm_receive_paste(UINT64 paste_id)
{
    if (fm_is_mount_view())
    {
        xapi_FinishPaste(paste_id, 0);
        return;
    }
    xj380_reset_permission_prompts(); // A fresh explicit transfer can retry a refusal.
    XClipInfo info;
    XClipU64  bytes = 0;
    INT64     ret   = (INT64)xapi_GetPasteInfo(paste_id, &info);
    if (ret >= 0 && info.window != handle) ret = -EACCES;
    if (ret >= 0)
        for (unsigned i = 0; i < info.count; ++i)
            if (info.entries[i].format == XCLIP_FILES) bytes = info.entries[i].bytes;
    XClipFiles *files =
        bytes >= sizeof(XClipFiles) && bytes <= XCLIP_TEXT_LIMIT ? (XClipFiles *)malloc((size_t)bytes) : NULL;
    char source[1024] = {}, name[256] = {}, destination[1024] = {};
    bool cut = false;
    if (!files)
    {
        if (ret >= 0) ret = bytes ? -ENOMEM : -ENODATA;
    }
    else if (xapi_ReadPaste(paste_id, XCLIP_FILES, files, bytes) != (XClipResult)bytes)
        ret = -ESTALE;
    else if (files->count != 1)
        ret = -EOPNOTSUPP; // The current file manager selects one entry at a time.
    else
    {
        XClipPath path;
        memcpy(&path, files + 1, sizeof(path));
        if (path.offset > bytes || path.bytes > bytes - path.offset || path.bytes > sizeof(source))
            ret = -ENAMETOOLONG;
        else
        {
            memcpy(source, (char *)files + path.offset, path.bytes);
            const char *base = strrchr(source, '/');
            if (!base || !fm_copy_string(name, sizeof(name), base + 1) ||
                !fm_join_path_checked(destination, sizeof(destination), current_path, name))
                ret = -ENAMETOOLONG;
            else
                ret = 0;
            cut = files->operation == XCLIP_FILE_MOVE;
        }
    }
    free(files);
    struct stat source_stat;
    if (ret >= 0 && (xj380_ensure_file_access(source, XFA_STAT | (cut ? XFA_REMOVE : XFA_READ)) < 0 ||
                     xj380_ensure_file_access(destination, XFA_WRITE | XFA_CREATE) < 0)) ret = -errno;
    if (ret >= 0 && stat(source, &source_stat) < 0) ret = -errno;
    if (ret >= 0 &&
        (!strcmp(source, destination) || (S_ISDIR(source_stat.st_mode) && fm_is_path_prefix(current_path, source))))
        ret = -EINVAL;
    if (ret >= 0 && fm_path_exists(destination)) ret = -EEXIST;
    if (ret >= 0 && cut) ret = (INT64)xapi_ClipboardClaimMove(paste_id);
    if (ret >= 0)
    {
        g_transfer_cut = cut;
        if (cut) ret = (INT64)xapi_RenameFile(source, destination);
        if (!cut || ret == -EXDEV)
        {
            ret = fm_authorize_tree(source, destination, false);
            if (ret >= 0 && cut) ret = fm_authorize_tree(source, NULL, true);
            if (ret < 0)
            {
                xapi_FinishPaste(paste_id, 0);
                fm_show_error(fm_tr("fmanager.ui.paste_cancelled", "粘贴已取消"),
                              fm_tr("fmanager.ui.permission_denied_files_were_not_copied_or_deleted", "未获得所需权限，文件未复制或删除。"));
                return;
            }
            UINT64 total = fm_tree_size(source), done = 0;
            fm_show_progress(cut ? fm_tr("fmanager.ui.moving", "正在移动") : fm_tr("fmanager.ui.copying", "正在复制"), source, 0, total);
            ret = fm_copy_tree(source, destination, &done, total);
            if (ret >= 0 && cut) ret = fm_delete_tree(source);
        }
    }
    xapi_FinishPaste(paste_id, ret >= 0 && cut ? XCLIP_FINISH_MOVED : 0);
    if (ret < 0)
    {
        char detail[256];
        snprintf(detail, sizeof(detail), fm_tr("fmanager.ui.error_code", "%s 错误码：%lld"), fm_error_text(ret), (long long)ret);
        fm_show_error(fm_tr("fmanager.ui.paste_failed_5fff5bf8", "粘贴失败"), detail);
    }
    // Failed recursive copies can also leave newly created entries.
    fm_invalidate(FM_RELOAD | FM_LAYOUT);
}

static void fm_open_shortcut_properties(char *path)
{
    fm_cancel_inline_rename();
    fm_reset_click();
    // The editor is a separate window. The context-menu click must not leave
    // suppression armed for the user's first click after returning to the list.
    yicixing_lock = false;
    char *args[] = {path, NULL};
    INT64 result = xj380_launch_desktop_entry((char *)"/apps/system/shortcutprops/shortcutprops.elf", args);
    if (result < 0)
        fm_show_error(fm_tr("fmanager.ui.properties_failed", "无法读取属性"), fm_error_text(result));
}

void fm_show_properties()
{
    DirNode selected_file;
    char path[1024];
    if (!fm_make_selected_path(path, sizeof(path), &selected_file)) return;
    if (selected_file.filetype != 1 && xj380_is_shortcut(path))
    {
        fm_open_shortcut_properties(path);
        return;
    }
    struct stat st;
    memset(&st, 0, sizeof(st));
    if (stat(path, &st) != 0)
    {
        fm_show_error(fm_tr("fmanager.ui.properties_failed", "无法读取属性"), fm_tr("fmanager.ui.the_target_path_does_not_exist_or_cannot_be_accessed", "目标路径不存在或无法访问。"));
        return;
    }

    int x, y;
    if (!fm_draw_modal_base(fm_tr("fmanager.ui.properties", "属性"), 520, 246, &x, &y)) return;
    char line[640];
    char extension[32];
    bool windows = S_ISREG(st.st_mode) && get_file_type(path, extension, sizeof(extension)) && !strcmp(extension, "exe");
    int icon_space = windows ? 20 : 0;
    if (windows) fm_draw_icon(x + 18, y + 46, 12, "gear", 0xf8fbffff);
    snprintf(line, sizeof(line), fm_tr("fmanager.ui.name", "名称：%s"), selected_file.filename);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18 + icon_space, y + 40, 484 - icon_space, 24, line, 10, 0x333333ff);
    snprintf(line, sizeof(line), fm_tr("fmanager.ui.path", "路径：%s"), path);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18, y + 64, 484, 24, line, 10, 0x333333ff);
    const char *type = S_ISDIR(st.st_mode) ? fm_tr("fmanager.ui.folder", "文件夹") : fm_tr("fmanager.ui.file", "文件");
    if (windows) type = fm_tr("fmanager.ui.windows_application", "Windows 应用程序");
    snprintf(line, sizeof(line), fm_tr("fmanager.ui.type", "类型：%s"), type);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18, y + 88, 484, 24, line, 10, 0x333333ff);
    snprintf(line, sizeof(line), fm_tr("fmanager.ui.size_bytes", "大小：%lld 字节"), (long long)st.st_size);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18, y + 112, 484, 24, line, 10, 0x333333ff);
    snprintf(line, sizeof(line), fm_tr("fmanager.ui.mode_0", "权限：0%o"), st.st_mode & 0777);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18, y + 136, 484, 24, line, 10, 0x333333ff);
    snprintf(line, sizeof(line), fm_tr("fmanager.ui.modified", "修改时间：%lld"), (long long)st.st_mtime);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18, y + 160, 484, 24, line, 10, 0x333333ff);
    snprintf(line, sizeof(line), fm_tr("fmanager.ui.created_changed", "创建/变更时间：%lld"), (long long)st.st_ctime);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18, y + 184, 484, 24, line, 10, 0x333333ff);
    xtext_draw_ui_rect(fm_draw_handle(), x + 18, y + 208, 484, 24,
                       fm_tr("fmanager.ui.this_window_will_close_automatically", "窗口会自动关闭。"), 10, 0x777777ff);
    fm_wait_modal();
    need_paint = true;
}

void process_crl(int CRLid, UINT64 data)
{
    // The drive overview operates on mounts. File mutations belong inside an
    // opened filesystem, where the ordinary directory menu is restored.
    if (fm_is_mount_view() && CRLid != FM_CMD_REFRESH && CRLid != FM_CMD_PROPERTIES &&
        CRLid != FM_CMD_SCROLLBAR) return;
    if (CRLid == FM_CMD_REFRESH) { fm_invalidate(FM_RELOAD | FM_LAYOUT); return; }
    if (CRLid == FM_CMD_NEW_FOLDER) fm_new_folder();
    else if (CRLid == FM_CMD_RENAME) fm_rename_selected();
    else if (CRLid == FM_CMD_DELETE)
    {
        DirNode selected_file;
        char filepath[1024];
        if (!fm_make_selected_path(filepath, sizeof(filepath), &selected_file)) return;

        INT64 ret = fm_authorize_tree(filepath, NULL, true);
        if (ret >= 0) ret = fm_delete_tree(filepath);
        if (ret < 0)
        {
            char detail[256];
            snprintf(detail, sizeof(detail), fm_tr("fmanager.ui.error_code", "%s 错误码：%lld"), fm_error_text(ret), (long long)ret);
            fm_show_error(fm_tr("fmanager.ui.delete_failed", "删除失败"), detail);
            fm_invalidate(FM_RELOAD | FM_LAYOUT);
            return;
        }

        paint_dir(current_path);
    }
    else if (CRLid == FM_CMD_COPY) fm_copy_selected(false);
    else if (CRLid == FM_CMD_CUT) fm_copy_selected(true);
    else if (CRLid == FM_CMD_PASTE) fm_paste_clipboard();
    else if (CRLid == FM_CMD_CREATE_SHORTCUT) fm_create_shortcut();
    else if (CRLid == FM_CMD_PROPERTIES) fm_show_properties();
    else if (CRLid == FM_CMD_SCROLLBAR) register_scrollbar_position((int)data);
}

void fm_finish_inline_rename()
{
    xj380_reset_permission_prompts(); // A fresh explicit transfer can retry a refusal.
    if (!g_inline_rename_active || g_inline_rename_box == 0) return;

    char new_name[XAPI_TEXT_INPUT_BOX_BUFFER_SIZE];
    memset(new_name, 0, sizeof(new_name));
    xapi_GetTextInputBox(g_inline_rename_box, new_name);

    if (!fm_name_is_valid(new_name))
    {
        fm_cancel_inline_rename();
        fm_show_error(fm_tr("fmanager.ui.rename_failed", "重命名失败"), fm_tr("fmanager.ui.name_cannot_be_empty_or_contain_path_separators", "名称不能为空，且不能包含路径分隔符。"));
        return;
    }

    if (strcmp(new_name, g_inline_rename_old_name) == 0)
    {
        fm_cancel_inline_rename();
        paint_dir(current_path);
        return;
    }

    char old_path[1024];
    if (!fm_join_path_checked(old_path, sizeof(old_path), current_path, g_inline_rename_old_name))
    {
        fm_cancel_inline_rename();
        fm_show_error(fm_tr("fmanager.ui.rename_failed", "重命名失败"), fm_tr("fmanager.ui.the_original_path_is_too_long_or_invalid", "原路径太长或名称无效。"));
        return;
    }

    char new_path[1024];
    if (!fm_join_path_checked(new_path, sizeof(new_path), current_path, new_name))
    {
        fm_cancel_inline_rename();
        fm_show_error(fm_tr("fmanager.ui.rename_failed", "重命名失败"), fm_tr("fmanager.ui.the_new_path_is_too_long_or_invalid", "新路径太长或名称无效。"));
        return;
    }

    if (xj380_ensure_file_access(old_path, XFA_REMOVE) < 0 ||
        xj380_ensure_file_access(new_path, XFA_WRITE | XFA_CREATE) < 0)
    {
        fm_show_error(fm_tr("fmanager.ui.rename_cancelled", "重命名已取消"), fm_tr("fmanager.ui.write_permission_denied", "写入权限被拒绝。"));
        return;
    }
    INT64 ret = (INT64)xapi_RenameFile(old_path, new_path);
    fm_cancel_inline_rename();
    if (ret < 0)
    {
        char detail[256];
        snprintf(detail, sizeof(detail), fm_tr("fmanager.ui.error_code", "%s 错误码：%lld"), fm_error_text(ret), (long long)ret);
        fm_show_error(fm_tr("fmanager.ui.rename_failed", "重命名失败"), detail);
        return;
    }

    paint_dir(current_path);
}
