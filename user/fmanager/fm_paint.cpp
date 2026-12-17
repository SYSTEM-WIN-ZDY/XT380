#include <xtext_layout.h>
#include <x3api.h>
#include <krlibc.h>
#include "fm_proto.h"
#include <xguiapi.h>
#include <xposix/stdlib.h>
#include <xposix/errno.h>
#include <libsys.h>
#include <xmount.h>
#include <xshortcut.h>

char path[1024] = "/";

FILE_TYPEINFO_INDEX file_ti_index[2048];
DirNode file_dir_cache[256];

bool need_duopage = false;
int  file_count_base = 0;
int  file_count = 0;

static const int FM_TOOLBAR_HEIGHT = 26;
static const int FM_HEADER_TOP = 120;
static const int FM_HEADER_HEIGHT = 24;
static const int FM_LIST_TOP = FM_HEADER_TOP + FM_HEADER_HEIGHT;
static const int FM_SIDEBAR_TOP = FM_LIST_TOP + 4;
static const int FM_ROW_HEIGHT = 24;
static const int FM_SIDEBAR_W = 132;
static const int FM_TILE_HEIGHT = 132;
static const int FM_TILE_GAP = 12;
static const int FM_TILE_STEP = FM_TILE_HEIGHT + FM_TILE_GAP;

static XMountInfo mount_cache[256];
static XMountPoint mount_points[XMOUNT_MAX_POINTS];
static INT64 mount_list_error;

static unsigned pending_damage = FM_RELOAD | FM_LAYOUT;
static bool dirty_rows[256];
static char cached_path[1024];
static HDLE drawing_surface;

void fm_invalidate(unsigned damage)
{
    pending_damage |= damage;
    need_paint = true;
}

HDLE fm_draw_handle() { return drawing_surface; }

bool fm_begin_frame()
{
    UINT64 width = 0, height = 0;
    xapi_GetWindowSize(handle, &width, &height);
    if (width == 0 || height == 0 || width > 16384 || height > 16384) return false;
    if ((int)width != fmr_width || (int)height != fmr_height)
    {
        fmr_width = (int)width;
        fmr_height = (int)height;
        fm_invalidate(FM_LAYOUT);
    }
    INT64 surface = xapi_BeginPaint(handle, fmr_width, fmr_height);
    drawing_surface = surface < 0 ? 0 : (HDLE)surface;
    return drawing_surface != 0;
}

bool fm_end_frame()
{
    if (!drawing_surface) return false;
    HDLE surface = drawing_surface;
    drawing_surface = 0;
    if (xapi_EndPaint(handle, surface) < 0)
    {
        fm_invalidate(FM_LAYOUT);
        return false;
    }
    return true;
}

struct FmIconCache
{
    const char *name;
    int width, height;
    UINT32 background;
    XCOLORA *pixels;
};
static FmIconCache icon_cache[32];

void fm_draw_icon(int x, int y, int width, const char *name, UINT32 background)
{
    FmIconCache *empty = NULL;
    for (unsigned i = 0; i < sizeof(icon_cache) / sizeof(icon_cache[0]); ++i)
    {
        FmIconCache *entry = &icon_cache[i];
        if (!entry->pixels) { if (!empty) empty = entry; continue; }
        if (entry->width == width && entry->background == background && strcmp(entry->name, name) == 0)
        {
            xapi_WriteBufferA(fm_draw_handle(), x, y, width, entry->height, entry->pixels);
            return;
        }
    }
    int height = xapi_DrawFA(fm_draw_handle(), x, y, width, (char *)name);
    if (!empty || height <= 0 || height > 64 || x < 0 || y < 0 || x + width > fmr_width ||
        y + height > fmr_height) return;
    XCOLORA *pixels = (XCOLORA *)malloc((size_t)width * height * sizeof(XCOLORA));
    if (!pixels) return;
    xapi_ReadBufferA(fm_draw_handle(), x, y, width, height, (XCOLOR *)pixels);
    *empty = {name, width, height, background, pixels};
}

void fm_draw_background()
{
    static XCOLORA *pixels;
    static int cached_width;
    int width = fmr_width - 1;
    if (pixels && cached_width == width)
    {
        xapi_WriteBufferA(fm_draw_handle(), 0, 26, width, 94, pixels);
        return;
    }
    free(pixels);
    pixels = NULL;
    cached_width = 0;
    xapi_DrawPNG(fm_draw_handle(), 0, 26, width, 94, "/system/resources/image/fm_bg.png");
    if (width <= 0 || fmr_height < 120) return;
    pixels = (XCOLORA *)malloc((size_t)width * 94 * sizeof(XCOLORA));
    if (pixels)
    {
        xapi_ReadBufferA(fm_draw_handle(), 0, 26, width, 94, (XCOLOR *)pixels);
        cached_width = width;
    }
}

int fm_list_top() { return FM_LIST_TOP; }
int fm_row_height() { return fm_is_mount_view() ? FM_TILE_STEP : FM_ROW_HEIGHT; }

bool fm_is_mount_view()
{
    if (strncmp(current_path, "/mnt", 4) != 0) return false;
    const char *suffix = current_path + 4;
    while (*suffix == '/') ++suffix;
    return *suffix == '\0';
}

const char *fm_mount_path(int file_index)
{
    if (!fm_is_mount_view() || file_index < 0 || file_index >= file_count) return NULL;
    return mount_points[file_index].path;
}

int fm_tile_columns()
{
    // Reserve scrollbar space even when it is hidden so adding the last mount
    // cannot change the column count and make the layout oscillate.
    int available = fmr_width - fm_sidebar_width() - 4 - 22 - 16;
    int columns = (available + FM_TILE_GAP) / (292 + FM_TILE_GAP);
    return columns < 1 ? 1 : columns;
}

static int fm_tile_rows()
{
    int rows = (fmr_height - FM_LIST_TOP - 8) / FM_TILE_STEP;
    return rows < 1 ? 1 : rows;
}

int fm_visible_rows()
{
    if (fm_is_mount_view()) return fm_tile_rows() * fm_tile_columns();
    int rows = (fmr_height - FM_LIST_TOP - 8) / FM_ROW_HEIGHT;
    return rows < 1 ? 1 : rows;
}

int fm_sidebar_width()
{
    return fmr_width >= 520 ? FM_SIDEBAR_W : 0;
}

int fm_max_scroll_base()
{
    if (fm_is_mount_view())
    {
        int columns = fm_tile_columns();
        int rows = (file_count + columns - 1) / columns - fm_tile_rows();
        return rows < 0 ? 0 : rows * columns;
    }
    int max_base = file_count - fm_visible_rows();
    return max_base < 0 ? 0 : max_base;
}

void fm_clamp_scroll_base()
{
    int old_base = file_count_base;
    int max_base = fm_max_scroll_base();
    if (file_count_base < 0) file_count_base = 0;
    if (file_count_base > max_base) file_count_base = max_base;
    if (fm_is_mount_view())
    {
        file_count_base -= file_count_base % fm_tile_columns();
        if (old_base != file_count_base) choosing_index = -1;
    }
}

bool fm_scrollbar_rect(int *x1, int *y1, int *x2, int *y2)
{
    if (!need_duopage) return false;
    if (fmr_width < 80 || fmr_height <= 164) return false;
    if (x1 != NULL) *x1 = fmr_width - 22;
    if (y1 != NULL) *y1 = FM_LIST_TOP;
    if (x2 != NULL) *x2 = fmr_width - 7;
    if (y2 != NULL) *y2 = fmr_height - 10;
    return true;
}

bool fm_scrollbar_thumb_rect(int *x1, int *y1, int *x2, int *y2)
{
    int bar_x1, bar_y1, bar_x2, bar_y2;
    if (!fm_scrollbar_rect(&bar_x1, &bar_y1, &bar_x2, &bar_y2)) return false;

    int visible_rows = fm_visible_rows();
    if (file_count <= visible_rows) return false;

    int track_h = bar_y2 - bar_y1;
    if (track_h <= 0) return false;
    int thumb_h = (track_h * visible_rows) / file_count;
    if (thumb_h < 28) thumb_h = track_h < 28 ? track_h : 28;
    if (thumb_h > track_h) thumb_h = track_h;

    int max_base = fm_max_scroll_base();
    int travel = track_h - thumb_h;
    int thumb_y = bar_y1;
    if (max_base > 0 && travel > 0)
    {
        thumb_y += (file_count_base * travel + max_base / 2) / max_base;
    }

    if (x1 != NULL) *x1 = bar_x1 + 2;
    if (y1 != NULL) *y1 = thumb_y;
    if (x2 != NULL) *x2 = bar_x2 - 2;
    if (y2 != NULL) *y2 = thumb_y + thumb_h;
    return true;
}

static bool visible_index_is_valid(int visible_index)
{
    int visible_count = file_count - file_count_base;
    int visible_rows = fm_visible_rows();
    if (visible_count > visible_rows)
    {
        visible_count = visible_rows;
    }

    return visible_index >= 0 && visible_index < visible_count;
}

static int fm_lower_ascii(int ch)
{
    if (ch >= 'A' && ch <= 'Z')
    {
        return ch + ('a' - 'A');
    }
    return ch;
}

static int fm_compare_filename(const char *a, const char *b)
{
    const char *original_a = a;
    const char *original_b = b;

    while (*a && *b)
    {
        int ca = fm_lower_ascii((unsigned char)*a);
        int cb = fm_lower_ascii((unsigned char)*b);
        if (ca != cb)
        {
            return ca - cb;
        }
        a++;
        b++;
    }

    int result = fm_lower_ascii((unsigned char)*a) - fm_lower_ascii((unsigned char)*b);
    return result == 0 ? strcmp(original_a, original_b) : result;
}

static int fm_compare_dirnode(const void *a, const void *b)
{
    const DirNode *left = (const DirNode *)a;
    const DirNode *right = (const DirNode *)b;

    if (left->filetype != right->filetype)
    {
        return left->filetype ? -1 : 1;
    }

    return fm_compare_filename(left->filename, right->filename);
}

static void fm_sort_file_cache()
{
    if (file_count > 1)
    {
        qsort(file_dir_cache, file_count, sizeof(file_dir_cache[0]), fm_compare_dirnode);
    }
}

bool fm_get_selected_file(DirNode *node)
{
    if (node == NULL || choosing_index < 0)
    {
        return false;
    }

    int file_index = choosing_index + file_count_base;
    if (file_index < 0 || file_index >= file_count)
    {
        return false;
    }

    *node = file_dir_cache[file_index];
    return true;
}

static int fm_list_left()
{
    return fm_sidebar_width() + 4;
}

static int fm_name_x()
{
    return fm_list_left() + 24;
}

static int fm_type_x()
{
    return fm_list_left() + 236;
}

static int fm_size_x()
{
    return fm_list_left() + 396;
}

static int fm_list_right()
{
    int right = need_duopage ? fmr_width - 22 : fmr_width - 1;
    if (right < fm_list_left() + 120) right = fm_list_left() + 120;
    return right;
}

bool fm_mount_item_rect(int visible_index, XTextRect *rectangle)
{
    if (!rectangle || visible_index < 0 || visible_index >= fm_visible_rows()) return false;
    int columns = fm_tile_columns();
    int available = fmr_width - fm_list_left() - 22 - 16;
    int width = (available - (columns - 1) * FM_TILE_GAP) / columns;
    if (width < 1) return false;
    *rectangle = {fm_list_left() + 8 + (visible_index % columns) * (width + FM_TILE_GAP),
                  FM_LIST_TOP + 8 + (visible_index / columns) * FM_TILE_STEP, width, FM_TILE_HEIGHT};
    return true;
}

int fm_mount_item_at(int x, int y)
{
    for (int i = 0; i < fm_visible_rows() && i + file_count_base < file_count; ++i)
    {
        XTextRect rectangle;
        if (fm_mount_item_rect(i, &rectangle) && x >= rectangle.x && x < rectangle.x + rectangle.width &&
            y >= rectangle.y && y < rectangle.y + rectangle.height && y < fmr_height - 8) return i;
    }
    return -1;
}

int fm_item_name_x()
{
    XTextRect rectangle;
    if (fm_is_mount_view() && fm_mount_item_rect(choosing_index, &rectangle)) return rectangle.x + 58;
    return fm_name_x();
}

int fm_item_name_y(int visible_index)
{
    XTextRect rectangle;
    if (fm_is_mount_view() && fm_mount_item_rect(visible_index, &rectangle)) return rectangle.y + 8;
    return FM_LIST_TOP + FM_ROW_HEIGHT * visible_index;
}

int fm_item_name_width()
{
    XTextRect rectangle;
    if (fm_is_mount_view() && fm_mount_item_rect(choosing_index, &rectangle)) return rectangle.width - 70;
    int width = fm_type_x() - fm_name_x() - 8;
    return width < 80 ? 80 : width;
}

void refresh_fm_part(int x1, int y1, int x2, int y2)
{
    xapi_RefreshPartWindow(fm_draw_handle(), x1 + 12, y1 + 27, x2 + 13, y2 + 28);
}

static bool path_is_prefix(const char *path, const char *prefix)
{
    size_t len = strlen(prefix);
    return strcmp(path, prefix) == 0 || (strncmp(path, prefix, len) == 0 && path[len] == '/');
}

bool fm_sidebar_item_rect(int index, XTextRect *rectangle)
{
    if (rectangle == NULL || index < 0 || index >= 5 || fm_sidebar_width() == 0) return false;
    *rectangle = {8, FM_SIDEBAR_TOP + index * 34, fm_sidebar_width() - 16, 28};
    return true;
}

static void paint_sidebar_item(int index, const char *label, const char *target)
{
    XTextRect rectangle;
    if (!fm_sidebar_item_rect(index, &rectangle)) return;
    int x = rectangle.x, y = rectangle.y, w = rectangle.width;
    bool selected = strcmp(target, "/") == 0 ? strcmp(current_path, "/") == 0 : path_is_prefix(current_path, target);
    xapi_DrawRect(fm_draw_handle(), x, y, x + w - 1, y + 27, selected ? 0xe5f3ffff : 0xf8f8f8ff, true);
    xapi_DrawRect(fm_draw_handle(), x, y, x + w - 1, y + 27, selected ? 0x9cc7f4ff : 0xe4e4e4ff, false);
    xtext_draw_ui_rect(fm_draw_handle(), x + 10, y, w - 20, 28, label, 10, selected ? 0x005a9eff : 0x333333ff);
}

static void paint_sidebar()
{
    int width = fm_sidebar_width();
    if (width <= 0) return;
    xapi_DrawRect(fm_draw_handle(), 0, 120, width, fmr_height - 1, 0xf8f8f8ff, true);
    xapi_DrawLine(fm_draw_handle(), width, 120, width, fmr_height - 1, 0xd6d6d6ff);
    xtext_draw_ui_rect(fm_draw_handle(), 18, FM_HEADER_TOP, width - 30, FM_HEADER_HEIGHT,
                       fm_tr("fmanager.ui.locations", "常用位置"), 10, 0x333333ff);
    paint_sidebar_item(0, fm_tr("fmanager.ui.root", "根目录"), "/");
    paint_sidebar_item(1, fm_tr("fmanager.ui.users", "用户"), "/users");
    paint_sidebar_item(2, fm_tr("fmanager.ui.apps", "应用"), "/apps");
    paint_sidebar_item(3, fm_tr("fmanager.ui.system", "系统"), "/system");
    paint_sidebar_item(4, fm_tr("fmanager.ui.this_pc", "此电脑"), "/mnt");
}

void paint_fm_back()
{
    xapi_DrawRect(fm_draw_handle(), 0, 0, fmr_width - 1, FM_TOOLBAR_HEIGHT - 1, 0xeaeaeaff, true);
    xapi_DrawRect(fm_draw_handle(), 52, 2, fmr_width - 5, FM_TOOLBAR_HEIGHT - 3, 0xffffffff, true);
    fm_draw_background();
    fm_draw_icon(7, 6, 8, "chevron-left", 0xeaeaeaff);
    fm_draw_icon(31, 6, 8, "chevron-right", 0xeaeaeaff);
    xtext_draw_ui_rect(fm_draw_handle(), 56, 3, fmr_width - 64, FM_TOOLBAR_HEIGHT - 6,
                       current_path, 11, 0x000000ff, XTEXT_ALIGN_LEFT, 9);
}

static void paint_scrollbar()
{
    int x1, y1, x2, y2, tx1, ty1, tx2, ty2;
    if (!fm_scrollbar_rect(&x1, &y1, &x2, &y2) ||
        !fm_scrollbar_thumb_rect(&tx1, &ty1, &tx2, &ty2)) return;
    xapi_DrawRect(fm_draw_handle(), x1, y1, x2, y2, 0xf2f2f2ff, true);
    xapi_DrawRect(fm_draw_handle(), tx1, ty1, tx2, ty2, 0xa4a4a4ff, true);
}

static void fm_draw_row_text(int x, int top, int right, const char *text, UINT32 color)
{
    xtext_draw_ui_rect(fm_draw_handle(), x, top, right - x, FM_ROW_HEIGHT, text, 10, color);
}

static void fm_format_capacity(UINT64 bytes, char *text, size_t capacity)
{
    static const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    UINT64 unit = 1;
    unsigned index = 0;
    while (index < 6 && bytes / unit >= 1024) { unit *= 1024; ++index; }
    if (!index) snprintf(text, capacity, "%llu B", (unsigned long long)bytes);
    else snprintf(text, capacity, "%llu.%llu %s", (unsigned long long)(bytes / unit),
                  (unsigned long long)((bytes % unit) * 10 / unit), units[index]);
}

static unsigned fm_usage_scaled(UINT64 used, UINT64 total, unsigned scale)
{
    if (!total || !scale) return 0;
    if (used >= total) return scale;
    // Preserve the ratio without overflowing on filesystems near UINT64_MAX.
    while (total > (UINT64)-1 / scale) { total >>= 1; used >>= 1; }
    return (unsigned)(used * scale / total);
}

static void paint_mount_item(int visible_index)
{
    XTextRect rectangle;
    if (!fm_mount_item_rect(visible_index, &rectangle)) return;
    const XMountInfo &mount = mount_cache[file_count_base + visible_index];
    int x = rectangle.x, y = rectangle.y, width = rectangle.width;
    bool selected = choosing_index == visible_index;
    UINT32 background = selected ? 0xe5f3ffff : 0xffffffff;
    xapi_DrawRect(fm_draw_handle(), x, y, x + width - 1, y + FM_TILE_HEIGHT - 1, background, true);
    xapi_DrawRect(fm_draw_handle(), x, y, x + width - 1, y + FM_TILE_HEIGHT - 1,
                  selected ? 0x9cc7f4ff : 0xe1e5eaff, false);
    fm_draw_icon(x + 12, y + 14, 32, "hard-drive", background);
    const char *mount_path = mount_points[file_count_base + visible_index].path;
    const char *name = !strcmp(mount_path, "/") ? fm_tr("fmanager.ui.system_drive", "系统盘") : mount.name;
    xtext_draw_ui_rect(fm_draw_handle(), x + 58, y + 6, width - 70, 26, name, 12, 0x202b38ff);

    char text[384];
    const char *filesystem = !strcmp(mount.filesystem, "fatfs") ? "FAT" : mount.filesystem;
    if (!strcmp(filesystem, "ext4ro")) filesystem = "ext4";
    if (!filesystem[0]) filesystem = fm_tr("fmanager.ui.unknown", "未知");
    snprintf(text, sizeof(text), "%s: %s%s", fm_tr("fmanager.ui.file_system", "文件系统"), filesystem,
             mount.flags & XMOUNT_READ_ONLY ? fm_tr("fmanager.ui.read_only", " (只读)") : "");
    xtext_draw_ui_rect(fm_draw_handle(), x + 58, y + 32, width - 70, 20, text, 10, 0x667381ff);
    snprintf(text, sizeof(text), "%s: %s", fm_tr("fmanager.ui.mount", "挂载点"), mount_path);
    xtext_draw_ui_rect(fm_draw_handle(), x + 12, y + 56, width - 24, 20, text, 10, 0x526171ff);

    int bar_width = width - 24;
    if (bar_width > 2)
    {
        xapi_DrawRect(fm_draw_handle(), x + 12, y + 82, x + width - 13, y + 93, 0xe8edf2ff, true);
        if ((mount.flags & XMOUNT_CAPACITY_VALID) && mount.total_bytes)
        {
            UINT64 free_bytes = mount.free_bytes > mount.total_bytes ? mount.total_bytes : mount.free_bytes;
            UINT64 used = mount.total_bytes - free_bytes;
            int fill = fm_usage_scaled(used, mount.total_bytes, bar_width - 2);
            UINT32 color = fm_usage_scaled(used, mount.total_bytes, 100) >= 90 ? 0xd83b3bff : 0x2488d8ff;
            if (fill) xapi_DrawRect(fm_draw_handle(), x + 13, y + 83, x + 12 + fill, y + 92, color, true);
        }
        xapi_DrawRect(fm_draw_handle(), x + 12, y + 82, x + width - 13, y + 93, 0xcbd4ddff, false);
    }
    if (mount.flags & XMOUNT_CAPACITY_VALID)
    {
        char total[32], available[32];
        fm_format_capacity(mount.total_bytes, total, sizeof(total));
        fm_format_capacity(mount.available_bytes, available, sizeof(available));
        snprintf(text, sizeof(text), fm_tr("fmanager.ui.free_of", "%s 可用，共 %s"), available, total);
    }
    else snprintf(text, sizeof(text), "%s", fm_tr("fmanager.ui.capacity_unavailable", "容量不可用"));
    xtext_draw_ui_rect(fm_draw_handle(), x + 12, y + 102, width - 24, 22, text, 10, 0x526171ff);
}

static int fm_compare_mount_point(const void *left, const void *right)
{
    return fm_compare_filename(((const XMountPoint *)left)->path, ((const XMountPoint *)right)->path);
}

static void fm_load_mounts()
{
    file_count = 0;
    mount_list_error = 0;
    INT64 count = (INT64)enter_syscall(XAPI_ENUM_MOUNT_POINTS, (UINT64)mount_points, XMOUNT_MAX_POINTS, 0, 0, 0, 0);
    if (count < 0 || count > XMOUNT_MAX_POINTS)
    {
        mount_list_error = count < 0 ? count : -EOVERFLOW;
        return;
    }
    qsort(mount_points, (size_t)count, sizeof(mount_points[0]), fm_compare_mount_point);
    int mounts = 0;
    for (int i = 0; i < count; ++i)
    {
        const char *mount_path = mount_points[i].path;
        XMountInfo info = {};
        INT64 status = (INT64)enter_syscall(XAPI_QUERY_MOUNT_INFO, (UINT64)mount_path, (UINT64)&info, 0, 0, 0, 0);
        // Mounts can disappear between enumeration and the capacity query.
        if (status == -ENODEV || status == -ENOENT) continue;
        if (status < 0) memset(&info, 0, sizeof(info));
        const char *base = strrchr(mount_path, '/');
        if (!info.name[0]) strncpy(info.name, base && base[1] ? base + 1 : mount_path, sizeof(info.name) - 1);
        file_dir_cache[mounts] = {};
        strncpy(file_dir_cache[mounts].filename, info.name, sizeof(file_dir_cache[mounts].filename) - 1);
        file_dir_cache[mounts].filetype = 1;
        mount_points[mounts] = mount_points[i];
        mount_cache[mounts++] = info;
    }
    file_count = mounts;
}

void paint_item(int index, char *name, bool is_folder, UINT64 size, bool is_choosing)
{
    int left = fm_list_left();
    int y = FM_LIST_TOP + FM_ROW_HEIGHT * index;
    int right = fm_list_right();
    xapi_DrawRect(fm_draw_handle(), left, y, right, y + FM_ROW_HEIGHT - 1, 0xffffffff, true);
    if (is_choosing) xapi_DrawRect(fm_draw_handle(), left, y, right, y + FM_ROW_HEIGHT - 1, 0xe5f3ffff, true);

    fm_draw_row_text(fm_name_x(), y, fm_type_x() - 8, name, 0x000000ff);
    if (is_folder)
    {
        fm_draw_icon(left + 4, y + (FM_ROW_HEIGHT - 16) / 2, 16, "folder-open", is_choosing ? 0xe5f3ffff : 0xffffffff);
        fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, fm_tr("fmanager.ui.folder", "文件夹"), 0x6d6d6dff);
    }
    else
    {
        char file_type[32];
        memset(file_type, 0, sizeof(char) * 32);
        if (get_file_type(name, file_type, sizeof(file_type)))
        {
            if (strcmp("jlo", file_type) == 0)
            {
                char shortcut_path[XJ380_SHORTCUT_PATH_MAX];
                size_t directory_length = strlen(current_path), name_length = strlen(name);
                bool separator = strcmp(current_path, "/") != 0;
                bool fits = directory_length + separator + name_length < sizeof(shortcut_path);
                if (fits)
                {
                    memcpy(shortcut_path, current_path, directory_length);
                    if (separator) shortcut_path[directory_length++] = '/';
                    memcpy(shortcut_path + directory_length, name, name_length + 1);
                }
                fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, fm_tr("shortcut.ui.type", "快捷方式"), 0x6d6d6dff);
                if (!fits || !xj380_draw_shortcut_icon(fm_draw_handle(), left + 4, y + (FM_ROW_HEIGHT - 16) / 2,
                                                     16, shortcut_path))
                    fm_draw_icon(left + 6, y + (FM_ROW_HEIGHT - 12) / 2, 12, "file",
                                 is_choosing ? 0xe5f3ffff : 0xffffffff);
            }
            else if (!strcmp("elf", file_type) || !strcmp("epf", file_type) || !strcmp("exe", file_type))
            {
                const char *type = !strcmp("exe", file_type)
                    ? fm_tr("fmanager.ui.windows_application", "Windows 应用程序")
                    : fm_tr("fmanager.ui.executable", "可执行文件");
                fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, type, 0x6d6d6dff);
                fm_draw_icon(left + 6, y + (FM_ROW_HEIGHT - 12) / 2, 12, "gear", is_choosing ? 0xe5f3ffff : 0xffffffff);
            }
            else if (strcmp("txt", file_type) == 0)
            {
                fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, fm_tr("fmanager.ui.text_file", "文本文件"), 0x6d6d6dff);
                fm_draw_icon(left + 6, y + (FM_ROW_HEIGHT - 12) / 2, 12, "file-lines",
                             is_choosing ? 0xe5f3ffff : 0xffffffff);
            }
            else if (strcmp("png", file_type) == 0)
            {
                fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, fm_tr("fmanager.ui.png_image", "PNG 图片文件"), 0x6d6d6dff);
                fm_draw_icon(left + 6, y + (FM_ROW_HEIGHT - 12) / 2, 12, "file-image",
                             is_choosing ? 0xe5f3ffff : 0xffffffff);
            }
            else if (strcmp("jpg", file_type) == 0)
            {
                fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, fm_tr("fmanager.ui.jpeg_image", "JPEG 图片文件"), 0x6d6d6dff);
                fm_draw_icon(left + 6, y + (FM_ROW_HEIGHT - 12) / 2, 12, "file-image",
                             is_choosing ? 0xe5f3ffff : 0xffffffff);
            }
            else if (strcmp("bmp", file_type) == 0)
            {
                fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, fm_tr("fmanager.ui.bitmap_image", "位图文件"), 0x6d6d6dff);
                fm_draw_icon(left + 6, y + (FM_ROW_HEIGHT - 12) / 2, 12, "file-image",
                             is_choosing ? 0xe5f3ffff : 0xffffffff);
            }
            else if (strcmp("svg", file_type) == 0)
            {
                fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, fm_tr("fmanager.ui.vector_image", "矢量图文件"), 0x6d6d6dff);
                fm_draw_icon(left + 6, y + (FM_ROW_HEIGHT - 12) / 2, 12, "file-image",
                             is_choosing ? 0xe5f3ffff : 0xffffffff);
            }
            else if (strcmp("md", file_type) == 0)
            {
                fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, "Markdown", 0x6d6d6dff);
                fm_draw_icon(left + 4, y + (FM_ROW_HEIGHT - 16) / 2, 16, "markdown",
                             is_choosing ? 0xe5f3ffff : 0xffffffff);
            }
            else
            {
                for (int i = 0; i < 2048 && file_ti_index[i].file_type[0] != '\0'; i++)
                {
                    if (strcmp(file_type, file_ti_index[i].file_type) == 0)
                    {
                        fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, file_ti_index[i].file_type_name, 0x6d6d6dff);
                        goto type_is_found;
                    }
                }
                char description[64];
                snprintf(description, sizeof(description), "%s%s", file_type, fm_tr("fmanager.ui.file_60c6fe63", " 文件"));
                fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, description, 0x6d6d6dff);
                fm_draw_icon(left + 6, y + (FM_ROW_HEIGHT - 12) / 2, 12, "file", is_choosing ? 0xe5f3ffff : 0xffffffff);
            }
        }
        else
        {
            fm_draw_row_text(fm_type_x(), y, fm_size_x() - 8, fm_tr("fmanager.ui.unknown_file", "未知类型文件"), 0x6d6d6dff);
            fm_draw_icon(left + 6, y + (FM_ROW_HEIGHT - 12) / 2, 12, "file", is_choosing ? 0xe5f3ffff : 0xffffffff);
        }
type_is_found:
        char file_size_str[32];
        snprintf(file_size_str, sizeof(file_size_str), "%llu KB",
                 (unsigned long long)(size / 1024 + (size % 1024 != 0)));
        fm_draw_row_text(fm_size_x(), y, fm_list_right() - 8, file_size_str, 0x6d6d6dff);
    }
}

static void refresh_visible_item(int visible_index)
{
    if (!visible_index_is_valid(visible_index))
    {
        return;
    }

    int file_index = file_count_base + visible_index;
    if (fm_is_mount_view())
    {
        paint_mount_item(visible_index);
        XTextRect rectangle;
        if (fm_mount_item_rect(visible_index, &rectangle))
            refresh_fm_part(rectangle.x, rectangle.y, rectangle.x + rectangle.width - 1,
                            rectangle.y + rectangle.height - 1);
        return;
    }
    paint_item(visible_index,
        file_dir_cache[file_index].filename,
        file_dir_cache[file_index].filetype,
        file_dir_cache[file_index].length,
        (choosing_index == visible_index));
    refresh_fm_part(fm_list_left(), FM_LIST_TOP + FM_ROW_HEIGHT * visible_index,
                    fmr_width - 1, FM_LIST_TOP + FM_ROW_HEIGHT * (visible_index + 1) - 1);
}

void refresh_choose_change(int old_visible_index, int new_visible_index)
{
    if (old_visible_index >= 0 && old_visible_index < 256) dirty_rows[old_visible_index] = true;
    if (new_visible_index >= 0 && new_visible_index < 256) dirty_rows[new_visible_index] = true;
    fm_invalidate(FM_SELECTION);
}

void fm_reload_directory()
{
    if (!fm_is_mount_view() && xj380_ensure_file_access(current_path, XFA_LIST) < 0)
    {
        if (cached_path[0]) strcpy(current_path, cached_path);
        else { strcpy(cached_path, current_path); file_count = 0; }
        pending_damage &= ~FM_RELOAD;
        fm_invalidate(FM_LAYOUT);
        fm_show_error(fm_tr("fmanager.ui.access_denied", "访问被拒绝"),
                      fm_tr("fmanager.ui.directory_access_denied_the_current_list_was_kept", "未获得目录访问权限，原列表已保留。"));
        return;
    }
    char selected_name[sizeof(current_path)] = {};
    int selected = file_count_base + choosing_index;
    bool same_path = strcmp(cached_path, current_path) == 0;
    if (same_path && choosing_index >= 0 && selected >= 0 && selected < file_count)
        strcpy(selected_name, fm_is_mount_view() ? fm_mount_path(selected) : file_dir_cache[selected].filename);
    choosing_index = -1;
    fm_reset_click();
    xj380_clear_shortcut_icons();
    if (!same_path) file_count_base = 0;
    if (fm_is_mount_view()) fm_load_mounts();
    else
    {
        int32_t count = 0;
        DirNode *entries = NULL;
        xapi_SearchFile(current_path, &count, &entries);
        file_count = count <= 0 || !entries ? 0 : (count > 255 ? 255 : count);
        if (file_count) memcpy(file_dir_cache, entries, sizeof(DirNode) * file_count);
        xapi_SearchFile_freem(entries, count);
        fm_sort_file_cache();
    }
    strcpy(cached_path, current_path);
    fm_refresh_context_menu();
    fm_clamp_scroll_base();
    need_duopage = file_count > fm_visible_rows();
    for (int i = file_count_base; selected_name[0] && i < file_count && i < file_count_base + fm_visible_rows(); ++i)
        if (strcmp(selected_name, fm_is_mount_view() ? fm_mount_path(i) : file_dir_cache[i].filename) == 0)
            choosing_index = i - file_count_base;
    pending_damage &= ~FM_RELOAD;
    fm_invalidate(FM_LAYOUT);
}

void fm_sync_directory()
{
    if ((pending_damage & FM_RELOAD) || strcmp(cached_path, current_path) != 0) fm_reload_directory();
}

void fm_render_pending()
{
    if (!need_paint && !pending_damage) return;
    if (!pending_damage) pending_damage = FM_LAYOUT; // Modal dismissal and legacy commands.
    fm_sync_directory();
    fm_cancel_inline_rename();
    if (!fm_begin_frame()) return;
    // Consume invalidation before rendering. Events arriving during this frame
    // remain in the queue and will request the following frame after commit.
    unsigned damage = pending_damage;
    pending_damage = 0;
    need_paint = false;
    fm_clamp_scroll_base();
    need_duopage = file_count > fm_visible_rows();
    if (damage & FM_LAYOUT)
    {
        xapi_DrawRect(fm_draw_handle(), 0, 0, fmr_width - 1, fmr_height - 1, 0xffffffff, true);
        paint_fm_back();
        paint_sidebar();
        xapi_DrawLine(fm_draw_handle(), 0, FM_LIST_TOP - 1, fmr_width - 1, FM_LIST_TOP - 1, 0xc4c4c4ff);
        if (fm_is_mount_view())
        {
            char title[96];
            snprintf(title, sizeof(title), fm_tr("fmanager.ui.devices_and_drives", "设备和驱动器 (%d)"), file_count);
            xtext_draw_ui_rect(fm_draw_handle(), fm_list_left() + 12, FM_HEADER_TOP,
                               fm_list_right() - fm_list_left() - 24, FM_HEADER_HEIGHT, title, 11, 0x205a85ff);
        }
        else
        {
            xtext_draw_ui_rect(fm_draw_handle(), fm_name_x(), FM_HEADER_TOP, fm_type_x() - fm_name_x() - 8,
                               FM_HEADER_HEIGHT, fm_tr("fmanager.ui.name_8b8cef9c", "文件名称"), 10, 0x000000ff);
            xtext_draw_ui_rect(fm_draw_handle(), fm_type_x(), FM_HEADER_TOP, fm_size_x() - fm_type_x() - 8,
                               FM_HEADER_HEIGHT, fm_tr("fmanager.ui.type_abdfb937", "类型"), 10, 0x000000ff);
            xtext_draw_ui_rect(fm_draw_handle(), fm_size_x(), FM_HEADER_TOP, fm_list_right() - fm_size_x() - 8,
                               FM_HEADER_HEIGHT, fm_tr("fmanager.ui.size", "大小"), 10, 0x000000ff);
        }
    }
    if (damage & (FM_LAYOUT | FM_LIST))
    {
        xapi_DrawRect(fm_draw_handle(), fm_list_left(), FM_LIST_TOP, fmr_width - 1,
                      fmr_height - 1, 0xffffffff, true);
        if (file_count == 0)
        {
            char *message = fm_is_mount_view() ? fm_tr("fmanager.ui.no_mounted_filesystems", "没有已挂载的文件系统") :
                                               fm_tr("fmanager.ui.empty_folder", "空文件夹");
            if (fm_is_mount_view() && mount_list_error)
                message = fm_tr("fmanager.ui.cannot_read_mounted_filesystems_refresh_to_retry", "无法读取挂载列表，请刷新重试");
            const int font_size = 10;
            int left = fm_list_left();
            xtext_draw_ui_rect(fm_draw_handle(), left, FM_LIST_TOP, fmr_width - left,
                               fmr_height - FM_LIST_TOP, message, font_size, 0x6d6d6dff, XTEXT_ALIGN_CENTER);
        }
        for (int i = 0; i < fm_visible_rows() && i + file_count_base < file_count; ++i)
        {
            if (fm_is_mount_view()) paint_mount_item(i);
            else paint_item(i, file_dir_cache[i + file_count_base].filename,
                            file_dir_cache[i + file_count_base].filetype, file_dir_cache[i + file_count_base].length,
                            choosing_index == i);
        }
        paint_scrollbar();
        refresh_fm_part(damage & FM_LAYOUT ? 0 : fm_list_left(), damage & FM_LAYOUT ? 0 : FM_LIST_TOP,
                        fmr_width - 1, fmr_height - 1);
    }
    else
    {
        for (int i = 0; i < 256; ++i)
            if (dirty_rows[i]) refresh_visible_item(i);
    }
    memset(dirty_rows, 0, sizeof(dirty_rows));
    fm_end_frame();
}

void paint_dir(char *path)
{
    (void)path;
    fm_reload_directory();
    fm_render_pending();
}
