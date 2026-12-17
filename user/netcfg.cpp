#include <xtext_layout.h>
#include <libsys.h>
#include <x3api.h>
#include <xj380_i18n.h>
#include <xi18n.h>
#include <xnet_manager.h>
#include <errno.h>

static const int      NETCFG_WIDTH             = 760;
static const int      NETCFG_HEIGHT            = 540;
static const int      NETCFG_LOOP_SLEEP_MS     = 16;
static const int      NETCFG_STARTUP_GUARD     = 32;
static const int      NETCFG_MAX_STATUS_LINES  = 96;
static const int      NETCFG_MAX_LOG_LINES     = 48;
static const int      NETCFG_LINE_LENGTH       = 96;
static const int      NETCFG_HEADER_TEXT_MAX   = 52;
static const int      NETCFG_INPUT_TEXT_MAX    = 72;
static const int      NETCFG_SCROLL_STEP       = 3;
#define NETCFG_LINE_HEIGHT (xtext_mono_cell().height)
static const int      NETCFG_HELP_TOP          = 52;
#define NETCFG_HELP_BOTTOM (NETCFG_HELP_TOP + 3 * NETCFG_LINE_HEIGHT + 12)
#define NETCFG_STATUS_PANEL_TOP (NETCFG_HELP_BOTTOM + NETCFG_LINE_HEIGHT + 8)
#define NETCFG_STATUS_TOP (NETCFG_STATUS_PANEL_TOP + 6)
static const uint32_t NETCFG_COLOR_BG          = 0xf4f1ebff;
static const uint32_t NETCFG_COLOR_PANEL       = 0xfffcf6ff;
static const uint32_t NETCFG_COLOR_HEADER      = 0x264653ff;
static const uint32_t NETCFG_COLOR_TEXT        = 0x1f2933ff;
static const uint32_t NETCFG_COLOR_MUTED       = 0x51606aff;
static const uint32_t NETCFG_COLOR_STATUS      = 0xd8f3dcff;
static const uint32_t NETCFG_COLOR_ERROR       = 0xb00020ff;
static const uint32_t NETCFG_COLOR_LOG         = 0x2a9d8fff;

typedef struct netcfg_line {
    char     text[NETCFG_LINE_LENGTH];
    uint32_t color;
} netcfg_line_t;

static HDLE          g_window               = 0;
static bool          g_need_redraw          = true;
static int           g_startup_submit_guard = NETCFG_STARTUP_GUARD;
static char          g_input[256]           = "auto";
static int           g_input_len            = 4;
static char          g_status[128]          = "就绪";
static netcfg_line_t g_status_lines[NETCFG_MAX_STATUS_LINES];
static int           g_status_line_count    = 0;
static netcfg_line_t g_log_lines[NETCFG_MAX_LOG_LINES];
static int           g_log_line_count       = 0;
static int           g_status_scroll_top    = 0;
static int           g_log_scroll_top       = 0;
static int           g_last_mouse_y         = 0;
static UINT64        g_width                = NETCFG_WIDTH;
static UINT64        g_height               = NETCFG_HEIGHT;
static int           g_language             = XJ380_LANGUAGE_ZH_CN;

static char *netcfg_tr(const char *key, const char *zh_cn, const char *en_us)
{
    return (char *)xapi_Translate(g_language, key, g_language == XJ380_LANGUAGE_EN_US ? en_us : zh_cn);
}

static int netcfg_log_panel_top(void)
{
    int top = (int)g_height - 152;
    return top < NETCFG_STATUS_PANEL_TOP + 96 ? NETCFG_STATUS_PANEL_TOP + 96 : top;
}

static int netcfg_status_panel_bottom(void)
{
    return netcfg_log_panel_top() - 40;
}

static int netcfg_log_panel_bottom(void)
{
    return (int)g_height - 72;
}

static int netcfg_status_visible(void)
{
    int visible = (netcfg_status_panel_bottom() - NETCFG_STATUS_TOP - 8) / NETCFG_LINE_HEIGHT;
    return visible < 1 ? 1 : visible;
}

static int netcfg_log_top(void)
{
    return netcfg_log_panel_top() + 6;
}

static int netcfg_log_visible(void)
{
    int visible = (netcfg_log_panel_bottom() - netcfg_log_top() - 4) / NETCFG_LINE_HEIGHT;
    return visible < 1 ? 1 : visible;
}

static void netcfg_log_serial(const char *text)
{
    if (text == NULL) {
        return;
    }
    xapi_OutputSerial((char *)text);
}

static const char *netcfg_resolve_dns_alias(const char *value)
{
    if (value == NULL) {
        return NULL;
    }
    if (strcmp(value, "ali") == 0 || strcmp(value, "alidns") == 0 || strcmp(value, "aliyun") == 0) {
        return "223.5.5.5";
    }
    if (strcmp(value, "ali2") == 0 || strcmp(value, "alidns2") == 0 || strcmp(value, "aliyun2") == 0) {
        return "223.6.6.6";
    }
    if (strcmp(value, "auto") == 0 || strcmp(value, "dhcp") == 0) {
        return value;
    }
    return value;
}

static void netcfg_format_head_text(const char *text, char *buffer, int buffer_size, int max_chars)
{
    if (buffer == NULL || buffer_size <= 0) {
        return;
    }
    buffer[0] = '\0';
    if (text == NULL) {
        return;
    }

    int len = (int)strlen(text);
    if (len <= max_chars || max_chars < 4) {
        strncpy(buffer, text, (size_t)buffer_size - 1);
        buffer[buffer_size - 1] = '\0';
        return;
    }

    int copy_len = MIN(max_chars - 3, buffer_size - 1);
    memcpy(buffer, text, (uint64_t)copy_len);
    memcpy(buffer + copy_len, "...", 3);
    buffer[copy_len + 3] = '\0';
}

static void netcfg_format_tail_text(const char *text, char *buffer, int buffer_size, int max_chars)
{
    if (buffer == NULL || buffer_size <= 0) {
        return;
    }
    buffer[0] = '\0';
    if (text == NULL) {
        return;
    }

    int len = (int)strlen(text);
    if (len <= max_chars || max_chars < 4) {
        strncpy(buffer, text, (size_t)buffer_size - 1);
        buffer[buffer_size - 1] = '\0';
        return;
    }

    int copy_len = MIN(max_chars - 3, buffer_size - 1);
    memcpy(buffer, "...", 3);
    memcpy(buffer + 3, text + len - copy_len, (uint64_t)copy_len);
    buffer[copy_len + 3] = '\0';
}

static void netcfg_clamp_status_scroll(void)
{
    int max_scroll = MAX(0, g_status_line_count - netcfg_status_visible());
    g_status_scroll_top = MAX(0, MIN(g_status_scroll_top, max_scroll));
}

static void netcfg_clamp_log_scroll(void)
{
    int max_scroll = MAX(0, g_log_line_count - netcfg_log_visible());
    g_log_scroll_top = MAX(0, MIN(g_log_scroll_top, max_scroll));
}

static void netcfg_append_visual_line(netcfg_line_t *lines, int *count, int max_count, const char *text, uint32_t color)
{
    if (lines == NULL || count == NULL || text == NULL || text[0] == '\0' || max_count <= 0) {
        return;
    }

    if (*count == max_count) {
        for (int i = 1; i < max_count; ++i) {
            lines[i - 1] = lines[i];
        }
        (*count)--;
    }

    strncpy(lines[*count].text, text, NETCFG_LINE_LENGTH - 1);
    lines[*count].text[NETCFG_LINE_LENGTH - 1] = '\0';
    lines[*count].color                        = color;
    (*count)++;
}

static void netcfg_append_wrapped_line(netcfg_line_t *lines, int *count, int max_count, const char *text, uint32_t color)
{
    if (lines == NULL || count == NULL || text == NULL) {
        return;
    }

    int len = (int)strlen(text);
    int pos = 0;
    while (pos < len || (len == 0 && pos == 0)) {
        char line[NETCFG_LINE_LENGTH];
        int  chunk_len = 0;

        while (pos < len && (text[pos] == '\n' || text[pos] == '\r')) {
            pos++;
        }
        while (pos + chunk_len < len &&
               text[pos + chunk_len] != '\n' &&
               text[pos + chunk_len] != '\r' &&
               chunk_len < NETCFG_LINE_LENGTH - 1) {
            line[chunk_len] = text[pos + chunk_len];
            chunk_len++;
        }

        if (chunk_len == 0 && pos >= len) {
            break;
        }

        line[chunk_len] = '\0';
        netcfg_append_visual_line(lines, count, max_count, line, color);
        pos += chunk_len;
    }
}

static void netcfg_set_status(const char *text)
{
    strncpy(g_status, text, sizeof(g_status) - 1);
    g_status[sizeof(g_status) - 1] = '\0';
    g_need_redraw                  = true;
}

static void netcfg_set_status_tr(const char *key, const char *zh_cn, const char *en_us)
{
    netcfg_set_status(netcfg_tr(key, zh_cn, en_us));
}

static void netcfg_append_log(const char *text, uint32_t color)
{
    if (text == NULL) {
        return;
    }

    int old_count = g_log_line_count;
    bool keep_bottom = (g_log_scroll_top + netcfg_log_visible()) >= old_count;

    netcfg_append_wrapped_line(g_log_lines, &g_log_line_count, NETCFG_MAX_LOG_LINES, text, color);
    if (keep_bottom) {
        g_log_scroll_top = MAX(0, g_log_line_count - netcfg_log_visible());
    }
    netcfg_clamp_log_scroll();
    g_need_redraw = true;
}

static int netcfg_open_file(const char *path)
{
    if (path == NULL) {
        return -1;
    }
    return open(path, O_RDONLY);
}

static int netcfg_read_text_file(const char *path, char *buffer, size_t size)
{
    if (path == NULL || buffer == NULL || size == 0) {
        return -1;
    }

    int fd = netcfg_open_file(path);
    if (fd < 0) {
        return -1;
    }

    int got = read(fd, buffer, size - 1);
    close(fd);
    if (got < 0) {
        return -1;
    }

    buffer[got] = '\0';
    return got;
}

static int netcfg_write_text_file(const char *path, const char *text)
{
    if (path == NULL || text == NULL) {
        return -1;
    }

    int fd = netcfg_open_file(path);
    if (fd < 0) {
        return -1;
    }

    int expected = (int)strlen(text);
    int wrote    = write(fd, (char *)text, (uint64_t)expected);
    close(fd);
    return wrote == expected ? 0 : -1;
}

static int netcfg_apply_dns_value(const char *value, const char *second = NULL)
{
    if (!value || !value[0]) return -EINVAL;
    XNetDnsConfig config   = {sizeof(config), 1, 1, XNET_DNS_MANUAL, second ? 2U : 1U, 0, {}};
    const char   *resolved = netcfg_resolve_dns_alias(value);
    if (!strcmp(resolved, "auto") || !strcmp(resolved, "dhcp"))
    {
        if (second) return -EINVAL;
        config.method       = XNET_DNS_AUTO;
        config.server_count = 0;
    }
    else
    {
        if (xapi_NetParseAddress(resolved, &config.servers[0])) return -EINVAL;
        if (second && xapi_NetParseAddress(netcfg_resolve_dns_alias(second), &config.servers[1])) return -EINVAL;
    }
    int permission = xapiRequestPermissions(user_permissions_from_mask(XPERM_CS));
    if (permission) return permission < 0 ? permission : -EACCES;
    return int(xapi_NetApplyDnsConfig(&config));
}

static void netcfg_saved_status(void)
{
    XNetSavedConfig saved = {};
    saved.size            = sizeof(saved);
    saved.version         = XNET_ABI_VERSION;
    XNetResult result     = xapi_NetGetSavedConfig(&saved);
    char       text[160];
    if (result < 0)
        snprintf(text, sizeof(text), netcfg_tr("netcfg.netcfg.saved_config_read_failed_lld_43a85031", "启动配置读取失败：%lld", "Saved config read failed: %lld"), result);
    else
        snprintf(text, sizeof(text), netcfg_tr("netcfg.netcfg.startup_config_s_revision_llu_s_5574186f", "启动配置：%s，修订 %llu%s", "Startup config: %s, revision %llu%s"),
                 saved.flags & XNET_SAVED_ENABLED ? netcfg_tr("netcfg.netcfg.enabled_993f6f0b", "已启用", "enabled") : netcfg_tr("netcfg.netcfg.disabled_200fc119", "未启用", "disabled"),
                 saved.revision,
                 saved.flags & XNET_SAVED_RECOVERED ? netcfg_tr("netcfg.netcfg.damaged_snapshot_ignored_6cf59967", "（已忽略损坏快照）", " (damaged snapshot ignored)") : "");
    netcfg_append_wrapped_line(g_status_lines, &g_status_line_count, NETCFG_MAX_STATUS_LINES, text,
                               result < 0 ? NETCFG_COLOR_ERROR : NETCFG_COLOR_TEXT);
    XNetConfigStatus status = {};
    status.size             = sizeof(status);
    status.version          = XNET_ABI_VERSION;
    if (xapi_NetGetConfigStatus(&status) == 0 && (status.flags & XNET_CONFIG_DONE))
    {
        snprintf(text, sizeof(text), netcfg_tr("netcfg.netcfg.last_restore_read_lld_apply_lld_ba025644", "上次恢复：读取 %lld，应用 %lld", "Last restore: read %lld, apply %lld"),
                 status.load_result, status.apply_result);
        netcfg_append_wrapped_line(g_status_lines, &g_status_line_count, NETCFG_MAX_STATUS_LINES, text,
                                   status.load_result < 0 || status.apply_result < 0 ? NETCFG_COLOR_ERROR
                                                                                     : NETCFG_COLOR_TEXT);
    }
}

static XNetResult netcfg_save_live(void)
{
    XNetSavedConfig saved = {};
    saved.size            = sizeof(saved);
    saved.version         = XNET_ABI_VERSION;
    XNetResult result     = xapi_NetGetSavedConfig(&saved);
    if (result) return result;
    XNetInterfaceInfo info = {};
    info.size              = sizeof(info);
    info.version           = 1;
    result                 = xapi_NetGetInterfaceInfo(0, &info);
    if (result) return result;
    saved.flags = XNET_SAVED_ENABLED;
    saved.ipv4  = {sizeof(XNetInterfaceConfig), 1, 1, info.ipv4_method, {}, {}, 0, 0};
    if (info.ipv4_method == XNET_CONFIG_STATIC)
    {
        XNetInterfaceAddress addresses[XNET_MAX_INTERFACE_ADDRESSES];
        uint32_t             count;
        result = xapi_NetGetInterfaceAddresses(0, addresses, XNET_MAX_INTERFACE_ADDRESSES, &count);
        if (result) return result;
        bool found = false;
        for (uint32_t i = 0; i < count; ++i)
        {
            if (addresses[i].address.family != XNET_IPV4) continue;
            saved.ipv4.address     = addresses[i].address;
            saved.ipv4.prefix_bits = addresses[i].prefix_bits;
            found                  = true;
            break;
        }
        if (!found) return -EADDRNOTAVAIL;
        saved.ipv4.gateway = info.gateway;
    }
    saved.dns         = {};
    saved.dns.size    = sizeof(saved.dns);
    saved.dns.version = 1;
    result            = xapi_NetGetDnsConfig(&saved.dns);
    if (result) return result;
    // Automatic DNS is a policy, not the lease's current server address.
    if (saved.dns.method == XNET_DNS_AUTO)
    {
        saved.dns.server_count = 0;
        memset(saved.dns.servers, 0, sizeof(saved.dns.servers));
    }
    return xapi_NetSaveConfig(&saved);
}

static XNetResult netcfg_forget_saved(void)
{
    XNetSavedConfig saved = {};
    saved.size            = sizeof(saved);
    saved.version         = 1;
    XNetResult result     = xapi_NetGetSavedConfig(&saved);
    if (result && result != -EBADMSG) return result;
    if (result == -EBADMSG)
    {
        saved.revision = XNET_CONFIG_ANY_REVISION;
        saved.ipv4     = {sizeof(XNetInterfaceConfig), 1, 1, XNET_CONFIG_DHCP, {}, {}, 0, 0};
        saved.dns      = {sizeof(XNetDnsConfig), 1, 1, XNET_DNS_AUTO, 0, 0, {}};
    }
    saved.flags = 0; // Persist a tombstone, do not revive an older enabled slot.
    return xapi_NetSaveConfig(&saved);
}

static void netcfg_refresh_status(void)
{
    static char status_path[] = "/run/NetworkManager/status";
    char        buffer[1024];
    memset(buffer, 0, sizeof(buffer));

    g_status_line_count = 0;
    int got = netcfg_read_text_file(status_path, buffer, sizeof(buffer));
    if (got <= 0) {
        netcfg_append_visual_line(g_status_lines, &g_status_line_count, NETCFG_MAX_STATUS_LINES,
                                  netcfg_tr("netcfg.netcfg.failed_to_read_run_networkmanager_st_92675131", "读取 /run/NetworkManager/status 失败", "Failed to read /run/NetworkManager/status"),
                                  NETCFG_COLOR_ERROR);
        g_status_scroll_top = 0;
        netcfg_set_status_tr("netcfg.status.status_read_failed_15ea7d3d", "读取状态失败", "Status read failed");
        return;
    }

    char *cursor = buffer;
    while (*cursor != '\0' && g_status_line_count < NETCFG_MAX_STATUS_LINES) {
        char line[NETCFG_LINE_LENGTH * 2];
        size_t len = 0;
        while (cursor[len] != '\0' && cursor[len] != '\n' && len + 1 < sizeof(line)) {
            line[len] = cursor[len];
            len++;
        }
        line[len] = '\0';

        uint32_t color = line[0] == '[' ? 0x457b9dff : NETCFG_COLOR_TEXT;
        netcfg_append_wrapped_line(g_status_lines, &g_status_line_count, NETCFG_MAX_STATUS_LINES, line, color);

        if (cursor[len] == '\n') {
            cursor += len + 1;
        } else {
            cursor += len;
        }
    }

    XNetDnsConfig dns = {};
    dns.size          = sizeof(dns);
    dns.version       = 1;
    if (!xapi_NetGetDnsConfig(&dns))
    {
        for (uint32_t i = 0; i < dns.server_count; ++i)
        {
            char address[80], line[110];
            if (!xapi_NetFormatAddress(&dns.servers[i], address, sizeof(address)))
            {
                snprintf(line, sizeof(line), "DNS %u: %s", i + 1, address);
                netcfg_append_wrapped_line(g_status_lines, &g_status_line_count, NETCFG_MAX_STATUS_LINES, line,
                                           NETCFG_COLOR_TEXT);
            }
        }
    }
    netcfg_saved_status();
    g_status_scroll_top = 0;
    netcfg_clamp_status_scroll();
    netcfg_set_status_tr("netcfg.status.status_refreshed_c56f3439", "状态已刷新", "Status refreshed");
}

static void netcfg_render_window(void)
{
    g_language = xj380_read_language();
    char header_status[NETCFG_LINE_LENGTH];
    char input_view[NETCFG_LINE_LENGTH];
    xapi_GetWindowSize(g_window, &g_width, &g_height);
    netcfg_format_head_text(g_status, header_status, sizeof(header_status), NETCFG_HEADER_TEXT_MAX);
    netcfg_format_tail_text(g_input, input_view, sizeof(input_view), NETCFG_INPUT_TEXT_MAX);

    int status_bottom = netcfg_status_panel_bottom();
    int log_top = netcfg_log_panel_top();
    int log_bottom = netcfg_log_panel_bottom();

    xapi_DrawRect(g_window, 0, 0, (UINT32)g_width - 1, (UINT32)g_height - 1, NETCFG_COLOR_BG, true);
    xapi_DrawRect(g_window, 0, 0, (UINT32)g_width - 1, 39, NETCFG_COLOR_HEADER, true);
    xapi_DrawRect(g_window, 12, NETCFG_HELP_TOP, (UINT32)g_width - 13, NETCFG_HELP_BOTTOM, 0xf2ebe2ff, true);
    xapi_DrawRect(g_window, 12, NETCFG_STATUS_PANEL_TOP, (UINT32)g_width - 13, status_bottom, NETCFG_COLOR_PANEL, true);
    xapi_DrawRect(g_window, 12, log_top, (UINT32)g_width - 13, log_bottom, 0xf8f9faff, true);
    xapi_DrawRect(g_window, 12, (UINT32)g_height - 64, (UINT32)g_width - 13, (UINT32)g_height - 16, 0xffffffff, true);
    xapi_DrawRect(g_window, 12, NETCFG_STATUS_PANEL_TOP, (UINT32)g_width - 13, status_bottom, 0xd7cec2ff, false);
    xapi_DrawRect(g_window, 12, log_top, (UINT32)g_width - 13, log_bottom, 0xd3d8deff, false);
    xapi_DrawRect(g_window, 12, (UINT32)g_height - 64, (UINT32)g_width - 13, (UINT32)g_height - 16, 0xd9d9d9ff, false);

    const char *title = netcfg_tr("netcfg.netcfg.network_config_82085106", "网络配置", "Network Config");
    int title_width = xtext_metrics(XTEXT_FONT_UI, 11, title).advance_x;
    if (title_width > 220) title_width = 220;
    int hint_width = (int)g_width / 3;
    if (hint_width > 240) hint_width = 240;
    int hint_x = (int)g_width - hint_width - 16;
    int status_x = 16 + title_width + 16;
    xtext_draw_ui_rect(g_window, 16, 0, title_width, 40, title, 11, 0xffffffff, XTEXT_ALIGN_LEFT, 9);
    xtext_draw_ui_wrapped_rect(g_window, status_x, 0, hint_x - status_x - 12, 40,
                               header_status, 10, NETCFG_COLOR_STATUS, 8);
    xtext_draw_ui_wrapped_rect(g_window, hint_x, 0, hint_width, 40,
                               netcfg_tr("netcfg.netcfg.wheel_scroll_panels_d31985dc", "滚轮：滚动面板", "Wheel: scroll panels"),
                               9, 0xcfe8e6ff, 8);

    xtext_draw_mono_row(g_window, 18, NETCFG_HELP_TOP + 4, NETCFG_LINE_HEIGHT,
                        netcfg_tr("netcfg.netcfg.command_a9f1e124", "命令:", "Command:"), NETCFG_COLOR_MUTED);
    xtext_draw_mono_row(g_window, 118, NETCFG_HELP_TOP + 4, NETCFG_LINE_HEIGHT,
                        (char *)"auto  save  reload  forget", NETCFG_COLOR_TEXT);
    xtext_draw_mono_row(g_window, 18, NETCFG_HELP_TOP + 4 + NETCFG_LINE_HEIGHT, NETCFG_LINE_HEIGHT,
                        (char *)"manual <ip> <mask> <gateway> [dns]", NETCFG_COLOR_TEXT);
    xtext_draw_mono_row(g_window, 18, NETCFG_HELP_TOP + 4 + 2 * NETCFG_LINE_HEIGHT, NETCFG_LINE_HEIGHT,
                        (char *)"dns <IPv4|IPv6|auto> [server2]", NETCFG_COLOR_TEXT);
    xtext_draw_mono_row(g_window, 470, NETCFG_HELP_TOP + 4, NETCFG_LINE_HEIGHT,
                        netcfg_tr("netcfg.netcfg.status_file_fb26bbd7", "状态文件", "Status File"), NETCFG_COLOR_MUTED);
    xtext_draw_mono_row(g_window, 470, NETCFG_HELP_TOP + 4 + NETCFG_LINE_HEIGHT, NETCFG_LINE_HEIGHT,
                        (char *)"/run/NetworkManager/status", NETCFG_COLOR_TEXT);
    xtext_draw_mono_row(g_window, 18, NETCFG_HELP_BOTTOM + 4, NETCFG_LINE_HEIGHT,
                        netcfg_tr("netcfg.netcfg.live_network_status_4002ef00", "实时网络状态", "Live Network Status"), NETCFG_COLOR_MUTED);
    xtext_draw_mono_row(g_window, 18, log_top - NETCFG_LINE_HEIGHT - 4, NETCFG_LINE_HEIGHT,
                        netcfg_tr("netcfg.netcfg.recent_activity_a4da6c25", "最近操作", "Recent Activity"), NETCFG_COLOR_MUTED);
    netcfg_clamp_status_scroll();
    netcfg_clamp_log_scroll();

    int status_end = MIN(g_status_line_count, g_status_scroll_top + netcfg_status_visible());
    for (int i = g_status_scroll_top; i < status_end; ++i) {
        xtext_draw_mono_line(g_window, 20, NETCFG_STATUS_TOP + (i - g_status_scroll_top) * NETCFG_LINE_HEIGHT,
                        g_status_lines[i].text, g_status_lines[i].color);
    }

    int log_end = MIN(g_log_line_count, g_log_scroll_top + netcfg_log_visible());
    for (int i = g_log_scroll_top; i < log_end; ++i) {
        xtext_draw_mono_line(g_window, 20, netcfg_log_top() + (i - g_log_scroll_top) * NETCFG_LINE_HEIGHT,
                        g_log_lines[i].text, g_log_lines[i].color);
    }

    char *input_label = netcfg_tr("netcfg.netcfg.input_98565e56", "输入:", "Input:");
    const int input_x = 18 + xtext_metrics(XTEXT_FONT_MONO, 10, input_label).advance_x + 12;
    xtext_draw_mono_row(g_window, 18, (int)g_height - 64, 49, input_label, NETCFG_COLOR_MUTED);
    xtext_draw_mono_row(g_window, input_x, (int)g_height - 64, 49, input_view, NETCFG_COLOR_TEXT);
    xapi_RefreshWindow(g_window);
    g_need_redraw = false;
}

static void netcfg_apply_command(void)
{
    xj380_reset_permission_prompts(); // A fresh user command may retry a denial.
    static char ipv4_path[] = "/run/NetworkManager/ipv4";

    char command[sizeof(g_input)];
    strncpy(command, g_input, sizeof(command) - 1);
    command[sizeof(command) - 1] = '\0';

    char *verb = strtok(command, " ");
    if (verb == NULL) {
        netcfg_set_status_tr("netcfg.status.command_is_empty_e9d93e1b", "命令为空", "Command is empty");
        netcfg_append_log(netcfg_tr("netcfg.netcfg.command_is_empty_b8f0fb0e", "命令为空。", "Command is empty."), NETCFG_COLOR_ERROR);
        return;
    }

    if (strcmp(verb, "refresh") == 0) {
        netcfg_refresh_status();
        netcfg_append_log(netcfg_tr("netcfg.netcfg.network_status_refreshed_955debb1", "已刷新网络状态。", "Network status refreshed."), NETCFG_COLOR_LOG);
        return;
    }

    if (!strcmp(verb, "save") || !strcmp(verb, "reload") || !strcmp(verb, "forget"))
    {
        int        permissions = xapiRequestPermissions(user_permissions_from_mask(XPERM_CS));
        XNetResult result      = permissions               ? (permissions < 0 ? permissions : -EACCES)
                                 : !strcmp(verb, "save")   ? netcfg_save_live()
                                 : !strcmp(verb, "reload") ? xapi_NetReloadConfig()
                                                           : netcfg_forget_saved();
        netcfg_refresh_status();
        if (result)
        {
            char message[160];
            snprintf(message, sizeof(message),
                     netcfg_tr("netcfg.netcfg.startup_config_operation_failed_lld_f7f2e0a7", "启动配置操作失败：%lld", "Startup config operation failed: %lld"), result);
            netcfg_set_status_tr("netcfg.status.startup_config_operation_failed_e754eae8", "启动配置操作失败", "Startup config operation failed");
            netcfg_append_log(message, NETCFG_COLOR_ERROR);
        }
        else
        {
            const char *message =
                !strcmp(verb, "save")
                    ? netcfg_tr("netcfg.netcfg.saved_current_policy_for_the_next_bo_813ec872", "已保存当前策略，重启后恢复。", "Saved current policy for the next boot.")
                : !strcmp(verb, "reload")
                    ? netcfg_tr("netcfg.netcfg.reloaded_startup_config_disabled_con_54d8b293", "已重载启动配置；未启用的配置不覆盖当前连接。", "Reloaded startup config; disabled config leaves the live network unchanged.")
                    : netcfg_tr("netcfg.netcfg.disabled_startup_restore_live_connec_e96cda15", "已取消启动恢复，当前连接保持。", "Disabled startup restore; live connections are unchanged.");
            netcfg_set_status_tr("netcfg.status.startup_config_operation_completed_bc9823ee", "启动配置操作完成", "Startup config operation completed");
            netcfg_append_log(message, NETCFG_COLOR_LOG);
        }
        return;
    }

    if (strcmp(verb, "auto") == 0)
    {
        if (netcfg_write_text_file(ipv4_path, "method=auto\n") < 0)
        {
            netcfg_set_status_tr("netcfg.status.apply_failed_48f351b5", "应用失败", "Apply failed");
            netcfg_append_log(netcfg_tr("netcfg.netcfg.failed_to_enable_dhcp_8c4afa4d", "启用 DHCP 失败。", "Failed to enable DHCP."), NETCFG_COLOR_ERROR);
            return;
        }
        netcfg_refresh_status();
        netcfg_set_status_tr("netcfg.status.dhcp_enabled_75271086", "DHCP 已启用", "DHCP enabled");
        netcfg_append_log(netcfg_tr("netcfg.netcfg.ipv4_switched_to_dhcp_855138ba", "IPv4 已切换为 DHCP。", "IPv4 switched to DHCP."), NETCFG_COLOR_LOG);
        return;
    }

    if (strcmp(verb, "dns") == 0) {
        char *dns = strtok(NULL, " ");
        char *second = strtok(NULL, " ");
        if (dns == NULL || strtok(NULL, " ") != NULL)
        {
            netcfg_set_status_tr("netcfg.status.invalid_dns_command_a95d2aa0", "DNS 命令无效", "Invalid DNS command");
            netcfg_append_log(netcfg_tr("netcfg.help.dns_usage", "用法: dns <IPv4|IPv6|auto|ali|ali2> [server2]", "用法: dns <IPv4|IPv6|auto|ali|ali2> [server2]"), NETCFG_COLOR_ERROR);
            return;
        }
        if (netcfg_apply_dns_value(dns, second) < 0)
        {
            netcfg_set_status_tr("netcfg.status.dns_apply_failed_323e14c7", "DNS 应用失败", "DNS apply failed");
            netcfg_append_log(netcfg_tr("netcfg.netcfg.failed_to_update_dns_server_try_dns__66fed1ed", "更新 DNS 服务器失败。可尝试：dns ali", "Failed to update DNS server. Try: dns ali"),
                              NETCFG_COLOR_ERROR);
            return;
        }
        netcfg_refresh_status();
        netcfg_set_status_tr("netcfg.status.dns_updated_d9afb3e6", "DNS 已更新", "DNS updated");
        netcfg_append_log(netcfg_tr("netcfg.netcfg.dns_server_updated_d39ceb80", "DNS 服务器已更新。", "DNS server updated."), NETCFG_COLOR_LOG);
        return;
    }

    if (strcmp(verb, "manual") == 0) {
        char *ip   = strtok(NULL, " ");
        char *mask = strtok(NULL, " ");
        char *gw   = strtok(NULL, " ");
        char *dns  = strtok(NULL, " ");
        if (ip == NULL || mask == NULL || gw == NULL) {
            netcfg_set_status_tr("netcfg.status.invalid_manual_command_20ffaf6a", "手动配置命令无效", "Invalid manual command");
            netcfg_append_log(netcfg_tr("netcfg.help.manual_usage", "用法: manual <ip> <mask> <gateway> [dns]", "用法: manual <ip> <mask> <gateway> [dns]"), NETCFG_COLOR_ERROR);
            return;
        }

        char ipv4_text[192];
        snprintf(ipv4_text, sizeof(ipv4_text),
                 "method=manual\n"
                 "address=%s\n"
                 "netmask=%s\n"
                 "gateway=%s\n",
                 ip, mask, gw);
        if (netcfg_write_text_file(ipv4_path, ipv4_text) < 0) {
            netcfg_set_status_tr("netcfg.status.manual_config_failed_d04b2153", "手动配置失败", "Manual config failed");
            netcfg_append_log(netcfg_tr("netcfg.netcfg.failed_to_apply_manual_ipv4_config_cd4d9c91", "应用手动 IPv4 配置失败。", "Failed to apply manual IPv4 config."),
                              NETCFG_COLOR_ERROR);
            return;
        }

        if (dns != NULL) {
            if (netcfg_apply_dns_value(dns) < 0) {
                netcfg_set_status_tr("netcfg.status.dns_apply_failed_323e14c7", "DNS 应用失败", "DNS apply failed");
                netcfg_append_log(netcfg_tr("netcfg.netcfg.ipv4_was_applied_but_dns_update_fail_74a4b62c", "IPv4 已应用，但 DNS 更新失败。", "IPv4 was applied, but DNS update failed."),
                                  NETCFG_COLOR_ERROR);
                netcfg_refresh_status();
                return;
            }
        }

        netcfg_refresh_status();
        netcfg_set_status_tr("netcfg.status.manual_ipv4_applied_881f237b", "手动 IPv4 已应用", "Manual IPv4 applied");
        netcfg_append_log(netcfg_tr("netcfg.netcfg.manual_ipv4_config_applied_82b7384b", "手动 IPv4 配置已应用。", "Manual IPv4 config applied."), NETCFG_COLOR_LOG);
        return;
    }

    netcfg_set_status_tr("netcfg.status.unknown_command_54e36d3b", "未知命令", "Unknown command");
    netcfg_append_log(netcfg_tr("netcfg.netcfg.unknown_command_9c4d6a28", "未知命令。", "Unknown command."), NETCFG_COLOR_ERROR);
}

static void netcfg_message_proc(UINT64 type, UINT64 hData, UINT64 lData)
{
    switch (type) {
    case MSG_CHAR:
        if ((char)lData >= ' ' && g_input_len < (int)sizeof(g_input) - 1) {
            g_input[g_input_len++] = (char)lData;
            g_input[g_input_len]   = '\0';
            g_need_redraw          = true;
        }
        break;
    case MSG_SPCHAR:
        if ((char)lData == '\b') {
            if (g_input_len > 0) {
                g_input[--g_input_len] = '\0';
                g_need_redraw          = true;
            }
        } else if ((char)lData == '\n') {
            if (g_startup_submit_guard > 0) {
                break;
            }
            netcfg_apply_command();
        }
        break;
    case MSG_MOVE:
        g_last_mouse_y = (int)lData;
        break;
    case MSG_ROLLER:
        if (g_last_mouse_y >= netcfg_log_panel_top() && g_last_mouse_y <= netcfg_log_panel_bottom()) {
            g_log_scroll_top -= (int)hData * NETCFG_SCROLL_STEP;
            netcfg_clamp_log_scroll();
        } else {
            g_status_scroll_top -= (int)hData * NETCFG_SCROLL_STEP;
            netcfg_clamp_status_scroll();
        }
        g_need_redraw = true;
        break;
    case MSG_RESIZE:
        g_width = hData;
        g_height = lData;
        netcfg_clamp_status_scroll();
        netcfg_clamp_log_scroll();
        g_need_redraw = true;
        break;
    default:
        break;
    }
}

static int netcfg_main_impl(int argc, char *argv[], char *envp[])
{
    (void)argc;
    (void)argv;
    (void)envp;

    XWINDOW window;
    g_language = xj380_read_language();
    netcfg_set_status_tr("netcfg.status.ready_7e9f0492", "就绪", "Ready");
    window.title  = netcfg_tr("netcfg.netcfg.network_config_82085106", "网络配置", "Network Config");
    window.width  = NETCFG_WIDTH;
    window.height = NETCFG_HEIGHT;
    window.sets   = XWIN_NORMAL | XWIN_SUPPORT_RESIZEABLE;

    xapi_CreateWindow(&g_window, &window);
    xapi_SetIcon(g_window, "/system/resources/icon/terminal.png");
    SetMsgPrcor(g_window, netcfg_message_proc);
    netcfg_log_serial((char *)"netcfg: window created\n");

    netcfg_append_log(netcfg_tr("netcfg.netcfg.ready_press_enter_to_apply_the_curre_e787ba15", "就绪。按 Enter 应用当前命令。", "Ready. Press Enter to apply the current command."),
                      NETCFG_COLOR_LOG);
    netcfg_append_log(netcfg_tr("netcfg.netcfg.dns_shortcuts_dns_ali_dns_ali2_52011b8a", "DNS 快捷命令：dns ali / dns ali2", "DNS shortcuts: dns ali / dns ali2"),
                      NETCFG_COLOR_LOG);
    netcfg_refresh_status();
    netcfg_render_window();

    while (true) {
        if (g_need_redraw) {
            netcfg_render_window();
        }
        if (g_startup_submit_guard > 0) {
            g_startup_submit_guard--;
        }
        xapi_Sleep(NETCFG_LOOP_SLEEP_MS);
    }

    return 0;
}

extern "C" int netcfg_main_cpp(int argc, char *argv[], char *envp[]) asm("_Z4mainiPPcS0_");
extern "C" int netcfg_main_cpp(int argc, char *argv[], char *envp[])
{
    return netcfg_main_impl(argc, argv, envp);
}
