#include <xtext_layout.h>
#include <x3api.h>
#include <xj380_i18n.h>
#include "picturer_view.h"

static const int PATH_CAPACITY = 1024;
static const int TOOLBAR_HEIGHT = 52;
static const int STATUS_HEIGHT = 28;
static const UINT64 IMAGE_BYTE_LIMIT = 128ULL * 1024 * 1024;
static const UINT64 FILE_BYTE_LIMIT = 64ULL * 1024 * 1024;
static const UINT64 CANVAS_BYTE_LIMIT = 64ULL * 1024 * 1024;

enum PicturerCommand
{
    CommandNone, CommandOpen, CommandPrevious, CommandNext, CommandFit,
    CommandActual, CommandZoomOut, CommandZoomIn
};

struct PicturerButton
{
    PicturerCommand command;
    int x, width;
    const char *label;
    bool enabled;
};

struct PicturerMessage
{
    UINT64 type, high, low, timestamp_ns;
};

static HDLE g_window;
static int g_language;
static int g_width = 880, g_height = 600;
static PicturerView g_view = {0, 0, 880, 520, 1.0, 0, 0, true};
static PicturerPixel *g_image, *g_canvas;
static UINT64 g_canvas_capacity;
static char g_path[PATH_CAPACITY];
static char g_directory[PATH_CAPACITY];
static char **g_files;
static int g_file_count, g_file_capacity, g_file_index = -1;
static bool g_list_incomplete;
static char g_status[256];
static bool g_canvas_dirty = true, g_toolbar_dirty = true;
static bool g_load_requested, g_scan_requested;
static bool g_loading;
static bool g_image_drag, g_slider_drag, g_drag_moved, g_pointer_down, g_ctrl;
static int g_mouse_x = -1, g_mouse_y = -1, g_press_x, g_press_y;
static double g_drag_x, g_drag_y;
static PicturerCommand g_pressed_button, g_hover_button;
static PicturerButton g_buttons[8];
static int g_button_count, g_slider_x, g_slider_width;
static UINT64 g_last_click_ns, g_double_click_ns;
static bool g_last_click_valid;
static int g_last_click_x, g_last_click_y;

// XAPI invokes the callback on a separate message thread. Only the main thread
// owns image/list/buffer lifetimes; the callback publishes complete messages.
static PicturerMessage g_messages[256];
static unsigned g_message_read, g_message_write;

static char *viewer_tr(const char *key, const char *fallback)
{
    return (char *)xj380_tr_key_lang(g_language, key, fallback);
}

static const char *path_name(const char *path)
{
    const char *name = strrchr(path, '/');
    return name ? name + 1 : path;
}

static void set_status(const char *text)
{
    picturer_copy_path(g_status, sizeof(g_status), text);
    g_toolbar_dirty = true;
}

static void invalidate_view()
{
    g_canvas_dirty = true;
    g_toolbar_dirty = true;
}

static bool point_in_canvas(int x, int y)
{
    return x >= 0 && x < g_width && y >= 0 && y < g_view.height;
}

static bool can_navigate(int direction)
{
    int next = g_file_index + direction;
    return g_file_index >= 0 && next >= 0 && next < g_file_count;
}

static void add_button(PicturerCommand command, int *x, int width, const char *label, bool enabled)
{
    if (*x + width > g_width - 8) return;
    g_buttons[g_button_count++] = {command, *x, width, label, enabled};
    *x += width + 6;
}

static void layout_toolbar()
{
    g_button_count = 0;
    g_slider_width = 0;
    int x = 10;
    bool wide = g_width >= 720;
    add_button(CommandOpen, &x, wide ? 76 : 44, viewer_tr("picturer.text.open", "打开"), true);
    add_button(CommandPrevious, &x, 32, "<", can_navigate(-1));
    add_button(CommandNext, &x, 32, ">", can_navigate(1));
    x += 6;
    add_button(CommandFit, &x, wide ? 84 : 52, viewer_tr("picturer.text.fit", "适应窗口"), g_image != NULL);
    add_button(CommandActual, &x, 52, "100%", g_image != NULL);
    x += 6;
    add_button(CommandZoomOut, &x, 30, "-", g_image != NULL);
    if (g_width - x >= 200)
    {
        g_slider_x = x + 4;
        g_slider_width = g_width - x - 116;
        x += g_slider_width + 16;
    }
    add_button(CommandZoomIn, &x, 30, "+", g_image != NULL);
}

static PicturerCommand hit_button(int x, int y)
{
    if (y < g_view.height + 9 || y >= g_view.height + 43) return CommandNone;
    for (int i = 0; i < g_button_count; ++i)
    {
        const PicturerButton &button = g_buttons[i];
        if (button.enabled && x >= button.x && x < button.x + button.width) return button.command;
    }
    return CommandNone;
}

static bool hit_slider(int x, int y)
{
    return g_image && g_slider_width > 0 && x >= g_slider_x - 5 &&
           x <= g_slider_x + g_slider_width + 5 && y >= g_view.height + 12 && y < g_view.height + 42;
}

static void draw_text(int x, int y, const char *text, UINT32 color)
{
    if (x >= 0 && y >= 0 && x < g_width && y < g_height)
        xapi_DrawTextTop(g_window, x, y, (char *)text, 10, color);
}

static void draw_centered_text(int y, const char *text, UINT32 color)
{
    int width = (int)xapi_CalcTextWidth((char *)text, 10);
    int x = (g_width - width) / 2;
    draw_text(x < 8 ? 8 : x, y, text, color);
}

static void draw_toolbar()
{
    layout_toolbar();
    int top = g_view.height;
    xapi_DrawRect(g_window, 0, top, g_width - 1, g_height - 1, 0x24272dff, true);
    xapi_DrawLine(g_window, 0, top, g_width - 1, top, 0x414650ff);
    for (int i = 0; i < g_button_count; ++i)
    {
        const PicturerButton &button = g_buttons[i];
        bool selected = (button.command == CommandFit && g_view.fit && g_image) ||
                        (button.command == CommandActual && !g_view.fit && g_view.scale == 1.0 && g_image);
        UINT32 fill = selected ? 0x285077ff : (g_hover_button == button.command ? 0x444b57ff : 0x30343cff);
        xapi_DrawRect(g_window, button.x, top + 9, button.x + button.width - 1, top + 42, fill, true);
        int width = (int)xapi_CalcTextWidth((char *)button.label, 10);
        draw_text(button.x + (button.width - width) / 2, xtext_reference_y(top + 9, 34, XTEXT_FONT_UI, 10), button.label,
                  button.enabled ? 0xf0f1f4ff : 0x777d87ff);
    }
    if (g_slider_width > 0)
    {
        // 100% sits at one third of the slider, leaving room for fine control
        // below 100% and for magnification through 800% above it.
        double fraction = g_view.scale <= 1.0 ? (g_view.scale - 0.1) / 2.7 : 1.0 / 3 + (g_view.scale - 1) / 10.5;
        fraction = picturer_clamp(fraction, 0, 1);
        int thumb = g_slider_x + (int)(fraction * g_slider_width);
        xapi_DrawRect(g_window, g_slider_x, top + 25, g_slider_x + g_slider_width, top + 28, 0x545c69ff, true);
        xapi_DrawRect(g_window, g_slider_x, top + 25, thumb, top + 28, 0x72b4f5ff, true);
        xapi_DrawRect(g_window, thumb - 4, top + 18, thumb + 4, top + 35,
                      g_image ? 0xc6e3ffff : 0x777d87ff, true);
    }
    if (g_width >= 480)
    {
        char percent[32];
        if (g_image) snprintf(percent, sizeof(percent), "%d%%", (int)(g_view.scale * 100 + 0.5));
        else strcpy(percent, "--");
        draw_text(g_width - 64, xtext_reference_y(top + 9, 34, XTEXT_FONT_UI, 10), percent, 0xf0f1f4ff);
    }
    int status_y = top + TOOLBAR_HEIGHT;
    xapi_DrawLine(g_window, 0, status_y, g_width - 1, status_y, 0x383d46ff);
    char info[192];
    if (g_image)
        snprintf(info, sizeof(info), "%d x %d   %d / %d", g_view.image_width, g_view.image_height,
                 g_file_index >= 0 ? g_file_index + 1 : 1, g_file_count > 0 ? g_file_count : 1);
    else if (g_file_index >= 0) snprintf(info, sizeof(info), "%d / %d", g_file_index + 1, g_file_count);
    else info[0] = '\0';
    int info_width = (int)xapi_CalcTextWidth(info, 10);
    const int status_label_y = xtext_reference_y(status_y, g_height - status_y, XTEXT_FONT_UI, 10);
    if (g_width >= info_width + 20) draw_text(g_width - info_width - 10, status_label_y, info, 0xb6becaff);
    const char *left = g_status[0] ? g_status : (g_path[0] ? path_name(g_path) : viewer_tr("picturer.text.ready", "就绪"));
    // Clip long UTF-8 names on character boundaries before drawing the status.
    char label[PATH_CAPACITY];
    picturer_copy_path(label, sizeof(label), left);
    int available = g_width - info_width - 36;
    int length = strlen(label);
    if (length > 0 && (int)xapi_CalcTextWidth(label, 10) > available)
    {
        // Each width query enters the kernel. Binary search avoids hundreds of
        // font measurements when a long path is shown in a narrow window.
        int low = 0, high = length;
        int target = available > 20 ? available - 20 : 0;
        while (low < high)
        {
            int middle = (low + high + 1) / 2;
            int cut = middle;
            while (cut > 0 && ((unsigned char)label[cut] & 0xc0) == 0x80) --cut;
            char saved = label[cut];
            label[cut] = '\0';
            int width = (int)xapi_CalcTextWidth(label, 10);
            label[cut] = saved;
            if (width <= target) low = middle;
            else high = middle - 1;
        }
        length = low;
        while (length > 0 && ((unsigned char)label[length] & 0xc0) == 0x80) --length;
        label[length] = '\0';
        if (available > 20 && length + 3 < (int)sizeof(label)) strcpy(label + length, "...");
    }
    if (available > 0) draw_text(10, status_label_y, label, 0xb6becaff);
}

static void redraw()
{
    if (g_canvas_dirty)
    {
        UINT64 bytes = (UINT64)g_view.width * g_view.height * sizeof(PicturerPixel);
        if (bytes > g_canvas_capacity)
        {
            free(g_canvas);
            g_canvas = NULL;
            g_canvas_capacity = 0;
            if (bytes <= CANVAS_BYTE_LIMIT) g_canvas = (PicturerPixel *)malloc(bytes);
            if (g_canvas) g_canvas_capacity = bytes;
        }
        if (g_canvas)
        {
            picturer_render(g_view, g_image, g_canvas);
            xapi_WriteBufferA(g_window, 0, 0, g_view.width, g_view.height, (XCOLORA *)g_canvas);
        }
        else
        {
            xapi_DrawRect(g_window, 0, 0, g_width - 1, g_view.height - 1, 0x1c1e23ff, true);
            set_status(viewer_tr("picturer.text.not_enough_memory_to_draw_the_image", "内存不足，无法绘制图片"));
        }
        if (!g_image)
        {
            int middle = g_view.height / 2;
            draw_centered_text(middle - 18, g_loading ? viewer_tr("picturer.text.loading_image", "正在加载图片...") :
                               g_path[0] ? viewer_tr("picturer.text.image_unavailable", "无法显示图片") :
                                                     viewer_tr("picturer.text.open_an_image_to_get_started", "打开图片，开始浏览"),
                               0xeeeeeeff);
            draw_centered_text(middle + 14, g_loading ? path_name(g_path) : g_path[0] ? g_status :
                               viewer_tr("picturer.text.click_open_or_press_ctrl_o", "点击打开或按 Ctrl+O"), 0xaab4c3ff);
        }
        g_canvas_dirty = false;
    }
    if (g_toolbar_dirty)
    {
        draw_toolbar();
        g_toolbar_dirty = false;
    }
    xapi_RefreshWindow(g_window);
}

static void clear_files()
{
    for (int i = 0; i < g_file_count; ++i) free(g_files[i]);
    free(g_files);
    g_files = NULL;
    g_file_count = g_file_capacity = 0;
    g_file_index = -1;
    g_list_incomplete = false;
}

static bool append_file(const char *name)
{
    if (g_file_count == g_file_capacity)
    {
        int capacity = g_file_capacity ? g_file_capacity * 2 : 32;
        if (capacity > 1048576) return false;
        char **files = (char **)realloc(g_files, (size_t)capacity * sizeof(char *));
        if (!files) return false;
        g_files = files;
        g_file_capacity = capacity;
    }
    char *copy = strdup(name);
    if (!copy) return false;
    g_files[g_file_count++] = copy;
    return true;
}

static int compare_files(const void *left, const void *right)
{
    return picturer_natural_compare(*(const char *const *)left, *(const char *const *)right);
}

static void scan_directory()
{
    clear_files();
    picturer_copy_path(g_directory, sizeof(g_directory), g_path);
    char *slash = strrchr(g_directory, '/');
    if (!slash) strcpy(g_directory, ".");
    else if (slash == g_directory) slash[1] = '\0';
    else *slash = '\0';

    DIR *directory = opendir(g_directory);
    if (directory)
    {
        while (true)
        {
            errno = 0;
            struct dirent *entry = readdir(directory);
            if (!entry)
            {
                if (errno) g_list_incomplete = true;
                break;
            }
            if (!picturer_image_path(entry->d_name) || entry->d_type == DT_DIR) continue;
            char path[PATH_CAPACITY];
            if (!picturer_join_path(path, sizeof(path), g_directory, entry->d_name)) continue;
            struct stat st;
            if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) continue;
            if (!append_file(entry->d_name))
            {
                g_list_incomplete = true;
                break;
            }
        }
        closedir(directory);
    }
    else g_list_incomplete = true;

    const char *current = path_name(g_path);
    bool found = false;
    for (int i = 0; i < g_file_count; ++i)
        if (strcmp(g_files[i], current) == 0) found = true;
    // Keep the requested entry navigable even if it disappeared during scanning.
    if (!found && !append_file(current)) g_list_incomplete = true;
    if (g_file_count > 1) qsort(g_files, g_file_count, sizeof(char *), compare_files);
    for (int i = 0; i < g_file_count; ++i)
        if (strcmp(g_files[i], current) == 0) g_file_index = i;
}

static void request_open(const char *path)
{
    char absolute[PATH_CAPACITY];
    bool copied;
    if (path && path[0] == '/') copied = picturer_copy_path(absolute, sizeof(absolute), path);
    else
    {
        char cwd[PATH_CAPACITY];
        copied = path && getcwd(cwd, sizeof(cwd)) && picturer_join_path(absolute, sizeof(absolute), cwd, path);
    }
    if (!copied)
    {
        set_status(viewer_tr("picturer.text.the_path_is_too_long_or_invalid", "路径过长或无效"));
        return;
    }
    if (xj380_ensure_file_access(absolute, XFA_READ) < 0)
    {
        set_status(viewer_tr("picturer.text.read_permission_denied_the_current_image_was_kept", "未获得读取权限，原图片已保留"));
        return;
    }
    picturer_copy_path(g_path, sizeof(g_path), absolute);
    g_scan_requested = g_load_requested = true;
    g_image_drag = g_slider_drag = false;
    g_last_click_ns = 0;
    g_last_click_valid = false;
}

static void load_requested_image()
{
    g_load_requested = false;
    free(g_image);
    g_image = NULL;
    g_view.image_width = g_view.image_height = 0;
    picturer_fit(g_view);
    if (g_scan_requested)
    {
        g_scan_requested = false;
        scan_directory();
    }
    char title[PATH_CAPACITY + 80];
    snprintf(title, sizeof(title), "%s - %s", path_name(g_path), viewer_tr("picturer.text.image_viewer", "图片查看器"));
    xapi_SetWindowTitle(g_window, title);
    set_status(viewer_tr("picturer.text.loading_image", "正在加载图片..."));
    g_loading = true;
    invalidate_view();
    redraw();

    // Reading a known system file needs SR alone. Obtain the byte limit from
    // the readable descriptor rather than requiring SV just for stat().
    off_t file_size = -1;
    if (picturer_image_path(g_path))
    {
        int fd = open(g_path, O_RDONLY);
        if (fd >= 0)
        {
            file_size = lseek(fd, 0, SEEK_END);
            close(fd);
        }
    }
    UINT32 width = 0, height = 0;
    if (!picturer_image_path(g_path))
        set_status(viewer_tr("picturer.text.supported_images_png_jpeg_and_bmp", "支持 PNG、JPEG 和 BMP 图片"));
    else if (file_size < 0)
        set_status(viewer_tr("picturer.text.the_image_is_missing_or_unreadable", "图片不存在或无法读取"));
    else if (file_size == 0 || (UINT64)file_size > FILE_BYTE_LIMIT)
        set_status(viewer_tr("picturer.text.the_image_file_is_empty_or_exceeds_64_mib", "图片文件为空或超过 64 MiB"));
    else
    {
        xapi_GetPicSize(&width, &height, g_path);
        UINT64 bytes = (UINT64)width * height * sizeof(PicturerPixel);
        XapiSystemStats stats = {};
        bool have_stats = xapi_GetSystemStats(&stats) == 0;
        // Loading temporarily holds a decoded image plus a kernel output copy,
        // in addition to the application's cache and the compressed input.
        UINT64 required = bytes <= IMAGE_BYTE_LIMIT ? bytes * 3 + (UINT64)file_size + 16 * 1024 * 1024 : 0;
        if (!width || !height)
            set_status(viewer_tr("picturer.text.the_image_is_corrupt_or_unsupported", "图片损坏或格式不受支持"));
        else if (width > 32768 || height > 32768 || bytes > IMAGE_BYTE_LIMIT)
            set_status(viewer_tr("picturer.text.image_too_large_decoded_cache_limit_is_128_mib", "图片尺寸过大，解码缓存上限为 128 MiB"));
        else if (have_stats && required > stats.memory_free_bytes)
            set_status(viewer_tr("picturer.text.not_enough_available_memory_to_load_this_image", "可用内存不足，无法加载这张图片"));
        else
        {
            g_image = (PicturerPixel *)malloc(bytes);
            if (!g_image) set_status(viewer_tr("picturer.text.image_cache_allocation_failed", "图片缓存分配失败"));
            else if (!xapi_LoadPicture((XCOLORA *)g_image, width, height, g_path))
            {
                free(g_image);
                g_image = NULL;
                set_status(viewer_tr("picturer.text.image_decoding_failed", "图片解码失败"));
            }
            else
            {
                g_view.image_width = width;
                g_view.image_height = height;
                picturer_fit(g_view);
                set_status(g_list_incomplete ? viewer_tr("picturer.text.folder_list_incomplete_image_is_available", "目录列表不完整，仍可查看当前图片") : "");
            }
        }
    }
    g_loading = false;
    invalidate_view();
}

static void zoom_at(double scale, int x, int y)
{
    if (!g_image) return;
    picturer_zoom(g_view, scale, x, y);
    g_image_drag = false;
    g_last_click_ns = 0;
    g_last_click_valid = false;
    invalidate_view();
}

static void slider_zoom(int x)
{
    if (!g_image || g_slider_width <= 0) return;
    double fraction = picturer_clamp((double)(x - g_slider_x) / g_slider_width, 0, 1);
    double scale = fraction <= 1.0 / 3 ? 0.1 + fraction * 2.7 : 1 + (fraction - 1.0 / 3) * 10.5;
    zoom_at(scale, g_view.width / 2, g_view.height / 2);
}

static void execute_command(PicturerCommand command)
{
    g_image_drag = g_slider_drag = false;
    g_pointer_down = false;
    g_last_click_ns = 0;
    g_last_click_valid = false;
    if (command == CommandOpen)
    {
        char result[PATH_CAPACITY] = {};
        UINT64 ret = xapi_FileDialog(XAPI_FILE_DIALOG_OPEN, viewer_tr("picturer.text.open_image", "打开图片"),
                                     g_path[0] ? g_path : (char *)"/users", result, sizeof(result));
        g_ctrl = false;
        if ((INT64)ret < 0) set_status(viewer_tr("picturer.text.could_not_open_the_file_dialog", "打开文件对话框失败"));
        else if (result[0]) request_open(result);
    }
    else if (command == CommandPrevious || command == CommandNext)
    {
        int direction = command == CommandPrevious ? -1 : 1;
        if (can_navigate(direction))
        {
            int next = g_file_index + direction;
            char path[PATH_CAPACITY];
            if (picturer_join_path(path, sizeof(path), g_directory, g_files[next]))
            {
                if (xj380_ensure_file_access(path, XFA_READ) < 0)
                    set_status(viewer_tr("picturer.text.cannot_read_image_the_current_image_was_kept", "无法读取图片，原图片已保留"));
                else
                {
                    g_file_index = next;
                    picturer_copy_path(g_path, sizeof(g_path), path);
                    g_load_requested = true;
                }
            }
        }
    }
    else if (g_image)
    {
        if (command == CommandFit)
        {
            picturer_fit(g_view);
            invalidate_view();
        }
        else if (command == CommandActual) zoom_at(1, g_view.width / 2, g_view.height / 2);
        else if (command == CommandZoomOut) zoom_at(g_view.scale / 1.25, g_view.width / 2, g_view.height / 2);
        else if (command == CommandZoomIn) zoom_at(g_view.scale * 1.25, g_view.width / 2, g_view.height / 2);
    }
    layout_toolbar();
}

static void move_drag(int x, int y)
{
    if (!g_pointer_down) return;
    if (x - g_press_x > 3 || g_press_x - x > 3 || y - g_press_y > 3 || g_press_y - y > 3)
    {
        g_drag_moved = true;
        g_last_click_ns = 0;
        g_last_click_valid = false;
    }
    if (g_slider_drag) slider_zoom(x);
    else if (g_image_drag && g_drag_moved)
    {
        g_view.x = g_drag_x + x - g_press_x;
        g_view.y = g_drag_y + y - g_press_y;
        picturer_clamp_position(g_view);
        invalidate_view();
    }
}

static void handle_message(const PicturerMessage &message)
{
    int x = (int)message.high;
    int y = (int)message.low;
    switch (message.type)
    {
    case MSG_POINTER_CANCEL:
        g_last_click_ns = 0;
        g_last_click_valid = false;
        g_image_drag = g_slider_drag = g_pointer_down = g_drag_moved = false;
        break;
    case MSG_RESIZE:
        g_width = x > 0 && x <= 32768 ? x : 1;
        g_height = y > 0 && y <= 32768 ? y : 1;
        picturer_resize(g_view, g_width, g_height > TOOLBAR_HEIGHT + STATUS_HEIGHT ?
                        g_height - TOOLBAR_HEIGHT - STATUS_HEIGHT : 1);
        g_image_drag = g_slider_drag = false;
        g_pointer_down = false;
        g_hover_button = CommandNone;
        g_mouse_x = g_mouse_y = -1;
        g_last_click_ns = 0;
        g_last_click_valid = false;
        layout_toolbar();
        invalidate_view();
        break;
    case MSG_MOVE:
    {
        g_mouse_x = x;
        g_mouse_y = y;
        move_drag(x, y);
        PicturerCommand hover = hit_button(x, y);
        if (hover != g_hover_button)
        {
            g_hover_button = hover;
            g_toolbar_dirty = true;
        }
        break;
    }
    case MSG_LBUTTON_PRESS:
        g_pointer_down = true;
        g_mouse_x = g_press_x = x;
        g_mouse_y = g_press_y = y;
        g_drag_x = g_view.x;
        g_drag_y = g_view.y;
        g_drag_moved = false;
        g_pressed_button = hit_button(x, y);
        g_slider_drag = hit_slider(x, y);
        g_image_drag = g_image && point_in_canvas(x, y) &&
                       (g_view.image_width * g_view.scale > g_view.width ||
                        g_view.image_height * g_view.scale > g_view.height);
        if (g_slider_drag) slider_zoom(x);
        break;
    case MSG_LBUTTONUP:
        // This also arrives when the pointer was released outside the client.
        move_drag(x, y);
        g_image_drag = g_slider_drag = false;
        g_pointer_down = false;
        break;
    case MSG_LBUTTON:
        move_drag(x, y);
        g_image_drag = g_slider_drag = false;
        g_pointer_down = false;
        if (hit_button(x, y) != CommandNone && hit_button(x, y) == g_pressed_button)
        {
            execute_command(g_pressed_button);
            break;
        }
        if (g_drag_moved)
        {
            g_last_click_ns = 0;
            g_last_click_valid = false;
            break;
        }
        if (g_image && point_in_canvas(x, y) && point_in_canvas(g_press_x, g_press_y))
        {
            UINT64 now = message.timestamp_ns;
            int dx = x - g_last_click_x, dy = y - g_last_click_y;
            if (g_last_click_valid && now >= g_last_click_ns && now - g_last_click_ns < g_double_click_ns &&
                dx >= -5 && dx <= 5 && dy >= -5 && dy <= 5)
            {
                if (g_view.fit) zoom_at(1, x, y);
                else execute_command(CommandFit);
                g_last_click_ns = 0;
                g_last_click_valid = false;
            }
            else
            {
                g_last_click_ns = now;
                g_last_click_valid = true;
                g_last_click_x = x;
                g_last_click_y = y;
            }
        }
        break;
    case MSG_ROLLER:
        if (g_image)
        {
            // Wheel messages contain only a delta. Remember pointer moves and
            // fall back to the viewport center if no canvas position is known.
            int anchor_x = point_in_canvas(g_mouse_x, g_mouse_y) ? g_mouse_x : g_view.width / 2;
            int anchor_y = point_in_canvas(g_mouse_x, g_mouse_y) ? g_mouse_y : g_view.height / 2;
            int steps = x < -16 ? -16 : (x > 16 ? 16 : x);
            double scale = g_view.scale;
            while (steps > 0) { scale *= 1.25; --steps; }
            while (steps < 0) { scale /= 1.25; ++steps; }
            zoom_at(scale, anchor_x, anchor_y);
        }
        break;
    case MSG_KEYUP:
        if (message.low == XKEY_CTRL) g_ctrl = false;
        break;
    case MSG_KEYDOWN:
        if (message.low == XKEY_CTRL) g_ctrl = true;
        else if ((g_ctrl && (y == 'o' || y == 'O')) || y == 15) execute_command(CommandOpen);
        else if (message.low == XKEY_LEFT) execute_command(CommandPrevious);
        else if (message.low == XKEY_RIGHT) execute_command(CommandNext);
        else if (y == '+' || y == '=') execute_command(CommandZoomIn);
        else if (y == '-' || y == '_') execute_command(CommandZoomOut);
        else if (y == '0') execute_command(CommandFit);
        else if (y == '1') execute_command(CommandActual);
        else if (message.low == XKEY_ESC)
        {
            g_image_drag = g_slider_drag = g_pointer_down = g_ctrl = false;
            if (g_image) execute_command(CommandFit);
        }
        break;
    default: break;
    }
}

static void picturer_message_proc(UINT64 type, UINT64 high, UINT64 low)
{
    UINT64 timestamp_ns = 0;
    bool timed = xapi_DecodePointerMessage(&type, &high, &low, &timestamp_ns, 0);
    if (type != MSG_RESIZE && type != MSG_MOVE && type != MSG_LBUTTON_PRESS && type != MSG_LBUTTONUP &&
        type != MSG_LBUTTON && type != MSG_ROLLER && type != MSG_KEYDOWN && type != MSG_KEYUP &&
        type != MSG_POINTER_CANCEL) return;
    if (!timed && type == MSG_LBUTTON) timestamp_ns = xapi_GetTimeNano();
    unsigned write = __atomic_load_n(&g_message_write, __ATOMIC_RELAXED);
    unsigned next = (write + 1) % 256;
    while (next == __atomic_load_n(&g_message_read, __ATOMIC_ACQUIRE)) xapi_Sleep(1);
    g_messages[write] = {type, high, low, timestamp_ns};
    __atomic_store_n(&g_message_write, next, __ATOMIC_RELEASE);
}

static void process_messages()
{
    unsigned read = __atomic_load_n(&g_message_read, __ATOMIC_RELAXED);
    // Bound a batch so a continuous stream of motion cannot starve painting.
    for (int count = 0; count < 256 && read != __atomic_load_n(&g_message_write, __ATOMIC_ACQUIRE); ++count)
    {
        PicturerMessage message = g_messages[read];
        read = (read + 1) % 256;
        __atomic_store_n(&g_message_read, read, __ATOMIC_RELEASE);
        handle_message(message);
    }
}

static int picturer_main_impl(int argc, char *argv[], char *envp[])
{
    (void)envp;
    static_assert(sizeof(PicturerPixel) == sizeof(XCOLORA), "XAPI RGBA pixel size must match");
    g_language = xj380_read_language();
    UINT64 double_click_ms = xj380_read_setting_number("mouse_double_click", XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS);
    if (double_click_ms < XJ380_MOUSE_DOUBLE_CLICK_MIN_MS) double_click_ms = XJ380_MOUSE_DOUBLE_CLICK_MIN_MS;
    if (double_click_ms > XJ380_MOUSE_DOUBLE_CLICK_MAX_MS) double_click_ms = XJ380_MOUSE_DOUBLE_CLICK_MAX_MS;
    g_double_click_ns = double_click_ms * 1000000ULL;
    XWINDOW window = {};
    window.title = viewer_tr("picturer.text.image_viewer", "图片查看器");
    window.width = g_width;
    window.height = g_height;
    window.sets = XWIN_NORMAL | XWIN_SUPPORT_RESIZEABLE;
    xapi_CreateWindow(&g_window, &window);
    if (!g_window) return -1;
    xapi_SetIcon(g_window, (char *)"/system/resources/icon/picviewer.png");
    SetTimedMsgPrcor(g_window, picturer_message_proc);
    layout_toolbar();

    // Desktop/file associations pass only the image as argv[0]. Shell launches
    // may instead pass the executable followed by the image in argv[1].
    if (argc > 1 && argv && argv[1] && argv[1][0]) request_open(argv[1]);
    else if (argc == 1 && argv && argv[0] && argv[0][0] &&
             !picturer_equal_ignore_case(path_name(argv[0]), "picturer.elf") &&
             !picturer_equal_ignore_case(path_name(argv[0]), "picturer")) request_open(argv[0]);

    UINT64 last_frame_ns = 0;
    while (true)
    {
        process_messages();
        if (g_load_requested) load_requested_image();
        UINT64 now = xapi_GetTimeNano();
        if ((g_canvas_dirty || g_toolbar_dirty) && (now - last_frame_ns >= 16000000ULL || !last_frame_ns))
        {
            redraw();
            last_frame_ns = xapi_GetTimeNano();
        }
        xapi_Sleep(1);
    }
}

extern "C" int picturer_main_cpp(int argc, char *argv[], char *envp[]) asm("_Z4mainiPPcS0_");
extern "C" int picturer_main_cpp(int argc, char *argv[], char *envp[])
{
    return picturer_main_impl(argc, argv, envp);
}
