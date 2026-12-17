#include <xtext_layout.h>
#include <x3api.h>
#include <xlaunch.h>
#include <xapi_json.h>
#include <fcntl.h>
#include <libsys.h>
#include <krlibc.h>
#include <unistd.h>
#include <user/dock_settings.h>
#include "cm_proto.h"
#include "../../kernel/build_settings.h"


int cindex = 1;

bool dont_refresh = false;
bool about_memory_show_mb = false;
static int g_ctrlmenu_language = XJ380_LANGUAGE_ZH_CN;

static XCOLORA *ctrlmenu_background_cache = NULL;
static UINT64   ctrlmenu_background_width = 0;
static UINT64   ctrlmenu_background_height = 0;
static char     ctrlmenu_background_path[256];
static unsigned pending_damage = CM_FULL;
static HDLE drawing_surface;
static XPaintControl frame_controls[XPAINT_MAX_CONTROLS];
static unsigned frame_control_count;
static bool frame_controls_valid;
static XCOLORA *background_region_cache;
static size_t background_region_capacity;

HDLE ctrlmenu_draw_handle() { return drawing_surface; }

void ctrlmenu_invalidate(unsigned damage) { pending_damage |= damage; }

void ctrlmenu_reset_controls() { frame_control_count = 0; frame_controls_valid = true; }

XPaintControl *ctrlmenu_control(unsigned type, UINT64 key, int x, int y, const char *text)
{
    if (frame_control_count == XPAINT_MAX_CONTROLS) { frame_controls_valid = false; return NULL; }
    XPaintControl *item = &frame_controls[frame_control_count++];
    memset(item, 0, sizeof(*item));
    item->type = type; item->key = key; item->x = x; item->y = y;
    if (text) strncpy(item->text, text, sizeof(item->text) - 1);
    return item;
}

UINT64 ctrlmenu_control_id(UINT64 key)
{
    for (unsigned i = 0; i < frame_control_count; ++i)
        if (frame_controls[i].key == key) return frame_controls[i].native_id;
    return 0;
}
static const char *CTRLMENU_CONFIG_BACKGROUND = "/system/resources/image/background3.png";
static const char *CTRLMENU_FALLBACK_BACKGROUND = "/system/resources/image/background3.png";

static const char *wday_keys[7] = {
    "ctrlmenu.weekday.sunday", "ctrlmenu.weekday.monday", "ctrlmenu.weekday.tuesday",
    "ctrlmenu.weekday.wednesday", "ctrlmenu.weekday.thursday", "ctrlmenu.weekday.friday",
    "ctrlmenu.weekday.saturday",
};

void init_ctrlmenu_background_cache();

static bool restore_background(int x1, int y1, int x2, int y2)
{
    init_ctrlmenu_background_cache();
    if (!ctrlmenu_background_cache) return false;
    int width = x2 - x1, height = y2 - y1;
    if (width <= 0 || height <= 0) return false;
    XCOLORA *pixels = ctrlmenu_background_cache + (size_t)y1 * win_width;
    if (width != (int)win_width || x1 != 0)
    {
        size_t count = (size_t)width * height;
        if (count > background_region_capacity)
        {
            XCOLORA *replacement = (XCOLORA *)malloc(count * sizeof(XCOLORA));
            if (!replacement) return false;
            free(background_region_cache);
            background_region_cache = replacement;
            background_region_capacity = count;
        }
        pixels = background_region_cache;
        for (int y = 0; y < height; ++y)
            memcpy(pixels + (size_t)y * width,
                   ctrlmenu_background_cache + (size_t)(y1 + y) * win_width + x1, width * sizeof(XCOLORA));
    }
    xapi_WriteBufferA(drawing_surface, x1, y1, width, height, pixels);
    return true;
}

void init_ctrlmenu_background_cache()
{
    if (win_width == 0 || win_height == 0) return;

    char requested_path[sizeof(ctrlmenu_background_path)];
    memset(requested_path, 0, sizeof(requested_path));
    strncpy(requested_path, get_ctrlmenu_background_file_path(), sizeof(requested_path) - 1);

    if (ctrlmenu_background_cache != NULL && ctrlmenu_background_width == win_width &&
        ctrlmenu_background_height == win_height && strcmp(ctrlmenu_background_path, requested_path) == 0)
        return;

    if (ctrlmenu_background_cache != NULL)
    {
        free(ctrlmenu_background_cache);
        ctrlmenu_background_cache = NULL;
    }

    size_t pixel_count = (size_t)win_width * (size_t)win_height;
    if (pixel_count == 0 || pixel_count > (size_t)-1 / sizeof(XCOLORA)) return;

    ctrlmenu_background_cache = (XCOLORA *)malloc(pixel_count * sizeof(XCOLORA));
    if (ctrlmenu_background_cache == NULL) return;

    bool loaded = xapi_LoadPicture(ctrlmenu_background_cache, (UINT32)win_width, (UINT32)win_height,
                                   (char *)requested_path);
    if (!loaded && strcmp(requested_path, CTRLMENU_CONFIG_BACKGROUND) != 0)
    {
        loaded = xapi_LoadPicture(ctrlmenu_background_cache, (UINT32)win_width, (UINT32)win_height,
                                  (char *)CTRLMENU_CONFIG_BACKGROUND);
    }
    if (!loaded)
    {
        loaded = xapi_LoadPicture(ctrlmenu_background_cache, (UINT32)win_width, (UINT32)win_height,
                                  (char *)CTRLMENU_FALLBACK_BACKGROUND);
    }

    if (!loaded)
    {
        free(ctrlmenu_background_cache);
        ctrlmenu_background_cache = NULL;
        ctrlmenu_background_width = 0;
        ctrlmenu_background_height = 0;
        ctrlmenu_background_path[0] = '\0';
        return;
    }

    ctrlmenu_background_width = win_width;
    ctrlmenu_background_height = win_height;
    strncpy(ctrlmenu_background_path, requested_path, sizeof(ctrlmenu_background_path) - 1);
    ctrlmenu_background_path[sizeof(ctrlmenu_background_path) - 1] = '\0';
}

static const UINT32 CTRLMENU_BLUE        = 0x00a2e8ff;
static const UINT32 CTRLMENU_PANEL       = 0x12324af2;
static const UINT32 CTRLMENU_PANEL_SOFT  = 0x1d4c69ee;
static const UINT32 CTRLMENU_CARD        = 0x173c58e8;
static const UINT32 CTRLMENU_CARD_ACTIVE = 0x00a2e8ff;
static const UINT32 CTRLMENU_WHITE       = 0xffffffff;
static const UINT32 CTRLMENU_TEXT_DIM    = 0xc8f7ffff;
static const UINT32 CTRLMENU_TEXT_MUTED  = 0xb8d8e8ff;

enum CtrlmenuAppCategory
{
    CM_APP_FAVORITE = 1 << 0,
    CM_APP_SYSTEM   = 1 << 1,
    CM_APP_CREATE   = 1 << 2,
    CM_APP_NETWORK  = 1 << 3,
    CM_APP_DEV      = 1 << 4,
    CM_APP_MEDIA    = 1 << 5,
};

struct CtrlmenuAppEntry
{
    char   *title_zh;
    char   *title_en;
    const char *title_key;
    char   *desc_zh;
    char   *desc_en;
    const char *desc_key;
    char   *path;
    char   *icon;
    UINT32  categories;
    int     setting_page;
};

struct CtrlmenuAppCategoryEntry
{
    char  *title_zh;
    char  *title_en;
    const char *title_key;
    UINT32 category;
};

static CtrlmenuAppEntry g_ctrlmenu_apps[] = {
    {(char *)"文件管理器", (char *)"File Manager", "ctrlmenu.showcase_title.file_manager", (char *)"浏览磁盘、用户目录和系统文件", (char *)"Browse disks, user folders and system files", "ctrlmenu.showcase_description.browse_disks_user_folders_and_system_files", (char *)"/apps/system/fmanager/fmanager.elf",
     (char *)"folder-open", CM_APP_FAVORITE | CM_APP_SYSTEM, 0},
    {(char *)"终端", (char *)"Terminal", "ctrlmenu.showcase_title.terminal", (char *)"打开原生命令行 Shell", (char *)"Open the native command shell", "ctrlmenu.showcase_description.open_the_native_command_shell",
     (char *)"/apps/system/shell/shell.elf", (char *)"file-lines",
     CM_APP_FAVORITE | CM_APP_SYSTEM | CM_APP_DEV, 0},
    {(char *)"任务管理器", (char *)"Task Manager", "ctrlmenu.showcase_title.task_manager", (char *)"查看进程、窗口和系统任务", (char *)"View processes, windows and system tasks", "ctrlmenu.showcase_description.view_processes_windows_and_system_tasks", (char *)"/apps/system/taskmgr/taskmgr.elf", (char *)"gear",
     CM_APP_FAVORITE | CM_APP_SYSTEM, 0},
    {(char *)"控制面板", (char *)"Control Panel", "ctrlmenu.showcase_title.control_panel", (char *)"账户、外观、网络、时间与设备", (char *)"Accounts, appearance, network, time and devices", "ctrlmenu.showcase_description.accounts_appearance_network_time_and_devices", NULL, (char *)"gear",
     CM_APP_FAVORITE | CM_APP_SYSTEM, 1},
    {(char *)"关于 XJ380", (char *)"About XJ380", "ctrlmenu.showcase_title.about_xj380", (char *)"查看系统版本和版权信息", (char *)"View system version and copyright", "ctrlmenu.showcase_description.view_system_version_and_copyright", (char *)"/apps/system/xjver/xjver.elf", (char *)"user",
     CM_APP_FAVORITE | CM_APP_SYSTEM, 0},
    {(char *)"计算器", (char *)"Calculator", "ctrlmenu.showcase_title.calculator", (char *)"基础计算工具", (char *)"Basic calculator", "ctrlmenu.showcase_description.basic_calculator",
     (char *)"/apps/builtin/calc/calc.elf", (char *)"file",
     CM_APP_FAVORITE, 0},
    {(char *)"权限测试", (char *)"Permission Demo", "ctrlmenu.showcase_title.permission_demo", (char *)"测试权限申请、拒绝与文件读写", (char *)"Test permissions, consent and file access", "ctrlmenu.showcase_description.test_permissions_consent_and_file_access", (char *)"/apps/permission-demo/permission-demo.elf",
     (char *)"gear", CM_APP_DEV, 0},
    {(char *)"文本编辑器", (char *)"Text Editor", "ctrlmenu.showcase_title.text_editor", (char *)"编辑文本和配置文件", (char *)"Edit text and configuration files", "ctrlmenu.showcase_description.edit_text_and_configuration_files", (char *)"/apps/builtin/texter/texter.elf", (char *)"markdown",
     CM_APP_FAVORITE | CM_APP_CREATE | CM_APP_DEV, 0},
    {(char *)"图片查看器", (char *)"Image Viewer", "ctrlmenu.showcase_title.image_viewer", (char *)"查看图片文件", (char *)"View image files", "ctrlmenu.showcase_description.view_image_files",
     (char *)"/apps/builtin/picturer/picturer.elf", (char *)"file-image",
     CM_APP_CREATE | CM_APP_MEDIA, 0},
    {(char *)"相册", (char *)"Gallery", "ctrlmenu.showcase_title.gallery", (char *)"浏览、搜索和管理照片", (char *)"Browse, search and manage photos", "ctrlmenu.showcase_description.browse_search_and_manage_photos",
     (char *)"/apps/builtin/gallery/gallery.elf", (char *)"file-image",
     CM_APP_CREATE | CM_APP_MEDIA, 0},
    {(char *)"浏览器", (char *)"Browser", "ctrlmenu.showcase_title.browser", (char *)"浏览网页和 HTTP 内容", (char *)"Browse web pages and HTTP content", "ctrlmenu.showcase_description.browse_web_pages_and_http_content", (char *)"/apps/builtin/browser/browser.elf", (char *)"file",
     CM_APP_NETWORK, 0},
    {(char *)"Nut", (char *)"Nut", "ctrlmenu.showcase_title.nut", (char *)"脚本和自动化运行环境", (char *)"Script and automation runtime", "ctrlmenu.showcase_description.script_and_automation_runtime",
     (char *)"/apps/builtin/nut/nut.elf", (char *)"file-lines",
     CM_APP_DEV, 0},
    {(char *)"兼容终端", (char *)"Compat Terminal", "ctrlmenu.showcase_title.compat_terminal", (char *)"Linux 兼容层终端", (char *)"Linux compatibility terminal", "ctrlmenu.showcase_description.linux_compatibility_terminal", (char *)"/apps/busyterm/busyterm.elf", (char *)"file-lines",
     CM_APP_DEV, 0},
};

static CtrlmenuAppCategoryEntry g_ctrlmenu_categories[] = {
    {(char *)"全部", (char *)"All", "ctrlmenu.category.all", 0},
    {(char *)"常用", (char *)"Favorites", "ctrlmenu.category.favorites", CM_APP_FAVORITE},
    {(char *)"系统", (char *)"System", "ctrlmenu.category.system", CM_APP_SYSTEM},
    {(char *)"创作", (char *)"Create", "ctrlmenu.category.create", CM_APP_CREATE},
    {(char *)"网络", (char *)"Network", "ctrlmenu.category.network", CM_APP_NETWORK},
    {(char *)"开发", (char *)"Development", "ctrlmenu.category.development", CM_APP_DEV},
    {(char *)"媒体", (char *)"Media", "ctrlmenu.category.media", CM_APP_MEDIA},
};

static int g_app_showcase_category = 0;
static char   *g_last_launch_path = NULL;
static UINT64  g_last_launch_time = 0;

static int ctrlmenu_app_count()
{
    return (int)(sizeof(g_ctrlmenu_apps) / sizeof(g_ctrlmenu_apps[0]));
}

static int ctrlmenu_category_count()
{
    return (int)(sizeof(g_ctrlmenu_categories) / sizeof(g_ctrlmenu_categories[0]));
}

static char *ctrlmenu_app_title(const CtrlmenuAppEntry *app)
{
    return (char *)xj380_tr_key_lang(g_ctrlmenu_language, app->title_key);
}

static char *ctrlmenu_app_desc(const CtrlmenuAppEntry *app)
{
    return (char *)xj380_tr_key_lang(g_ctrlmenu_language, app->desc_key);
}

static char *ctrlmenu_category_title(const CtrlmenuAppCategoryEntry *category)
{
    return (char *)xj380_tr_key_lang(g_ctrlmenu_language, category->title_key);
}

static bool ctrlmenu_point_in_rect(int x, int y, int x1, int y1, int x2, int y2)
{
    return x >= x1 && x <= x2 && y >= y1 && y <= y2;
}

static void ctrlmenu_draw_card(int x1, int y1, int x2, int y2, UINT32 fill)
{
    xapi_DrawRect(ctrlmenu_draw_handle(), x1, y1, x2, y2, fill, true);
    xapi_DrawRect(ctrlmenu_draw_handle(), x1, y1, x2, y1 + 2, CTRLMENU_BLUE, true);
}

static void ctrlmenu_draw_app_icon(int x, int y, char *icon)
{
    xapi_DrawRect(ctrlmenu_draw_handle(), x, y, x + 39, y + 39, CTRLMENU_PANEL_SOFT, true);
    xapi_DrawFA(ctrlmenu_draw_handle(), x + 10, y + 9, 19, icon);
}

static void ctrlmenu_draw_app_card(const CtrlmenuAppEntry *app, int x1, int y1, int x2, int y2)
{
    ctrlmenu_draw_card(x1, y1, x2, y2, CTRLMENU_CARD);
    int height = y2 - y1;
    ctrlmenu_draw_app_icon(x1 + 14, y1 + (height - 40) / 2, app->icon);
    int title_height = height >= 72 ? 28 : 24;
    int description_height = height >= 80 ? 36 : 32;
    int text_top = y1 + (height - title_height - description_height) / 2;
    int text_x = x1 + 66, width = x2 - text_x - 12;
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), text_x, text_top, width, title_height,
                       ctrlmenu_app_title(app), 16, CTRLMENU_WHITE, XTEXT_ALIGN_LEFT, 12);
    xtext_draw_ui_wrapped_rect(ctrlmenu_draw_handle(), text_x, text_top + title_height, width,
                               description_height, ctrlmenu_app_desc(app), 11, CTRLMENU_TEXT_DIM, 9);
}

static void ctrlmenu_draw_status_row(int x, int y, int width, int height, char *name, char *value)
{
    XTextMetrics label = xtext_metrics(XTEXT_FONT_UI, 11, name);
    int label_width = label.ink_right - label.ink_left;
    if (label_width < 96) label_width = 96;
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), x, y, label_width, height,
                       name, 11, CTRLMENU_TEXT_MUTED);
    int value_x = x + label_width + 12;
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), value_x, y, x + width - value_x, height,
                       value, 11, CTRLMENU_WHITE, XTEXT_ALIGN_LEFT, 9);
}

void ctrlmenu_format_memory(char *buffer, size_t size, uint64_t memory_kib, bool show_mb)
{
    if (buffer == NULL || size == 0) return;
    const uint64_t unit_kib = show_mb ? 1024 : 1024 * 1024;
    const uint64_t tenths = (memory_kib / unit_kib) * 10 +
                            ((memory_kib % unit_kib) * 10 + unit_kib - 1) / unit_kib;
    snprintf(buffer, size, "%llu.%llu %s", (unsigned long long)(tenths / 10),
             (unsigned long long)(tenths % 10), show_mb ? "MB" : "GB");
}

static void ctrlmenu_format_resolution(char *buffer, size_t size)
{
    if (buffer == NULL || size == 0) return;
    memset(buffer, 0, size);
    strcat(buffer, xcr_int2char(win_width));
    strcat(buffer, " x ");
    strcat(buffer, xcr_int2char(win_height));
}

static void ctrlmenu_format_datetime(char *buffer, size_t size)
{
    if (buffer == NULL || size == 0) return;
    memset(buffer, 0, size);

    TimeType tm;
    xapi_GetTimeX(&tm);
    sprintf(buffer, "%d-%02u-%02u %02u:%02u", tm.tm_year, tm.tm_mon, tm.tm_mday, tm.tm_hour, tm.tm_min);
}

static void ctrlmenu_launch_app(const CtrlmenuAppEntry *app)
{
    if (app == NULL) return;

    UINT64 now = xapi_GetTimeNano();
    char *launch_key = app->path != NULL ? app->path : app->title_zh;
    if (g_last_launch_path == launch_key && now >= g_last_launch_time &&
        now - g_last_launch_time < 300000000ULL)
    {
        return;
    }
    g_last_launch_path = launch_key;
    g_last_launch_time = now;

    if (app->setting_page > 0)
    {
        cindex = 3;
        setting_cindex = app->setting_page;
        draw_background();
        return;
    }

    if (app->path != NULL) xj380_launch_desktop_entry(app->path, NULL);
}

static void ctrlmenu_home_app_rect(int index, int *x1, int *y1, int *x2, int *y2)
{
    int left   = 24;
    int right  = (int)win_width - 24;
    int top    = (win_height < 700) ? 300 : 312;
    int gap    = (win_height < 700) ? 10 : 16;
    int height = (win_height < 700) ? 72 : 82;
    int cols   = (win_width >= 1120) ? 3 : 2;
    int width  = (right - left - gap * (cols - 1)) / cols;

    *x1 = left + (index % cols) * (width + gap);
    *y1 = top + (index / cols) * (height + gap);
    *x2 = *x1 + width;
    *y2 = *y1 + height;
}

static bool ctrlmenu_app_visible_in_showcase(const CtrlmenuAppEntry *app)
{
    UINT32 category = g_ctrlmenu_categories[g_app_showcase_category].category;
    return category == 0 || (app->categories & category) != 0;
}

static void ctrlmenu_showcase_app_rect(int visible_index, int *x1, int *y1, int *x2, int *y2)
{
    int left   = 224;
    int right  = (int)win_width - 24;
    int top    = 202;
    int gap    = (win_height < 700) ? 8 : 14;
    int height = (win_height < 700) ? 62 : 86;
    int cols   = (right - left >= 900) ? 3 : 2;
    int width  = (right - left - gap * (cols - 1)) / cols;

    *x1 = left + (visible_index % cols) * (width + gap);
    *y1 = top + (visible_index / cols) * (height + gap);
    *x2 = *x1 + width;
    *y2 = *y1 + height;
}

void draw_background() { ctrlmenu_invalidate(CM_FULL); }

void draw_background_body() { ctrlmenu_invalidate(CM_BODY); }

void draw_background_time() { ctrlmenu_invalidate(CM_CLOCK); }

static void paint_header()
{
    xtext_draw_ui_rect(drawing_surface, 30, 0, 226, 116, (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.control_center"),
                       40, 0xffffffff, XTEXT_ALIGN_LEFT, 16);
    xapi_DrawRect(drawing_surface, 0, 116, win_width - 1, 120, 0x00a2e8ff, true);
    if (cindex == 1) xapi_DrawRect(drawing_surface, 280, 60, 386, 120, 0x00a2e8ff, true);
    else if (cindex == 2) xapi_DrawRect(drawing_surface, 386, 60, 544, 120, 0x00a2e8ff, true);
    else xapi_DrawRect(drawing_surface, 544, 60, 670, 120, 0x00a2e8ff, true);
    xapi_DrawTextInRect(drawing_surface, 280, 60, 106, 56, (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.home"), 16, 0xffffffff);
    xapi_DrawTextInRect(drawing_surface, 386, 60, 158, 56, (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.apps"), 16, 0xffffffff);
    xapi_DrawTextInRect(drawing_surface, 544, 60, 126, 56, (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.panel"), 16, 0xffffffff);
}

static XTextRect ctrlmenu_clock_rect()
{
    return {690, 0, (int)win_width - 714, 116};
}

static XTextRect ctrlmenu_back_rect()
{
    return {8, (int)win_height - 38, (int)win_width - 16, 30};
}

static void paint_clock()
{
    char time_str_buffer[64];
    memset(time_str_buffer, 0, 64);

    TimeType tm;
    xapi_GetTimeX(&tm);

    int wday_index = tm.tm_wday > 0 ? tm.tm_wday - 1 : 0;
    if (wday_index < 0 || wday_index > 6) wday_index = 0;
    snprintf(time_str_buffer, sizeof(time_str_buffer), xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.clock.format"),
             (int)tm.tm_year, (int)tm.tm_mon, (int)tm.tm_mday,
             xj380_tr_key_lang(g_ctrlmenu_language, wday_keys[wday_index]), tm.tm_hour, tm.tm_min);
    XTextRect rectangle = ctrlmenu_clock_rect();
    if (rectangle.width < 200)
        snprintf(time_str_buffer, sizeof(time_str_buffer), "%02u:%02u", tm.tm_hour, tm.tm_min);
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), rectangle.x, rectangle.y, rectangle.width, rectangle.height,
                       time_str_buffer, 16, 0xffffffff, XTEXT_ALIGN_RIGHT, 10);

}

void draw_mainpage()
{
    UserInfo user_info;
    memset(&user_info, 0, sizeof(user_info));
    xapi_GetCurrentUser(&user_info);

    char system_version[64];
    char memory_size[64];
    char resolution[64];
    char datetime[64];
    memset(system_version, 0, sizeof(system_version));
    xapi_GetSystemVersion(system_version);
    uint64_t memory_kib = xapi_GetMemorySize();
    ctrlmenu_format_memory(memory_size, sizeof(memory_size), memory_kib, memory_kib < 1024 * 1024);
    ctrlmenu_format_resolution(resolution, sizeof(resolution));
    ctrlmenu_format_datetime(datetime, sizeof(datetime));

    int user_x1 = 24;
    int user_y1 = 140;
    int user_x2 = 344;
    int user_y2 = 260;
    ctrlmenu_draw_card(user_x1, user_y1, user_x2, user_y2, CTRLMENU_PANEL);
    ctrlmenu_draw_app_icon(user_x1 + 18, user_y1 + (user_y2 - user_y1 - 40) / 2, (char *)"user");
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), user_x1 + 76, user_y1 + 30, user_x2 - user_x1 - 92, 24,
                       (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.current_account"), 11, CTRLMENU_TEXT_DIM);
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), user_x1 + 76, user_y1 + 54, user_x2 - user_x1 - 92, 36,
                       user_info.name, 18, CTRLMENU_WHITE, XTEXT_ALIGN_LEFT, 12);

    int system_x1 = 368;
    int system_y1 = 140;
    int system_x2 = (int)win_width - 24;
    int system_y2 = 260;
    ctrlmenu_draw_card(system_x1, system_y1, system_x2, system_y2, CTRLMENU_PANEL);
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), system_x1 + 18, system_y1 + 12, system_x2 - system_x1 - 36, 32,
                       (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.xj380_operating_system"), 18, CTRLMENU_WHITE);
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), system_x1 + 18, system_y1 + 44, system_x2 - system_x1 - 36, 32,
                       OS_VERSION, 11, CTRLMENU_TEXT_DIM);
    int status_width = (system_x2 - system_x1 - 36) / 2;
    ctrlmenu_draw_status_row(system_x1 + 18, system_y1 + 76, status_width, 32,
                             (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.system_version"), system_version);
    ctrlmenu_draw_status_row((system_x1 + system_x2) / 2, system_y1 + 76, status_width, 32,
                             (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.kernel_version"), (char *)KN_VERSION);

    xtext_draw_ui_rect(ctrlmenu_draw_handle(), 24, 272, (int)win_width - 48, 32,
                       (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.quick_access"), 16, CTRLMENU_WHITE);
    int home_apps[] = {0, 1, 2, 3, 4, 5};
    for (int i = 0; i < (int)(sizeof(home_apps) / sizeof(home_apps[0])); i++)
    {
        int x1, y1, x2, y2;
        ctrlmenu_home_app_rect(i, &x1, &y1, &x2, &y2);
        if (y2 < (int)win_height - 44) ctrlmenu_draw_app_card(&g_ctrlmenu_apps[home_apps[i]], x1, y1, x2, y2);
    }

    int info_y = (win_width >= 1120) ? 508 : 606;
    int info_x1 = 24;
    int info_x2 = (int)win_width - 24;
    if (info_y + 86 < (int)win_height - 50)
    {
        ctrlmenu_draw_card(info_x1, info_y, info_x2, info_y + 86, CTRLMENU_PANEL);
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), info_x1 + 16, info_y + 6, info_x2 - info_x1 - 32, 32,
                           (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.system_status"), 16, CTRLMENU_WHITE);
        int slot_width = (info_x2 - info_x1 - 32) / 3;
        ctrlmenu_draw_status_row(info_x1 + 16, info_y + 44, slot_width, 30,
                                 (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.memory"), memory_size);
        ctrlmenu_draw_status_row(info_x1 + 16 + slot_width, info_y + 44, slot_width, 30,
                                 (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.resolution"), resolution);
        ctrlmenu_draw_status_row(info_x1 + 16 + slot_width * 2, info_y + 44, slot_width, 30,
                                 (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.current_time"), datetime);
    }

    XTextRect back = ctrlmenu_back_rect();
    xapi_DrawRect(ctrlmenu_draw_handle(), back.x, back.y, back.x + back.width - 1,
                   back.y + back.height - 1, 0x00a2e8ff, true);
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), back.x + 8, back.y, back.width - 16, back.height,
                       (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.back_to_desktop"), 16, 0xffffffff);
}

void draw_app_showcase()
{
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), 24, 132, 164, 44,
                       (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.app_showcase"), 24, CTRLMENU_WHITE, XTEXT_ALIGN_LEFT, 16);
    xtext_draw_ui_wrapped_rect(ctrlmenu_draw_handle(), 24, 176, 164, 44,
                               (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.choose_a_category_or_launch_an_app_directly"),
                               11, CTRLMENU_TEXT_DIM, 9);

    int category_x1 = 24;
    int category_x2 = 188;
    int category_y  = 220;
    for (int i = 0; i < ctrlmenu_category_count(); i++)
    {
        int y1 = category_y + i * 42;
        int y2 = y1 + 30;
        UINT32 color = (i == g_app_showcase_category) ? CTRLMENU_CARD_ACTIVE : CTRLMENU_CARD;
        xapi_DrawRect(ctrlmenu_draw_handle(), category_x1, y1, category_x2, y2, color, true);
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), category_x1 + 14, y1, category_x2 - category_x1 - 28, y2 - y1,
                           ctrlmenu_category_title(&g_ctrlmenu_categories[i]), 11,
                      CTRLMENU_WHITE);
    }

    int panel_x1 = 208;
    int panel_y1 = 136;
    int panel_x2 = (int)win_width - 24;
    int panel_y2 = (int)win_height - 24;
    ctrlmenu_draw_card(panel_x1, panel_y1, panel_x2, panel_y2, CTRLMENU_PANEL);
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), panel_x1 + 16, panel_y1 + 8, panel_x2 - panel_x1 - 32, 36,
                  ctrlmenu_category_title(&g_ctrlmenu_categories[g_app_showcase_category]), 18, CTRLMENU_WHITE);
    xtext_draw_ui_rect(ctrlmenu_draw_handle(), panel_x1 + 16, panel_y1 + 44, panel_x2 - panel_x1 - 32, 28,
                  (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.click_a_card_to_launch_an_app_control_panel_opens_here"),
                  11, CTRLMENU_TEXT_DIM);

    int visible_index = 0;
    for (int i = 0; i < ctrlmenu_app_count(); i++)
    {
        if (!ctrlmenu_app_visible_in_showcase(&g_ctrlmenu_apps[i])) continue;

        int x1, y1, x2, y2;
        ctrlmenu_showcase_app_rect(visible_index, &x1, &y1, &x2, &y2);
        if (y2 < (int)win_height - 30)
        {
            ctrlmenu_draw_app_card(&g_ctrlmenu_apps[i], x1, y1, x2, y2);
        }
        visible_index++;
    }
}

bool ctrlmenu_handle_mainpage_click(int x, int y)
{
    XTextRect back = ctrlmenu_back_rect();
    if (x >= back.x && y >= back.y && x < back.x + back.width && y < back.y + back.height)
    {
        exit_cm = true;
        xapi_CloseWindow(handle);
        return true;
    }

    int home_apps[] = {0, 1, 2, 3, 4, 5};
    for (int i = 0; i < (int)(sizeof(home_apps) / sizeof(home_apps[0])); i++)
    {
        int x1, y1, x2, y2;
        ctrlmenu_home_app_rect(i, &x1, &y1, &x2, &y2);
        if (y2 < (int)win_height - 44 && ctrlmenu_point_in_rect(x, y, x1, y1, x2, y2))
        {
            ctrlmenu_launch_app(&g_ctrlmenu_apps[home_apps[i]]);
            return true;
        }
    }

    return false;
}

bool ctrlmenu_handle_app_showcase_click(int x, int y)
{
    int category_x1 = 24;
    int category_x2 = 188;
    int category_y  = 220;
    for (int i = 0; i < ctrlmenu_category_count(); i++)
    {
        int y1 = category_y + i * 42;
        int y2 = y1 + 30;
        if (ctrlmenu_point_in_rect(x, y, category_x1, y1, category_x2, y2))
        {
            g_app_showcase_category = i;
            draw_background_body();
            return true;
        }
    }

    int visible_index = 0;
    for (int i = 0; i < ctrlmenu_app_count(); i++)
    {
        if (!ctrlmenu_app_visible_in_showcase(&g_ctrlmenu_apps[i])) continue;

        int x1, y1, x2, y2;
        ctrlmenu_showcase_app_rect(visible_index, &x1, &y1, &x2, &y2);
        if (y2 < (int)win_height - 30 && ctrlmenu_point_in_rect(x, y, x1, y1, x2, y2))
        {
            ctrlmenu_launch_app(&g_ctrlmenu_apps[i]);
            return true;
        }
        visible_index++;
    }

    return false;
}

int setting_cindex = 1;

enum CtrlmenuInputTarget
{
    CM_INPUT_NONE,
    CM_INPUT_DEFAULT_APP,
    CM_INPUT_BACKGROUND,
    CM_INPUT_CTRL_BACKGROUND,
};

static char                charbox_buffer[256];
static UINT64              charbox_input_id       = 0;
static CtrlmenuInputTarget charbox_target         = CM_INPUT_NONE;
static int                 charbox_default_app_id = -1;

static bool save_default_app_path(int id, const char *path)
{
    if (id < 0 || id >= 1024 || path == NULL) return false;

    UserInfo user;
    xapi_GetCurrentUser(&user);
    char runfile_path[256];
    snprintf(runfile_path, sizeof(runfile_path), "/users/%s/runfile.dat", user.name);
    XFILE *file = xapi_OpenFile(runfile_path);
    if (file == NULL || file->buffer == NULL || file->length < sizeof(RunfileSettings_Format))
    {
        if (file != NULL) xapi_CloseFile(file);
        return false;
    }

    RunfileSettings_Format *settings = (RunfileSettings_Format *)file->buffer;
    strncpy(settings->items[id].runpath, path, sizeof(settings->items[id].runpath) - 1);
    settings->items[id].runpath[sizeof(settings->items[id].runpath) - 1] = '\0';
    xapi_CloseFile(file);
    return true;
}

static bool create_input_box(const char *initial_value, CtrlmenuInputTarget target,
                             int default_app_id)
{
    if (dont_refresh || target == CM_INPUT_NONE) return false;

    memset(charbox_buffer, 0, sizeof(charbox_buffer));
    if (initial_value != NULL)
    {
        strncpy(charbox_buffer, initial_value, sizeof(charbox_buffer) - 1);
    }

    dont_refresh = true;
    charbox_target = target;
    charbox_default_app_id = default_app_id;
    draw_background_body();
    return true;
}

void delete_input_box(bool save)
{
    if (!dont_refresh) return;

    if (save) xapi_GetTextInputBox(charbox_input_id, charbox_buffer);
    charbox_input_id = 0;

    CtrlmenuInputTarget target         = charbox_target;
    int                 default_app_id = charbox_default_app_id;
    charbox_target                     = CM_INPUT_NONE;
    charbox_default_app_id = -1;

    if (save)
    {
        if (target == CM_INPUT_DEFAULT_APP) save_default_app_path(default_app_id, charbox_buffer);
        else if (target == CM_INPUT_BACKGROUND) set_background_file_path(charbox_buffer);
        else if (target == CM_INPUT_CTRL_BACKGROUND) set_ctrlmenu_background_file_path(charbox_buffer);
    }

    dont_refresh = false;
    draw_background_body();
}

enum CmJsonSettingType
{
    CM_JSON_STRING,
    CM_JSON_NUMBER,
    CM_JSON_BOOL,
};

struct CmJsonSetting
{
    char               key[64];
    CmJsonSettingType  type;
    char               string_value[512];
    double             number_value;
    bool               bool_value;
};

static const char *CM_SETTINGS_JSON_SUFFIX = "/settings.json";
static const char *CM_LEGACY_SETTINGS_SUFFIX = "/settings.dat";
static const int   CM_MAX_JSON_SETTINGS = 128;
static CmJsonSetting g_json_settings[CM_MAX_JSON_SETTINGS];
static int            g_json_setting_count = 0;
static bool           g_json_settings_loaded = false;

static void make_settings_path(char *path, size_t path_size)
{
    if (path == NULL || path_size == 0) return;

    UserInfo usif;
    memset(&usif, 0, sizeof(usif));
    xapi_GetCurrentUser(&usif);

    memset(path, 0, path_size);
    snprintf(path, path_size, "/users/%s%s", usif.name, CM_SETTINGS_JSON_SUFFIX);
}

static int cm_json_find_setting(const char *name)
{
    if (name == NULL) return -1;
    for (int i = 0; i < g_json_setting_count; i++)
    {
        if (strcmp(g_json_settings[i].key, name) == 0) return i;
    }
    return -1;
}

static void cm_json_set_default(CmJsonSetting *setting, const char *name)
{
    if (setting == NULL || name == NULL) return;
    memset(setting, 0, sizeof(*setting));
    strncpy(setting->key, name, sizeof(setting->key) - 1);
    if (strcmp(name, "background") == 0)
    {
        setting->type = CM_JSON_STRING;
        strcpy(setting->string_value, "/system/resources/image/background2.png");
    }
    else if (strcmp(name, "ctrlmenu_background") == 0)
    {
        setting->type = CM_JSON_STRING;
        strcpy(setting->string_value, "/system/resources/image/background3.png");
    }
    else if (strcmp(name, "timezone") == 0)
    {
        setting->type = CM_JSON_NUMBER;
        setting->number_value = 8;
    }
    else if (strcmp(name, "language") == 0)
    {
        setting->type = CM_JSON_NUMBER;
        setting->number_value = XJ380_LANGUAGE_ZH_CN;
    }
    else if (strcmp(name, "show_hardware_usage") == 0)
    {
        setting->type = CM_JSON_BOOL;
        setting->bool_value = true;
    }
    else if (strcmp(name, "keyboard_layout") == 0)
    {
        setting->type = CM_JSON_NUMBER;
        setting->number_value = 0;
    }
    else if (strcmp(name, "keyboard_repeat_rate") == 0)
    {
        setting->type = CM_JSON_NUMBER;
        setting->number_value = 40;
    }
    else if (strcmp(name, "keyboard_repeat_delay") == 0)
    {
        setting->type = CM_JSON_NUMBER;
        setting->number_value = 500;
    }
    else if (strcmp(name, "keyboard_long_press") == 0)
    {
        setting->type = CM_JSON_NUMBER;
        setting->number_value = 500;
    }
    else if (strcmp(name, "mouse_pointer_speed") == 0)
    {
        setting->type = CM_JSON_NUMBER;
        setting->number_value = 100;
    }
    else if (strcmp(name, "linux_env_sync_interval_seconds") == 0)
    {
        setting->type = CM_JSON_NUMBER;
        setting->number_value = 120;
    }
    else if (strcmp(name, "mouse_double_click") == 0)
    {
        setting->type = CM_JSON_NUMBER;
        setting->number_value = XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS;
    }
    else
    {
        setting->type = CM_JSON_BOOL;
        setting->bool_value = false;
    }
}

static int cm_json_add_setting(const char *name)
{
    if (name == NULL || *name == '\0' || g_json_setting_count >= CM_MAX_JSON_SETTINGS) return -1;
    int index = g_json_setting_count++;
    cm_json_set_default(&g_json_settings[index], name);
    return index;
}

static bool cm_json_save();

static char *cm_read_file(const char *path, size_t *length_out)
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

static bool cm_json_load()
{
    if (g_json_settings_loaded) return true;
    g_json_settings_loaded = true;
    g_json_setting_count = 0;

    char path[256];
    make_settings_path(path, sizeof(path));
    size_t text_length = 0;
    char *text = cm_read_file(path, &text_length);
    if (!text && errno != ENOENT)
    {
        // Never turn an unread settings file into writable defaults. A later
        // grant must reload it before changing any key.
        g_json_settings_loaded = false;
        return false;
    }

    if (text != NULL)
    {
        XJsonDocument document;
        memset(&document, 0, sizeof(document));
        if (xapi_parseJson(text, &document) == XAPI_JSON_PARSE_OK && document.root != NULL &&
            document.root->type == XAPI_JSON_VALUE_OBJECT)
        {
            for (XJsonObjectEntry *entry = document.root->as.objectValue; entry != NULL; entry = entry->next)
            {
                if (entry->key == NULL || entry->value == NULL || cm_json_find_setting(entry->key) >= 0) continue;
                int index = cm_json_add_setting(entry->key);
                if (index < 0) break;
                CmJsonSetting *setting = &g_json_settings[index];
                XJsonValue *value = entry->value;
                if (value->type == XAPI_JSON_VALUE_STRING && value->as.stringValue != NULL)
                {
                    setting->type = CM_JSON_STRING;
                    strncpy(setting->string_value, value->as.stringValue, sizeof(setting->string_value) - 1);
                }
                else if (value->type == XAPI_JSON_VALUE_NUMBER)
                {
                    setting->type = CM_JSON_NUMBER;
                    setting->number_value = value->as.numberValue;
                }
                else if (value->type == XAPI_JSON_VALUE_BOOL)
                {
                    setting->type = CM_JSON_BOOL;
                    setting->bool_value = value->as.boolValue != 0;
                }
            }
        }
        xapi_freeJsonDocument(&document);
        free(text);
    }

    // Read an already-authorized legacy fallback without starting a new grant
    // request. Login owns persistent migration; displaying settings is read-only.
    // JSON values always win over legacy keys.
    char legacy_path[256];
    UserInfo user;
    memset(&user, 0, sizeof(user));
    xapi_GetCurrentUser(&user);
    memset(legacy_path, 0, sizeof(legacy_path));
    snprintf(legacy_path, sizeof(legacy_path), "/users/%s%s", user.name, CM_LEGACY_SETTINGS_SUFFIX);
    char legacy_background_value[256];
    memset(legacy_background_value, 0, sizeof(legacy_background_value));
    size_t legacy_length = 0;
    char *legacy_buffer = xapi_QueryFileAccess(legacy_path, XFA_READ) == 0 ?
                          cm_read_file(legacy_path, &legacy_length) : NULL;
    if (legacy_buffer != NULL)
    {
        if (legacy_length >= sizeof(SettingsDataFileFormat))
        {
            SettingsDataFileFormat *old = (SettingsDataFileFormat *)legacy_buffer;
            memcpy(legacy_background_value, old->BackgroundFilePath, sizeof(old->BackgroundFilePath));
            legacy_background_value[sizeof(legacy_background_value) - 1] = '\0';
            int index = cm_json_find_setting("background");
            if (index < 0)
            {
                index = cm_json_add_setting("background");
                if (index >= 0)
                {
                    g_json_settings[index].type = CM_JSON_STRING;
                    memset(g_json_settings[index].string_value, 0,
                           sizeof(g_json_settings[index].string_value));
                    strncpy(g_json_settings[index].string_value, legacy_background_value,
                            sizeof(g_json_settings[index].string_value) - 1);
                }
            }

            index = cm_json_find_setting("timezone");
            if (index < 0)
            {
                index = cm_json_add_setting("timezone");
                if (index >= 0)
                {
                    g_json_settings[index].type = CM_JSON_NUMBER;
                    g_json_settings[index].number_value = old->ClockHourOffset;
                }
            }

            index = cm_json_find_setting("language");
            if (index < 0)
            {
                index = cm_json_add_setting("language");
                if (index >= 0)
                {
                    g_json_settings[index].type = CM_JSON_NUMBER;
                    g_json_settings[index].number_value = xj380_normalize_language(old->Language);
                }
            }
        }
        free(legacy_buffer);
    }

    return true;
}

static void cm_json_escape_string(const char *value, char *buffer, size_t size)
{
    size_t position = 0;
    if (size == 0) return;
    buffer[0] = '\0';
    for (const char *p = value != NULL ? value : ""; *p != '\0' && position + 1 < size; p++)
    {
        const char *escaped = NULL;
        char one[2] = {*p, '\0'};
        switch (*p)
        {
        case '\\': escaped = "\\\\"; break;
        case '"': escaped = "\\\""; break;
        case '\n': escaped = "\\n"; break;
        case '\r': escaped = "\\r"; break;
        case '\t': escaped = "\\t"; break;
        default: escaped = one; break;
        }
        size_t length = strlen(escaped);
        if (position + length >= size) break;
        memcpy(buffer + position, escaped, length);
        position += length;
        buffer[position] = '\0';
    }
}

static bool cm_json_append(char *buffer, size_t capacity, size_t *position, const char *value)
{
    if (buffer == NULL || position == NULL || value == NULL || *position >= capacity) return false;
    size_t length = strlen(value);
    if (length >= capacity - *position) return false;
    memcpy(buffer + *position, value, length);
    *position += length;
    buffer[*position] = '\0';
    return true;
}

static bool cm_json_save()
{
    char path[256];
    make_settings_path(path, sizeof(path));

    size_t capacity = 2;
    for (int i = 0; i < g_json_setting_count; i++)
    {
        size_t key_length = strlen(g_json_settings[i].key);
        size_t value_length = g_json_settings[i].type == CM_JSON_STRING ? strlen(g_json_settings[i].string_value) : 32;
        capacity += key_length * 2 + value_length * 2 + 16;
    }
    char *text = (char *)malloc(capacity);
    if (text == NULL) return false;

    size_t position = 0;
    text[0] = '\0';
    if (!cm_json_append(text, capacity, &position, "{"))
    {
        free(text);
        return false;
    }
    for (int i = 0; i < g_json_setting_count; i++)
    {
        CmJsonSetting *setting = &g_json_settings[i];
        char escaped[1024];
        if (i != 0 && !cm_json_append(text, capacity, &position, ","))
        {
            free(text);
            return false;
        }
        cm_json_escape_string(setting->key, escaped, sizeof(escaped));
        if (!cm_json_append(text, capacity, &position, "\"") ||
            !cm_json_append(text, capacity, &position, escaped) ||
            !cm_json_append(text, capacity, &position, "\":"))
        {
            free(text);
            return false;
        }
        if (setting->type == CM_JSON_STRING)
        {
            cm_json_escape_string(setting->string_value, escaped, sizeof(escaped));
            if (!cm_json_append(text, capacity, &position, "\"") ||
                !cm_json_append(text, capacity, &position, escaped) ||
                !cm_json_append(text, capacity, &position, "\""))
            {
                free(text);
                return false;
            }
        }
        else if (setting->type == CM_JSON_NUMBER)
        {
            char number[32];
            int_to_string((int)setting->number_value, number, sizeof(number));
            if (!cm_json_append(text, capacity, &position, number))
            {
                free(text);
                return false;
            }
        }
        else
        {
            if (!cm_json_append(text, capacity, &position, setting->bool_value ? "true" : "false"))
            {
                free(text);
                return false;
            }
        }
    }
    if (!cm_json_append(text, capacity, &position, "}"))
    {
        free(text);
        return false;
    }

    if (xj380_ensure_file_access(path, XFA_WRITE | XFA_CREATE) < 0)
    {
        free(text);
        return false;
    }
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0)
    {
        free(text);
        return false;
    }

    size_t written_total = 0;
    while (written_total < position)
    {
        ssize_t written = write(fd, text + written_total, position - written_total);
        if (written <= 0)
        {
            close(fd);
            free(text);
            return false;
        }
        written_total += (size_t)written;
    }
    bool success = fsync(fd) == 0;
    if (close(fd) != 0) success = false;
    free(text);
    return success;
}

static bool cm_prepare_settings_write()
{
    char path[256];
    make_settings_path(path, sizeof(path));
    if (xj380_ensure_file_access(path, XFA_READ | XFA_WRITE | XFA_CREATE) < 0)
    {
        xapi_SendAppMessage((char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.settings"), (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.settings_access_denied_changes_were_not_saved"));
        return false;
    }
    return cm_json_load();
}

static void cm_settings_save_failed()
{
    xapi_SendAppMessage((char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.settings"), (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.save_failed_the_previous_value_was_kept"));
}

static int cm_json_ensure_setting(const char *name)
{
    if (!cm_json_load()) return -1;
    int index = cm_json_find_setting(name);
    if (index >= 0) return index;
    // Defaults stay in memory until an explicit, CS-authorized edit saves them.
    return cm_json_add_setting(name);
}

bool read_settings_dynamic_value(const char *name, char *buffer, size_t size)
{
    if (name == NULL || buffer == NULL || size == 0) return false;
    buffer[0] = '\0';
    int index = cm_json_ensure_setting(name);
    if (index < 0) return false;
    CmJsonSetting *setting = &g_json_settings[index];
    if (setting->type == CM_JSON_STRING) strncpy(buffer, setting->string_value, size - 1);
    else if (setting->type == CM_JSON_NUMBER) int_to_string((int)setting->number_value, buffer, (int)size);
    else strcpy(buffer, setting->bool_value ? "1" : "0");
    buffer[size - 1] = '\0';
    return true;
}

bool read_settings_bool(const char *name, bool default_value)
{
    char value[64];
    if (!read_settings_dynamic_value(name, value, sizeof(value))) return default_value;
    return strcmp(value, "1") == 0 || strcmp(value, "true") == 0 || strcmp(value, "on") == 0;
}

int read_settings_dock_alpha(const char *name)
{
    int index = cm_json_load() ? cm_json_find_setting(name) : -1;
    if (index < 0 || g_json_settings[index].type != CM_JSON_NUMBER) return XJ380_DOCK_ALPHA_DEFAULT;
    return xj380_dock_alpha_from_number(g_json_settings[index].number_value);
}

bool change_settings_bool(const char *name, bool value)
{
    if (!cm_prepare_settings_write()) return false;
    int index = cm_json_ensure_setting(name);
    if (index < 0) return false;
    CmJsonSetting previous = g_json_settings[index];
    g_json_settings[index].type = CM_JSON_BOOL;
    g_json_settings[index].bool_value = value;
    if (cm_json_save()) return true;
    g_json_settings[index] = previous;
    cm_settings_save_failed();
    return false;
}

static void cm_json_set_string(const char *name, const char *value)
{
    if (!cm_prepare_settings_write()) return;
    int index = cm_json_ensure_setting(name);
    if (index < 0) return;
    CmJsonSetting previous = g_json_settings[index];
    g_json_settings[index].type = CM_JSON_STRING;
    memset(g_json_settings[index].string_value, 0, sizeof(g_json_settings[index].string_value));
    strncpy(g_json_settings[index].string_value, value != NULL ? value : "",
            sizeof(g_json_settings[index].string_value) - 1);
    if (!cm_json_save()) { g_json_settings[index] = previous; cm_settings_save_failed(); }
}

static double cm_json_get_number(const char *name, double default_value)
{
    int index = cm_json_ensure_setting(name);
    if (index < 0) return default_value;
    CmJsonSetting *setting = &g_json_settings[index];
    if (setting->type == CM_JSON_NUMBER) return setting->number_value;
    if (setting->type == CM_JSON_BOOL) return setting->bool_value ? 1 : 0;
    return atoi(setting->string_value);
}

static bool cm_json_set_number(const char *name, double value)
{
    if (!cm_prepare_settings_write()) return false;
    int index = cm_json_ensure_setting(name);
    if (index < 0) return false;
    CmJsonSetting previous = g_json_settings[index];
    g_json_settings[index].type = CM_JSON_NUMBER;
    g_json_settings[index].number_value = value;
    if (cm_json_save()) return true;
    g_json_settings[index] = previous;
    cm_settings_save_failed();
    return false;
}

bool change_settings_number(const char *name, int value)
{
    if (!cm_json_set_number(name, value)) return false;
    // Publish only after a successful authorized write; cancellation and failed
    // saves must leave the trusted display-session preference unchanged.
    if (!strcmp(name, "language")) xapi_FlushTime();
    return true;
}

void change_setting_apps(int id)
{
    if (id < 0 || id >= 1024 || charbox_input_id != 0) return;

    char current_path[256];
    memset(current_path, 0, sizeof(current_path));
    UserInfo user;
    xapi_GetCurrentUser(&user);
    char runfile_path[256];
    snprintf(runfile_path, sizeof(runfile_path), "/users/%s/runfile.dat", user.name);
    XFILE *file = xapi_OpenFile(runfile_path);
    if (file != NULL && file->buffer != NULL && file->length >= sizeof(RunfileSettings_Format))
    {
        RunfileSettings_Format *settings = (RunfileSettings_Format *)file->buffer;
        strncpy(current_path, settings->items[id].runpath, sizeof(current_path) - 1);
    }
    if (file != NULL) xapi_CloseFile(file);

    create_input_box(current_path, CM_INPUT_DEFAULT_APP, id);
}

void change_setting_background()
{
    if (charbox_input_id != 0) return;

    char *background = get_background_file_path();
    create_input_box(background, CM_INPUT_BACKGROUND, -1);
}

void change_setting_ctrlmenu_background()
{
    if (charbox_input_id != 0) return;

    char *background = get_ctrlmenu_background_file_path();
    create_input_box(background, CM_INPUT_CTRL_BACKGROUND, -1);
}

void change_settings_background_path(const char *path)
{
    if (path == NULL) return;
    cm_json_set_string("background", path);
}

void change_settings_ctrlmenu_background_path(const char *path)
{
    if (path == NULL) return;
    cm_json_set_string("ctrlmenu_background", path);
}

int read_settings_time_offset()
{
    return (int)cm_json_get_number("timezone", 8);
}

void change_clock_offset_minutes(int value)
{
    int offset = (int)cm_json_get_number("timezone_minutes", 8 * 60);
    offset += value;
    while (offset < -12 * 60) offset += 24 * 60;
    while (offset >= 14 * 60) offset -= 24 * 60;
    if (!cm_json_set_number("timezone_minutes", offset)) return;
    if (!cm_json_set_number("timezone", offset / 60)) return;
    xapi_FlushTime();
    draw_background_body();
}

void change_clock_hour_offset(int value)
{
    int offset = (int)cm_json_get_number("timezone", 8);
    offset = (offset + value) % 24;
    if (offset < 0) offset += 24;
    if (!cm_json_set_number("timezone", offset)) return;

    xapi_FlushTime();
    draw_background_body();
}

int read_settings_language()
{
    double number = cm_json_get_number("language", XJ380_LANGUAGE_ZH_CN);
    return xj380_language_from_number(&number);
}

void change_settings_language(int language)
{
    int normalized = xj380_normalize_language(language);
    if (!change_settings_number("language", normalized)) return;
    g_ctrlmenu_language = normalized;
    draw_background();
}

char background_file_path[256];

void set_background_file_path(const char *path)
{
    if (path == NULL) return;
    change_settings_background_path(path);
    draw_background_body();
}

void set_ctrlmenu_background_file_path(const char *path)
{
    if (path == NULL) return;
    change_settings_ctrlmenu_background_path(path);
    draw_background_body();
}

char *get_background_file_path()
{
    if (!read_settings_dynamic_value("background", background_file_path, sizeof(background_file_path)))
        strcpy(background_file_path, "/system/resources/image/background2.png");
    return background_file_path;
}

char ctrlmenu_background_file_path[256];

char *get_ctrlmenu_background_file_path()
{
    if (!read_settings_dynamic_value("ctrlmenu_background", ctrlmenu_background_file_path,
                                     sizeof(ctrlmenu_background_file_path)))
        strcpy(ctrlmenu_background_file_path, CTRLMENU_CONFIG_BACKGROUND);
    return ctrlmenu_background_file_path;
}

static void paint_input_dialog()
{
    ctrlmenu_reset_controls(); // Underlying controls must not receive modal input.
    int x = (int)win_width / 2 - 300, y = (int)win_height / 2 - 50;
    xapi_DrawRect(drawing_surface, x, y, x + 600, y + 100, 0x007accff, true);
    xtext_draw_ui_rect(drawing_surface, x + 8, y, 584, 32,
                       (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.enter_a_new_value"), 11, 0xffffffff);
    ctrlmenu_control(XPAINT_BUTTON, 114514, x + 542, y + 68, (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.cancel"));
    ctrlmenu_control(XPAINT_BUTTON, 114515, x + 484, y + 68, (char *)xj380_tr_key_lang(g_ctrlmenu_language, "ctrlmenu.ui.ok"));
    XPaintControl *input = ctrlmenu_control(XPAINT_TEXT_INPUT, 1400000, x + 8, y + 38, charbox_buffer);
    if (input) { input->width = 584; input->flags = XPAINT_CONTROL_FOCUS; }
}

void ctrlmenu_render_pending()
{
    if (!pending_damage) return;
    unsigned damage = pending_damage;
    const bool wifi_modal = cm_wifi_modal_active();
    if (cm_account_modal_active() || (wifi_modal && (damage & CM_CONTENT))) damage |= CM_BODY;
    if (!wifi_modal || (damage & (CM_FULL | CM_BODY | CM_CONTENT))) damage &= ~CM_WIFI_PASSWORD;
    pending_damage = 0;
    // The fixed header has no clock area on narrow displays. Consume that
    // invalidation without repeatedly retrying an empty/out-of-bounds frame.
    XTextRect clock = ctrlmenu_clock_rect();
    if (clock.width <= 0 || clock.height <= 0) damage &= ~CM_CLOCK;
    if (!damage) return;
    INT64 surface = xapi_BeginPaint(handle, win_width, win_height);
    if (surface <= 0) { pending_damage |= damage; return; }
    drawing_surface = (HDLE)surface;
    if (damage & CM_WIFI_PASSWORD)
    {
        int x, y, width, height;
        if (cm_wifi_password_paint(x, y, width, height))
        {
            xapi_RefreshPartWindow(drawing_surface, x, y, x + width, y + height);
            if (xapi_EndPaint(handle, drawing_surface) != 0) pending_damage |= CM_WIFI_PASSWORD;
        }
        else xapi_CancelPaint(handle, drawing_surface);
        drawing_surface = 0;
        pending_damage |= damage & CM_CLOCK;
        return;
    }
    bool content = damage & (CM_FULL | CM_BODY | CM_CONTENT);
    bool full = damage & CM_FULL;
    int x1 = 0, y1 = full ? 0 : 121, x2 = (int)win_width, y2 = (int)win_height;
    if (!content) { x1 = clock.x; y1 = clock.y; x2 = clock.x + clock.width; y2 = clock.y + clock.height; }
    else if (!(damage & (CM_FULL | CM_BODY)) && cindex == 3) x1 = (int)(win_width / 10 * 3) + 16;
    bool okay = restore_background(x1, y1, x2, y2);
    g_ctrlmenu_language = read_settings_language();
    about_memory_show_mb = read_settings_bool("memory_mb", about_memory_show_mb);
    if (full) paint_header();
    if (full || !content) paint_clock();
    if (content)
    {
        ctrlmenu_settings_sync_inputs();
        ctrlmenu_reset_controls();
        if (cindex == 1) draw_mainpage();
        else if (cindex == 2) draw_app_showcase();
        else
        {
            ctrlmenu_settings_prepare_data(!wifi_modal && (damage & (CM_FULL | CM_BODY)));
            draw_setting(x1 == 0);
        }
        if (dont_refresh) paint_input_dialog();
        if (cm_account_modal_active()) cm_account_paint();
        if (wifi_modal) cm_wifi_modal_paint();
        INT64 controls_result = -1;
        if (okay && frame_controls_valid)
            controls_result = xapi_PaintControls(handle, drawing_surface, frame_controls, frame_control_count);
        okay = okay && frame_controls_valid && controls_result == 0;
    }
    xapi_RefreshPartWindow(drawing_surface, x1, y1, x2, y2);
    if (content && (damage & CM_CLOCK) && !full)
    {
        okay = restore_background(clock.x, clock.y, clock.x + clock.width, clock.y + clock.height) && okay;
        paint_clock();
        xapi_RefreshPartWindow(drawing_surface, clock.x, clock.y, clock.x + clock.width, clock.y + clock.height);
    }
    if (!okay) xapi_CancelPaint(handle, drawing_surface);
    else okay = xapi_EndPaint(handle, drawing_surface) == 0;
    drawing_surface = 0;
    if (!okay) pending_damage |= damage;
    else if (content)
    {
        ctrlmenu_settings_controls_committed();
        charbox_input_id = dont_refresh ? ctrlmenu_control_id(1400000) : 0;
        if (wifi_modal) cm_wifi_modal_committed();
    }
}
