#include <xtext_layout.h>
#include "archive.h"
#include "cli.h"
#include <xj380_i18n.h>

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <x3api.h>
#include <xtuiapi.h>

static const int LIST_TOP = 180;
static const int ROW_HEIGHT = 26;
static const int FOOTER_HEIGHT = 50;
static const unsigned EVENT_CAPACITY = 128;

struct UiItem
{
    char name[XA_ENTRY_NAME_MAX];
    char path[XA_PATH_MAX];
    uint64_t size;
    uint64_t packed_size;
    bool directory;
    bool archive;
    bool selected;
};

struct UiEvent
{
    UINT64 type, high, low, time;
};

enum Modal { MODAL_NONE, MODAL_LOCATION, MODAL_EXTRACT, MODAL_HELP };
enum Action { OPEN, CREATE_ZIP, CREATE_TAR, EXTRACT, TEST, SELECT_ALL, REFRESH, HELP, ACTION_COUNT };

static HDLE g_window;
static int g_width = 960, g_height = 640;
static int g_language;
static char g_directory[XA_PATH_MAX];
static char g_archive[XA_PATH_MAX];
static char g_prefix[XA_PATH_MAX];
static XaEntry *g_entries;
static size_t g_entry_count;
static UiItem g_items[XA_MAX_ENTRIES];
static int g_item_count, g_scroll, g_focus = -1, g_anchor = -1;
static bool g_redraw = true, g_ctrl, g_shift;
static char g_status[XA_PATH_MAX + 96];
static int g_last_click = -1;
static UINT64 g_click_time;
static UINT64 g_double_click_ns = XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS * 1000000ULL;
static UiEvent g_events[EVENT_CAPACITY];
static unsigned g_event_read, g_event_write;
static Modal g_modal;
static UINT64 g_input_box;
static char g_edit[XAPI_TEXT_INPUT_BOX_BUFFER_SIZE];

static const UINT32 BG = 0xf4f6f9ff, WHITE = 0xffffffff, LINE = 0xd5dce5ff;
static const UINT32 TEXT = 0x202d40ff, MUTED = 0x63748aff, ACCENT = 0x225fa8ff, SELECTED = 0xdbeaffff;

static char *tr(const char *key, const char *fallback)
{
    return (char *)xapi_Translate(g_language, key, fallback);
}

static void copy_text(char *out, size_t capacity, const char *source)
{
    size_t size = strlen(source);
    if (size >= capacity)
    {
        size = capacity - 1;
        while (size && ((unsigned char)source[size] & 0xc0) == 0x80) --size;
    }
    memmove(out, source, size);
    out[size] = '\0';
}

static bool join_path(char *out, size_t capacity, const char *base, const char *name)
{
    size_t length = strlen(base);
    int size = snprintf(out, capacity, "%s%s%s", base, length && base[length - 1] == '/' ? "" : "/", name);
    return size >= 0 && (size_t)size < capacity;
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static void parent_path(char *path)
{
    size_t size = strlen(path);
    while (size > 1 && path[size - 1] == '/') path[--size] = '\0';
    char *slash = strrchr(path, '/');
    if (slash == NULL) strcpy(path, ".");
    else if (slash == path) slash[1] = '\0';
    else *slash = '\0';
}

static bool archive_name(const char *name)
{
    size_t size = strlen(name);
    return size >= 4 && (strcasecmp(name + size - 4, ".zip") == 0 || strcasecmp(name + size - 4, ".tar") == 0);
}

static void status(const char *text)
{
    copy_text(g_status, sizeof(g_status), text);
    g_redraw = true;
}

static int visible_rows()
{
    int rows = (g_height - FOOTER_HEIGHT - LIST_TOP) / ROW_HEIGHT;
    return rows > 0 ? rows : 1;
}

static void clamp_scroll()
{
    int maximum = g_item_count - visible_rows();
    if (maximum < 0) maximum = 0;
    if (g_scroll > maximum) g_scroll = maximum;
    if (g_scroll < 0) g_scroll = 0;
}

static int compare_items(const void *a, const void *b)
{
    const UiItem *left = (const UiItem *)a, *right = (const UiItem *)b;
    if (left->directory != right->directory) return left->directory ? -1 : 1;
    return strcasecmp(left->name, right->name);
}

static void reset_list()
{
    g_scroll = 0;
    g_focus = g_anchor = g_last_click = -1;
    g_click_time = 0;
    qsort(g_items, g_item_count, sizeof(UiItem), compare_items);
    g_redraw = true;
}

static int selected_count()
{
    int count = 0;
    for (int i = 0; i < g_item_count; ++i) if (g_items[i].selected) ++count;
    return count;
}

static uint64_t add_size(uint64_t left, uint64_t right)
{
    return right > ~0ULL - left ? ~0ULL : left + right;
}

static unsigned saved_percentage(uint64_t size, uint64_t packed)
{
    if (!size || packed >= size) return 0;
    // Accumulate the fraction without multiplying a ZIP64 byte count by 100.
    uint64_t saved = size - packed, remainder = 0;
    unsigned percent = 0;
    for (unsigned i = 0; i < 100; ++i)
    {
        if (remainder >= size - saved) { remainder -= size - saved; ++percent; }
        else remainder += saved;
    }
    return percent;
}

static bool load_directory(const char *path)
{
    char directory[XA_PATH_MAX];
    if (strlen(path) >= sizeof(directory)) { status(tr("xarchive.ui.directory_path_is_too_long", "目录路径过长")); return false; }
    copy_text(directory, sizeof(directory), path);
    if (xj380_ensure_file_access(directory, XFA_LIST | XFA_STAT) < 0)
    {
        status(tr("xarchive.ui.directory_access_denied_the_current_list_was_kept", "未获得目录访问权限，原列表已保留"));
        return false;
    }
    DIR *dir = opendir(directory);
    if (dir == NULL) { status(tr("xarchive.ui.cannot_open_directory", "无法打开目录")); return false; }
    copy_text(g_directory, sizeof(g_directory), directory);
    g_archive[0] = g_prefix[0] = '\0';
    free(g_entries);
    g_entries = NULL;
    g_entry_count = 0;
    g_item_count = 0;
    bool truncated = false;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL)
    {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (g_item_count == XA_MAX_ENTRIES) { truncated = true; break; }
        UiItem item = {};
        copy_text(item.name, sizeof(item.name), entry->d_name);
        if (!join_path(item.path, sizeof(item.path), directory, entry->d_name)) continue;
        struct stat info;
        if (lstat(item.path, &info) != 0) continue;
        item.directory = S_ISDIR(info.st_mode);
        item.size = info.st_size > 0 ? (uint64_t)info.st_size : 0;
        item.archive = !item.directory && archive_name(item.name);
        g_items[g_item_count++] = item;
    }
    closedir(dir);
    reset_list();
    status(truncated ? tr("xarchive.ui.showing_the_first_2048_items_enter_a_subfolder_in_the_a", "仅显示前 2048 项；可通过地址栏进入子目录") :
                       tr("xarchive.ui.select_files_or_folders_to_create_zip_tar_ctrl_click_to", "选择文件或目录，然后创建 ZIP / TAR；按住 Ctrl 可多选"));
    return true;
}

static void archive_view()
{
    g_item_count = 0;
    size_t prefix_size = strlen(g_prefix);
    for (size_t i = 0; i < g_entry_count; ++i)
    {
        const XaEntry &entry = g_entries[i];
        const char *name = entry.name;
        while (name[0] == '.' && name[1] == '/') name += 2;
        if (strncmp(name, g_prefix, prefix_size) != 0) continue;
        name += prefix_size;
        if (!name[0] || strcmp(name, ".") == 0) continue;
        const char *slash = strchr(name, '/');
        size_t length = slash ? (size_t)(slash - name) : strlen(name);
        if (length == 0 || length >= XA_ENTRY_NAME_MAX) continue;
        char child[XA_ENTRY_NAME_MAX];
        memcpy(child, name, length);
        child[length] = '\0';
        int index = 0;
        for (; index < g_item_count; ++index) if (!strcmp(g_items[index].name, child)) break;
        if (index == g_item_count)
        {
            if (g_item_count == XA_MAX_ENTRIES) break;
            UiItem item = {};
            copy_text(item.name, sizeof(item.name), child);
            if (prefix_size + length >= sizeof(item.path)) continue;
            memcpy(item.path, g_prefix, prefix_size);
            memcpy(item.path + prefix_size, child, length + 1);
            item.directory = slash != NULL || entry.is_dir;
            g_items[g_item_count++] = item;
        }
        g_items[index].size = add_size(g_items[index].size, entry.size);
        g_items[index].packed_size = add_size(g_items[index].packed_size, entry.packed_size);
    }
    reset_list();
    status(tr("xarchive.ui.double_click_folders_to_browse_extract_all_saves_the_en", "双击文件夹浏览；“解压全部”将完整归档保存到指定目录"));
}

static bool load_archive(const char *path)
{
    char archive[XA_PATH_MAX];
    if (strlen(path) >= sizeof(archive)) { status(tr("xarchive.ui.archive_path_is_too_long", "归档路径过长")); return false; }
    copy_text(archive, sizeof(archive), path);
    if (xj380_ensure_file_access(archive, XFA_READ | XFA_STAT) < 0)
    {
        status(tr("xarchive.ui.archive_read_denied_the_current_list_was_kept", "未获得归档读取权限，原列表已保留"));
        return false;
    }
    XaEntry *entries = (XaEntry *)calloc(XA_MAX_ENTRIES, sizeof(XaEntry));
    if (entries == NULL) { status(tr("xarchive.ui.out_of_memory", "内存不足")); return false; }
    char error[256] = {};
    size_t count = 0;
    if (xa_list_archive(archive, entries, XA_MAX_ENTRIES, &count, error, sizeof(error)) != 0)
    {
        free(entries);
        status(error);
        return false;
    }
    free(g_entries);
    g_entries = entries;
    g_entry_count = count;
    copy_text(g_archive, sizeof(g_archive), archive);
    copy_text(g_directory, sizeof(g_directory), archive);
    parent_path(g_directory);
    g_prefix[0] = '\0';
    archive_view();
    return true;
}

static void go_parent()
{
    if (g_archive[0])
    {
        if (g_prefix[0])
        {
            parent_path(g_prefix);
            if (!strcmp(g_prefix, ".")) g_prefix[0] = '\0';
            else
            {
                size_t length = strlen(g_prefix);
                g_prefix[length++] = '/';
                g_prefix[length] = '\0';
            }
            archive_view();
        }
        else load_directory(g_directory);
    }
    else
    {
        char parent[XA_PATH_MAX];
        copy_text(parent, sizeof(parent), g_directory);
        parent_path(parent);
        load_directory(parent);
    }
}

// Clip at the app boundary before converting to XAPI's unsigned coordinates.
// Text is shortened at UTF-8 boundaries so long archive paths cannot cover
// neighbouring size columns or turn a narrow resized window into a large draw.
static void rect(int x1, int y1, int x2, int y2, UINT32 color, bool fill = true)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= g_width) x2 = g_width - 1;
    if (y2 >= g_height) y2 = g_height - 1;
    if (x1 <= x2 && y1 <= y2) xapi_DrawRect(g_window, x1, y1, x2, y2, color, fill);
}

static void text(int x, int y, int width, const char *value, UINT32 color = TEXT)
{
    if (x < 0 || y < 0 || y + 16 > g_height || x >= g_width || width <= 0) return;
    if (width > g_width - x) width = g_width - x;
    char buffer[XA_PATH_MAX + 96];
    copy_text(buffer, sizeof(buffer), value);
    size_t length = strlen(buffer);
    bool clipped = false;
    while (length && xapi_CalcTextWidth(buffer, 10) > (UINT32)width)
    {
        size_t start = length - 1;
        while (start && ((unsigned char)buffer[start] & 0xc0) == 0x80) --start;
        length = start;
        buffer[length] = '\0';
        clipped = true;
    }
    if (clipped && length > 3)
    {
        for (int i = 0; i < 3 && length; ++i)
        {
            do { --length; } while (length && ((unsigned char)buffer[length] & 0xc0) == 0x80);
        }
        memcpy(buffer + length, "...", 4);
        while (length && xapi_CalcTextWidth(buffer, 10) > (UINT32)width)
        {
            do { --length; } while (length && ((unsigned char)buffer[length] & 0xc0) == 0x80);
            memcpy(buffer + length, "...", 4);
        }
    }
    if (xapi_CalcTextWidth(buffer, 10) <= (UINT32)width) xapi_DrawTextTop(g_window, x, y, buffer, 10, color);
}

static void format_size(uint64_t size, char out[32])
{
    if (size < 1024) snprintf(out, 32, "%llu B", (unsigned long long)size);
    else if (size < 1024ULL * 1024) snprintf(out, 32, "%llu KB", (unsigned long long)((size + 512) / 1024));
    else if (size < 1024ULL * 1024 * 1024)
        snprintf(out, 32, "%llu.%llu MB", (unsigned long long)(size / (1024 * 1024)),
                 (unsigned long long)((size % (1024 * 1024)) * 10 / (1024 * 1024)));
    else snprintf(out, 32, "%llu GB", (unsigned long long)(size / (1024 * 1024 * 1024)));
}

static bool enabled(int action)
{
    if (action == CREATE_ZIP || action == CREATE_TAR) return !g_archive[0] && selected_count() > 0;
    if (action == EXTRACT || action == TEST) return g_archive[0] != '\0';
    return true;
}

static int button_width() { return (g_width - 24) / ACTION_COUNT; }

static const char *button_label(int action)
{
    switch (action)
    {
    case OPEN: return tr("xarchive.ui.open", "打开归档");
    case CREATE_ZIP: return tr("xarchive.ui.add_zip", "添加 ZIP");
    case CREATE_TAR: return tr("xarchive.ui.add_tar", "添加 TAR");
    case EXTRACT: return tr("xarchive.ui.extract_all", "解压全部");
    case TEST: return tr("xarchive.ui.test", "校验");
    case SELECT_ALL: return tr("xarchive.ui.select_all", "全选");
    case REFRESH: return tr("xarchive.ui.refresh", "刷新");
    default: return tr("xarchive.ui.help", "帮助");
    }
}

static void archive_icon(int x, int y, int width)
{
    rect(x, y, x + width, y + 5, 0x8864adff);
    rect(x, y + 7, x + width, y + 12, 0x4e8b70ff);
    rect(x, y + 14, x + width, y + 19, 0xc88a49ff);
    rect(x + width / 2 - 1, y, x + width / 2 + 2, y + 19, 0xeac582ff);
}

static void draw_button(int action)
{
    int width = button_width();
    int x = 12 + action * width;
    bool active = enabled(action);
    rect(x + 3, 27, x + width - 4, 96, active ? WHITE : 0xecf0f5ff);
    rect(x + 3, 27, x + width - 4, 96, LINE, false);
    int center = x + width / 2;
    UINT32 color = active ? ACCENT : 0xa3afbeff;
    if (action == CREATE_ZIP || action == CREATE_TAR) archive_icon(center - 13, 39, 26);
    else if (action == OPEN)
    {
        rect(center - 15, 40, center - 1, 44, 0xd6a443ff);
        rect(center - 15, 44, center + 15, 61, 0xe8bb59ff);
    }
    else if (action == EXTRACT)
    {
        rect(center - 2, 37, center + 2, 54, color);
        for (int i = 0; i < 8; ++i) rect(center - 8 + i, 50 + i, center + 8 - i, 50 + i, color);
        rect(center - 15, 61, center + 15, 64, color);
    }
    else if (action == TEST)
    {
        for (int i = 0; i < 8; ++i) rect(center - 13 + i, 50 + i, center - 10 + i, 53 + i, color);
        for (int i = 0; i < 17; ++i) rect(center - 5 + i, 57 - i, center - 2 + i, 60 - i, color);
    }
    else
    {
        const char *symbol = action == SELECT_ALL ? "[+]" : action == REFRESH ? "F5" : "?";
        text(center - 14, 44, 38, symbol, color);
    }
    const char *label = button_label(action);
    int label_width = (int)xapi_CalcTextWidth((char *)label, 10);
    text(x + (width > label_width ? (width - label_width) / 2 : 6), 76, width - 12, label,
         active ? TEXT : MUTED);
}

static int modal_help_row_height()
{
    int height = xtext_metrics(XTEXT_FONT_UI, 10).line_height + 4;
    return height > 24 ? height : 24;
}

static int modal_height()
{
    return g_modal == MODAL_HELP ? 92 + 5 * modal_help_row_height() : 212;
}

static void modal_bounds(int *left, int *top, int *width)
{
    *width = g_width - 32;
    if (*width > 650) *width = 650;
    *left = (g_width - *width) / 2;
    *top = (g_height - modal_height() - 6) / 2;
    if (*top < 12) *top = 12;
}

static void draw_modal()
{
    int x, y, width;
    modal_bounds(&x, &y, &width);
    rect(x + 5, y + 5, x + width + 5, y + modal_height() + 6, 0x9eabbaff);
    rect(x, y, x + width, y + modal_height(), WHITE);
    rect(x, y, x + width, y + 32, ACCENT);
    text(x + 16, y + 10, width - 32,
         g_modal == MODAL_HELP ? tr("xarchive.ui.xarchive_help", "XArchive 使用帮助") :
         g_modal == MODAL_EXTRACT ? tr("xarchive.ui.extract_to_directory", "解压到目录") : tr("xarchive.ui.go_to_location", "转到位置"), WHITE);
    if (g_modal == MODAL_HELP)
    {
        const int row_height = modal_help_row_height();
        const char *lines[] = {
            tr("xarchive.ui.select_files_folders_then_add_zip_tar_ctrl_click_for_mu", "选择文件 / 目录 → 添加 ZIP 或 TAR；Ctrl + 单击可多选"),
            tr("xarchive.ui.open_an_archive_browse_folders_then_extract_all_test", "打开归档 → 双击目录浏览 → 解压全部 / 校验"),
            "xarchive -c backup.zip PATH...  |  -x backup.zip -C /users/out",
            tr("xarchive.ui.f1_help_f5_refresh_enter_open_backspace_up_esc_close", "F1 帮助 · F5 刷新 · Enter 打开 · Backspace 上级 · Esc 关闭"),
            tr("xarchive.ui.zip_store_deflate_tar_packing_existing_files_are_preser", "ZIP 支持 Store / Deflate；TAR 打包；不覆盖现有文件")
        };
        for (int row = 0; row < 5; ++row)
            text(x + 16, xtext_reference_y(y + 42 + row * row_height, row_height, XTEXT_FONT_UI, 10),
                 width - 32, lines[row], row < 2 ? TEXT : MUTED);
    }
    else
    {
        text(x + 16, y + 50, width - 32, g_modal == MODAL_EXTRACT ?
             tr("xarchive.ui.enter_a_destination_missing_folders_are_created_existin", "输入目标目录；缺少的目录会自动创建，已有文件不覆盖。") :
             tr("xarchive.ui.enter_a_folder_path_or_a_zip_tar_archive_path", "输入文件夹路径或 ZIP / TAR 归档路径。"), MUTED);
        text(x + 16, y + 119, width - 32, tr("xarchive.ui.click_the_input_to_edit_enter_accepts_and_esc_cancels", "单击输入框编辑，按 Enter 确定或 Esc 取消"), MUTED);
        if (!g_input_box && width > 48 && y + 106 < g_height)
            g_input_box = xapi_PutTextInputBox(g_window, x + 16, y + 82, width - 32, g_edit);
    }
    const int buttons_top = y + modal_height() - 42;
    rect(x + width - 188, buttons_top, x + width - 104, buttons_top + 29, ACCENT);
    xapi_DrawTextInRect(g_window, x + width - 188, buttons_top, 85, 30, (char *)tr("xarchive.ui.ok", "确定"), 10, WHITE);
    rect(x + width - 94, buttons_top, x + width - 16, buttons_top + 29, BG);
    xapi_DrawTextInRect(g_window, x + width - 94, buttons_top, 79, 30, (char *)tr("xarchive.ui.cancel", "取消"), 10, TEXT);
}

static void redraw()
{
    rect(0, 0, g_width - 1, g_height - 1, WHITE);
    rect(0, 0, g_width - 1, 104, BG);
    text(16, 6, g_width - 32, tr("xarchive.ui.xarchive_archive_manager_zip_tar", "XArchive 压缩文件管理器  ·  ZIP / TAR"), MUTED);
    for (int i = 0; i < ACTION_COUNT; ++i) draw_button(i);
    rect(12, 112, 43, 140, BG);
    text(20, 119, 20, "^", ACCENT);
    rect(52, 112, g_width - 13, 140, BG);
    rect(52, 112, g_width - 13, 140, LINE, false);
    char location[XA_PATH_MAX * 2 + 32];
    if (g_archive[0]) snprintf(location, sizeof(location), "%s  >  /%s", g_archive, g_prefix);
    else copy_text(location, sizeof(location), g_directory);
    text(62, 120, g_width - 88, location);
    rect(0, 150, g_width - 1, 178, 0xeaf0f7ff);
    int size_x = g_width - 325, packed_x = g_width - 215, type_x = g_width - 105;
    text(42, 158, size_x - 50, tr("xarchive.ui.name", "名称"), MUTED);
    text(size_x, 158, 102, tr("xarchive.ui.size", "大小"), MUTED);
    text(packed_x, 158, 102, tr("xarchive.ui.packed", "压缩后"), MUTED);
    text(type_x, 158, 95, tr("xarchive.ui.type", "类型"), MUTED);
    for (int row = 0; row < visible_rows() && row + g_scroll < g_item_count; ++row)
    {
        int index = row + g_scroll, y = LIST_TOP + row * ROW_HEIGHT;
        const UiItem &item = g_items[index];
        if (item.selected) rect(8, y, g_width - 22, y + ROW_HEIGHT - 1, SELECTED);
        else if (row & 1) rect(8, y, g_width - 22, y + ROW_HEIGHT - 1, 0xf8faffff);
        if (item.directory)
        {
            rect(18, y + 6, 26, y + 8, 0xd6a443ff);
            rect(18, y + 9, 33, y + 19, 0xe8bb59ff);
        }
        else if (item.archive) archive_icon(18, y + 3, 16);
        else { rect(20, y + 5, 31, y + 20, 0xc7d5e5ff); rect(23, y + 9, 28, y + 10, WHITE); }
        text(42, xtext_reference_y(y, ROW_HEIGHT, XTEXT_FONT_UI, 10), size_x - 50, item.name);
        char size[32];
        format_size(item.size, size);
        text(size_x, xtext_reference_y(y, ROW_HEIGHT, XTEXT_FONT_UI, 10), 102, item.directory && !g_archive[0] ? "--" : size, MUTED);
        format_size(item.packed_size, size);
        text(packed_x, xtext_reference_y(y, ROW_HEIGHT, XTEXT_FONT_UI, 10), 102, g_archive[0] ? size : "--", MUTED);
        text(type_x, xtext_reference_y(y, ROW_HEIGHT, XTEXT_FONT_UI, 10), 78, item.directory ? tr("xarchive.ui.folder", "文件夹") :
             item.archive ? tr("xarchive.ui.archive", "压缩包") : tr("xarchive.ui.file", "文件"), MUTED);
        if (index == g_focus) rect(8, y, g_width - 22, y + ROW_HEIGHT - 1, LINE, false);
    }
    if (!g_item_count) text(42, LIST_TOP + 24, g_width - 64, tr("xarchive.ui.this_folder_is_empty", "此目录为空"), MUTED);
    if (g_item_count > visible_rows())
    {
        int track = visible_rows() * ROW_HEIGHT;
        int thumb = track * visible_rows() / g_item_count;
        if (thumb < 18) thumb = 18;
        int y = LIST_TOP + (track - thumb) * g_scroll / (g_item_count - visible_rows());
        rect(g_width - 17, LIST_TOP, g_width - 7, LIST_TOP + track, BG);
        rect(g_width - 17, y, g_width - 7, y + thumb, 0x9fb3cbff);
    }
    int footer = g_height - FOOTER_HEIGHT;
    rect(0, footer, g_width - 1, g_height - 1, BG);
    rect(0, footer, g_width - 1, footer, LINE);
    char summary[192];
    uint64_t bytes = 0, packed = 0;
    for (int i = 0; i < g_item_count; ++i)
    {
        bytes = add_size(bytes, g_items[i].size);
        packed = add_size(packed, g_items[i].packed_size);
    }
    char size[32];
    format_size(bytes, size);
    unsigned ratio = saved_percentage(bytes, packed);
    snprintf(summary, sizeof(summary), tr("xarchive.ui.items_selected", "%d 项 · 已选 %d 项 · %s"),
             g_item_count, selected_count(), size);
    if (g_archive[0])
    {
        size_t used = strlen(summary);
        snprintf(summary + used, sizeof(summary) - used, tr("xarchive.ui.saved", " · 节省 %u%%"), ratio);
    }
    text(14, footer + 6, g_width - 28, summary);
    text(14, footer + 29, g_width - 28, g_status, MUTED);
    if (g_modal != MODAL_NONE) draw_modal();
    xapi_RefreshWindow(g_window);
    g_redraw = false;
}

static void close_modal()
{
    if (g_input_box) xapi_DeleteTextInputBox(g_input_box);
    g_input_box = 0;
    g_modal = MODAL_NONE;
    g_redraw = true;
}

static void open_modal(Modal modal, const char *initial = "")
{
    if (strlen(initial) >= sizeof(g_edit))
    {
        status(tr("xarchive.ui.use_the_command_line_for_paths_longer_than_the_255_byte", "输入框最多支持 255 字节路径，请使用命令行处理更长路径"));
        return;
    }
    close_modal();
    g_modal = modal;
    copy_text(g_edit, sizeof(g_edit), initial);
}

static void begin_work(const char *message)
{
    status(message);
    redraw();
}

static void discard_pending_input()
{
    // Clicks queued while a synchronous file dialog or operation was active
    // must not apply to a new list after navigation.
    __atomic_store_n(&g_event_read, __atomic_load_n(&g_event_write, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    g_ctrl = g_shift = false;
    g_last_click = -1;
}

static void accept_modal()
{
    if (g_modal == MODAL_HELP) { close_modal(); return; }
    if (g_input_box) xapi_GetTextInputBox(g_input_box, g_edit);
    g_edit[sizeof(g_edit) - 1] = '\0';
    if (!g_edit[0]) return;
    Modal modal = g_modal;
    char path[sizeof(g_edit)];
    copy_text(path, sizeof(path), g_edit);
    close_modal();
    if (modal == MODAL_LOCATION)
    {
        struct stat info;
        if (stat(path, &info) == 0 && S_ISDIR(info.st_mode)) load_directory(path);
        else load_archive(path);
        return;
    }
    if (xj380_ensure_file_access(g_archive, XFA_READ) < 0 ||
        xj380_ensure_file_access(path, XFA_WRITE | XFA_CREATE) < 0)
    {
        status(tr("xarchive.ui.extraction_permission_denied_operation_cancelled", "未获得解压权限，操作已取消"));
        return;
    }
    begin_work(tr("xarchive.ui.extracting_archive_please_wait", "正在解压归档，请稍候..."));
    char error[256] = {};
    if (xa_extract_archive(g_archive, path, error, sizeof(error)) != 0) status(error);
    else
    {
        char message[XA_PATH_MAX + 96];
        snprintf(message, sizeof(message), tr("xarchive.ui.extracted_to", "解压完成：%s"), path);
        status(message);
    }
    discard_pending_input();
}

static void open_dialog()
{
    char path[XA_PATH_MAX] = {};
    if ((INT64)xapi_FileDialog(XAPI_FILE_DIALOG_OPEN, tr("xarchive.ui.open_zip_tar_archive", "打开 ZIP / TAR 归档"),
                              g_archive[0] ? g_archive : g_directory, path, sizeof(path)) < 0)
        status(tr("xarchive.ui.cannot_open_file_dialog", "无法打开文件对话框"));
    else if (path[0]) load_archive(path);
    discard_pending_input();
}

static void create_archive(int format)
{
    const char *paths[XA_MAX_ENTRIES];
    size_t count = 0;
    for (int i = 0; i < g_item_count; ++i) if (g_items[i].selected) paths[count++] = g_items[i].path;
    if (!count || g_archive[0]) return;
    const char *extension = format == XA_FORMAT_ZIP ? ".zip" : ".tar";
    char initial[XA_PATH_MAX], output[XA_PATH_MAX] = {};
    if (!join_path(initial, sizeof(initial), g_directory, format == XA_FORMAT_ZIP ? "archive.zip" : "archive.tar"))
    {
        status(tr("xarchive.ui.output_path_is_too_long", "输出路径过长"));
        return;
    }
    if ((INT64)xapi_FileDialog(XAPI_FILE_DIALOG_SAVE, tr("xarchive.ui.create_archive", "创建归档"), initial,
                              output, sizeof(output)) < 0)
    {
        status(tr("xarchive.ui.cannot_open_save_dialog", "无法打开保存对话框"));
        return;
    }
    discard_pending_input();
    if (!output[0]) return;
    size_t length = strlen(output);
    if (length < 4 || strcasecmp(output + length - 4, extension) != 0)
    {
        if (length + 4 >= sizeof(output)) { status(tr("xarchive.ui.output_path_is_too_long", "输出路径过长")); return; }
        memcpy(output + length, extension, 5);
    }
    if (xj380_ensure_file_access(output, XFA_WRITE | XFA_CREATE) < 0)
    {
        status(tr("xarchive.ui.archive_save_denied_operation_cancelled", "未获得归档保存权限，操作已取消"));
        return;
    }
    for (size_t i = 0; i < count; ++i)
        if (xj380_ensure_file_access(paths[i], XFA_READ | XFA_STAT) < 0)
        {
            status(tr("xarchive.ui.source_read_denied_operation_cancelled", "未获得源文件读取权限，操作已取消"));
            return;
        }
    begin_work(tr("xarchive.ui.creating_archive_please_wait", "正在创建归档，请稍候..."));
    char error[256] = {};
    if (xa_create_archive(output, format, paths, count, error, sizeof(error)) != 0) status(error);
    else if (load_archive(output))
        status(tr("xarchive.ui.archive_created_browse_test_or_extract_its_contents", "归档已创建；可以浏览、校验或解压"));
    discard_pending_input();
}

static void extract_dialog()
{
    char destination[XA_PATH_MAX];
    copy_text(destination, sizeof(destination), g_archive);
    char *dot = strrchr(destination, '.');
    if (dot && dot > base_name(destination)) *dot = '\0';
    else
    {
        size_t length = strlen(destination);
        if (length + 4 >= sizeof(destination)) return;
        memcpy(destination + length, "_out", 5);
    }
    char candidate[XA_PATH_MAX];
    copy_text(candidate, sizeof(candidate), destination);
    struct stat info;
    for (unsigned suffix = 1; lstat(candidate, &info) == 0; ++suffix)
    {
        int size = snprintf(candidate, sizeof(candidate), "%s_%u", destination, suffix);
        if (size < 0 || (size_t)size >= sizeof(candidate) || suffix > 9999)
        {
            status(tr("xarchive.ui.cannot_choose_an_extraction_directory", "无法生成解压目录"));
            return;
        }
    }
    open_modal(MODAL_EXTRACT, candidate);
}

static void action(int command)
{
    if (!enabled(command)) return;
    switch (command)
    {
    case OPEN: open_dialog(); break;
    case CREATE_ZIP: create_archive(XA_FORMAT_ZIP); break;
    case CREATE_TAR: create_archive(XA_FORMAT_TAR); break;
    case EXTRACT: extract_dialog(); break;
    case TEST:
    {
        begin_work(tr("xarchive.ui.testing_archive_please_wait", "正在校验归档，请稍候..."));
        char error[256] = {};
        status(xa_test_archive(g_archive, error, sizeof(error)) == 0 ?
               tr("xarchive.ui.test_passed_zip_contents_and_crcs_or_tar_headers_and_bo", "校验通过；ZIP 文件内容与 CRC 一致，TAR 文件头和边界有效") : error);
        discard_pending_input();
        break;
    }
    case SELECT_ALL:
    {
        bool select = selected_count() != g_item_count;
        for (int i = 0; i < g_item_count; ++i) g_items[i].selected = select;
        g_redraw = true;
        break;
    }
    case REFRESH:
        if (g_archive[0]) load_archive(g_archive);
        else load_directory(g_directory);
        break;
    case HELP: open_modal(MODAL_HELP); break;
    }
}

static void activate(int index)
{
    if (index < 0 || index >= g_item_count) return;
    UiItem &item = g_items[index];
    if (g_archive[0])
    {
        if (item.directory)
        {
            size_t length = strlen(item.path);
            if (length + 1 >= sizeof(g_prefix))
            {
                status(tr("xarchive.ui.archive_folder_path_is_too_long", "归档目录路径过长"));
                return;
            }
            copy_text(g_prefix, sizeof(g_prefix), item.path);
            g_prefix[length++] = '/';
            g_prefix[length] = '\0';
            archive_view();
        }
        else status(tr("xarchive.ui.use_extract_all_to_save_the_archive_contents_to_a_direc", "点击“解压全部”可将归档内容保存到目录"));
    }
    else if (item.directory) load_directory(item.path);
    else if (item.archive) load_archive(item.path);
}

static void select_item(int index)
{
    if (g_shift && g_anchor >= 0)
    {
        int first = index < g_anchor ? index : g_anchor, last = index > g_anchor ? index : g_anchor;
        for (int i = 0; i < g_item_count; ++i) g_items[i].selected = i >= first && i <= last;
    }
    else
    {
        bool select = !g_items[index].selected;
        if (!g_ctrl) for (int i = 0; i < g_item_count; ++i) g_items[i].selected = false;
        g_items[index].selected = g_ctrl ? select : true;
        g_anchor = index;
    }
    g_focus = index;
    if (index < g_scroll) g_scroll = index;
    if (index >= g_scroll + visible_rows()) g_scroll = index - visible_rows() + 1;
    clamp_scroll();
    g_redraw = true;
}

static void handle_click(int x, int y, UINT64 time)
{
    if (g_modal != MODAL_NONE)
    {
        g_last_click = -1;
        int left, top, width;
        modal_bounds(&left, &top, &width);
        if (y >= top + modal_height() - 42 && y <= top + modal_height() - 13)
        {
            if (x >= left + width - 188 && x <= left + width - 104) accept_modal();
            else if (x >= left + width - 94 && x <= left + width - 16) close_modal();
        }
        return;
    }
    if (y >= 27 && y <= 96 && x >= 12 && x < g_width - 12 && button_width() > 0)
    {
        g_last_click = -1;
        int command = (x - 12) / button_width();
        if (command < ACTION_COUNT) action(command);
        return;
    }
    if (y >= 112 && y <= 140)
    {
        g_last_click = -1;
        if (x >= 12 && x <= 43) go_parent();
        else if (x >= 52) open_modal(MODAL_LOCATION, g_archive[0] ? g_archive : g_directory);
        return;
    }
    if (y >= LIST_TOP && y < LIST_TOP + visible_rows() * ROW_HEIGHT)
    {
        if (x >= g_width - 20)
        {
            g_last_click = -1;
            int max_scroll = g_item_count - visible_rows();
            if (max_scroll > 0) g_scroll = (y - LIST_TOP) * max_scroll / (visible_rows() * ROW_HEIGHT);
            clamp_scroll();
            g_redraw = true;
            return;
        }
        int index = g_scroll + (y - LIST_TOP) / ROW_HEIGHT;
        if (index < 0 || index >= g_item_count) { g_last_click = -1; return; }
        bool double_click = index == g_last_click && time >= g_click_time && time - g_click_time < g_double_click_ns;
        g_last_click = index;
        g_click_time = time;
        if (double_click && !g_ctrl && !g_shift) { g_last_click = -1; activate(index); }
        else select_item(index);
    }
    else g_last_click = -1;
}

static void process_event(const UiEvent &event)
{
    if (event.type == MSG_POINTER_CANCEL) { g_last_click = -1; return; }
    if (event.type == MSG_RESIZE)
    {
        g_last_click = -1;
        if (g_input_box)
        {
            xapi_GetTextInputBox(g_input_box, g_edit);
            xapi_DeleteTextInputBox(g_input_box);
            g_input_box = 0;
        }
        g_width = (int)event.high;
        g_height = (int)event.low;
        clamp_scroll();
        g_redraw = true;
    }
    else if (event.type == MSG_LBUTTON) handle_click((int)event.high, (int)event.low, event.time);
    else if (event.type == MSG_ROLLER && g_modal == MODAL_NONE)
    {
        g_last_click = -1;
        int delta = (int)event.high;
        if (delta > 100) delta = 100;
        if (delta < -100) delta = -100;
        g_scroll -= delta * 3;
        clamp_scroll();
        g_redraw = true;
    }
    else if (event.type == MSG_KEYUP)
    {
        if (event.low == XKEY_CTRL) g_ctrl = false;
        if (event.low == XKEY_SHIFT) g_shift = false;
    }
    else if (event.type == MSG_KEYDOWN)
    {
        UINT64 key = event.low;
        if (key == XKEY_CTRL) g_ctrl = true;
        if (key == XKEY_SHIFT) g_shift = true;
        if (g_modal != MODAL_NONE)
        {
            if (key == XKEY_ESC) close_modal();
            else if (key == XKEY_ENTER || key == '\n') accept_modal();
            return;
        }
        if (key == XKEY_ESC) { xapi_CloseWindow(g_window); exit(0); }
        else if (key == XKEY_BACKSPACE) go_parent();
        else if (key == XKEY_ENTER || key == '\n') activate(g_focus);
        else if (key == XKEY_F1) action(HELP);
        else if (key == XKEY_F5) action(REFRESH);
        else if (key == XKEY_UP && g_item_count) select_item(g_focus > 0 ? g_focus - 1 : 0);
        else if (key == XKEY_DOWN && g_item_count)
            select_item(g_focus + 1 < g_item_count ? g_focus + 1 : g_item_count - 1);
        else if (g_ctrl && (key == 'a' || key == 'A')) action(SELECT_ALL);
        else if (g_ctrl && (key == 'o' || key == 'O')) action(OPEN);
    }
}

static void message_proc(UINT64 type, UINT64 high, UINT64 low)
{
    UINT64 timestamp_ns = 0;
    bool timed = xapi_DecodePointerMessage(&type, &high, &low, &timestamp_ns, 0);
    if (type != MSG_LBUTTON && type != MSG_RESIZE && type != MSG_ROLLER &&
        type != MSG_KEYDOWN && type != MSG_KEYUP && type != MSG_POINTER_CANCEL) return;
    if (!timed && type == MSG_LBUTTON) timestamp_ns = xapi_GetTimeNano();
    // The callback only publishes input. All file I/O, dialogs, drawing and
    // state changes run on the main thread, outside the message callback.
    unsigned write = __atomic_load_n(&g_event_write, __ATOMIC_RELAXED);
    unsigned next = (write + 1) % EVENT_CAPACITY;
    while (next == __atomic_load_n(&g_event_read, __ATOMIC_ACQUIRE)) xapi_Sleep(1);
    g_events[write] = {type, high, low, timestamp_ns};
    __atomic_store_n(&g_event_write, next, __ATOMIC_RELEASE);
}

static void process_events()
{
    for (unsigned i = 0; i < EVENT_CAPACITY; ++i)
    {
        unsigned read = __atomic_load_n(&g_event_read, __ATOMIC_RELAXED);
        if (read == __atomic_load_n(&g_event_write, __ATOMIC_ACQUIRE)) break;
        UiEvent event = g_events[read];
        __atomic_store_n(&g_event_read, (read + 1) % EVENT_CAPACITY, __ATOMIC_RELEASE);
        process_event(event);
    }
}

static int graphical_main(const char *path)
{
    XWINDOW window = {};
    window.title = tr("xarchive.ui.xarchive_archive_manager", "XArchive 压缩文件管理器");
    window.width = g_width;
    window.height = g_height;
    window.sets = XWIN_NORMAL | XWIN_SUPPORT_RESIZEABLE;
    xapi_CreateWindow(&g_window, &window);
    if (!g_window) return 1;
    xapi_SetIcon(g_window, (char *)"/system/resources/icon/folder.png");
    UINT64 double_click_ms = xj380_read_setting_number("mouse_double_click", XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS);
    if (double_click_ms < XJ380_MOUSE_DOUBLE_CLICK_MIN_MS) double_click_ms = XJ380_MOUSE_DOUBLE_CLICK_MIN_MS;
    if (double_click_ms > XJ380_MOUSE_DOUBLE_CLICK_MAX_MS) double_click_ms = XJ380_MOUSE_DOUBLE_CLICK_MAX_MS;
    g_double_click_ns = double_click_ms * 1000000ULL;
    SetTimedMsgPrcor(g_window, message_proc);
    if (getcwd(g_directory, sizeof(g_directory)) == NULL) strcpy(g_directory, "/users");
    if (path && path[0])
    {
        struct stat info;
        if (stat(path, &info) == 0 && S_ISDIR(info.st_mode)) load_directory(path);
        else load_archive(path);
    }
    else if (!load_directory(g_directory)) load_directory("/");
    for (;;)
    {
        process_events();
        if (g_redraw) redraw();
        xapi_Sleep(1);
    }
}

extern "C" int main(int argc, char **argv, char **envp)
{
    (void)envp;
    g_language = xj380_read_language();
    xa_set_language(g_language);
    if (argc > 1 && argv && argv[1])
    {
        if (!strcmp(argv[1], "--gui"))
        {
            if (argc > 3) return 2;
            return graphical_main(argc == 3 ? argv[2] : NULL);
        }
        if (argc > 2 || argv[1][0] == '-' || !strcmp(argv[1], "c") || !strcmp(argv[1], "a") ||
            !strcmp(argv[1], "x") || !strcmp(argv[1], "l") || !strcmp(argv[1], "t") ||
            !strcmp(argv[1], "create") || !strcmp(argv[1], "extract") ||
            !strcmp(argv[1], "list") || !strcmp(argv[1], "test")) return xa_command_line(argc, argv);
        return graphical_main(argv[1]);
    }
    // XAPI file associations traditionally supply the document as argv[0].
    if (argc == 1 && argv && argv[0] && archive_name(argv[0])) return graphical_main(argv[0]);
    return graphical_main(NULL);
}
