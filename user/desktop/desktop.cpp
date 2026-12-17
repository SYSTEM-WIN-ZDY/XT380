#include <x3api.h>
#include <xlaunch.h>
#include <xpermissions.h>
#include <xshortcut.h>
#include <xtext_layout.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <krlibc.h>
#include <libsys.h>
#include <poll.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <xposix/socket.h>
#include <xj380_i18n.h>
#include <ime_utf8.h>

static const char *DEFAULT_DESKTOP_BACKGROUND = "/system/resources/image/background2.png";
static const char *FALLBACK_DESKTOP_BACKGROUND = "/system/resources/image/background3.png";

static HDLE   g_desktop_handle = 0;
static HDLE      g_desktop_surface   = 0;
static UINT64 g_screen_width    = 0;
static UINT64 g_screen_height   = 0;
static bool   g_needs_redraw    = false;
static bool     g_icons_dirty       = false;
static bool   g_overlays_dirty = false;
static bool   g_widgets_dirty   = false;
static bool   g_context_menu_open = false;
static int    g_desktop_language = XJ380_LANGUAGE_ZH_CN;
static char   g_desktop_background_path[256];
static bool   g_desktop_settings_snapshot_valid = false;
static XCOLORA *g_background_pixels               = NULL;
static bool     g_wallpaper_checkpoint;
static XCOLORA  *g_static_desktop_pixels           = NULL;
static bool      g_static_checkpoint;
static int       g_static_drag_icon                = -2;
static XTextRect g_feedback_rects[3];
static unsigned  g_feedback_rect_count = 0;

static DirNode g_entries[256];
static UINT32  g_entry_count = 0;
static int g_shortcut_error;
static bool g_launch_error_is_shortcut = true;
static UINT64 g_shortcut_error_deadline;

enum class DesktopLaunchKind { Application, Directory, File, Properties };

struct DesktopLaunchRequest
{
    DesktopLaunchKind kind;
    char path[512];
};

struct DesktopLaunchResult
{
    int error;
    DesktopLaunchKind kind;
    bool shortcut;
};

static constexpr unsigned DESKTOP_LAUNCH_QUEUE_SIZE = 32;
static DesktopLaunchRequest g_launch_requests[DESKTOP_LAUNCH_QUEUE_SIZE];
static unsigned g_launch_read_index;
static unsigned g_launch_write_index;
static bool g_launch_queue_full;
static int g_launch_socket = -1;
static pid_t g_launch_worker = -1;
static bool g_launch_in_progress;

static const int ICON_CELL_W = 110;
static const int ICON_CELL_H = 110;
static const int ICON_SIZE   = 74;
static const int ICON_DRAG_THRESHOLD = 5;
static const int MAX_DESKTOP_ICONS = 258;

struct DesktopIconPosition
{
    char name[256];
    int  slot;
};

struct DesktopIconSettings
{
    UINT32 magic;
    UINT32 version;
    UINT32 count;
    DesktopIconPosition positions[MAX_DESKTOP_ICONS];
};

static const UINT32 DESKTOP_ICON_MAGIC = 0x49434f4e;
static const UINT32 DESKTOP_ICON_VERSION = 1;
static const char *SYSTEM_ICON_KEY = ":system:";
static const char *TRASH_ICON_KEY = ":trash:";

static DesktopIconSettings g_icon_settings;
static int  g_icon_slots[MAX_DESKTOP_ICONS];
static int  g_icon_count = 0;
static int                 g_hovered_icon         = -1;
static int                 g_selected_icon        = -1;
static int                 g_pointer_x            = -1;
static int                 g_pointer_y            = -1;
static int  g_drag_icon = -1;
static int  g_drag_start_x = 0;
static int  g_drag_start_y = 0;
static int  g_drag_origin_slot = 0;
static int  g_drag_preview_slot = 0;
static int                 g_drag_offset_x        = 0;
static int                 g_drag_offset_y        = 0;
static bool g_icon_settings_loaded = false;
static bool g_dragging_icon = false;
static bool g_icon_drag_moved = false;
static int  g_last_click_icon = -1;
static UINT64 g_last_click_ns = 0;
static UINT64 g_double_click_ns = XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS * 1000000ULL;

static const UINT32 WIDGET_GLASS       = 0x12324ae8;
static const UINT32 WIDGET_GLASS_SOFT  = 0x1d4c69dd;
static const UINT32 WIDGET_BLUE        = 0x0f6cbfff;
static const UINT32 WIDGET_BLUE_SOFT   = 0x9fd2ffff;
static const UINT32 WIDGET_WHITE       = 0xffffffff;
static const UINT32 WIDGET_TEXT_DIM    = 0xd7e9f7ff;
static const UINT32 WIDGET_TEXT_MUTED  = 0xa9c5ddff;
static const UINT32 WIDGET_SHADOW      = 0x00000055;

enum DesktopWidgetFlags
{
    DESKTOP_WIDGET_CLOCK  = 1 << 0,
    DESKTOP_WIDGET_SYSTEM = 1 << 1,
    DESKTOP_WIDGET_APPS   = 1 << 2,
    DESKTOP_WIDGET_NOTE   = 1 << 3,
};

enum DesktopWidgetCommand
{
    DESKTOP_CMD_TOGGLE_WIDGETS = 9101,
    DESKTOP_CMD_NEXT_WIDGET_LAYOUT,
    DESKTOP_CMD_REFRESH_WIDGETS,
};

struct DesktopWidgetSettings
{
    UINT32 magic;
    UINT32 version;
    UINT32 enabled_flags;
    UINT32 layout;
    char   note[160];
};

static const UINT32 DESKTOP_WIDGET_MAGIC = 0x574a5833; // WJX3
static const UINT32 DESKTOP_WIDGET_VERSION = 1;
static const UINT32 DESKTOP_WIDGET_ALL =
    DESKTOP_WIDGET_CLOCK | DESKTOP_WIDGET_SYSTEM | DESKTOP_WIDGET_APPS | DESKTOP_WIDGET_NOTE;

static DesktopWidgetSettings g_widget_settings;
static int g_widget_area_x1 = 0;
static int g_widget_area_y1 = 0;
static int g_widget_area_x2 = 0;
static int g_widget_area_y2 = 0;
static int g_last_widget_min = -1;
static int g_context_menu_x = 0;
static int g_context_menu_y = 0;
static char g_context_shortcut[256];

typedef SettingsDataFileFormat DesktopSettings;

static void redraw_desktop();
static const char *desktop_icon_key(int index);
static void set_saved_icon_slot(const char *key, int slot);
static void load_desktop_settings(DesktopSettings *settings);

static HDLE desktop_draw_handle()
{
    return g_desktop_surface;
}

static bool begin_desktop_paint()
{
    INT64 surface = xapi_BeginPaint(g_desktop_handle, g_screen_width, g_screen_height);
    if (surface <= 0)
    {
        g_needs_redraw = true;
        return false;
    }
    g_desktop_surface = (HDLE)surface;
    return true;
}

static void finish_desktop_paint(const XTextRect *rects, unsigned count, bool ready)
{
    HDLE surface      = g_desktop_surface;
    g_desktop_surface = 0;
    if (!ready) xapi_CancelPaint(g_desktop_handle, surface);
    if (!ready || xapi_EndPaint(g_desktop_handle, surface) < 0)
    {
        g_wallpaper_checkpoint = false;
        g_static_checkpoint = false;
        g_static_drag_icon = -2;
        g_needs_redraw     = true;
        return;
    }
    memcpy(g_feedback_rects, rects, count * sizeof(*rects));
    g_feedback_rect_count = count;
}

static void load_mouse_settings()
{
    UINT64 timeout = xj380_read_setting_number("mouse_double_click", XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS);
    if (timeout < XJ380_MOUSE_DOUBLE_CLICK_MIN_MS) timeout = XJ380_MOUSE_DOUBLE_CLICK_MIN_MS;
    if (timeout > XJ380_MOUSE_DOUBLE_CLICK_MAX_MS) timeout = XJ380_MOUSE_DOUBLE_CLICK_MAX_MS;
    __atomic_store_n(&g_double_click_ns, timeout * 1000000ULL, __ATOMIC_RELEASE);
}

static void copy_cstr(char *dst, size_t dst_size, const char *src)
{
    if (dst == NULL || dst_size == 0) return;
    memset(dst, 0, dst_size);
    if (src == NULL) return;
    strncpy(dst, src, dst_size - 1);
}

static void update_desktop_settings_snapshot(const DesktopSettings *settings)
{
    if (settings == NULL) return;
    copy_cstr(g_desktop_background_path, sizeof(g_desktop_background_path), settings->BackgroundFilePath);
    g_desktop_language = settings->Language;
    g_desktop_settings_snapshot_valid = true;
}

static void poll_desktop_settings()
{
    DesktopSettings settings;
    load_desktop_settings(&settings);
    if (!g_desktop_settings_snapshot_valid ||
        strcmp(g_desktop_background_path, settings.BackgroundFilePath) != 0 ||
        g_desktop_language != settings.Language)
    {
        g_needs_redraw = true;
    }
}

static void path_join(char *out, size_t out_size, const char *base, const char *name)
{
    if (out == NULL || out_size == 0) return;
    memset(out, 0, out_size);
    if (base == NULL) return;
    strncpy(out, base, out_size - 1);
    size_t used = strlen(out);
    if (used + 1 < out_size && used > 0 && out[used - 1] != '/')
    {
        out[used++] = '/';
        out[used] = '\0';
    }
    if (name != NULL && used + 1 < out_size)
    {
        size_t copy_len = strlen(name);
        if (copy_len > out_size - used - 1) copy_len = out_size - used - 1;
        memcpy(out + used, name, copy_len);
        out[used + copy_len] = '\0';
    }
}

static void set_default_desktop_settings(DesktopSettings *settings)
{
    if (settings == NULL) return;
    memset(settings, 0, sizeof(DesktopSettings));
    strcpy(settings->BackgroundFilePath, DEFAULT_DESKTOP_BACKGROUND);
    settings->ClockHourOffset = 8;
    settings->Language = XJ380_LANGUAGE_ZH_CN;
}

static char *read_desktop_settings_file(const char *path, size_t *length_out)
{
    if (path == NULL || length_out == NULL) return NULL;
    *length_out = 0;

    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return NULL;

    const size_t capacity = 65535;
    char *buffer = (char *)malloc(capacity + 1);
    if (buffer == NULL)
    {
        close(fd);
        return NULL;
    }

    size_t length = 0;
    while (length < capacity)
    {
        ssize_t got = read(fd, buffer + length, capacity - length);
        if (got <= 0) break;
        length += (size_t)got;
    }
    close(fd);
    buffer[length] = '\0';
    *length_out = length;
    return buffer;
}

static bool load_legacy_desktop_settings(const UserInfo *user, DesktopSettings *settings)
{
    if (user == NULL || settings == NULL || user->name[0] == '\0') return false;

    char path[256];
    snprintf(path, sizeof(path), "/users/%s/settings.dat", user->name);
    // Login handles persistent migration. A display-only fallback must neither
    // request extra permissions nor save/delete settings behind the reader.
    if (xapi_QueryFileAccess(path, XFA_READ) != 0) return false;
    size_t legacy_length = 0;
    char *legacy_buffer = read_desktop_settings_file(path, &legacy_length);
    if (legacy_buffer == NULL)
    {
        return false;
    }

    DesktopSettings legacy;
    memset(&legacy, 0, sizeof(legacy));
    size_t copy_size = legacy_length < sizeof(legacy) ? legacy_length : sizeof(legacy);
    if (copy_size > 0) memcpy(&legacy, legacy_buffer, copy_size);
    free(legacy_buffer);
    legacy.BackgroundFilePath[sizeof(legacy.BackgroundFilePath) - 1] = '\0';
    if (legacy.BackgroundFilePath[0] != '\0')
        copy_cstr(settings->BackgroundFilePath, sizeof(settings->BackgroundFilePath), legacy.BackgroundFilePath);
    if (copy_size >= sizeof(legacy))
    {
        settings->ClockHourOffset = legacy.ClockHourOffset;
        settings->Language = xj380_normalize_language(legacy.Language);
    }
    return true;
}

static void load_desktop_settings(DesktopSettings *settings)
{
    if (settings == NULL) return;
    set_default_desktop_settings(settings);

    UserInfo user;
    memset(&user, 0, sizeof(user));
    xapi_GetCurrentUser(&user);
    if (user.name[0] == '\0') return;

    char path[256];
    memset(path, 0, sizeof(path));
    snprintf(path, sizeof(path), "/users/%s/settings.json", user.name);

    size_t json_length = 0;
    char *json_text = read_desktop_settings_file(path, &json_length);
    if (json_text == NULL || json_length == 0 || json_length > 65535)
    {
        if (json_text != NULL) free(json_text);
        load_legacy_desktop_settings(&user, settings);
        return;
    }

    XJsonDocument document;
    memset(&document, 0, sizeof(document));
    if (xapi_parseJson(json_text, &document) != XAPI_JSON_PARSE_OK || document.root == NULL ||
        document.root->type != XAPI_JSON_VALUE_OBJECT)
    {
        free(json_text);
        xapi_freeJsonDocument(&document);
        load_legacy_desktop_settings(&user, settings);
        return;
    }
    XJsonValue *background = xapi_jsonObjectGet(document.root, "background");
    if (background != NULL && background->type == XAPI_JSON_VALUE_STRING && background->as.stringValue != NULL)
        copy_cstr(settings->BackgroundFilePath, sizeof(settings->BackgroundFilePath), background->as.stringValue);
    XJsonValue *timezone = xapi_jsonObjectGet(document.root, "timezone");
    if (timezone != NULL && timezone->type == XAPI_JSON_VALUE_NUMBER)
        settings->ClockHourOffset = (int)timezone->as.numberValue;
    XJsonValue *language = xapi_jsonObjectGet(document.root, "language");
    if (language != NULL && language->type == XAPI_JSON_VALUE_NUMBER)
        settings->Language = xj380_language_from_number(&language->as.numberValue);
    xapi_freeJsonDocument(&document);
    free(json_text);

    // Persistent legacy cleanup belongs to authenticated login initialization.
}

static void current_user_base_path(char *path, size_t path_size)
{
    UserInfo user;
    memset(&user, 0, sizeof(user));
    xapi_GetCurrentUser(&user);
    if (user.name[0] == '\0')
    {
        copy_cstr(path, path_size, "/users/Root");
        return;
    }

    memset(path, 0, path_size);
    snprintf(path, path_size, "/users/%s", user.name);
}

static void current_widget_settings_path(char *path, size_t path_size)
{
    char base[256];
    current_user_base_path(base, sizeof(base));
    path_join(path, path_size, base, "desktop_widgets.dat");
}

static void current_icon_settings_path(char *path, size_t path_size)
{
    char base[256];
    current_user_base_path(base, sizeof(base));
    path_join(path, path_size, base, "desktop_icons.dat");
}

static void load_icon_settings()
{
    if (g_icon_settings_loaded) return;
    g_icon_settings_loaded = true;
    memset(&g_icon_settings, 0, sizeof(g_icon_settings));
    g_icon_settings.magic = DESKTOP_ICON_MAGIC;
    g_icon_settings.version = DESKTOP_ICON_VERSION;

    char path[256];
    current_icon_settings_path(path, sizeof(path));
    XFILE *file = xapi_OpenFile(path);
    if (file == NULL || file->buffer == NULL)
    {
        if (file != NULL) xapi_CloseFile(file);
        return;
    }

    const size_t header_size = sizeof(g_icon_settings.magic) + sizeof(g_icon_settings.version) +
                               sizeof(g_icon_settings.count);
    if (file->length >= header_size)
    {
        memcpy(&g_icon_settings, file->buffer, header_size);
        size_t settings_size = header_size + (size_t)g_icon_settings.count * sizeof(DesktopIconPosition);
        if (g_icon_settings.magic != DESKTOP_ICON_MAGIC || g_icon_settings.version != DESKTOP_ICON_VERSION ||
            g_icon_settings.count > MAX_DESKTOP_ICONS || file->length < settings_size)
        {
            memset(&g_icon_settings, 0, sizeof(g_icon_settings));
            g_icon_settings.magic = DESKTOP_ICON_MAGIC;
            g_icon_settings.version = DESKTOP_ICON_VERSION;
        }
        else if (g_icon_settings.count > 0)
        {
            memcpy(g_icon_settings.positions, (char *)file->buffer + header_size,
                   (size_t)g_icon_settings.count * sizeof(DesktopIconPosition));
            for (UINT32 i = 0; i < g_icon_settings.count; i++)
                g_icon_settings.positions[i].name[sizeof(g_icon_settings.positions[i].name) - 1] = '\0';
        }
    }
    xapi_CloseFile(file);
}

static void save_icon_layout()
{
    memset(&g_icon_settings, 0, sizeof(g_icon_settings));
    g_icon_settings.magic = DESKTOP_ICON_MAGIC;
    g_icon_settings.version = DESKTOP_ICON_VERSION;
    for (int icon = 0; icon < g_icon_count; icon++)
    {
        set_saved_icon_slot(desktop_icon_key(icon), g_icon_slots[icon]);
    }

    const size_t header_size = sizeof(g_icon_settings.magic) + sizeof(g_icon_settings.version) +
                               sizeof(g_icon_settings.count);
    size_t settings_size = header_size + (size_t)g_icon_settings.count * sizeof(DesktopIconPosition);
    char path[256];
    current_icon_settings_path(path, sizeof(path));
    xapi_DeleteFile(path);
    xapi_WriteFile(path, (char *)&g_icon_settings, settings_size, 0);
}

static void set_default_widget_settings(DesktopWidgetSettings *settings)
{
    if (settings == NULL) return;
    memset(settings, 0, sizeof(DesktopWidgetSettings));
    settings->magic = DESKTOP_WIDGET_MAGIC;
    settings->version = DESKTOP_WIDGET_VERSION;
    settings->enabled_flags = 0;
    settings->layout = 0;
    int language = xj380_read_language();
    strcpy(settings->note,
           (char *)xj380_tr_key_lang(language, "desktop.ui.welcome_to_xj380_right_click_the_desktop_to_change_widget_layout"));
}

static bool save_widget_settings()
{
    char path[256];
    current_widget_settings_path(path, sizeof(path));
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    size_t position = 0;
    while (position < sizeof(g_widget_settings))
    {
        ssize_t wrote = write(fd, (char *)&g_widget_settings + position, sizeof(g_widget_settings) - position);
        if (wrote <= 0)
        {
            close(fd);
            return false;
        }
        position += (size_t)wrote;
    }
    return close(fd) == 0;
}

static bool load_widget_settings()
{
    set_default_widget_settings(&g_widget_settings);

    char path[256];
    current_widget_settings_path(path, sizeof(path));
    int fd = open(path, O_RDONLY);
    // A refused read must never trigger creation or overwrite unread data.
    if (fd < 0) return errno == ENOENT;

    DesktopWidgetSettings loaded = {};
    size_t copy_size = 0;
    while (copy_size < sizeof(loaded))
    {
        ssize_t got = read(fd, (char *)&loaded + copy_size, sizeof(loaded) - copy_size);
        if (got < 0)
        {
            close(fd);
            return false;
        }
        if (got == 0) break;
        copy_size += (size_t)got;
    }
    if (close(fd) != 0) return false;

    if (copy_size >= 16 && loaded.magic == DESKTOP_WIDGET_MAGIC)
    {
        loaded.note[sizeof(loaded.note) - 1] = '\0';
        g_widget_settings = loaded;
        g_widget_settings.enabled_flags &= DESKTOP_WIDGET_ALL;
        if (g_widget_settings.layout > 2) {
            g_widget_settings.layout = 0;
        }
    }
    return true;
}

static bool draw_background_image(const char *path)
{
    if (path == NULL || path[0] == '\0') return false;

    UINT32 image_width = 0;
    UINT32 image_height = 0;
    xapi_GetPicSize(&image_width, &image_height, (char *)path);
    if (image_width == 0 || image_height == 0) return false;

    xapi_DrawPicture(desktop_draw_handle(), 0, 0, (UINT32)g_screen_width, (UINT32)g_screen_height, (char *)path);
    return true;
}

static void draw_background(const char *preferred_path)
{
    if (draw_background_image(preferred_path)) return;
    if (preferred_path == NULL || strcmp(preferred_path, DEFAULT_DESKTOP_BACKGROUND) != 0)
    {
        if (draw_background_image(DEFAULT_DESKTOP_BACKGROUND)) return;
    }
    if (draw_background_image(FALLBACK_DESKTOP_BACKGROUND)) return;

    xapi_DrawRect(desktop_draw_handle(), 0, 0, (UINT32)g_screen_width - 1, (UINT32)g_screen_height - 1, 0x0f4c9aff,
                  true);
}

static void cache_desktop_background()
{
    // Pointer feedback reuses the wallpaper instead of decoding it or reading
    // settings and the desktop directory between clicks.
    g_wallpaper_checkpoint = xapi_SavePaintWallpaper(g_desktop_handle, desktop_draw_handle()) == 0;
    if (g_wallpaper_checkpoint)
    {
        free(g_background_pixels);
        g_background_pixels = NULL;
        return;
    }
    if (!g_background_pixels && g_screen_width && g_screen_height <= (size_t)-1 / sizeof(XCOLORA) / g_screen_width)
        g_background_pixels = (XCOLORA *)malloc(g_screen_width * g_screen_height * sizeof(XCOLORA));
    if (g_background_pixels)
        xapi_ReadBufferA(desktop_draw_handle(), 0, 0, g_screen_width, g_screen_height, (XCOLOR *)g_background_pixels);
}

static int desktop_rows()
{
    int rows = ((int)g_screen_height - 88) / ICON_CELL_H;
    return rows > 0 ? rows : 1;
}

static int desktop_columns()
{
    int columns = ((int)g_screen_width - 20) / ICON_CELL_W;
    return columns > 0 ? columns : 1;
}

static int desktop_slot_count()
{
    return desktop_rows() * desktop_columns();
}

static int icon_x(int index)
{
    return 20 + ICON_CELL_W * (index / desktop_rows());
}

static int icon_y(int index)
{
    int rows = desktop_rows();
    return 30 + (index - (index / rows) * rows) * ICON_CELL_H;
}

static int icon_image_x(int index)
{
    return icon_x(index) + (ICON_CELL_W - ICON_SIZE) / 2;
}

static void draw_centered_icon_text(const char *text, int index, int offset_x = 0, int offset_y = 0)
{
    const XTextStyle style = {XTEXT_FONT_UI, 11, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE,
                              XTEXT_REFERENCE_AUTO, 0};
    XTextMetrics metrics = {};
    if (xapi_GetTextMetrics(&style, text, &metrics) < 0) return;
    const int available = ICON_CELL_W - 4;
    char fitted[256];
    if (metrics.ink_right - metrics.ink_left > available)
    {
        size_t length = strlen(text);
        if (length > sizeof(fitted) - 4) length = sizeof(fitted) - 4;
        while (length && ((unsigned char)text[length] & 0xc0) == 0x80) --length;
        memcpy(fitted, text, length);
        while (true)
        {
            memcpy(fitted + length, "...", 4);
            if (xapi_GetTextMetrics(&style, fitted, &metrics) < 0) return;
            if (metrics.ink_right - metrics.ink_left <= available) break;
            if (!length) return;
            length = ime_utf8_previous(fitted, length);
        }
        text = fitted;
    }
    const int text_width = metrics.ink_right - metrics.ink_left;
    int       x          = icon_x(index) + offset_x + (ICON_CELL_W - text_width) / 2;
    int       y          = icon_y(index) + offset_y + ICON_SIZE + 1;
    // Keep the shadow and label inside their own icon cell, including at the
    // screen edges. The calibrated reference y and icon layout stay unchanged.
    const XTextRect clip = {icon_x(index) + offset_x + 2, icon_y(index) + offset_y, available, ICON_CELL_H};
    xapi_DrawTextEx(desktop_draw_handle(), x, y + 1, text, &style, 0x000000ff, &clip);
    xapi_DrawTextEx(desktop_draw_handle(), x, y, text, &style, 0xffffffff, &clip);
}

enum class DesktopIconImage { System, Trash, Folder, Document };

static void draw_desktop_icon(const char *label, DesktopIconImage image, int index, int offset_x = 0, int offset_y = 0)
{
    static const char *paths[] = {
        "/system/resources/icon/d_system.png",
        "/system/resources/icon/bin.png",
        "/system/resources/icon/folder.png",
        "/system/resources/icon/texter.png",
    };
    static XCOLORA pixels[sizeof(paths) / sizeof(paths[0])][ICON_SIZE * ICON_SIZE];
    static bool loaded[sizeof(paths) / sizeof(paths[0])];
    unsigned id = (unsigned)image;
    // Feedback must reuse decoded pixels when another process is reading an ELF.
    if (!loaded[id] && !g_launch_in_progress)
        loaded[id] = xapi_LoadPicture(pixels[id], ICON_SIZE, ICON_SIZE, (char *)paths[id]);
    int x = icon_image_x(index) + offset_x;
    int y = icon_y(index) + offset_y;
    if (loaded[id] &&
        xapi_PaintBitmapOver(g_desktop_handle, desktop_draw_handle(), x, y, ICON_SIZE, ICON_SIZE, pixels[id]) < 0 &&
        !g_launch_in_progress)
        xapi_DrawPicture(desktop_draw_handle(), x, y, ICON_SIZE, ICON_SIZE, (char *)paths[id]);
    draw_centered_icon_text(label, index, offset_x, offset_y);
}

static void draw_desktop_entry(UINT32 entry, const char *directory, int slot, int offset_x = 0, int offset_y = 0)
{
    const DirNode &node = g_entries[entry];
    if (node.filetype != 1 && xj380_is_shortcut(node.filename))
    {
        char path[XJ380_SHORTCUT_PATH_MAX];
        char label[sizeof(node.filename)];
        int length = snprintf(path, sizeof(path), "%s/%s", directory, node.filename);
        if (length > 0 && (size_t)length < sizeof(path))
        {
            auto draw_icon = g_launch_in_progress ? xj380_draw_cached_shortcut_icon : xj380_draw_shortcut_icon;
            draw_icon(desktop_draw_handle(), icon_image_x(slot) + offset_x, icon_y(slot) + offset_y, ICON_SIZE, path);
        }
        xj380_shortcut_label(node.filename, label, sizeof(label));
        draw_centered_icon_text(label, slot, offset_x, offset_y);
        return;
    }
    draw_desktop_icon(node.filename, node.filetype == 1 ? DesktopIconImage::Folder : DesktopIconImage::Document,
                      slot, offset_x, offset_y);
}

static XCOLORA icon_tint_pixel(int column, int row, int width, int height, bool strong)
{
    const bool border = row == 0 || column == 0 || row == height - 1 || column == width - 1;
    if (border) return {159, 210, 255, UINT8(strong ? 255 : 96)};
    return {58, 141, 232, UINT8(strong ? 51 : 22)};
}

static const XCOLORA *icon_tint_bitmap(int width, int height, bool strong)
{
    struct Tint
    {
        int width, height;
        XCOLORA pixels[ICON_CELL_W * ICON_CELL_H];
    };
    static Tint saved[2];
    auto &tint = saved[strong];
    if (tint.width != width || tint.height != height)
    {
        for (int row = 0; row < height; ++row)
            for (int column = 0; column < width; ++column)
                tint.pixels[row * width + column] = icon_tint_pixel(column, row, width, height, strong);
        tint.width = width;
        tint.height = height;
    }
    return tint.pixels;
}

static bool draw_icon_selection_box(int slot, bool strong)
{
    int x      = icon_x(slot);
    int y      = icon_y(slot);
    int width  = ICON_CELL_W;
    int height = ICON_CELL_H;
    if (x + width > (int)g_screen_width) width = (int)g_screen_width - x;
    if (y + height > (int)g_screen_height) height = (int)g_screen_height - y;
    if (x < 0 || y < 0 || width <= 0 || height <= 0) return true;

    static XCOLORA pixels[ICON_CELL_W * ICON_CELL_H];
    const XCOLORA *wallpaper = g_background_pixels ? g_background_pixels + y * g_screen_width + x : NULL;
    bool device_blend = g_wallpaper_checkpoint || (g_static_checkpoint && wallpaper);
    for (int row = 0; !g_wallpaper_checkpoint && device_blend && row < height; ++row)
        for (int column = 0; column < width; ++column)
            if (wallpaper[row * g_screen_width + column].Alpha != 255)
            {
                device_blend = false;
                break;
            }
    if (g_wallpaper_checkpoint)
    {
        // The legacy tint uses the wallpaper RGB and writes opaque alpha,
        // including when the original wallpaper pixel is translucent.
        if (xapi_RestorePaintWallpaper(g_desktop_handle, desktop_draw_handle(), x, y, width, height, true) < 0)
            return false;
    }
    else if (device_blend)
    {
        for (int row = 0; row < height; ++row)
            memcpy(pixels + row * width, wallpaper + row * g_screen_width, width * sizeof(XCOLORA));
        xapi_WriteBufferA(desktop_draw_handle(), x, y, width, height, pixels);
    }
    if (device_blend)
        return xapi_PaintBitmapOver(g_desktop_handle, desktop_draw_handle(), x, y, width, height,
                                     icon_tint_bitmap(width, height, strong)) == 0;
    if (!wallpaper)
        xapi_ReadBufferA(desktop_draw_handle(), x, y, width, height, (XCOLOR *)pixels);
    // With an opaque wallpaper, the existing RGB tint and alpha=255 are
    // exactly source-over. Keep the original integer formula for other pixels.
    for (int row = 0; row < height; ++row)
    {
        for (int column = 0; column < width; ++column)
        {
            const XCOLORA color = icon_tint_pixel(column, row, width, height, strong);
            const unsigned alpha = color.Alpha;
            XCOLORA &pixel  = pixels[row * width + column];
            if (wallpaper) pixel = wallpaper[row * g_screen_width + column];
            pixel.Red       = (color.Red * alpha + pixel.Red * (255 - alpha) + 127) / 255;
            pixel.Green     = (color.Green * alpha + pixel.Green * (255 - alpha) + 127) / 255;
            pixel.Blue      = (color.Blue * alpha + pixel.Blue * (255 - alpha) + 127) / 255;
            pixel.Alpha     = 255;
        }
    }
    xapi_WriteBufferA(desktop_draw_handle(), x, y, width, height, pixels);
    return true;
}

static const char *desktop_icon_key(int index)
{
    if (index == 0) return SYSTEM_ICON_KEY;
    if (index == 1) return TRASH_ICON_KEY;
    if (index >= 2 && index - 2 < (int)g_entry_count) return g_entries[index - 2].filename;
    return NULL;
}

static int saved_icon_slot(const char *key, int fallback)
{
    if (key == NULL) return fallback;
    for (UINT32 i = 0; i < g_icon_settings.count; i++)
    {
        if (strcmp(g_icon_settings.positions[i].name, key) == 0) return g_icon_settings.positions[i].slot;
    }
    return fallback;
}

static void set_saved_icon_slot(const char *key, int slot)
{
    if (key == NULL) return;
    for (UINT32 i = 0; i < g_icon_settings.count; i++)
    {
        if (strcmp(g_icon_settings.positions[i].name, key) == 0)
        {
            g_icon_settings.positions[i].slot = slot;
            return;
        }
    }
    if (g_icon_settings.count >= MAX_DESKTOP_ICONS) return;

    DesktopIconPosition *position = &g_icon_settings.positions[g_icon_settings.count++];
    memset(position, 0, sizeof(*position));
    copy_cstr(position->name, sizeof(position->name), key);
    position->slot = slot;
}

static bool icon_slot_used_before(int icon, int slot)
{
    for (int i = 0; i < icon; i++)
    {
        if (g_icon_slots[i] == slot) return true;
    }
    return false;
}

static void arrange_icon_slots()
{
    int slot_count = desktop_slot_count();
    for (int icon = 0; icon < g_icon_count; ++icon) g_icon_slots[icon] = -1;
    // Reserve existing positions first: a newly enumerated shortcut must not
    // claim a saved slot before its original owner is visited.
    for (int icon = 0; icon < g_icon_count; ++icon)
    {
        int slot = saved_icon_slot(desktop_icon_key(icon), -1);
        if (slot >= 0 && slot < slot_count && !icon_slot_used_before(g_icon_count, slot))
            g_icon_slots[icon] = slot;
    }
    for (int icon = 0; icon < g_icon_count; icon++)
    {
        if (g_icon_slots[icon] >= 0) continue;
        int slot = icon;
        if (slot >= slot_count || icon_slot_used_before(g_icon_count, slot))
        {
            slot = 0;
            while (slot < slot_count && icon_slot_used_before(g_icon_count, slot)) slot++;
            if (slot >= slot_count) slot = icon % slot_count;
        }
        g_icon_slots[icon] = slot;
    }
    // Retain every current name in memory across automatic directory refreshes.
    g_icon_settings.count = 0;
    for (int icon = 0; icon < g_icon_count; ++icon)
        set_saved_icon_slot(desktop_icon_key(icon), g_icon_slots[icon]);
}

static int icon_at(int x, int y)
{
    for (int icon = g_icon_count - 1; icon >= 0; icon--)
    {
        int slot = g_icon_slots[icon];
        int bx = icon_x(slot);
        int by = icon_y(slot);
        if (x >= bx && x < bx + ICON_CELL_W && y >= by && y < by + ICON_CELL_H) return icon;
    }
    return -1;
}

static void update_icon_hover(int x, int y)
{
    g_pointer_x = x;
    g_pointer_y = y;
    int icon    = g_context_menu_open || g_dragging_icon ? -1 : icon_at(x, y);
    if (g_hovered_icon == icon) return;
    g_hovered_icon = icon;
    g_icons_dirty  = true;
}

static void select_desktop_icon(int icon)
{
    if (g_selected_icon == icon) return;
    g_selected_icon = icon;
    g_icons_dirty   = true;
}

static int nearest_icon_slot(int x, int y)
{
    int column = (x - 20) / ICON_CELL_W;
    int row = (y - 30) / ICON_CELL_H;
    if (column < 0) column = 0;
    if (row < 0) row = 0;
    if (column >= desktop_columns()) column = desktop_columns() - 1;
    if (row >= desktop_rows()) row = desktop_rows() - 1;
    return column * desktop_rows() + row;
}

static bool desktop_widgets_visible()
{
    return g_widget_settings.enabled_flags != 0;
}

static bool desktop_widget_enabled(UINT32 flag)
{
    return (g_widget_settings.enabled_flags & flag) != 0;
}

static int desktop_widget_panel_width()
{
    int width = (int)g_screen_width / 4;
    if (width < 260) width = 260;
    if (width > 360) width = 360;
    return width;
}

static int desktop_widget_left()
{
    int panel_w = desktop_widget_panel_width();
    if (g_widget_settings.layout == 1) return 22;
    if (g_widget_settings.layout == 2) return ((int)g_screen_width - panel_w) / 2;
    return (int)g_screen_width - panel_w - 24;
}

static void draw_widget_card(int x, int y, int w, int h, const char *title, const char *icon)
{
    xapi_DrawRect(desktop_draw_handle(), x + 4, y + 5, x + w + 4, y + h + 5, WIDGET_SHADOW, true);
    xapi_DrawRect(desktop_draw_handle(), x, y, x + w, y + h, WIDGET_GLASS, true);
    xapi_DrawRect(desktop_draw_handle(), x, y, x + w, y + 3, WIDGET_BLUE, true);
    xapi_DrawRect(desktop_draw_handle(), x + 14, y + 16, x + 43, y + 45, WIDGET_GLASS_SOFT, true);
    if (icon != NULL) xapi_DrawFA(desktop_draw_handle(), x + 22, y + 22, 15, (char *)icon);
    if (title != NULL) xapi_DrawTextTop(desktop_draw_handle(), x + 54, y + 14, (char *)title, 15, WIDGET_WHITE);
}

static void draw_widget_status_text(int x, int y, const char *name, const char *value)
{
    xapi_DrawTextTop(desktop_draw_handle(), x, y, (char *)name, 11, WIDGET_TEXT_MUTED);
    xapi_DrawTextTop(desktop_draw_handle(), x + 82, y, (char *)value, 11, WIDGET_WHITE);
}

static void format_memory_text(char *buffer, size_t size)
{
    if (buffer == NULL || size == 0) return;
    memset(buffer, 0, size);
    UINT64 memory_mib = xapi_GetMemorySize() / 1024;
    if (memory_mib >= 1024)
    {
        snprintf(buffer, size, "%llu GB", memory_mib / 1024);
    }
    else
    {
        snprintf(buffer, size, "%llu MB", memory_mib);
    }
}

static void draw_clock_widget(int x, int y, int w)
{
    TimeType tm;
    memset(&tm, 0, sizeof(tm));
    xapi_GetTimeX(&tm);

    draw_widget_card(x, y, w, 136, (char *)xj380_tr_key_lang(g_desktop_language, "desktop.ui.time"), "user");

    char time_text[24];
    char date_text[64];
    memset(time_text, 0, sizeof(time_text));
    memset(date_text, 0, sizeof(date_text));
    snprintf(time_text, sizeof(time_text), "%02d:%02d", tm.tm_hour % 24, tm.tm_min);
    snprintf(date_text, sizeof(date_text), xj380_tr_key_lang(g_desktop_language, "desktop.date.format"),
             (int)tm.tm_year, (int)tm.tm_mon, (int)tm.tm_mday);

    xapi_DrawTextTop(desktop_draw_handle(), x + 18, y + 54, time_text, 30, WIDGET_WHITE);
    xapi_DrawTextTop(desktop_draw_handle(), x + 20, y + 110, date_text, 11, WIDGET_TEXT_DIM);
}

static void draw_system_widget(int x, int y, int w)
{
    draw_widget_card(x, y, w, 132, (char *)xj380_tr_key_lang(g_desktop_language, "desktop.ui.system_status"), "gear");

    char memory_text[64];
    char resolution_text[64];
    char version_text[64];
    memset(memory_text, 0, sizeof(memory_text));
    memset(resolution_text, 0, sizeof(resolution_text));
    memset(version_text, 0, sizeof(version_text));

    format_memory_text(memory_text, sizeof(memory_text));
    snprintf(resolution_text, sizeof(resolution_text), "%llux%llu", g_screen_width, g_screen_height);
    xapi_GetSystemVersion(version_text);

    draw_widget_status_text(x + 20, y + 58, (char *)xj380_tr_key_lang(g_desktop_language, "desktop.ui.system"), version_text);
    draw_widget_status_text(x + 20, y + 82, (char *)xj380_tr_key_lang(g_desktop_language, "desktop.ui.memory"), memory_text);
    draw_widget_status_text(x + 20, y + 106, (char *)xj380_tr_key_lang(g_desktop_language, "desktop.ui.resolution"), resolution_text);
}

struct WidgetAppShortcut
{
    const char *title_zh;
    const char *title_en;
    const char *title_key;
    const char *path;
    const char *icon;
};

static const WidgetAppShortcut g_widget_apps[] = {
    {"文件", "Files", "desktop.shortcut.files", "/apps/system/fmanager/fmanager.elf", "folder-open"},
    {"终端", "Terminal", "desktop.shortcut.terminal", "/apps/system/shell/shell.elf", "file-lines"},
    {"设置", "Settings", "desktop.shortcut.settings", "/apps/system/ctrlmenu/ctrlmenu.elf", "gear"},
    {"文本", "Text", "desktop.shortcut.text", "/apps/builtin/texter/texter.elf", "markdown"},
};

static int widget_app_count()
{
    return (int)(sizeof(g_widget_apps) / sizeof(g_widget_apps[0]));
}

static void widget_app_rect(int widget_x, int widget_y, int index, int *x1, int *y1, int *x2, int *y2)
{
    int col = index % 2;
    int row = index / 2;
    int cell_w = 108;
    int cell_h = 54;
    *x1 = widget_x + 18 + col * (cell_w + 12);
    *y1 = widget_y + 56 + row * (cell_h + 10);
    *x2 = *x1 + cell_w;
    *y2 = *y1 + cell_h;
}

static void draw_apps_widget(int x, int y, int w)
{
    draw_widget_card(x, y, w, 176, (char *)xj380_tr_key_lang(g_desktop_language, "desktop.ui.quick_launch"), "folder-open");

    for (int i = 0; i < widget_app_count(); i++)
    {
        int x1, y1, x2, y2;
        widget_app_rect(x, y, i, &x1, &y1, &x2, &y2);
        xapi_DrawRect(desktop_draw_handle(), x1, y1, x2, y2, WIDGET_GLASS_SOFT, true);
        xapi_DrawRect(desktop_draw_handle(), x1, y1, x1 + 3, y2, WIDGET_BLUE_SOFT, true);
        xapi_DrawFA(desktop_draw_handle(), x1 + 14, y1 + 15, 16, (char *)g_widget_apps[i].icon);
        xapi_DrawTextTop(desktop_draw_handle(), x1 + 42, y1 + 16,
                         (char *)xj380_tr_key_lang(g_desktop_language, g_widget_apps[i].title_key), 12, WIDGET_WHITE);
    }
}

static void draw_note_line(const char *line, int x, int y)
{
    if (line == NULL || line[0] == '\0') return;
    xapi_DrawTextTop(desktop_draw_handle(), x, y, (char *)line, 11, WIDGET_TEXT_DIM);
}

static void draw_note_widget(int x, int y, int w)
{
    draw_widget_card(x, y, w, 132, (char *)xj380_tr_key_lang(g_desktop_language, "desktop.ui.notes"), "file-lines");

    char line[96];
    int line_y = y + 56;
    const char *cursor = g_widget_settings.note;
    for (int row = 0; row < 3 && cursor != NULL && *cursor != '\0'; row++)
    {
        int len = 0;
        while (cursor[len] != '\0' && cursor[len] != '\n' && len + 1 < (int)sizeof(line))
        {
            line[len] = cursor[len];
            len++;
        }
        line[len] = '\0';
        draw_note_line(line, x + 20, line_y);
        line_y += 22;
        if (cursor[len] == '\n') cursor += len + 1;
        else cursor += len;
    }
}

static void draw_desktop_widgets()
{
    if (!desktop_widgets_visible())
    {
        g_widget_area_x1 = 0;
        g_widget_area_y1 = 0;
        g_widget_area_x2 = 0;
        g_widget_area_y2 = 0;
        return;
    }

    int x = desktop_widget_left();
    int y = 42;
    int w = desktop_widget_panel_width();
    int start_y = y;

    if (desktop_widget_enabled(DESKTOP_WIDGET_CLOCK))
    {
        draw_clock_widget(x, y, w);
        y += 150;
    }
    if (desktop_widget_enabled(DESKTOP_WIDGET_SYSTEM))
    {
        draw_system_widget(x, y, w);
        y += 146;
    }
    if (desktop_widget_enabled(DESKTOP_WIDGET_APPS))
    {
        draw_apps_widget(x, y, w);
        y += 190;
    }
    if (desktop_widget_enabled(DESKTOP_WIDGET_NOTE))
    {
        draw_note_widget(x, y, w);
        y += 146;
    }

    g_widget_area_x1 = x;
    g_widget_area_y1 = start_y;
    g_widget_area_x2 = x + w + 8;
    g_widget_area_y2 = y;
}

static const int DESKTOP_MENU_W = 188;
static const int DESKTOP_MENU_ITEM_H = 30;
static const int DESKTOP_MENU_COUNT = 3;

static int desktop_menu_count()
{
    return g_context_shortcut[0] ? 1 : DESKTOP_MENU_COUNT;
}

static void clamp_context_menu_position()
{
    if (g_context_menu_x + DESKTOP_MENU_W > (int)g_screen_width) {
        g_context_menu_x = (int)g_screen_width - DESKTOP_MENU_W - 2;
    }
    if (g_context_menu_y + DESKTOP_MENU_ITEM_H * desktop_menu_count() > (int)g_screen_height) {
        g_context_menu_y = (int)g_screen_height - DESKTOP_MENU_ITEM_H * desktop_menu_count() - 2;
    }
    if (g_context_menu_x < 0) g_context_menu_x = 0;
    if (g_context_menu_y < 24) g_context_menu_y = 24;
}

static void draw_context_menu()
{
    if (!g_context_menu_open) return;

    clamp_context_menu_position();
    int x = g_context_menu_x;
    int y = g_context_menu_y;
    int count = desktop_menu_count();
    int h = DESKTOP_MENU_ITEM_H * count;

    xapi_DrawRect(desktop_draw_handle(), x + 4, y + 4, x + DESKTOP_MENU_W + 4, y + h + 4, WIDGET_SHADOW, true);
    xapi_DrawRect(desktop_draw_handle(), x, y, x + DESKTOP_MENU_W, y + h, 0xf6fbffff, true);
    xapi_DrawRect(desktop_draw_handle(), x, y, x + DESKTOP_MENU_W, y + 2, WIDGET_BLUE, true);

    const char *labels[DESKTOP_MENU_COUNT] = {
        (char *)xj380_tr_key_lang(g_desktop_language, "desktop.ui.show_hide_widgets"),
        (char *)xj380_tr_key_lang(g_desktop_language, "desktop.ui.move_widgets"),
        (char *)xj380_tr_key_lang(g_desktop_language, "desktop.ui.refresh_desktop"),
    };
    if (g_context_shortcut[0])
        labels[0] = xapi_Translate(g_desktop_language, "shortcut.ui.menu_properties", "属性");
    for (int i = 0; i < count; i++)
    {
        int item_y = y + i * DESKTOP_MENU_ITEM_H;
        xapi_DrawTextTop(desktop_draw_handle(), x + 12, item_y + 6, (char *)labels[i], 11, 0x16283aff);
        if (i + 1 < count) {
            xapi_DrawRect(desktop_draw_handle(), x + 8, item_y + DESKTOP_MENU_ITEM_H - 1, x + DESKTOP_MENU_W - 8,
                          item_y + DESKTOP_MENU_ITEM_H - 1, 0xd5e3efff, true);
        }
    }
}

static void current_desktop_path(char *path, size_t path_size)
{
    UserInfo user;
    memset(&user, 0, sizeof(user));
    xapi_GetCurrentUser(&user);
    if (user.name[0] == '\0')
    {
        copy_cstr(path, path_size, "/users/Root/desktop");
        return;
    }

    memset(path, 0, path_size);
    snprintf(path, path_size, "/users/%s/desktop", user.name);
}

static bool seed_desktop_shortcuts()
{
    char directory[256], base[256], marker[XJ380_SHORTCUT_PATH_MAX], shortcut[XJ380_SHORTCUT_PATH_MAX];
    current_desktop_path(directory, sizeof(directory));
    current_user_base_path(base, sizeof(base));
    snprintf(marker, sizeof(marker), "%s/desktop_shortcuts.dat", base);
    XShortcutInfo defaults;
    if (xj380_read_shortcut("/system/resources/shortcuts/浏览器.jlo", &defaults) < 0) return false;
    snprintf(shortcut, sizeof(shortcut), "%s/浏览器.jlo", directory);
    bool migrated = false;
    char legacy_path[XJ380_SHORTCUT_PATH_MAX];
    snprintf(legacy_path, sizeof(legacy_path), "%s/xmuon.jlo", directory);
    XShortcutInfo legacy;
    if (xj380_read_shortcut(legacy_path, &legacy) == 0 && !strcmp(legacy.path, defaults.path) &&
        !strcmp(legacy.icon, defaults.icon))
    {
        // Publish the replacement with O_EXCL before removing the old default.
        // A pre-existing, unrelated destination must remain untouched.
        int result = xj380_create_shortcut(shortcut, defaults.path, defaults.icon);
        XShortcutInfo existing;
        bool same_target = result == 0 || (result == -EEXIST && xj380_read_shortcut(shortcut, &existing) == 0 &&
                                           !strcmp(existing.path, defaults.path) &&
                                           !strcmp(existing.icon, defaults.icon));
        if (same_target && unlink(legacy_path) == 0)
        {
            migrated = true;
            if (saved_icon_slot("浏览器.jlo", -1) < 0)
                for (UINT32 i = 0; i < g_icon_settings.count; ++i)
                    if (!strcmp(g_icon_settings.positions[i].name, "xmuon.jlo"))
                        copy_cstr(g_icon_settings.positions[i].name, sizeof(g_icon_settings.positions[i].name),
                                  "浏览器.jlo");
        }
    }
    struct stat info = {};
    if (stat(marker, &info) == 0 || errno != ENOENT) return migrated;
    xapi_Mkdir(directory);
    int result = xj380_create_shortcut(shortcut, defaults.path, defaults.icon);
    if (result < 0 && result != -EEXIST) return migrated;

    // Optional image profiles can supply additional templates. A broken or
    // missing optional link must not prevent the first-login marker below.
    const char *templates = "/system/resources/shortcuts";
    DIR        *links     = opendir(templates);
    if (links)
    {
        while (struct dirent *entry = readdir(links))
        {
            const char *name = entry->d_name;
            if (name[0] == '.' || strchr(name, '/') || !xj380_is_shortcut(name) ||
                !strcasecmp(name, "浏览器.jlo") || !strcasecmp(name, "xmuon.jlo"))
                continue;
            char source[XJ380_SHORTCUT_PATH_MAX];
            snprintf(source, sizeof(source), "%s/%s", templates, name);
            if (lstat(source, &info) < 0 || !S_ISREG(info.st_mode) || xj380_read_shortcut(source, &defaults) < 0)
                continue;
            snprintf(shortcut, sizeof(shortcut), "%s/%s", directory, name);
            xj380_create_shortcut(shortcut, defaults.path, defaults.icon);
        }
        closedir(links);
    }

    // Seed once per user. Preserve customized links, and respect later deletion.
    int fd = open(marker, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return migrated;
    bool saved = write(fd, "1\n", 2) == 2 && fsync(fd) == 0;
    if (close(fd) < 0) saved = false;
    if (!saved) unlink(marker);
    return migrated;
}

static void poll_desktop_directory()
{
    char directory[256];
    current_desktop_path(directory, sizeof(directory));
    if (xj380_shortcut_icons_changed())
    {
        xj380_clear_shortcut_icons();
        g_needs_redraw = true;
    }
    DirNode *entries = NULL;
    INT32 count = 0;
    xapi_SearchFile(directory, &count, &entries);
    INT32 allocated_count = count;
    // An access/IO failure must not make a populated desktop disappear.
    if (count < 0 || (count && !entries)) return;
    if (count > 255) count = 255;
    bool changed = (UINT32)count != g_entry_count;
    for (INT32 i = 0; !changed && i < count; ++i)
        changed = strcmp(entries[i].filename, g_entries[i].filename) != 0 ||
                  entries[i].filetype != g_entries[i].filetype || entries[i].length != g_entries[i].length;
    xapi_SearchFile_freem(entries, allocated_count);
    if (changed) g_needs_redraw = true;
}

static void refresh_desktop_entries()
{
    // Keep icon identities stable throughout a gesture. Directory refreshes
    // may reorder entries, so preserve selection by filename across reloads.
    if (g_dragging_icon) return;
    char selected_key[256];
    copy_cstr(selected_key, sizeof(selected_key), desktop_icon_key(g_selected_icon));
    char desktop_path[256];
    current_desktop_path(desktop_path, sizeof(desktop_path));
    xapi_Mkdir(desktop_path);

    g_entry_count = 0;
    DirNode *entries = NULL;
    INT32 entry_count = 0;
    xapi_SearchFile(desktop_path, &entry_count, &entries);
    INT32 allocated_count = entry_count;
    if (entry_count <= 0 || entries == NULL) entry_count = 0;
    g_entry_count = (UINT32)entry_count;
    if (g_entry_count > 255) g_entry_count = 255;
    if (g_entry_count != 0 && entries != NULL)
        memcpy(g_entries, entries, sizeof(DirNode) * g_entry_count);
    xapi_SearchFile_freem(entries, allocated_count);

    g_icon_count = (int)g_entry_count + 2;
    arrange_icon_slots();
    g_selected_icon = -1;
    for (int icon = 0; selected_key[0] && icon < g_icon_count; ++icon)
    {
        if (!strcmp(selected_key, desktop_icon_key(icon))) g_selected_icon = icon;
    }
    update_icon_hover(g_pointer_x, g_pointer_y);
}

struct DesktopIconFrame
{
    int hovered_icon, hovered_slot;
    int selected_icon, selected_slot;
    int drag_icon, origin_slot, preview_slot, drag_x, drag_y;
};

static DesktopIconFrame capture_icon_frame()
{
    DesktopIconFrame frame         = {};
    int              hovered_icon  = g_hovered_icon;
    int              selected_icon = g_selected_icon;
    frame.hovered_icon             = hovered_icon >= 0 && hovered_icon < g_icon_count ? hovered_icon : -1;
    frame.selected_icon            = selected_icon >= 0 && selected_icon < g_icon_count ? selected_icon : -1;
    frame.hovered_slot             = frame.hovered_icon >= 0 ? g_icon_slots[frame.hovered_icon] : 0;
    frame.selected_slot            = frame.selected_icon >= 0 ? g_icon_slots[frame.selected_icon] : 0;
    int drag_icon                  = g_drag_icon;
    frame.drag_icon =
        g_dragging_icon && g_icon_drag_moved && drag_icon >= 0 && drag_icon < g_icon_count ? drag_icon : -1;
    frame.origin_slot  = g_drag_origin_slot;
    frame.preview_slot = g_drag_preview_slot;
    frame.drag_x       = icon_x(frame.origin_slot) + g_drag_offset_x;
    frame.drag_y       = icon_y(frame.origin_slot) + g_drag_offset_y;
    int max_x          = (int)g_screen_width - ICON_CELL_W;
    int max_y          = (int)g_screen_height - ICON_CELL_H;
    if (max_x < 0) max_x = 0;
    if (max_y < 24) max_y = 24;
    if (frame.drag_x < 0) frame.drag_x = 0;
    if (frame.drag_y < 24) frame.drag_y = 24;
    if (frame.drag_x > max_x) frame.drag_x = max_x;
    if (frame.drag_y > max_y) frame.drag_y = max_y;
    return frame;
}

static XTextRect icon_cell_rect(int slot)
{
    return {icon_x(slot), icon_y(slot), ICON_CELL_W, ICON_CELL_H};
}

static unsigned icon_feedback_rects(const DesktopIconFrame &frame, XTextRect *rects)
{
    unsigned count = 0;
    if (frame.drag_icon >= 0)
    {
        rects[count++] = icon_cell_rect(frame.preview_slot);
        rects[count++] = {frame.drag_x, frame.drag_y, ICON_CELL_W, ICON_CELL_H};
    }
    else
    {
        if (frame.selected_icon >= 0) rects[count++] = icon_cell_rect(frame.selected_slot);
        if (frame.hovered_icon >= 0 && frame.hovered_icon != frame.selected_icon)
            rects[count++] = icon_cell_rect(frame.hovered_slot);
    }
    return count;
}

static bool restore_static_desktop_rect(const XTextRect &rect)
{
    int width  = rect.width;
    int height = rect.height;
    if (rect.x < 0 || rect.y < 0 || width > ICON_CELL_W || height > ICON_CELL_H) return true;
    if (rect.x + width > (int)g_screen_width) width = (int)g_screen_width - rect.x;
    if (rect.y + height > (int)g_screen_height) height = (int)g_screen_height - rect.y;
    if (width <= 0 || height <= 0) return true;
    if (g_static_checkpoint)
        return xapi_RestorePaintCheckpoint(g_desktop_handle, desktop_draw_handle(),
                                           rect.x, rect.y, width, height) == 0;
    if (!g_static_desktop_pixels) return false;
    static XCOLORA pixels[ICON_CELL_W * ICON_CELL_H];
    for (int row = 0; row < height; ++row)
        memcpy(pixels + row * width, g_static_desktop_pixels + (rect.y + row) * g_screen_width + rect.x,
               width * sizeof(XCOLORA));
    xapi_WriteBufferA(desktop_draw_handle(), rect.x, rect.y, width, height, pixels);
    return true;
}

static void draw_desktop_icon_at(int icon, int slot, int offset_x = 0, int offset_y = 0)
{
    if (icon < 2)
    {
        const char *key  = icon == 0 ? "desktop.ui.system" : "desktop.ui.trash";
        DesktopIconImage image = icon == 0 ? DesktopIconImage::System : DesktopIconImage::Trash;
        draw_desktop_icon(xj380_tr_key_lang(g_desktop_language, key), image, slot, offset_x, offset_y);
        return;
    }
    char directory[256];
    current_desktop_path(directory, sizeof(directory));
    draw_desktop_entry((UINT32)(icon - 2), directory, slot, offset_x, offset_y);
}

static void draw_desktop_icons(const DesktopIconFrame &frame)
{
    for (int icon = 0; icon < g_icon_count; ++icon)
    {
        if (icon != frame.drag_icon) draw_desktop_icon_at(icon, g_icon_slots[icon]);
    }
}

static bool draw_icon_feedback(const DesktopIconFrame &frame)
{
    if (frame.drag_icon >= 0)
    {
        if (!draw_icon_selection_box(frame.preview_slot, true)) return false;
        for (int icon = 0; icon < g_icon_count; ++icon)
        {
            if (icon != frame.drag_icon && g_icon_slots[icon] == frame.preview_slot)
                draw_desktop_icon_at(icon, frame.preview_slot);
        }
        draw_desktop_icon_at(frame.drag_icon, frame.origin_slot, frame.drag_x - icon_x(frame.origin_slot),
                             frame.drag_y - icon_y(frame.origin_slot));
        return true;
    }
    if (frame.hovered_icon >= 0 && frame.hovered_icon != frame.selected_icon)
    {
        if (!draw_icon_selection_box(frame.hovered_slot, false)) return false;
        draw_desktop_icon_at(frame.hovered_icon, frame.hovered_slot);
    }
    if (frame.selected_icon >= 0)
    {
        if (!draw_icon_selection_box(frame.selected_slot, true)) return false;
        draw_desktop_icon_at(frame.selected_icon, frame.selected_slot);
    }
    return true;
}

static void draw_shortcut_error()
{
    if (!__atomic_load_n(&g_shortcut_error_deadline, __ATOMIC_ACQUIRE)) return;
    int error = __atomic_load_n(&g_shortcut_error, __ATOMIC_RELAXED);
    bool shortcut = __atomic_load_n(&g_launch_error_is_shortcut, __ATOMIC_RELAXED);
    int width = (int)g_screen_width - 32;
    if (width > 440) width = 440;
    if (width < 80) return;
    int left = ((int)g_screen_width - width) / 2;
    xapi_DrawRect(desktop_draw_handle(), left, 40, left + width - 1, 139, 0x19344fff, true);
    xapi_DrawRect(desktop_draw_handle(), left, 40, left + width - 1, 139, WIDGET_BLUE_SOFT, false);
    xtext_draw_ui_rect(desktop_draw_handle(), left + 16, 48, width - 32, 28,
                       xj380_tr_key_lang(g_desktop_language, shortcut ?
                           "shortcut.ui.open_failed" : "desktop.ui.launch_failed"), 12, WIDGET_WHITE);
    xtext_draw_ui_wrapped_rect(desktop_draw_handle(), left + 16, 80, width - 32, 52,
                               xj380_tr_key_lang(g_desktop_language, shortcut ?
                                   xj380_shortcut_error(error) : "desktop.ui.check_application"), 10, WIDGET_WHITE, 9);
}

static void cache_static_desktop(const DesktopIconFrame &frame)
{
    g_static_checkpoint = xapi_SavePaintCheckpoint(g_desktop_handle, desktop_draw_handle()) == 0;
    if (g_static_checkpoint)
    {
        free(g_static_desktop_pixels);
        g_static_desktop_pixels = NULL;
        g_static_drag_icon = frame.drag_icon;
        return;
    }
    if (!g_static_desktop_pixels && g_screen_width && g_screen_height <= (size_t)-1 / sizeof(XCOLORA) / g_screen_width)
        g_static_desktop_pixels = (XCOLORA *)malloc(g_screen_width * g_screen_height * sizeof(XCOLORA));
    if (!g_static_desktop_pixels) return;
    xapi_ReadBufferA(desktop_draw_handle(), 0, 0, g_screen_width, g_screen_height, (XCOLOR *)g_static_desktop_pixels);
    g_static_drag_icon = frame.drag_icon;
}

static void draw_static_desktop(const DesktopIconFrame &frame)
{
    draw_desktop_icons(frame);
    draw_desktop_widgets();
    cache_static_desktop(frame);
}

static bool feedback_intersects(const XTextRect *rects, unsigned count, int x1, int y1, int x2, int y2)
{
    for (unsigned i = 0; i < count; ++i)
        if (rects[i].x < x2 && rects[i].y < y2 && rects[i].x + rects[i].width > x1 && rects[i].y + rects[i].height > y1)
            return true;
    return false;
}

static bool draw_desktop_feedback(const DesktopIconFrame &frame, const XTextRect *rects, unsigned count,
                                  bool full_refresh)
{
    if (!draw_icon_feedback(frame)) return false;
    // Feedback may cross widgets. Restore their foreground order only when
    // needed; unrelated icons and panels remain in the cached scene.
    if (desktop_widgets_visible() && feedback_intersects(rects, count, g_widget_area_x1, g_widget_area_y1,
                                                         g_widget_area_x2 + 5, g_widget_area_y2 + 5))
        draw_desktop_widgets();
    if (full_refresh)
    {
        draw_shortcut_error();
        draw_context_menu();
    }
    return true;
}

static void refresh_widget_area()
{
    g_widgets_dirty = false;
    redraw_desktop();
}

static void redraw_desktop()
{
    if (!begin_desktop_paint()) return;
    DesktopSettings settings;
    load_desktop_settings(&settings);
    update_desktop_settings_snapshot(&settings);
    draw_background(settings.BackgroundFilePath);
    cache_desktop_background();
    refresh_desktop_entries();
    DesktopIconFrame frame = capture_icon_frame();
    XTextRect        rects[3];
    unsigned         count = icon_feedback_rects(frame, rects);
    draw_static_desktop(frame);
    const bool ready = draw_desktop_feedback(frame, rects, count, true);
    if (ready) xapi_RefreshWindow(desktop_draw_handle());
    finish_desktop_paint(rects, count, ready);
}

static void repaint_desktop_icons(bool overlays_changed)
{
    if (!begin_desktop_paint()) return;
    DesktopIconFrame frame = capture_icon_frame();
    XTextRect        rects[3];
    unsigned         count   = icon_feedback_rects(frame, rects);
    const bool       rebuild = (!g_static_checkpoint && !g_static_desktop_pixels) || g_static_drag_icon != frame.drag_icon;
    const bool       full_refresh = rebuild || overlays_changed || g_context_menu_open ||
                                    __atomic_load_n(&g_shortcut_error_deadline, __ATOMIC_ACQUIRE);
    if (rebuild)
    {
        // Remove the dragged source once at gesture start; rebuild once more
        // after the drop to record its new slot and any displaced icon.
        if (g_wallpaper_checkpoint)
        {
            if (xapi_RestorePaintWallpaper(g_desktop_handle, desktop_draw_handle(), 0, 0,
                                           g_screen_width, g_screen_height, false) < 0)
            {
                finish_desktop_paint(rects, count, false);
                return;
            }
        }
        else if (g_background_pixels)
            xapi_WriteBufferA(desktop_draw_handle(), 0, 0, g_screen_width, g_screen_height, g_background_pixels);
        else if (g_launch_in_progress)
        {
            finish_desktop_paint(rects, count, false);
            return;
        }
        else
            draw_background(g_desktop_background_path);
        draw_static_desktop(frame);
    }
    else if (full_refresh)
    {
        // Menus and error messages are drawn over this checkpoint so their
        // removal needs neither wallpaper decoding nor a directory refresh.
        if (g_static_checkpoint)
        {
            if (xapi_RestorePaintCheckpoint(g_desktop_handle, desktop_draw_handle(), 0, 0,
                                            g_screen_width, g_screen_height) < 0)
            {
                finish_desktop_paint(rects, count, false);
                return;
            }
        }
        else
            xapi_WriteBufferA(desktop_draw_handle(), 0, 0, g_screen_width, g_screen_height, g_static_desktop_pixels);
    }
    else
    {
        // Restore old and new footprints from the complete static scene.
        // Never clear the visible desktop or decode every icon on each move.
        bool restored = true;
        for (unsigned i = 0; restored && i < g_feedback_rect_count; ++i)
            restored = restore_static_desktop_rect(g_feedback_rects[i]);
        for (unsigned i = 0; restored && i < count; ++i)
            restored = restore_static_desktop_rect(rects[i]);
        if (!restored)
        {
            finish_desktop_paint(rects, count, false);
            return;
        }
    }
    if (!draw_desktop_feedback(frame, rects, count, full_refresh))
    {
        finish_desktop_paint(rects, count, false);
        return;
    }
    if (full_refresh)
        xapi_RefreshWindow(desktop_draw_handle());
    else
    {
        for (unsigned i = 0; i < g_feedback_rect_count; ++i)
        {
            const XTextRect &rect = g_feedback_rects[i];
            xapi_RefreshPartWindow(desktop_draw_handle(), rect.x, rect.y, rect.x + rect.width, rect.y + rect.height);
        }
        for (unsigned i = 0; i < count; ++i)
        {
            const XTextRect &rect = rects[i];
            xapi_RefreshPartWindow(desktop_draw_handle(), rect.x, rect.y, rect.x + rect.width, rect.y + rect.height);
        }
    }
    finish_desktop_paint(rects, count, true);
}

static INT64 run_with_one_arg(const char *path, const char *arg)
{
    char *argv[] = {(char *)arg, NULL};
    return xj380_launch_desktop_entry((char *)path, argv);
}

static INT64 open_desktop_file(char *path)
{
    const char *dot = strrchr(path, '.');
    bool associated = dot && (!strcasecmp(dot, ".desktop") || !strcasecmp(dot, ".mp3") || !strcasecmp(dot, ".wav"));
    if (xj380_is_shortcut(path) || associated || xj380_probe_executable(path) != XLAUNCH_DOCUMENT)
        return xj380_launch_desktop_entry(path, NULL);
    if (dot && (!strcasecmp(dot, ".zip") || !strcasecmp(dot, ".tar")))
        return run_with_one_arg("/apps/system/xarchive/xarchive.elf", path);
    if (dot && (!strcmp(dot, ".png") || !strcmp(dot, ".jpg") || !strcmp(dot, ".jpeg") || !strcmp(dot, ".bmp")))
        return run_with_one_arg("/apps/builtin/picturer/picturer.elf", path);
    return run_with_one_arg("/apps/builtin/texter/texter.elf", path);
}

static int transfer_launch_record(int fd, void *record, size_t size, size_t &offset, bool writing)
{
    // Retain partial records across nonblocking calls. Use the syscall result
    // directly because the native runtime shares errno with the input thread.
    INT64 count = (INT64)enter_syscall(writing ? SYS_WRITE : SYS_READ, fd,
                                      (UINT64)((char *)record + offset), size - offset, 0, 0, 0);
    if (count < 0) return count == -EAGAIN || count == -EINTR ? 0 : (int)count;
    if (count == 0) return -EPIPE;
    offset += (size_t)count;
    if (offset < size) return 0;
    offset = 0;
    return 1;
}

static void desktop_launch_worker(int fd)
{
    DesktopLaunchRequest request;
    DesktopLaunchResult result = {};
    size_t offset = 0;
    bool reporting = false;
    for (;;)
    {
        // Applications launched through XAPI are children of this process.
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        pollfd channel = {fd, (short)(reporting ? POLLOUT : POLLIN), 0};
        int ready = poll(&channel, 1, 250);
        if (ready < 0 && errno != EINTR) return;
        if (ready <= 0) continue;
        if (channel.revents & (POLLHUP | POLLERR | POLLNVAL)) return;

        int transferred = reporting ? transfer_launch_record(fd, &result, sizeof(result), offset, true) :
                                      transfer_launch_record(fd, &request, sizeof(request), offset, false);
        if (transferred < 0) return;
        if (transferred == 0) continue;
        if (reporting)
        {
            reporting = false;
            continue;
        }

        INT64 launched;
        if (request.kind == DesktopLaunchKind::Directory)
            launched = run_with_one_arg("/apps/system/fmanager/fmanager.elf", request.path);
        else if (request.kind == DesktopLaunchKind::File)
            launched = open_desktop_file(request.path);
        else if (request.kind == DesktopLaunchKind::Properties)
            launched = run_with_one_arg("/apps/system/shortcutprops/shortcutprops.elf", request.path);
        else
            launched = xj380_launch_desktop_entry(request.path, NULL);
        result.error = launched < 0 ? (int)launched : 0;
        result.kind = request.kind;
        result.shortcut = request.kind == DesktopLaunchKind::File && xj380_is_shortcut(request.path);
        // In both cases the desktop can resume its own disk reads.
        reporting = true;
    }
}

static void start_desktop_launch_worker()
{
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sockets) < 0) return;
    // Fork before creating the window and its input thread. The worker gets
    // the desktop's credentials and its own libc state without drawing buffers.
    g_launch_worker = fork();
    if (g_launch_worker == 0)
    {
        close(sockets[0]);
        desktop_launch_worker(sockets[1]);
        close(sockets[1]);
        _exit(0);
    }
    close(sockets[1]);
    if (g_launch_worker > 0) g_launch_socket = sockets[0];
    else close(sockets[0]);
}

static void queue_desktop_launch(const char *path, DesktopLaunchKind kind)
{
    // The input callback is the sole producer. Publish the path and kind as a
    // snapshot so a directory refresh cannot change a pending launch.
    unsigned write_index = __atomic_load_n(&g_launch_write_index, __ATOMIC_RELAXED);
    unsigned read_index = __atomic_load_n(&g_launch_read_index, __ATOMIC_ACQUIRE);
    if (write_index - read_index == DESKTOP_LAUNCH_QUEUE_SIZE)
    {
        __atomic_store_n(&g_launch_queue_full, true, __ATOMIC_RELEASE);
        return;
    }
    DesktopLaunchRequest &request = g_launch_requests[write_index % DESKTOP_LAUNCH_QUEUE_SIZE];
    request.kind = kind;
    copy_cstr(request.path, sizeof(request.path), path);
    __atomic_store_n(&g_launch_write_index, write_index + 1, __ATOMIC_RELEASE);
}

static void show_desktop_launch_failure(int error, bool shortcut = false)
{
    struct timespec now = {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    __atomic_store_n(&g_launch_error_is_shortcut, shortcut, __ATOMIC_RELAXED);
    __atomic_store_n(&g_shortcut_error, error, __ATOMIC_RELAXED);
    UINT64 deadline = (UINT64)now.tv_sec * 1000000000ULL + now.tv_nsec + 5000000000ULL;
    __atomic_store_n(&g_shortcut_error_deadline, deadline, __ATOMIC_RELEASE);
    __atomic_store_n(&g_overlays_dirty, true, __ATOMIC_RELEASE);
}

static void dispatch_desktop_launches()
{
    static size_t request_offset, result_offset;
    static DesktopLaunchResult result;
    unsigned read_index = __atomic_load_n(&g_launch_read_index, __ATOMIC_RELAXED);
    unsigned write_index = __atomic_load_n(&g_launch_write_index, __ATOMIC_ACQUIRE);
    if (__atomic_exchange_n(&g_launch_queue_full, false, __ATOMIC_ACQUIRE))
        show_desktop_launch_failure(-EAGAIN);
    if (g_launch_socket >= 0)
    {
        int status = 0;
        if (g_launch_in_progress)
        {
            status = transfer_launch_record(g_launch_socket, &result, sizeof(result), result_offset, false);
            if (status > 0)
            {
                g_launch_in_progress = false;
                if (result.error < 0)
                {
                    if (result.kind == DesktopLaunchKind::Properties)
                        xapi_SendAppMessage(
                            (char *)xapi_Translate(g_desktop_language, "shortcut.ui.properties", "快捷方式属性"),
                            (char *)xj380_tr_key_lang(g_desktop_language, xj380_shortcut_error(result.error)));
                    else
                        show_desktop_launch_failure(result.error, result.shortcut);
                }
            }
        }
        if (status >= 0 && !g_launch_in_progress && read_index != write_index)
        {
            DesktopLaunchRequest &request = g_launch_requests[read_index % DESKTOP_LAUNCH_QUEUE_SIZE];
            status = transfer_launch_record(g_launch_socket, &request, sizeof(request), request_offset, true);
            if (status > 0)
            {
                g_launch_in_progress = true;
                __atomic_store_n(&g_launch_read_index, read_index + 1, __ATOMIC_RELEASE);
            }
        }
        if (status < 0)
        {
            close(g_launch_socket);
            g_launch_socket = -1;
            g_launch_in_progress = false;
            show_desktop_launch_failure(status);
        }
    }
    if (g_launch_socket < 0)
    {
        if (read_index != write_index)
        {
            __atomic_store_n(&g_launch_read_index, write_index, __ATOMIC_RELEASE);
            show_desktop_launch_failure(-EPIPE);
        }
        if (g_launch_worker > 0 && waitpid(g_launch_worker, NULL, WNOHANG) > 0) g_launch_worker = -1;
    }
}

static void queue_desktop_entry(const char *filename, DesktopLaunchKind kind)
{
    char desktop_path[256], run_path[sizeof(DesktopLaunchRequest::path)];
    current_desktop_path(desktop_path, sizeof(desktop_path));
    path_join(run_path, sizeof(run_path), desktop_path, filename);
    queue_desktop_launch(run_path, kind);
}

static void open_desktop_icon_at(int x, int y)
{
    int icon = icon_at(x, y);
    if (icon < 0) return;
    if (icon < 2)
    {
        if (icon == 0) queue_desktop_launch("/apps/system/fmanager/fmanager.elf", DesktopLaunchKind::Application);
        return;
    }

    UINT32 index = (UINT32)(icon - 2);
    if (index >= g_entry_count) return;
    const DirNode &entry = g_entries[index];
    queue_desktop_entry(entry.filename, entry.filetype == 1 ? DesktopLaunchKind::Directory : DesktopLaunchKind::File);
}

static void reset_desktop_double_click()
{
    g_last_click_icon = -1;
    g_last_click_ns = 0;
}

static void open_desktop_icon_on_double_click(int x, int y, UINT64 now_ns)
{
    int icon = icon_at(x, y);
    if (icon < 0)
    {
        reset_desktop_double_click();
        return;
    }

    // The message thread must not read/parse settings between the two clicks.
    UINT64 double_click_ns = __atomic_load_n(&g_double_click_ns, __ATOMIC_ACQUIRE);
    bool is_double_click = icon == g_last_click_icon && now_ns >= g_last_click_ns &&
                           now_ns - g_last_click_ns < double_click_ns;
    if (is_double_click)
    {
        reset_desktop_double_click();
        open_desktop_icon_at(x, y);
        return;
    }

    g_last_click_icon = icon;
    g_last_click_ns = now_ns;
}

static void begin_icon_drag(int x, int y)
{
    if (g_context_menu_open || y < 24) return;
    int icon = icon_at(x, y);
    select_desktop_icon(icon);
    update_icon_hover(x, y);
    if (icon < 0) return;

    g_drag_icon = icon;
    g_drag_start_x = x;
    g_drag_start_y = y;
    g_drag_origin_slot = g_icon_slots[icon];
    g_drag_preview_slot = g_drag_origin_slot;
    g_drag_offset_x     = 0;
    g_drag_offset_y     = 0;
    g_dragging_icon = true;
    g_icon_drag_moved = false;
}

static void move_icon_drag(int x, int y)
{
    if (!g_dragging_icon) return;
    int dx = x - g_drag_start_x;
    int dy = y - g_drag_start_y;
    if (!g_icon_drag_moved && dx > -ICON_DRAG_THRESHOLD && dx < ICON_DRAG_THRESHOLD &&
        dy > -ICON_DRAG_THRESHOLD && dy < ICON_DRAG_THRESHOLD)
        return;

    int slot = nearest_icon_slot(x, y);
    if (!g_icon_drag_moved || dx != g_drag_offset_x || dy != g_drag_offset_y || slot != g_drag_preview_slot)
    {
        g_icon_drag_moved   = true;
        g_drag_offset_x     = dx;
        g_drag_offset_y     = dy;
        g_drag_preview_slot = slot;
        g_icons_dirty       = true;
    }
}

static bool end_icon_drag(int x, int y)
{
    if (!g_dragging_icon) return false;
    move_icon_drag(x, y);
    bool icon_dragged = g_icon_drag_moved;
    if (icon_dragged)
    {
        int target_slot = g_drag_preview_slot;
        int target_icon = -1;
        for (int icon = 0; icon < g_icon_count; icon++)
        {
            if (icon != g_drag_icon && g_icon_slots[icon] == target_slot)
            {
                target_icon = icon;
                break;
            }
        }

        g_icon_slots[g_drag_icon] = target_slot;
        if (target_icon >= 0) g_icon_slots[target_icon] = g_drag_origin_slot;
        save_icon_layout();
    }

    g_dragging_icon = false;
    g_icon_drag_moved = false;
    g_drag_icon = -1;
    // Selection persists on release, including after a double-click or drop.
    // Feedback uses the cached scene; a click must not reload the wallpaper.
    if (icon_dragged) g_icons_dirty = true;
    update_icon_hover(x, y);
    return icon_dragged;
}

static bool open_widget_app_at(int x, int y)
{
    if (!desktop_widget_enabled(DESKTOP_WIDGET_APPS)) return false;

    int widget_x = desktop_widget_left();
    int widget_y = 42;
    int widget_w = desktop_widget_panel_width();
    (void)widget_w;
    if (desktop_widget_enabled(DESKTOP_WIDGET_CLOCK)) widget_y += 150;
    if (desktop_widget_enabled(DESKTOP_WIDGET_SYSTEM)) widget_y += 146;

    for (int i = 0; i < widget_app_count(); i++)
    {
        int x1, y1, x2, y2;
        widget_app_rect(widget_x, widget_y, i, &x1, &y1, &x2, &y2);
        if (x >= x1 && x <= x2 && y >= y1 && y <= y2)
        {
            queue_desktop_launch(g_widget_apps[i].path, DesktopLaunchKind::Application);
            return true;
        }
    }
    return false;
}

static void handle_widget_command(UINT64 command)
{
    DesktopWidgetSettings previous = g_widget_settings;
    if (command == DESKTOP_CMD_TOGGLE_WIDGETS || command == DESKTOP_CMD_NEXT_WIDGET_LAYOUT)
    {
        char path[256];
        current_widget_settings_path(path, sizeof(path));
        // Retry only for an explicit edit, and reload data hidden by an earlier
        // refusal before changing it. Startup defaults remain display-only.
        if (xj380_ensure_file_access(path, XFA_READ | XFA_WRITE | XFA_CREATE) < 0 || !load_widget_settings())
        {
            g_widget_settings = previous;
            xapi_SendAppMessage((char *)xj380_tr_key_lang(g_desktop_language, "desktop.notice.desktop"),
                                (char *)xj380_tr_key_lang(g_desktop_language, "desktop.notice.cannot_access_widget_settings_changes_were_not_saved"));
            return;
        }
    }
    previous = g_widget_settings;
    if (command == DESKTOP_CMD_TOGGLE_WIDGETS)
    {
        if (desktop_widgets_visible())
        {
            g_widget_settings.enabled_flags = 0;
        }
        else
        {
            g_widget_settings.enabled_flags = DESKTOP_WIDGET_ALL;
        }
        if (!save_widget_settings())
        {
            g_widget_settings = previous;
            xapi_SendAppMessage((char *)xj380_tr_key_lang(g_desktop_language, "desktop.notice.desktop"), (char *)xj380_tr_key_lang(g_desktop_language, "desktop.notice.cannot_save_widget_settings"));
        }
        g_needs_redraw = true;
    }
    else if (command == DESKTOP_CMD_NEXT_WIDGET_LAYOUT)
    {
        g_widget_settings.layout = (g_widget_settings.layout + 1) % 3;
        if (!save_widget_settings())
        {
            g_widget_settings = previous;
            xapi_SendAppMessage((char *)xj380_tr_key_lang(g_desktop_language, "desktop.notice.desktop"), (char *)xj380_tr_key_lang(g_desktop_language, "desktop.notice.cannot_save_widget_settings"));
        }
        g_needs_redraw = true;
    }
    else if (command == DESKTOP_CMD_REFRESH_WIDGETS)
    {
        g_needs_redraw = true;
    }
}

static void remember_context_shortcut(int x, int y)
{
    g_context_shortcut[0] = 0;
    int icon = icon_at(x, y);
    if (icon < 2 || (UINT32)(icon - 2) >= g_entry_count) return;
    const DirNode &entry = g_entries[icon - 2];
    if (entry.filetype != 1 && xj380_is_shortcut(entry.filename))
        copy_cstr(g_context_shortcut, sizeof(g_context_shortcut), entry.filename);
}

static bool handle_context_menu_click(int x, int y)
{
    if (!g_context_menu_open) return false;

    int menu_x = g_context_menu_x;
    int menu_y = g_context_menu_y;
    int menu_h = DESKTOP_MENU_ITEM_H * desktop_menu_count();
    g_context_menu_open = false;
    __atomic_store_n(&g_overlays_dirty, true, __ATOMIC_RELEASE);

    if (x >= menu_x && x <= menu_x + DESKTOP_MENU_W && y >= menu_y && y <= menu_y + menu_h)
    {
        int item = (y - menu_y) / DESKTOP_MENU_ITEM_H;
        if (item == 0 && g_context_shortcut[0])
            queue_desktop_entry(g_context_shortcut, DesktopLaunchKind::Properties);
        else if (item == 0) handle_widget_command(DESKTOP_CMD_TOGGLE_WIDGETS);
        else if (item == 1) handle_widget_command(DESKTOP_CMD_NEXT_WIDGET_LAYOUT);
        else if (item == 2) handle_widget_command(DESKTOP_CMD_REFRESH_WIDGETS);
    }
    return true;
}

static void desktop_MessagePrcor(UINT64 Type, UINT64 hData, UINT64 lData)
{
    UINT64 timestamp_ns = 0;
    bool timed = xapi_DecodePointerMessage(&Type, &hData, &lData, &timestamp_ns, 0);
    if (Type == MSG_POINTER_CANCEL)
    {
        reset_desktop_double_click();
        if (g_dragging_icon) g_icons_dirty = true;
        g_dragging_icon = g_icon_drag_moved = false;
        g_drag_icon = -1;
        return;
    }
    // Legacy kernels still deliver coordinates directly. New registrations
    // always use capture time, even when callback delivery takes much longer.
    if (!timed && Type == MSG_LBUTTON)
    {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        {
            reset_desktop_double_click();
            return;
        }
        timestamp_ns = (UINT64)now.tv_sec * 1000000000ULL + (UINT64)now.tv_nsec;
    }
    if (Type == MSG_LBUTTON)
    {
        int x = (int)hData;
        int y = (int)lData;
        bool icon_dragged = end_icon_drag(x, y);
        if (handle_context_menu_click(x, y))
        {
            update_icon_hover(x, y);
            reset_desktop_double_click();
            return;
        }
        if (icon_dragged)
        {
            reset_desktop_double_click();
            return;
        }
        if (y >= 24 && open_widget_app_at(x, y))
        {
            reset_desktop_double_click();
            return;
        }
        if (y >= 24) open_desktop_icon_on_double_click(x, y, timestamp_ns);
        else reset_desktop_double_click();
    }
    else if (Type == MSG_RBUTTON)
    {
        reset_desktop_double_click();
        remember_context_shortcut((int)hData, (int)lData);
        g_context_menu_x = (int)hData;
        g_context_menu_y = (int)lData;
        g_context_menu_open = true;
        update_icon_hover((int)hData, (int)lData);
        __atomic_store_n(&g_overlays_dirty, true, __ATOMIC_RELEASE);
    }
    else if (Type == MSG_CRL)
    {
        handle_widget_command(hData);
    }
    else if (Type == MSG_LBUTTON_PRESS)
    {
        begin_icon_drag((int)hData, (int)lData);
    }
    else if (Type == MSG_MOVE)
    {
        update_icon_hover((int)hData, (int)lData);
        move_icon_drag((int)hData, (int)lData);
    }
}

static int desktop_main_impl(int argc, char *argv[], char *envp[])
{
    (void)argc;
    (void)argv;
    (void)envp;

    start_desktop_launch_worker();
    XWINDOW window;
    memset(&window, 0, sizeof(window));
    window.title = (char *)xj380_tr_key_lang(xj380_read_language(), "desktop.ui.desktop");
    window.sets = XWIN_DESKTOP;
    xapi_CreateWindow(&g_desktop_handle, &window);
    if (g_desktop_handle == 0) return 1;

    xapi_GetWindowSize(g_desktop_handle, &g_screen_width, &g_screen_height);
    load_mouse_settings();
    SetTimedMsgPrcor(g_desktop_handle, desktop_MessagePrcor);
    load_widget_settings();
    load_icon_settings();
    bool shortcuts_migrated = seed_desktop_shortcuts();
    redraw_desktop();
    if (shortcuts_migrated) save_icon_layout();

    int settings_poll_ticks = 0;
    while (1)
    {
        dispatch_desktop_launches();
        UINT64 deadline = __atomic_load_n(&g_shortcut_error_deadline, __ATOMIC_ACQUIRE);
        if (deadline)
        {
            struct timespec now = {};
            clock_gettime(CLOCK_MONOTONIC, &now);
            UINT64 now_ns = (UINT64)now.tv_sec * 1000000000ULL + now.tv_nsec;
            if (now_ns >= deadline && __atomic_compare_exchange_n(&g_shortcut_error_deadline, &deadline, 0, false,
                                                                 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                __atomic_store_n(&g_overlays_dirty, true, __ATOMIC_RELEASE);
        }
        // FAT32 can hold the volume for the whole ELF read. Keep rendering
        // from memory until the worker reports that the launch has returned.
        bool overlays_changed = __atomic_exchange_n(&g_overlays_dirty, false, __ATOMIC_ACQUIRE);
        if (g_needs_redraw && !g_launch_in_progress)
        {
            g_needs_redraw = false;
            g_icons_dirty  = false;
            redraw_desktop();
        }
        else if (g_icons_dirty || overlays_changed)
        {
            g_icons_dirty = false;
            repaint_desktop_icons(overlays_changed);
        }
        TimeType tm;
        memset(&tm, 0, sizeof(tm));
        xapi_GetTimeX(&tm);
        if (desktop_widgets_visible() && tm.tm_min != g_last_widget_min)
        {
            g_last_widget_min = tm.tm_min;
            g_widgets_dirty = true;
        }
        if (g_widgets_dirty && !g_launch_in_progress)
        {
            refresh_widget_area();
        }
        if (!g_launch_in_progress && !g_dragging_icon && ++settings_poll_ticks >= 60)
        {
            settings_poll_ticks = 0;
            load_mouse_settings();
            poll_desktop_directory();
        }
        xapi_Sleep(16);
    }

    return 0;
}

extern "C" int desktop_main_cpp(int argc, char *argv[], char *envp[]) asm("_Z4mainiPPcS0_");
extern "C" int desktop_main_cpp(int argc, char *argv[], char *envp[])
{
    return desktop_main_impl(argc, argv, envp);
}
