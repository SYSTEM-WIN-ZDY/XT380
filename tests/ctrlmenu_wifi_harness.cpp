// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "permission_types.h"
#include "xauth.h"
#include "xime.h"
#include "xnet_manager.h"
#include "xnet_wifi.h"
#include "xpaint.h"

using UINT64 = uint64_t;
using UINT32 = uint32_t;
using HDLE = uint64_t;
static HDLE handle = 7;
static UINT64 now = 1, win_width = 1024, win_height = 768;
enum { CM_BODY = 2, CM_CONTENT = 8, CM_WIFI_PASSWORD = 16, XTEXT_FONT_UI, XTEXT_ALIGN_LEFT, XTEXT_ALIGN_CENTER };
enum { MSG_CHAR, MSG_SPCHAR, MSG_LBUTTON, MSG_CRL, MSG_RESIZE, MSG_ROLLER };
enum { XKEY_ESC = 128, XKEY_BACKSPACE, XKEY_ENTER, XKEY_SPACE };
static unsigned reads, scans, disconnects, joins, damage;
static bool visible, protected_context, authorized = true;
static uint8_t expected_profile_flag, last_profile_flag;
static XNetWifiStatus radio;
static XNetInterfaceInfo interface_info;
static XNetResult status_result;
static std::vector<std::string> painted;
static std::vector<XPaintControl> controls;

void xapi_OutputSerial(char *text)
{
    (void)text;
}

int64_t xapi_GetAccountInfo(XAccountInfo *account)
{
    account->permissions = authorized ? unsigned(XPERM_CS) : 0U;
    return 0;
}

XImeResult xapi_ImeSetContext(const XImeContext *context)
{
    assert(context->window == handle);
    protected_context = context->flags == XIME_CONTEXT_PASSWORD;
    return 0;
}

XNetResult xapi_NetWifiGetStatus(XNetWifiStatus *status)
{
    assert(visible);
    assert(status->size == sizeof(*status) && status->version == XNET_ABI_VERSION);
    ++reads;
    if (!status_result) *status = radio;
    return status_result;
}

XNetResult xapi_NetWifiScan()
{
    ++scans;
    radio.state = XNET_WIFI_SCANNING;
    return 0;
}

XNetResult xapi_NetWifiDisconnect()
{
    ++disconnects;
    radio.state = XNET_WIFI_DISCONNECTING;
    return 0;
}

XNetResult xapi_NetWifiConnect(const XNetWifiConnectDesc *request)
{
    ++joins;
    assert(request->scan_generation == radio.scan_generation);
    // Both rows have the same SSID; only the second BSSID was clicked.
    assert(!memcmp(request->bssid, radio.points[1].bssid, sizeof(request->bssid)));
    assert(protected_context && request->password_bytes == 11 && !memcmp(request->password, "some secret", 11));
    assert(request->reserved == expected_profile_flag);
    last_profile_flag = request->reserved;
    radio.state = XNET_WIFI_CONNECTING;
    radio.target = radio.points[1];
    return 0;
}

XNetResult xapi_NetGetInterfaceInfo(XNetInterfaceId id, XNetInterfaceInfo *info)
{
    assert(id == 0 && info->size == sizeof(*info) && info->version == XNET_ABI_VERSION);
    *info = interface_info;
    return 0;
}

static int read_settings_language() { return 0; }
static const char *xj380_tr_key_lang(int, const char *key) { return key; }
static UINT64 ctrlmenu_clock_ns() { return now; }
static bool ctrlmenu_settings_network_visible() { return visible; }
static void ctrlmenu_invalidate(unsigned bits) { damage |= bits; }
static HDLE ctrlmenu_draw_handle() { return 1; }
static void ctrlmenu_reset_controls() { controls.clear(); }
static XPaintControl *ctrlmenu_control(unsigned type, UINT64 key, int x, int y, const char *text = NULL)
{
    assert(type == XPAINT_BUTTON || type == XPAINT_CHECKBOX);
    assert(type == XPAINT_CHECKBOX || key <= 0x7fffffffULL);
    int height = type == XPAINT_CHECKBOX ? 18 : 24;
    assert(x >= 0 && y >= 0 && x < (int)win_width && y + height <= (int)win_height);
    for (const auto &control : controls) assert(key != control.key);
    auto &control = controls.emplace_back();
    control.key = key;
    control.type = type;
    if (text) strcpy(control.text, text);
    return &control;
}

static void xapi_DrawRect(HDLE, int, int, int, int, uint32_t, bool) {}
static void xtext_draw_ui_rect(HDLE, int, int, int, int, const char *text, int, uint32_t,
                               int = XTEXT_ALIGN_LEFT, int = 0)
{
    painted.emplace_back(text);
}
static void xtext_draw_ui_wrapped_rect(HDLE, int, int, int, int, const char *text, int, uint32_t, int)
{
    painted.emplace_back(text);
}
struct FakeMetrics { int advance_x; };
static FakeMetrics xtext_metrics(unsigned, unsigned, const char *text) { return {int(strlen(text) * 5)}; }

void cm_wifi_modal_close();
#include "cm_wifi_production.inc"

static void draw()
{
    controls.clear();
    painted.clear();
    if (cm_wifi_modal_active()) cm_wifi_modal_paint();
    else cm_wifi_draw(132, 340, 990, 132, 756);
}

static bool shows(const char *text)
{
    for (const auto &label : painted) if (label.find(text) != std::string::npos) return true;
    return false;
}

static UINT64 button_key(const char *suffix, unsigned index = 0)
{
    std::string label = std::string("ctrlmenu.wifi.") + suffix;
    for (const auto &item : controls)
        if (item.text == label && index-- == 0) return item.key;
    return 0;
}

static XPaintControl *autoconnect_control()
{
    for (auto &item : controls)
        if (item.type == XPAINT_CHECKBOX) return &item;
    return nullptr;
}

static void tick()
{
    now += 1000000000;
    cm_wifi_tick(now, visible);
    draw();
}

static void fill_password()
{
    for (const char *p = "some secret"; *p; ++p)
        assert(cm_wifi_modal_event(*p == ' ' ? MSG_SPCHAR : MSG_CHAR, 0, *p == ' ' ? int(XKEY_SPACE) : int(*p)));
}

static void secrets_cleared()
{
    assert(dialog.request.password_bytes == 0);
    for (auto byte : dialog.request.password) assert(byte == 0);
}

static void open_second_row(bool expect_autoconnect = false)
{
    auto button = button_key("connect", 1);
    assert(button && cm_wifi_control(button) && cm_wifi_modal_active() && protected_context);
    draw();
    assert(shows("02:00:00:00:00:02"));
    assert(autoconnect_control() && autoconnect_control()->value == expect_autoconnect);
    cm_wifi_modal_committed();
    assert(cm_wifi_stale_event(now) && !cm_wifi_stale_event(now + 1));
}

int main()
{
    tick();
    assert(!reads);
    visible = true;
    status_result = -ENODEV;
    tick();
    assert(shows("ctrlmenu.wifi.driver_unavailable") && controls.empty());
    status_result = 0;
    tick();
    assert(shows("ctrlmenu.wifi.no_adapter") && controls.empty());
    radio.state = XNET_WIFI_UNSUPPORTED;
    strcpy(radio.adapter, "Intel AX210");
    tick();
    assert(shows("Intel AX210") && shows("ctrlmenu.wifi.unsupported_adapter") && controls.empty());
    radio.state = XNET_WIFI_IDLE;
    strcpy(radio.adapter, "Intel 8260");
    auto update = [&] {
        radio.count = 5;
        ++radio.scan_generation;
        for (unsigned i = 0; i < radio.count; ++i)
        {
            auto &point = radio.points[i];
            point.connectable = 1;
            point.security = XNET_WIFI_WPA2_PERSONAL;
            point.rssi_dbm = -45;
            point.bssid[0] = 2;
            point.bssid[5] = i + 1;
            const char name[] = "Wi-Fi\n\xff测试";
            memcpy(point.ssid, name, sizeof(name) - 1);
            point.ssid_bytes = sizeof(name) - 1;
        }
    };
    update();
    tick();
    assert(shows("Wi-Fi\\x0A\\xFF测试") && shows("WPA2-Personal") && shows("-45 dBm"));
    auto stale = button_key("connect", 1), next = button_key("next");
    assert(stale && next && cm_wifi_control(next));
    draw();
    assert(shows("02:00:00:00:00:05") && cm_wifi_control(stale) && !cm_wifi_modal_active());
    assert(cm_wifi_control(button_key("previous")));
    draw();
    stale = button_key("connect", 1);
    ++radio.scan_generation;
    tick();
    assert(cm_wifi_control(stale) && !cm_wifi_modal_active());
    damage = 0;
    tick();
    assert(!damage);

    authorized = false;
    visible = false;
    tick();
    visible = true;
    tick();
    assert(shows("ctrlmenu.wifi.permission_denied") && !button_key("connect") && !button_key("scan"));
    authorized = true;
    visible = false;
    tick();
    visible = true;
    tick();
    assert(cm_wifi_control(button_key("scan")) && scans == 1);
    tick();
    assert(shows("ctrlmenu.wifi.scanning") && !button_key("connect"));
    radio.state = XNET_WIFI_IDLE;
    update();
    tick();

    open_second_row();
    damage = 0;
    assert(cm_wifi_modal_event(MSG_SPCHAR, 0, XKEY_BACKSPACE) && !damage);
    const auto submit_key = button_key("connect");
    UINT64 checkbox_key = autoconnect_control()->key;
    assert(cm_wifi_modal_event(MSG_CRL, checkbox_key, 1));
    draw();
    assert(autoconnect_control() && autoconnect_control()->value == 1);
    damage = 0;
    fill_password();
    assert(damage == CM_WIFI_PASSWORD);
    painted.clear();
    int x, y, width, height;
    assert(cm_wifi_password_paint(x, y, width, height));
    assert(x >= 0 && y >= 122 && x + width <= int(win_width) && height < 232);
    assert(painted.size() == 2 && !shows("some secret") && shows("***********"));
    assert(button_key("connect") == submit_key);
    draw();
    assert(!shows("some secret") && shows("***********"));
    assert(cm_wifi_modal_event(MSG_ROLLER, 0, 0));
    assert(cm_wifi_modal_event(MSG_CRL, button_key("cancel"), 0));
    assert(!protected_context && !cm_wifi_modal_active() && !joins);
    secrets_cleared();
    draw();
    open_second_row();
    fill_password();
    now += 120000000000ULL;
    assert(cm_wifi_modal_event(MSG_SPCHAR, 0, XKEY_ENTER) && !joins);
    secrets_cleared();
    draw();
    assert(shows("ctrlmenu.wifi.password_expired"));
    open_second_row();
    fill_password();
    ++radio.scan_generation;
    tick();
    assert(!cm_wifi_modal_active() && !joins && shows("ctrlmenu.wifi.stale_scan"));
    secrets_cleared();

    open_second_row();
    checkbox_key = autoconnect_control()->key;
    assert(cm_wifi_modal_event(MSG_CRL, checkbox_key, 1));
    draw();
    assert(autoconnect_control() && autoconnect_control()->value == 1);
    assert(cm_wifi_modal_event(MSG_SPCHAR, 0, XKEY_ENTER) && !joins);
    draw();
    assert(shows("ctrlmenu.wifi.invalid_password"));
    fill_password();
    expected_profile_flag = XNET_WIFI_CONNECT_SAVE_PROFILE;
    assert(cm_wifi_modal_event(MSG_CRL, button_key("connect"), 0) && joins == 1);
    assert(last_profile_flag == XNET_WIFI_CONNECT_SAVE_PROFILE);
    secrets_cleared();
    tick();
    assert(shows("ctrlmenu.wifi.connecting") && button_key("cancel_connection"));
    radio.state = XNET_WIFI_FAILED;
    radio.error = XNET_WIFI_ERROR_WPA;
    radio.target = {};
    tick();
    assert(shows("ctrlmenu.wifi.error_wpa"));
    radio.autoconnect_ssid_bytes = radio.points[1].ssid_bytes;
    memcpy(radio.autoconnect_ssid, radio.points[1].ssid, radio.points[1].ssid_bytes);
    tick();
    open_second_row(true);
    assert(autoconnect_control() && autoconnect_control()->value == 1);
    checkbox_key = autoconnect_control()->key;
    assert(cm_wifi_modal_event(MSG_CRL, checkbox_key, 0));
    draw();
    assert(autoconnect_control() && autoconnect_control()->value == 0);
    fill_password();
    expected_profile_flag = XNET_WIFI_CONNECT_FORGET_PROFILE;
    assert(cm_wifi_modal_event(MSG_SPCHAR, 0, XKEY_ENTER) && joins == 2);
    assert(last_profile_flag == XNET_WIFI_CONNECT_FORGET_PROFILE);
    secrets_cleared();
    radio.state = XNET_WIFI_CONNECTED;
    strcpy(radio.interface_name, "wlan0");
    strcpy(interface_info.name, "eth0");
    interface_info.flags = XNET_LINK_UP | XNET_ADDRESS_READY;
    tick();
    assert(shows("ctrlmenu.wifi.connected_other_interface") && !shows("ctrlmenu.wifi.connected_ipv4"));
    strcpy(interface_info.name, "wlan0");
    interface_info.flags = XNET_LINK_UP;
    tick();
    assert(shows("ctrlmenu.wifi.connected_waiting_ipv4"));
    interface_info.flags |= XNET_ADDRESS_READY;
    tick();
    assert(shows("ctrlmenu.wifi.connected_ipv4") && shows("ctrlmenu.wifi.disconnect_to_scan"));
    radio.profile_error = XNET_WIFI_PROFILE_ERROR_UNSUPPORTED_FS;
    tick();
    assert(shows("ctrlmenu.wifi.connected_ipv4") && shows("ctrlmenu.wifi.autoconnect_unsupported_fs"));
    assert(!shows("ctrlmenu.wifi.autoconnect_save_failed"));
    radio.profile_error = XNET_WIFI_PROFILE_ERROR_STORAGE;
    tick();
    assert(shows("ctrlmenu.wifi.connected_ipv4") && shows("ctrlmenu.wifi.autoconnect_save_failed"));
    assert(cm_wifi_control(button_key("disconnect")) && disconnects == 1);
    tick();
    assert(shows("ctrlmenu.wifi.disconnecting"));
    assert(!shows("ctrlmenu.wifi.autoconnect_save_failed"));
    puts("Wi-Fi panel: snapshots, BSSID selection, automatic connection checkbox, stale input, permissions and link status passed");
}
