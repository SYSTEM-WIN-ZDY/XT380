#include <xtext_layout.h>
#include <xime.h>
#include <x3api.h>
#include <krlibc.h>
#include "cm_proto.h"
#include "../../kernel/build_settings.h"

/* Keep this control path on the private SXAH ABI; it is intentionally not an XAPI entry. */
#define SXAH_SET_MOUSE_WHEEL_REVERSE 128956723895689210ULL
#define SXAH_SET_INPUT_SETTINGS      128956723895689213ULL
static const char *CM_SETTINGS_PATH = "/system/resources/ctrlmenu.settings";
static const int   CM_MAX_PAGES = 16;
static const int   CM_MAX_ITEMS = 256;
static const int   CM_CONTENT_TOP = 132;
static const int   CM_SCROLLBAR_ID = 52000;
/* Keep synthetic control IDs far away from window-manager allocated text-box IDs. */
static const int   CM_ITEM_BUTTON_BASE = 1000000;
static const int   CM_ITEM_SWITCH_BASE = 1100000;
static const int   CM_ITEM_INPUT_BASE = 1500000;
static const int   CM_ITEM_DROPDOWN_BASE = 1600000;
static const int   CM_APP_BUTTON_BASE = 1200000;

enum CmSettingItemType
{
    CM_ITEM_H1,
    CM_ITEM_H2,
    CM_ITEM_H3,
    CM_ITEM_TEXT,
    CM_ITEM_VALUE,
    CM_ITEM_BUTTON,
    CM_ITEM_INPUT,
    CM_ITEM_SWITCH,
    CM_ITEM_DROPDOWN,
    CM_ITEM_DIVIDER,
    CM_ITEM_SPACE,
    CM_ITEM_DYNAMIC,
};

struct CmSettingItem
{
    CmSettingItemType type;
    char             *fields[5];
    int               screen_y;
    int               height;
    UINT64            input_id;
    bool              input_initialized;
    bool              input_reset;
    char              input_buffer[256];
};

struct CmSettingPage
{
    char *id;
    char *title;
    int   first_item;
    int   item_count;
};

static char            *g_config_data = NULL;
static CmSettingPage    g_pages[CM_MAX_PAGES];
static CmSettingItem    g_items[CM_MAX_ITEMS];
static int              g_page_count = 0;
static int              g_item_count = 0;
static int              g_scroll_y = 0;
static int              g_content_height = 0;

static char *cm_trim(char *text)
{
    while (*text == ' ' || *text == '\t') text++;
    size_t length = strlen(text);
    while (length > 0 &&
           (text[length - 1] == ' ' || text[length - 1] == '\t' || text[length - 1] == '\r'))
    {
        text[--length] = '\0';
    }
    return text;
}

static char *cm_text(char *text)
{
    if (text == NULL) return (char *)"";
    if (!strncmp(text, "tr:", 3)) return (char *)xj380_tr_key_lang(read_settings_language(), text + 3);

    char *separator = strchr(text, '^');
    if (separator == NULL) return text;

    static char buffers[4][256];
    static int  buffer_index = 0;
    char       *buffer = buffers[buffer_index++ % 4];
    memset(buffer, 0, 256);

    size_t length = (size_t)(separator - text);
    if (length > 255) length = 255;
    memcpy(buffer, text, length);
    buffer[length] = '\0';
    return xj380_tr_lang(read_settings_language(), buffer, separator + 1);
}

#include "cm_dropdown.h"

static int cm_split_fields(char *line, char **fields, int capacity)
{
    int count = 0;
    while (count < capacity)
    {
        char *separator = strchr(line, '|');
        if (separator != NULL) *separator = '\0';
        fields[count++] = cm_trim(line);
        if (separator == NULL) break;
        line = separator + 1;
    }
    return count;
}

static bool cm_item_type(const char *name, CmSettingItemType *type)
{
    if (strcmp(name, "h1") == 0) *type = CM_ITEM_H1;
    else if (strcmp(name, "h2") == 0) *type = CM_ITEM_H2;
    else if (strcmp(name, "h3") == 0) *type = CM_ITEM_H3;
    else if (strcmp(name, "text") == 0) *type = CM_ITEM_TEXT;
    else if (strcmp(name, "value") == 0) *type = CM_ITEM_VALUE;
    else if (strcmp(name, "button") == 0) *type = CM_ITEM_BUTTON;
    else if (strcmp(name, "input") == 0) *type = CM_ITEM_INPUT;
    else if (strcmp(name, "switch") == 0) *type = CM_ITEM_SWITCH;
    else if (strcmp(name, "dropdown") == 0) *type = CM_ITEM_DROPDOWN;
    else if (strcmp(name, "divider") == 0) *type = CM_ITEM_DIVIDER;
    else if (strcmp(name, "space") == 0) *type = CM_ITEM_SPACE;
    else if (strcmp(name, "dynamic") == 0) *type = CM_ITEM_DYNAMIC;
    else return false;
    return true;
}

static int cm_required_fields(CmSettingItemType type)
{
    if (type == CM_ITEM_DIVIDER) return 0;
    if (type == CM_ITEM_VALUE) return 2;
    if (type == CM_ITEM_BUTTON || type == CM_ITEM_INPUT || type == CM_ITEM_SWITCH || type == CM_ITEM_DROPDOWN) return 4;
    return 1;
}

static void cm_parse_config()
{
    CmSettingPage *page = NULL;
    char          *line = g_config_data;
    while (line != NULL && *line != '\0')
    {
        char *next = strchr(line, '\n');
        if (next != NULL) *next++ = '\0';

        char *trimmed = cm_trim(line);
        if (*trimmed != '\0' && *trimmed != '#')
        {
            char *fields[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
            int   field_count = cm_split_fields(trimmed, fields, 6);
            if (field_count >= 3 && strcmp(fields[0], "page") == 0 && g_page_count < CM_MAX_PAGES)
            {
                page = &g_pages[g_page_count++];
                page->id = fields[1];
                page->title = fields[2];
                page->first_item = g_item_count;
                page->item_count = 0;
            }
            else if (page != NULL && g_item_count < CM_MAX_ITEMS)
            {
                CmSettingItemType type;
                if (cm_item_type(fields[0], &type) && field_count - 1 >= cm_required_fields(type))
                {
                    CmSettingItem *item = &g_items[g_item_count++];
                    memset(item, 0, sizeof(*item));
                    item->type = type;
                    for (int i = 1; i < field_count && i <= 5; i++) item->fields[i - 1] = fields[i];
                    page->item_count++;
                }
            }
        }
        line = next;
    }
}

void ctrlmenu_settings_init()
{
    if (g_config_data != NULL) return;

    XFILE *file = xapi_OpenFile((char *)CM_SETTINGS_PATH);
    if (file == NULL || file->length == 0 || file->length > 65535)
    {
        if (file != NULL) xapi_CloseFile(file);
        return;
    }

    g_config_data = (char *)malloc((size_t)file->length + 1);
    if (g_config_data == NULL)
    {
        xapi_CloseFile(file);
        return;
    }
    memcpy(g_config_data, file->buffer, (size_t)file->length);
    g_config_data[file->length] = '\0';
    xapi_CloseFile(file);
    cm_parse_config();
}

static int cm_content_left()
{
    return (int)(win_width / 10 * 3) + 30;
}

static int cm_content_right()
{
    return (int)win_width - 34;
}

static int cm_content_bottom()
{
    return (int)win_height - 12;
}

static int cm_visible_height()
{
    int height = cm_content_bottom() - CM_CONTENT_TOP;
    return height > 1 ? height : 1;
}

static int cm_max_scroll()
{
    int maximum = g_content_height - cm_visible_height();
    return maximum > 0 ? maximum : 0;
}

static void cm_clamp_scroll()
{
    int maximum = cm_max_scroll();
    if (g_scroll_y < 0) g_scroll_y = 0;
    if (g_scroll_y > maximum) g_scroll_y = maximum;
}

static bool cm_fully_visible(int y, int height)
{
    return y >= CM_CONTENT_TOP && y + height <= cm_content_bottom();
}

void ctrlmenu_settings_sync_inputs()
{
    for (int i = 0; i < g_item_count; ++i)
        if (g_items[i].input_id && !g_items[i].input_reset)
            xapi_GetTextInputBox(g_items[i].input_id, g_items[i].input_buffer);
}

static void cm_clear_controls()
{
    ctrlmenu_settings_sync_inputs();
}

void ctrlmenu_settings_hide_controls() { cm_clear_controls(); }

void ctrlmenu_settings_controls_committed()
{
    for (int i = 0; i < g_item_count; ++i)
    {
        g_items[i].input_id = ctrlmenu_control_id(CM_ITEM_INPUT_BASE + i);
        if (g_items[i].input_id) g_items[i].input_reset = false;
    }
}

static RunfileSettings_Item cached_apps[128];
static int cached_app_count;
static bool cached_apps_available;
static char cached_network[1024];
static bool cached_network_available;
static int cached_data_page = -1;

bool ctrlmenu_settings_network_visible()
{
    return cindex == 3 && setting_cindex >= 1 && setting_cindex <= g_page_count &&
           strcmp(g_pages[setting_cindex - 1].id, "network") == 0;
}

void ctrlmenu_settings_prepare_data(bool reload)
{
    if (!reload && cached_data_page == setting_cindex) return;
    cached_data_page = setting_cindex;
    if (setting_cindex >= 1 && setting_cindex <= g_page_count &&
        !strcmp(g_pages[setting_cindex - 1].id, "user")) cm_account_refresh();
    if (setting_cindex == 4)
    {
        UserInfo user;
        xapi_GetCurrentUser(&user);
        char path[256];
        snprintf(path, sizeof(path), "/users/%s/runfile.dat", user.name);
        XFILE *file = xapi_OpenFile(path);
        cached_app_count = 0;
        cached_apps_available = file && file->buffer && file->length >= sizeof(RunfileSettings_Item);
        if (cached_apps_available)
        {
            UINT64 count = file->length / sizeof(RunfileSettings_Item);
            if (count > 128) count = 128;
            memcpy(cached_apps, file->buffer, count * sizeof(RunfileSettings_Item));
            while ((UINT64)cached_app_count < count && cached_apps[cached_app_count].exname[0])
                ++cached_app_count;
        }
        if (file) xapi_CloseFile(file);
    }
    if (ctrlmenu_settings_network_visible())
    {
        memset(cached_network, 0, sizeof(cached_network));
        int fd = open("/run/NetworkManager/status", O_RDONLY);
        cached_network_available = fd >= 0;
        if (fd >= 0) { read(fd, cached_network, sizeof(cached_network) - 1); close(fd); }
    }
}

#include "cm_appearance.h"

static char *cm_resolve_value(char *value, char *buffer, size_t size)
{
    if (value == NULL) return (char *)"";
    if (value[0] != '@') return value;

    memset(buffer, 0, size);
    if (cm_account_resolve(value, buffer, size)) return buffer;
    if (strcmp(value, "@os_version") == 0) return (char *)OS_VERSION;
    if (strcmp(value, "@kernel_version") == 0) return (char *)KN_VERSION;
    if (strcmp(value, "@system_version") == 0)
    {
        xapi_GetSystemVersion(buffer);
    }
    else if (strcmp(value, "@cpu") == 0)
    {
        xapi_GetCpuModel(buffer);
    }
    else if (strcmp(value, "@cpu_count") == 0)
    {
        XapiSystemStats stats;
        memset(&stats, 0, sizeof(stats));
        xapi_GetSystemStats(&stats);
        snprintf(buffer, size, "%llu", (unsigned long long)stats.cpu_count);
    }
    else if (strcmp(value, "@uptime") == 0)
    {
        XapiSystemStats stats;
        memset(&stats, 0, sizeof(stats));
        xapi_GetSystemStats(&stats);
        unsigned long long seconds = stats.timestamp_ns / 1000000000ULL;
        snprintf(buffer, size, "%llud %02lluh %02llum", seconds / 86400ULL,
                 (seconds / 3600ULL) % 24ULL, (seconds / 60ULL) % 60ULL);
    }
    else if (strcmp(value, "@memory") == 0)
    {
        ctrlmenu_format_memory(buffer, size, xapi_GetMemorySize(), about_memory_show_mb);
    }
    else if (strcmp(value, "@resolution") == 0)
    {
        snprintf(buffer, size, "%llux%llu", (unsigned long long)win_width, (unsigned long long)win_height);
    }
    else if (strcmp(value, "@current_time") == 0)
    {
        TimeType time;
        xapi_GetTimeX(&time);
        snprintf(buffer, size, xj380_tr_key_lang(read_settings_language(), "ctrlmenu.settings.datetime_format"),
                 (int)time.tm_year, (int)time.tm_mon, (int)time.tm_mday, time.tm_hour, time.tm_min);
    }
    else
    {
        const char *name = value + 1;
        if (strncmp(name, "network_", 8) == 0)
        {
            char data[sizeof(cached_network)];
            memcpy(data, cached_network, sizeof(data));
            const char *key = name + 8;
            char *line = data;
            while (line && *line)
            {
                char *next = strchr(line, '\n');
                if (next) *next++ = '\0';
                char *eq = strchr(line, '=');
                if (eq)
                {
                    *eq = '\0';
                    if (strcmp(line, key) == 0) { strncpy(buffer, eq + 1, size - 1); break; }
                }
                line = next;
            }
        }
        else if (strcmp(name, "timezone") == 0)
        {
            char setting_value[64];
            if (read_settings_dynamic_value(name, setting_value, sizeof(setting_value)))
            {
                int offset = atoi(setting_value);
                int minutes = 0;
                char minute_value[64];
                if (read_settings_dynamic_value("timezone_minutes", minute_value, sizeof(minute_value)))
                    offset = atoi(minute_value);
                else offset *= 60;
                int hours = offset / 60; minutes = offset < 0 ? -offset % 60 : offset % 60;
                snprintf(buffer, size, "UTC%+d:%02d", hours, minutes);
            }
        }
        else if (strcmp(name, "language") == 0)
        {
            snprintf(buffer, size, "%s", xj380_language_name(read_settings_language()));
        }
        else if (strcmp(name, "memory_mb") == 0)
        {
            about_memory_show_mb = read_settings_bool(name, about_memory_show_mb);
            strcpy(buffer, about_memory_show_mb ? "1" : "0");
        }
        else if (strcmp(name, "ime_active") == 0)
        {
            XImeState state = {}; state.size = sizeof(state); state.version = XIME_ABI_VERSION;
            XImeList list = {}; list.size = sizeof(list); list.version = XIME_ABI_VERSION;
            if (xapi_ImeGetState(&state) == 0 && xapi_ImeEnum(&list) == 0)
            {
                snprintf(buffer, size, "%s", state.active[0] ? state.active : xj380_tr_key_lang(read_settings_language(), "ctrlmenu.settings.direct_input"));
                for (uint32_t i = 0; i < list.count; ++i)
                    if (!strcmp(list.entries[i].id, state.active)) snprintf(buffer, size, "%s", list.entries[i].name);
            }
        }
        else if (strcmp(name, "keyboard_layout") == 0)
        {
            char layout[32];
            read_settings_dynamic_value(name, layout, sizeof(layout));
            strcpy(buffer, atoi(layout) == 1 ? "Dvorak^Dvorak" : "US^US");
        }
        else if (cm_dock_alpha_setting(name))
        {
            snprintf(buffer, size, "%d", read_settings_dock_alpha(name));
        }
        else
        {
            read_settings_dynamic_value(name, buffer, size);
        }
    }
    return buffer;
}

static bool cm_value_is_true(char *value)
{
    char buffer[256];
    char *resolved = cm_resolve_value(value, buffer, sizeof(buffer));
    return strcmp(resolved, "1") == 0 || strcmp(resolved, "true") == 0 || strcmp(resolved, "on") == 0;
}

static int cm_default_app_count() { return cached_app_count; }

static int cm_network_line_count()
{
    int count = 1;
    for (const char *p = cached_network; *p; ++p) if (*p == '\n') ++count;
    return count;
}

static int cm_dynamic_height(CmSettingItem *item)
{
    if (item->fields[0] == NULL) return 36;
    if (strcmp(item->fields[0], "wifi") == 0) return cm_wifi_height();
    if (strcmp(item->fields[0], "default_apps") == 0) return cm_default_app_count() * 54 + 8;
    if (strcmp(item->fields[0], "network_status") == 0) return cm_network_line_count() * 26 + 8;
    return 36;
}

static int cm_item_height(CmSettingItem *item)
{
    switch (item->type)
    {
    case CM_ITEM_H1: return 54;
    case CM_ITEM_H2: return 46;
    case CM_ITEM_H3: return 36;
    case CM_ITEM_TEXT: return 42;
    case CM_ITEM_VALUE: return 48;
    case CM_ITEM_BUTTON: return 56;
    case CM_ITEM_INPUT: return 62;
    case CM_ITEM_SWITCH: return 62;
    case CM_ITEM_DROPDOWN: return 56;
    case CM_ITEM_DIVIDER: return 22;
    case CM_ITEM_SPACE:
    {
        int height = item->fields[0] == NULL ? 16 : atoi(item->fields[0]);
        return height < 0 ? 0 : height;
    }
    case CM_ITEM_DYNAMIC: return cm_dynamic_height(item);
    }
    return 0;
}

static void cm_draw_card(int y, int height)
{
    xapi_DrawRect(ctrlmenu_draw_handle(), cm_content_left(), y, cm_content_right(), y + height - 6, 0x173c58e8, true);
}

static void cm_draw_default_apps(int y)
{
    if (!cached_apps_available)
    {
        if (cm_fully_visible(y, 30))
            xtext_draw_ui_rect(ctrlmenu_draw_handle(), cm_content_left(), y,
                               cm_content_right() - cm_content_left(), 30,
                               cm_text((char *)"tr:ctrlmenu.settings.default_app_configuration_is_unavailable"),
                               11, 0xffffffff, XTEXT_ALIGN_LEFT, 9);
        return;
    }
    for (int i = 0; i < cached_app_count; ++i)
    {
        int row_y = y + (int)i * 54;
        if (!cm_fully_visible(row_y, 50)) continue;
        cm_draw_card(row_y, 54);
        char extension[16] = ".";
        memcpy(extension + 1, cached_apps[i].exname, sizeof(cached_apps[i].exname));
        extension[sizeof(cached_apps[i].exname) + 1] = '\0';
        char describe[sizeof(cached_apps[i].describe)];
        char runpath[sizeof(cached_apps[i].runpath)];
        memcpy(describe, cached_apps[i].describe, sizeof(describe));
        memcpy(runpath, cached_apps[i].runpath, sizeof(runpath));
        describe[sizeof(describe) - 1] = '\0';
        runpath[sizeof(runpath) - 1] = '\0';
        int left = cm_content_left() + 14;
        int right = cm_content_right() - 96;
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left, row_y, 84, 24, extension, 11, 0xffffffff);
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left + 98, row_y, right - left - 98, 24,
                           describe, 11, 0xc8f7ffff, XTEXT_ALIGN_LEFT, 9);
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left, row_y + 24, right - left, 24,
                           runpath, 9, 0xb8d8e8ff);
        UINT64 id = CM_APP_BUTTON_BASE + i;
        ctrlmenu_control(XPAINT_BUTTON, id, cm_content_right() - 82, row_y + 12, cm_text((char *)"tr:ctrlmenu.settings.change"));
    }
}

static void cm_draw_network_status(int y)
{
    char buffer[1024];
    memset(buffer, 0, sizeof(buffer));
    memcpy(buffer, cached_network, sizeof(buffer));
    if (!cached_network_available)
    {
        if (cm_fully_visible(y, 30))
            xtext_draw_ui_rect(ctrlmenu_draw_handle(), cm_content_left(), y,
                               cm_content_right() - cm_content_left(), 30,
                               cm_text((char *)"tr:ctrlmenu.settings.network_runtime_status_is_unavailable"),
                               11, 0xffffffff, XTEXT_ALIGN_LEFT, 9);
        return;
    }
    int got = (int)strlen(buffer);
    if (got <= 0)
    {
        if (cm_fully_visible(y, 30))
            xtext_draw_ui_rect(ctrlmenu_draw_handle(), cm_content_left(), y,
                               cm_content_right() - cm_content_left(), 30,
                               cm_text((char *)"tr:ctrlmenu.settings.status_file_is_empty"), 11, 0xffffffff);
        return;
    }

    char *line = buffer;
    int   line_index = 0;
    while (line != NULL && *line != '\0')
    {
        char *next = strchr(line, '\n');
        if (next != NULL) *next++ = '\0';
        char *text = cm_trim(line);
        int   row_y = y + line_index * 26;
        if (*text != '\0' && cm_fully_visible(row_y, 24))
        {
            UINT32 color = text[0] == '[' ? 0x00a2e8ff : 0xffffffff;
            xtext_draw_ui_rect(ctrlmenu_draw_handle(), cm_content_left() + 10, row_y,
                               cm_content_right() - cm_content_left() - 20, 24, text, 11, color);
        }
        line_index++;
        line = next;
    }
}

static void cm_draw_dynamic(CmSettingItem *item, int y)
{
    if (item->fields[0] == NULL) return;
    if (strcmp(item->fields[0], "wifi") == 0)
        cm_wifi_draw(y, cm_content_left(), cm_content_right(), CM_CONTENT_TOP, cm_content_bottom());
    else if (strcmp(item->fields[0], "default_apps") == 0) cm_draw_default_apps(y);
    else if (strcmp(item->fields[0], "network_status") == 0) cm_draw_network_status(y);
}

static void cm_draw_button_control(UINT64 id, int x, int y, char *label)
{
    ctrlmenu_control(XPAINT_BUTTON, id, x, y, label);
}

static int cm_button_width(const char *label)
{
    // Native paint buttons use UI size 10 and add 22 pixels of padding.
    return xtext_metrics(XTEXT_FONT_UI, 10, label).advance_x + 22;
}

// Every input in a page shares a label column. Translated labels determine
// its width, so a long English label cannot run underneath the native field.
static int cm_input_column_left()
{
    int width = 152;
    if (setting_cindex > 0 && setting_cindex <= g_page_count)
    {
        CmSettingPage *page = &g_pages[setting_cindex - 1];
        for (int offset = 0; offset < page->item_count; ++offset)
        {
            CmSettingItem *item = &g_items[page->first_item + offset];
            if (item->type != CM_ITEM_INPUT && item->type != CM_ITEM_DROPDOWN) continue;
            XTextMetrics metrics = xtext_metrics(XTEXT_FONT_UI, 11, cm_text(item->fields[0]));
            int label_width = metrics.ink_right - metrics.ink_left;
            if (label_width > width) width = label_width;
        }
    }
    return cm_content_left() + width + 28;
}

static void cm_draw_item(CmSettingItem *item, int item_index, int y, int height)
{
    char value_buffer[512];
    int   left = cm_content_left();
    int   right = cm_content_right();

    if (item->type == CM_ITEM_DYNAMIC)
    {
        cm_draw_dynamic(item, y);
        return;
    }
    bool visible = cm_fully_visible(y, height);
    if (!visible) return;
    char *value = cm_resolve_value(item->fields[1], value_buffer, sizeof(value_buffer));

    switch (item->type)
    {
    case CM_ITEM_H1:
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left, y, right - left, height,
                           cm_text(item->fields[0]), 22, 0xffffffff);
        break;
    case CM_ITEM_H2:
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left, y, right - left, height,
                           cm_text(item->fields[0]), 16, 0xffffffff);
        break;
    case CM_ITEM_H3:
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left, y, right - left, height,
                           cm_text(item->fields[0]), 12, 0x00a2e8ff);
        break;
    case CM_ITEM_TEXT:
        xtext_draw_ui_wrapped_rect(ctrlmenu_draw_handle(), left, y, right - left, height,
                                   cm_text(item->fields[0]), 11, 0xb8d8e8ff, 9);
        break;
    case CM_ITEM_VALUE:
        cm_draw_card(y, height);
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left + 14, y + (height - 6 - 24) / 2, 192, 24,
                           cm_text(item->fields[0]), 11, 0xffffffff, XTEXT_ALIGN_LEFT, 9);
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left + 220, y + (height - 6 - 24) / 2,
                           right - left - 234, 24, cm_text(value), 11, 0xc8f7ffff, XTEXT_ALIGN_LEFT, 9);
        break;
    case CM_ITEM_BUTTON:
    {
        cm_draw_card(y, height);
        int control_y = y + (height - 6 - 24) / 2;
        char *button_label = cm_text(item->fields[2]);
        int button_x = right - cm_button_width(button_label) - 4;
        xtext_draw_ui_wrapped_rect(ctrlmenu_draw_handle(), left + 14, y, 192, height - 6,
                                   cm_text(item->fields[0]), 11, 0xffffffff, 9);
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left + 220, control_y,
                           button_x - left - 232, 24, cm_text(value), 11, 0xc8f7ffff, XTEXT_ALIGN_LEFT, 9);
        UINT64 id = CM_ITEM_BUTTON_BASE + item_index;
        cm_draw_button_control(id, button_x, control_y, button_label);
        break;
    }
    case CM_ITEM_INPUT:
    {
        cm_draw_card(y, height);
        int control_y = y + (height - 6 - 24) / 2;
        int input_left = cm_input_column_left();
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left + 14, control_y, input_left - left - 22, 24,
                           cm_text(item->fields[0]), 11, 0xffffffff, XTEXT_ALIGN_LEFT, 9);
        bool wallpaper_input = cm_wallpaper_input(item);
        char *button_label = cm_text(item->fields[2]);
        char *browse_label = cm_text((char *)"tr:ctrlmenu.settings.browse");
        int button_x = right - cm_button_width(button_label) - 4;
        int browse_x = button_x - cm_button_width(browse_label) - 12;
        int input_right = (wallpaper_input ? browse_x : button_x) - 12;
        if (!item->input_initialized)
        {
            strncpy(item->input_buffer, value, sizeof(item->input_buffer) - 1);
            item->input_buffer[sizeof(item->input_buffer) - 1] = '\0';
            item->input_initialized = true;
            item->input_reset = true;
        }
        XPaintControl *input = ctrlmenu_control(XPAINT_TEXT_INPUT, CM_ITEM_INPUT_BASE + item_index,
                                                input_left, control_y, item->input_buffer);
        if (input)
        {
            input->width = input_right - input_left;
            if (item->input_reset) input->flags = XPAINT_CONTROL_RESET_TEXT;
        }
        UINT64 id = CM_ITEM_BUTTON_BASE + item_index;
        cm_draw_button_control(id, button_x, control_y, button_label);
        if (wallpaper_input)
        {
            UINT64 browse_id = CM_WALLPAPER_BROWSE_BASE + item_index;
            cm_draw_button_control(browse_id, browse_x, control_y, browse_label);
        }
        break;
    }
    case CM_ITEM_DROPDOWN:
    {
        cm_draw_card(y, height);
        int control_y = y + (height - 6 - 24) / 2;
        int input_left = cm_input_column_left();
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left + 14, control_y, input_left - left - 22, 24,
                           cm_text(item->fields[0]), 11, 0xffffffff, XTEXT_ALIGN_LEFT, 9);
        CmDropdownOptions options;
        if (!cm_parse_dropdown(item->fields[2], &options) || right - input_left - 14 < 48) break;
        XPaintControl *dropdown = ctrlmenu_control(XPAINT_DROPDOWN, CM_ITEM_DROPDOWN_BASE + item_index,
                                                   input_left, control_y);
        if (dropdown)
        {
            dropdown->width = right - input_left - 14;
            xapi_SetDropDownItems(dropdown, options.labels, options.count, cm_dropdown_selected(item, options));
        }
        break;
    }
    case CM_ITEM_SWITCH:
    {
        cm_draw_card(y, height);
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left + 14, y + 6, right - left - 110, 22,
                           cm_text(item->fields[0]), 11, 0xffffffff, XTEXT_ALIGN_LEFT, 9);
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), left + 14, y + 28, right - left - 110, 22,
                           cm_text(item->fields[1]), 9, 0xb8d8e8ff);
        UINT64 id = CM_ITEM_SWITCH_BASE + item_index;
        XPaintControl *toggle = ctrlmenu_control(XPAINT_SWITCH, id, right - 82, y + 16);
        if (toggle) toggle->value = cm_value_is_true(item->fields[2]) ? 1 : 0;
        break;
    }
    case CM_ITEM_DIVIDER:
        xapi_DrawRect(ctrlmenu_draw_handle(), left, y + 10, right, y + 11, 0x4e7d94ff, true);
        break;
    case CM_ITEM_SPACE:
    case CM_ITEM_DYNAMIC:
        break;
    }
}

static void cm_layout_page(CmSettingPage *page, bool draw)
{
    int virtual_y = CM_CONTENT_TOP;
    for (int offset = 0; offset < page->item_count; offset++)
    {
        int item_index = page->first_item + offset;
        CmSettingItem *item = &g_items[item_index];
        int height = cm_item_height(item);
        int screen_y = virtual_y - g_scroll_y;
        item->screen_y = screen_y;
        item->height = height;
        if (draw) cm_draw_item(item, item_index, screen_y, height);
        virtual_y += height;
    }
    g_content_height = virtual_y - CM_CONTENT_TOP;
}

static void cm_draw_sidebar()
{
    int sidebar_right = (int)(win_width / 10 * 3);
    xapi_DrawRect(ctrlmenu_draw_handle(), sidebar_right + 8, CM_CONTENT_TOP,
                  sidebar_right + 12, win_height - 8, 0x00a2e8ff, true);
    for (int i = 0; i < g_page_count; i++)
    {
        int y = CM_CONTENT_TOP + i * 44;
        UINT32 color = i + 1 == setting_cindex ? 0x00a2e8ff : 0x173c58e8;
        xapi_DrawRect(ctrlmenu_draw_handle(), 8, y, sidebar_right, y + 34, color, true);
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), 18, y, sidebar_right - 30, 34,
                           cm_text(g_pages[i].title), 14, 0xffffffff, XTEXT_ALIGN_LEFT, 11);
        if (i + 1 == setting_cindex)
        {
            xapi_DrawRect(ctrlmenu_draw_handle(), sidebar_right, y, sidebar_right + 8, y + 34, 0x00a2e8ff, true);
        }
    }
}

static void cm_draw_scrollbar()
{
    int maximum = cm_max_scroll();
    if (maximum <= 0) return;
    int track_height = cm_visible_height();
    int thumb_height = track_height * track_height / g_content_height;
    if (thumb_height < 32) thumb_height = 32;
    if (thumb_height > track_height) thumb_height = track_height;
    int travel = track_height - thumb_height;
    int position = maximum > 0 ? g_scroll_y * travel / maximum : 0;
    XPaintControl *bar = ctrlmenu_control(XPAINT_SCROLLBAR, CM_SCROLLBAR_ID, win_width - 24, CM_CONTENT_TOP);
    if (bar) { bar->height = track_height; bar->value = thumb_height; bar->extent = position; }
}

void draw_setting(bool sidebar)
{
    ctrlmenu_settings_init();
    if (sidebar) cm_draw_sidebar();
    if (g_page_count == 0)
    {
        xtext_draw_ui_rect(ctrlmenu_draw_handle(), cm_content_left(), CM_CONTENT_TOP,
                           cm_content_right() - cm_content_left(), 36,
                           cm_text((char *)"tr:ctrlmenu.settings.unable_to_read_control_center_configuration"),
                           16, 0xffffffff, XTEXT_ALIGN_LEFT, 11);
        return;
    }
    if (setting_cindex < 1 || setting_cindex > g_page_count) setting_cindex = 1;

    CmSettingPage *page = &g_pages[setting_cindex - 1];
    cm_layout_page(page, false);
    cm_clamp_scroll();
    cm_layout_page(page, true);
    cm_draw_scrollbar();
}

static void cm_set_wheel_reverse(bool enabled)
{
    if (!change_settings_bool("wheel_reverse", enabled)) return;
    enter_syscall(SXAH_SET_MOUSE_WHEEL_REVERSE, enabled ? 1 : 0, 0, 0, 0, 0, 0);
}

static const char *cm_device_input_value(const char *action)
{
    for (int i = 0; i < g_item_count; i++)
    {
        CmSettingItem *item = &g_items[i];
        if (item->type != CM_ITEM_INPUT || item->fields[3] == NULL || strcmp(item->fields[3], action) != 0)
            continue;
        if (item->input_id != 0) xapi_GetTextInputBox(item->input_id, item->input_buffer);
        return item->input_buffer;
    }
    return "";
}

static int cm_clamp_device_number(const char *text, int fallback, int minimum, int maximum)
{
    int value = text != NULL && text[0] != '\0' ? atoi(text) : fallback;
    if (value < minimum) value = minimum;
    if (value > maximum) value = maximum;
    return value;
}

static void cm_apply_device_settings()
{
    char value[64];
    read_settings_dynamic_value("keyboard_layout", value, sizeof(value));
    int layout = cm_clamp_device_number(value, 0, 0, 1);
    int repeat_rate = cm_clamp_device_number(cm_device_input_value("apply_keyboard_repeat_rate"), 40, 1, 100);
    int repeat_delay = cm_clamp_device_number(cm_device_input_value("apply_keyboard_repeat_delay"), 500, 0, 5000);
    int long_press = cm_clamp_device_number(cm_device_input_value("apply_keyboard_long_press"), 500, 0, 10000);
    int pointer_speed = cm_clamp_device_number(cm_device_input_value("apply_mouse_pointer_speed"), 100, 10, 400);
    int double_click = cm_clamp_device_number(cm_device_input_value("apply_mouse_double_click"),
                                             XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS, XJ380_MOUSE_DOUBLE_CLICK_MIN_MS,
                                             XJ380_MOUSE_DOUBLE_CLICK_MAX_MS);

    if (!change_settings_number("keyboard_layout", layout) ||
        !change_settings_number("keyboard_repeat_rate", repeat_rate) ||
        !change_settings_number("keyboard_repeat_delay", repeat_delay) ||
        !change_settings_number("keyboard_long_press", long_press) ||
        !change_settings_number("mouse_pointer_speed", pointer_speed) ||
        !change_settings_number("mouse_double_click", double_click)) return;
    enter_syscall(SXAH_SET_INPUT_SETTINGS, layout, repeat_rate, repeat_delay, long_press, pointer_speed,
                  double_click);
}

static bool cm_write_network_file(const char *path, const char *text)
{
    if (xj380_ensure_file_access(path, XFA_WRITE) < 0)
    {
        xapi_SendAppMessage((char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.network"), (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.write_access_denied_configuration_not_applied"));
        return false;
    }
    int fd = open(path, O_WRONLY);
    if (fd < 0)
    {
        xapi_SendAppMessage((char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.network"), (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.cannot_open_network_configuration"));
        return false;
    }
    size_t n = strlen(text);
    int wrote = write(fd, (char *)text, (uint64_t)n);
    close(fd);
    if (wrote != (int)n)
        xapi_SendAppMessage((char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.network"), (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.network_configuration_write_failed"));
    return wrote == (int)n;
}

static const char *cm_network_input_value(const char *action)
{
    for (int i = 0; i < g_item_count; i++)
    {
        CmSettingItem *item = &g_items[i];
        if (item->type != CM_ITEM_INPUT || item->fields[3] == NULL || strcmp(item->fields[3], action) != 0)
            continue;
        if (item->input_id != 0) xapi_GetTextInputBox(item->input_id, item->input_buffer);
        return item->input_buffer;
    }
    return "";
}

static void cm_run_action(char *action)
{
    if (action == NULL) return;
    if (strcmp(action, "change_password") == 0)
    {
        cm_account_open();
        return;
    }
    if (strcmp(action, "toggle_memory_unit") == 0)
    {
        bool value = !read_settings_bool("memory_mb", about_memory_show_mb);
        if (change_settings_bool("memory_mb", value)) about_memory_show_mb = value;
    }
    else if (strcmp(action, "edit_background") == 0)
    {
        change_setting_background();
        return;
    }
    else if (strcmp(action, "edit_ctrlmenu_background") == 0)
    {
        change_setting_ctrlmenu_background();
        return;
    }
    else if (strcmp(action, "timezone_plus") == 0) change_clock_offset_minutes(+60);
    else if (strcmp(action, "timezone_minus") == 0) change_clock_offset_minutes(-60);
    else if (strcmp(action, "timezone_plus30") == 0) change_clock_offset_minutes(+30);
    else if (strcmp(action, "timezone_minus30") == 0) change_clock_offset_minutes(-30);
    else if (strcmp(action, "language_zh") == 0) change_settings_language(XJ380_LANGUAGE_ZH_CN);
    else if (strcmp(action, "language_en") == 0) change_settings_language(XJ380_LANGUAGE_EN_US);
    else if (strcmp(action, "toggle_wheel_reverse") == 0)
    {
        bool enabled = !read_settings_bool("wheel_reverse", false);
        cm_set_wheel_reverse(enabled);
    }
    else if (strcmp(action, "ime_next") == 0 || strcmp(action, "ime_direct") == 0)
    {
        XImeList list = {}; list.size = sizeof(list); list.version = XIME_ABI_VERSION;
        XImeState state = {}; state.size = sizeof(state); state.version = XIME_ABI_VERSION;
        if (xapi_ImeEnum(&list) == 0 && xapi_ImeGetState(&state) == 0)
        {
            XImeSelect select = {}; select.size = sizeof(select); select.version = XIME_ABI_VERSION;
            int64_t result = 0;
            if (!strcmp(action, "ime_next") && list.count)
            {
                uint32_t next = 0;
                for (uint32_t i = 0; i < list.count; ++i)
                    if (!strcmp(list.entries[i].id, state.active)) next = (i + 1) % list.count;
                strcpy(select.id, list.entries[next].id);
            }
            result = xapi_ImeSetActive(&select);
            if (result < 0) xapi_SendAppMessage((char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.input_method"), (char *)xj380_tr_key_lang(read_settings_language(), "ctrlmenu.notice.unable_to_save_input_method_settings"));
        }
    }
    else if (strcmp(action, "toggle_keyboard_layout") == 0)
    {
        char value[32];
        read_settings_dynamic_value("keyboard_layout", value, sizeof(value));
        if (change_settings_number("keyboard_layout", atoi(value) == 1 ? 0 : 1)) cm_apply_device_settings();
    }
    else if (strcmp(action, "apply_keyboard_repeat_rate") == 0 ||
             strcmp(action, "apply_keyboard_repeat_delay") == 0 ||
             strcmp(action, "apply_keyboard_long_press") == 0 ||
             strcmp(action, "apply_mouse_pointer_speed") == 0 ||
             strcmp(action, "apply_mouse_double_click") == 0)
    {
        cm_apply_device_settings();
    }
    else if (strcmp(action, "network_dhcp") == 0)
        cm_write_network_file("/run/NetworkManager/ipv4", "method=auto\n");
    else if (strcmp(action, "apply_linux_env_interval") == 0)
    {
        const char *text = cm_device_input_value(action);
        unsigned seconds = 0;
        bool valid = text && *text;
        for (const char *p = text; valid && *p; ++p)
        {
            if (*p < '0' || *p > '9' || seconds > 86400U / 10U) valid = false;
            else seconds = seconds * 10U + (unsigned)(*p - '0');
        }
        if (!valid || seconds < 1 || seconds > 86400)
        {
            xapi_SendAppMessage((char *)"Console", (char *)"Enter a whole number of seconds from 1 to 86400.");
            return;
        }
        if (!change_settings_number("linux_env_sync_interval_seconds", (int)seconds)) return;
    }
    else if (strcmp(action, "network_reconnect") == 0)
        cm_write_network_file("/run/NetworkManager/ipv4", "method=auto\n");
    else if (strcmp(action, "network_dns_auto") == 0)
        cm_write_network_file("/run/dns/server", "auto\n");
    else if (strcmp(action, "network_static_apply") == 0)
    {
        const char *address = cm_network_input_value("network_address_input");
        const char *netmask = cm_network_input_value("network_netmask_input");
        const char *gateway = cm_network_input_value("network_gateway_input");
        const char *dns = cm_network_input_value("network_dns_input");
        char config[512];
        snprintf(config, sizeof(config), "method=manual\naddress=%s\nnetmask=%s\ngateway=%s\n",
                 address, netmask, gateway);
        if (!cm_write_network_file("/run/NetworkManager/ipv4", config)) return;
        if (dns[0] != '\0')
        {
            char dns_config[128];
            snprintf(dns_config, sizeof(dns_config), "%s\n", dns);
            cm_write_network_file("/run/dns/server", dns_config);
        }
    }
    draw_background_body();
}

bool ctrlmenu_settings_handle_control(UINT64 id, UINT64 data)
{
    if (cm_handle_wallpaper_browse(id)) return true;
    /* Text input IDs come from the window manager and may overlap our
       synthetic button ID ranges. Resolve them first so clicking one field
       never dispatches to a different row's button. */
    for (int i = 0; i < g_item_count; i++)
    {
        CmSettingItem *input_item = &g_items[i];
        if (input_item->type == CM_ITEM_INPUT && input_item->input_id != 0 && input_item->input_id == id)
        {
            xapi_GetTextInputBox(input_item->input_id, input_item->input_buffer);
            return true;
        }
    }
    if (cm_wifi_control(id)) return true;
    if (id >= CM_ITEM_DROPDOWN_BASE && id < CM_ITEM_DROPDOWN_BASE + CM_MAX_ITEMS)
    {
        int index = (int)(id - CM_ITEM_DROPDOWN_BASE);
        if (index >= g_item_count || setting_cindex <= 0 || setting_cindex > g_page_count) return true;
        CmSettingPage *page = &g_pages[setting_cindex - 1];
        CmSettingItem *item = &g_items[index];
        if (index < page->first_item || index >= page->first_item + page->item_count ||
            item->type != CM_ITEM_DROPDOWN || !cm_fully_visible(item->screen_y, item->height)) return true;
        cm_apply_dropdown(item, data);
        return true;
    }
    if (id == CM_SCROLLBAR_ID)
    {
        int track_height = cm_visible_height();
        int thumb_height = g_content_height > 0 ? track_height * track_height / g_content_height : track_height;
        if (thumb_height < 32) thumb_height = 32;
        if (thumb_height > track_height) thumb_height = track_height;
        int travel = track_height - thumb_height;
        int position = (int)data - thumb_height / 2;
        if (position < 0) position = 0;
        if (position > travel) position = travel;
        int next_scroll = travel > 0 ? position * cm_max_scroll() / travel : 0;
        if (next_scroll != g_scroll_y) { g_scroll_y = next_scroll; ctrlmenu_invalidate(CM_CONTENT); }
        return true;
    }
    if (id >= CM_APP_BUTTON_BASE && id < CM_APP_BUTTON_BASE + 128)
    {
        change_setting_apps((int)(id - CM_APP_BUTTON_BASE));
        return true;
    }

    int item_index = -1;
    if (id >= CM_ITEM_BUTTON_BASE && id < CM_ITEM_BUTTON_BASE + CM_MAX_ITEMS)
        item_index = (int)(id - CM_ITEM_BUTTON_BASE);
    else if (id >= CM_ITEM_SWITCH_BASE && id < CM_ITEM_SWITCH_BASE + CM_MAX_ITEMS)
        item_index = (int)(id - CM_ITEM_SWITCH_BASE);
    if (item_index < 0 || item_index >= g_item_count) return false;

    CmSettingItem *item = &g_items[item_index];
    if (item->type == CM_ITEM_SWITCH && item->fields[2] != NULL && item->fields[2][0] == '@')
    {
        const char *name = item->fields[2] + 1;
        bool value = data != 0;
        if (strcmp(name, "wheel_reverse") == 0) cm_set_wheel_reverse(value);
        else
        {
            if (change_settings_bool(name, value) && strcmp(name, "memory_mb") == 0) about_memory_show_mb = value;
        }
        draw_background_body();
        return true;
    }
    if (item->type == CM_ITEM_INPUT && item->input_id != 0)
    {
        xapi_GetTextInputBox(item->input_id, item->input_buffer);
        if (item->fields[3] != NULL && strcmp(item->fields[3], "edit_background") == 0)
        {
            set_background_file_path(item->input_buffer);
            return true;
        }
        if (item->fields[3] != NULL && strcmp(item->fields[3], "edit_ctrlmenu_background") == 0)
        {
            set_ctrlmenu_background_file_path(item->input_buffer);
            return true;
        }
        if (item->fields[3] != NULL && strcmp(item->fields[3], "apply_dock_alpha") == 0)
        {
            cm_apply_dock_alpha(item);
            return true;
        }
    }
    if (item->type == CM_ITEM_BUTTON && cm_run_appearance_action(item->fields[3]))
    {
        draw_background_body();
        return true;
    }
    cm_run_action(item->fields[3]);
    return true;
}

bool ctrlmenu_settings_handle_click(int x, int y)
{
    int sidebar_right = (int)(win_width / 10 * 3);
    if (x <= sidebar_right)
    {
        for (int i = 0; i < g_page_count; i++)
        {
            int item_y = CM_CONTENT_TOP + i * 44;
            if (y >= item_y && y <= item_y + 34)
            {
                if (setting_cindex != i + 1)
                {
                    setting_cindex = i + 1;
                    g_scroll_y = 0;
                }
                draw_background_body();
                return true;
            }
        }
        return false;
    }

    return false;
}

void ctrlmenu_settings_scroll(int delta)
{
    if (delta == 0 || cindex != 3 || dont_refresh) return;
    int old_scroll = g_scroll_y;
    g_scroll_y -= delta * 54;
    cm_clamp_scroll();
    if (old_scroll != g_scroll_y) ctrlmenu_invalidate(CM_CONTENT);
}
