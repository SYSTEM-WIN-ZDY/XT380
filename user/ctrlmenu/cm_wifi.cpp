// SPDX-License-Identifier: Apache-2.0
#include <x3api.h>
#include <xauth.h>
#include <xime.h>
#include <xnet_manager.h>
#include <xnet_wifi.h>
#include <xtext_layout.h>
#include <krlibc.h>
#include <errno.h>
#include "cm_proto.h"

namespace
{
constexpr unsigned PAGE_SIZE = 4;
constexpr int STATUS_HEIGHT = 90, ACTION_HEIGHT = 42, TITLE_HEIGHT = 36, ROW_HEIGHT = 60;
constexpr int DIALOG_HEIGHT = 264, DIALOG_PAD = 16, PASSWORD_TOP = 73, PASSWORD_FIELD_HEIGHT = 36;
constexpr int PASSWORD_HELP_TOP = 114, PASSWORD_HELP_HEIGHT = 48, AUTOCONNECT_TOP = 170, PASSWORD_BUTTON_TOP = 220;
constexpr UINT64 POLL_NS = 500000000ULL, PASSWORD_TIMEOUT_NS = 120000000000ULL;
constexpr UINT64 FIRST_KEY = 0x40000000ULL, LAST_KEY = 0x7fffffffULL, KEYS_PER_FRAME = 16;
constexpr UINT32 WHITE = 0xffffffff, DIM = 0xc8e5f5ff, ACCENT = 0x8feaffff, CARD = 0x173c58e8;
constexpr UINT32 DIALOG_BACKGROUND = 0x12324aff;
enum Control { AP_0 = 0, SCAN = PAGE_SIZE, DISCONNECT, PREVIOUS, NEXT, AUTOCONNECT, CANCEL_PASSWORD, SUBMIT_PASSWORD };
enum AddressState { WAITING_FOR_ADDRESS, HAS_ADDRESS, OTHER_INTERFACE };

XNetWifiStatus snapshot;
XNetResult status_error;
AddressState address_state;
const char *notice;
unsigned page;
UINT64 next_poll, input_after;
UINT64 keys = FIRST_KEY;
bool active_page, can_change;

struct PasswordDialog
{
    bool open, ready, invalid, autoconnect;
    UINT64 deadline;
    XNetWifiAccessPoint target;
    XNetWifiConnectDesc request;
} dialog;

const char *tr(const char *key)
{
    return xj380_tr_key_lang(read_settings_language(), key);
}

void erase_password()
{
    volatile uint8_t *bytes = dialog.request.password;
    for (unsigned i = 0; i < sizeof(dialog.request.password); ++i) bytes[i] = 0;
    dialog.request.password_bytes = 0;
}

void renew_keys()
{
    // Buttons may still be queued against the old paint transaction. Never
    // let a slot in a different scan or page inherit that event.
    keys = keys <= LAST_KEY - 2 * KEYS_PER_FRAME ? keys + KEYS_PER_FRAME : FIRST_KEY;
}

bool can_change_settings()
{
    XAccountInfo account = {};
    return xapi_GetAccountInfo(&account) != 0 || (account.permissions & XPERM_CS);
}

bool managed()
{
    return active_page && !status_error && snapshot.state >= XNET_WIFI_IDLE && snapshot.state <= XNET_WIFI_FAILED;
}

bool may_scan()
{
    return snapshot.state == XNET_WIFI_IDLE || snapshot.state == XNET_WIFI_FAILED;
}

bool may_join()
{
    return managed() && can_change && (may_scan() || snapshot.state == XNET_WIFI_CONNECTED);
}

bool may_disconnect()
{
    return snapshot.state == XNET_WIFI_CONNECTED || snapshot.state == XNET_WIFI_CONNECTING;
}

unsigned page_count()
{
    return snapshot.count ? (snapshot.count + PAGE_SIZE - 1) / PAGE_SIZE : 1;
}

unsigned row_count()
{
    unsigned used = page * PAGE_SIZE;
    unsigned count = snapshot.count > used ? snapshot.count - used : 0;
    return count < PAGE_SIZE ? count : PAGE_SIZE;
}

unsigned utf8_printable(const uint8_t *p, unsigned remaining)
{
    uint32_t first = p[0], code = first;
    unsigned size = 1;
    if (first >= 0x80)
    {
        size = first >= 0xc2 && first <= 0xdf ? 2 : first >= 0xe0 && first <= 0xef ? 3 :
               first >= 0xf0 && first <= 0xf4 ? 4 : 0;
        if (!size || size > remaining) return 0;
        code = first & (0x7f >> size);
        for (unsigned i = 1; i < size; ++i)
        {
            if ((p[i] & 0xc0) != 0x80) return 0;
            code = (code << 6) | (p[i] & 0x3f);
        }
        if ((size == 3 && code < 0x800) || (size == 4 && code < 0x10000) || code > 0x10ffff ||
            (code >= 0xd800 && code <= 0xdfff)) return 0;
    }
    // Escape control bytes, line separators and direction controls supplied
    // by the access point. Leave ordinary UTF-8 names readable.
    if (code < 0x20 || (code >= 0x7f && code <= 0x9f) || code == 0x61c ||
        (code >= 0x200b && code <= 0x200f) || (code >= 0x2028 && code <= 0x202e) ||
        (code >= 0x2060 && code <= 0x206f) || code == 0xfeff) return 0;
    return size;
}

const char *ssid_text(const XNetWifiAccessPoint &point, char (&text)[XNET_WIFI_MAX_SSID * 4 + 1])
{
    constexpr char hex[] = "0123456789ABCDEF";
    unsigned bytes = point.ssid_bytes <= sizeof(point.ssid) ? point.ssid_bytes : sizeof(point.ssid);
    if (!bytes) return tr("ctrlmenu.wifi.hidden_ssid");
    unsigned out = 0;
    for (unsigned i = 0; i < bytes;)
    {
        unsigned size = utf8_printable(point.ssid + i, bytes - i);
        if (point.ssid[i] == '\\')
        {
            text[out++] = '\\';
            text[out++] = '\\';
            ++i;
        }
        else if (size)
        {
            memcpy(text + out, point.ssid + i, size);
            out += size;
            i += size;
        }
        else
        {
            unsigned byte = point.ssid[i++];
            text[out++] = '\\';
            text[out++] = 'x';
            text[out++] = hex[byte >> 4];
            text[out++] = hex[byte & 15];
        }
    }
    text[out] = 0;
    return text;
}

bool is_target(const XNetWifiAccessPoint &point)
{
    return memcmp(snapshot.target.bssid, point.bssid, sizeof(point.bssid)) == 0;
}

void bssid_text(const XNetWifiAccessPoint &point, char (&text)[18])
{
    const uint8_t *b = point.bssid;
    snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X",
             unsigned(b[0]), unsigned(b[1]), unsigned(b[2]), unsigned(b[3]), unsigned(b[4]), unsigned(b[5]));
}

const char *status_key()
{
    if (!active_page) return "ctrlmenu.wifi.loading";
    if (status_error == -ENODEV || status_error == -ENOSYS || status_error == -EINVAL)
        return "ctrlmenu.wifi.driver_unavailable";
    if (status_error) return "ctrlmenu.wifi.status_unavailable";
    switch (snapshot.state)
    {
    case XNET_WIFI_NO_ADAPTER: return "ctrlmenu.wifi.no_adapter";
    case XNET_WIFI_UNSUPPORTED: return "ctrlmenu.wifi.unsupported_adapter";
    case XNET_WIFI_IDLE: return "ctrlmenu.wifi.idle";
    case XNET_WIFI_SCANNING: return "ctrlmenu.wifi.scanning";
    case XNET_WIFI_CONNECTING: return "ctrlmenu.wifi.connecting";
    case XNET_WIFI_DISCONNECTING: return "ctrlmenu.wifi.disconnecting";
    case XNET_WIFI_CONNECTED:
        if (address_state == HAS_ADDRESS) return "ctrlmenu.wifi.connected_ipv4";
        if (address_state == OTHER_INTERFACE) return "ctrlmenu.wifi.connected_other_interface";
        return "ctrlmenu.wifi.connected_waiting_ipv4";
    case XNET_WIFI_FAILED:
        switch (snapshot.error)
        {
        case XNET_WIFI_ERROR_FIRMWARE: return "ctrlmenu.wifi.error_firmware";
        case XNET_WIFI_ERROR_RADIO: return "ctrlmenu.wifi.error_radio";
        case XNET_WIFI_ERROR_SCAN: return "ctrlmenu.wifi.error_scan";
        case XNET_WIFI_ERROR_NOT_FOUND: return "ctrlmenu.wifi.error_not_found";
        case XNET_WIFI_ERROR_ASSOCIATION: return "ctrlmenu.wifi.error_association";
        case XNET_WIFI_ERROR_WPA: return "ctrlmenu.wifi.error_wpa";
        case XNET_WIFI_ERROR_LINK_LOST: return "ctrlmenu.wifi.error_link_lost";
        default: return "ctrlmenu.wifi.error_driver";
        }
    default: return "ctrlmenu.wifi.status_unavailable";
    }
}

const char *action_error(XNetResult result)
{
    switch (result)
    {
    case 0: return nullptr;
    case -EPERM:
    case -EACCES: return "ctrlmenu.wifi.permission_denied";
    case -EBUSY: return "ctrlmenu.wifi.busy";
    case -ESTALE:
    case -ENOENT: return "ctrlmenu.wifi.stale_scan";
    case -EOPNOTSUPP: return "ctrlmenu.wifi.unsupported_network";
    case -EISCONN: return "ctrlmenu.wifi.disconnect_to_scan";
    case -ENODEV: return "ctrlmenu.wifi.driver_unavailable";
    default: return "ctrlmenu.wifi.action_failed";
    }
}

const char *hint()
{
    if (notice) return notice;
    if (!status_error && snapshot.state == XNET_WIFI_CONNECTED)
    {
        if (snapshot.profile_error == XNET_WIFI_PROFILE_ERROR_UNSUPPORTED_FS)
            return "ctrlmenu.wifi.autoconnect_unsupported_fs";
        if (snapshot.profile_error == XNET_WIFI_PROFILE_ERROR_STORAGE)
            return "ctrlmenu.wifi.autoconnect_save_failed";
    }
    if (managed() && !can_change) return "ctrlmenu.wifi.permission_denied";
    if (snapshot.state == XNET_WIFI_CONNECTED) return "ctrlmenu.wifi.disconnect_to_scan";
    return nullptr;
}

AddressState read_address_state(const XNetWifiStatus &status)
{
    if (status.state != XNET_WIFI_CONNECTED || !status.interface_name[0]) return WAITING_FOR_ADDRESS;
    // V1 exposes one logical default interface. Never mistake the wired
    // interface's address for proof that the wireless interface has one.
    XNetInterfaceInfo info = {};
    info.size = sizeof(info);
    info.version = XNET_ABI_VERSION;
    if (xapi_NetGetInterfaceInfo(0, &info)) return WAITING_FOR_ADDRESS;
    if (strncmp(status.interface_name, info.name, sizeof(info.name))) return OTHER_INTERFACE;
    return (info.flags & (XNET_LINK_UP | XNET_ADDRESS_READY)) == (XNET_LINK_UP | XNET_ADDRESS_READY) ?
           HAS_ADDRESS : WAITING_FOR_ADDRESS;
}

void action_finished(XNetResult result)
{
    notice = action_error(result);
    if (result == -EACCES || result == -EPERM) can_change = false;
    // Invalidate queued clicks immediately, even before the next status read.
    renew_keys();
    next_poll = 0;
    ctrlmenu_invalidate(CM_CONTENT);
}

bool password_context(bool enable)
{
    XImeContext context = {};
    context.size = sizeof(context);
    context.version = XIME_ABI_VERSION;
    context.window = handle;
    context.flags = enable ? XIME_CONTEXT_PASSWORD : 0;
    return xapi_ImeSetContext(&context) == 0;
}

bool dialog_rect(int &x, int &y, int &width)
{
    width = (int)win_width - 24;
    if (width > 540) width = 540;
    x = ((int)win_width - width) / 2;
    y = ((int)win_height - DIALOG_HEIGHT) / 2;
    if (y < 104) y = 104;
    return width >= 216 && y + DIALOG_HEIGHT <= (int)win_height;
}

void open_password(const XNetWifiAccessPoint &point)
{
    int x, y, width;
    if (!dialog_rect(x, y, width))
    {
        notice = "ctrlmenu.wifi.password_unavailable";
        ctrlmenu_invalidate(CM_CONTENT);
        return;
    }
    if (!password_context(true))
    {
        notice = "ctrlmenu.wifi.password_unavailable";
        ctrlmenu_invalidate(CM_CONTENT);
        return;
    }
    erase_password();
    dialog.open = true;
    dialog.ready = dialog.invalid = false;
    dialog.autoconnect = snapshot.autoconnect_ssid_bytes == point.ssid_bytes && point.ssid_bytes &&
                         memcmp(snapshot.autoconnect_ssid, point.ssid, point.ssid_bytes) == 0;
    dialog.target = point;
    dialog.deadline = ctrlmenu_clock_ns() + PASSWORD_TIMEOUT_NS;
    dialog.request.size = sizeof(dialog.request);
    dialog.request.version = XNET_ABI_VERSION;
    dialog.request.scan_generation = snapshot.scan_generation;
    memcpy(dialog.request.bssid, point.bssid, sizeof(point.bssid));
    input_after = ctrlmenu_clock_ns();
    renew_keys();
    notice = nullptr;
    ctrlmenu_invalidate(CM_BODY);
}

void submit_password()
{
    dialog.request.reserved = dialog.autoconnect ? XNET_WIFI_CONNECT_SAVE_PROFILE :
                                                   XNET_WIFI_CONNECT_FORGET_PROFILE;
    XNetResult result = dialog.request.password_bytes < 8 ? -EINVAL : xapi_NetWifiConnect(&dialog.request);
    erase_password();
    input_after = ctrlmenu_clock_ns();
    if (result == -EINVAL)
    {
        dialog.invalid = true;
        ctrlmenu_invalidate(CM_WIFI_PASSWORD);
        return;
    }
    cm_wifi_modal_close();
    action_finished(result);
}

bool fits(int y, int height, int top, int bottom) { return y >= top && y + height <= bottom; }

int button_width(const char *label) { return xtext_metrics(XTEXT_FONT_UI, 10, label).advance_x + 22; }

void button(Control id, int x, int y, const char *label)
{
    ctrlmenu_control(XPAINT_BUTTON, keys + id, x, y, label);
}

void draw_point(int y, int left, int right, unsigned slot, const XNetWifiAccessPoint &point)
{
    HDLE surface = ctrlmenu_draw_handle();
    bool connected = snapshot.state == XNET_WIFI_CONNECTED && is_target(point);
    bool pending = snapshot.state == XNET_WIFI_CONNECTING && is_target(point);
    xapi_DrawRect(surface, left, y, right, y + ROW_HEIGHT - 6, connected ? 0x235c68ff : CARD, true);

    char name[XNET_WIFI_MAX_SSID * 4 + 1], bssid[18], details[160];
    bssid_text(point, bssid);
    const char *security = point.security == XNET_WIFI_WPA2_PERSONAL ? "WPA2-Personal" :
                           tr(point.security == XNET_WIFI_OPEN ? "ctrlmenu.wifi.open_network" : "ctrlmenu.wifi.protected");
    const char *suffix = connected ? tr("ctrlmenu.wifi.connected_badge") :
                         pending ? tr("ctrlmenu.wifi.connecting_badge") :
                         !point.connectable ? tr("ctrlmenu.wifi.unsupported_network") : "";
    char signal[20] = {};
    if (point.rssi_dbm != -256) snprintf(signal, sizeof(signal), "  ·  %d dBm", int(point.rssi_dbm));
    snprintf(details, sizeof(details), "%s  ·  %s%s%s%s", bssid, security, signal, *suffix ? "  ·  " : "", suffix);

    int pad = 12, text_width = right - left - 2 * pad;
    if (may_join() && point.connectable && !connected)
    {
        const char *label = tr("ctrlmenu.wifi.connect");
        int width = button_width(label);
        if (text_width >= width + 60)
        {
            button(static_cast<Control>(AP_0 + slot), right - pad - width, y + 14, label);
            text_width -= width + pad;
        }
    }
    xtext_draw_ui_rect(surface, left + pad, y + 2, text_width, 26, ssid_text(point, name), 13, WHITE,
                       XTEXT_ALIGN_LEFT, 10);
    xtext_draw_ui_rect(surface, left + pad, y + 28, text_width, 23, details, 10, DIM,
                       XTEXT_ALIGN_LEFT, 8);
}
}

bool cm_wifi_tick(UINT64 now, bool visible)
{
    if (dialog.open)
    {
        int x, y, width;
        if (now >= dialog.deadline || !dialog_rect(x, y, width))
        {
            cm_wifi_modal_close();
            notice = "ctrlmenu.wifi.password_expired";
        }
    }
    if (!visible)
    {
        if (active_page) renew_keys();
        if (dialog.open) cm_wifi_modal_close();
        active_page = false;
        return false;
    }
    bool entering = !active_page;
    if (entering)
    {
        active_page = true;
        can_change = can_change_settings();
        next_poll = 0;
        page = 0;
        notice = nullptr;
    }
    if (now < next_poll) return false;
    next_poll = now + POLL_NS;

    XNetWifiStatus next = {};
    next.size = sizeof(next);
    next.version = XNET_ABI_VERSION;
    XNetResult error = xapi_NetWifiGetStatus(&next);
    if (!error && next.count > XNET_WIFI_MAX_APS) error = -EINVAL;
    if (error) next = {};
    auto address = read_address_state(next);
    bool new_scan = next.scan_generation != snapshot.scan_generation;
    bool link_changed = next.state != snapshot.state || address != address_state;
    if (entering || new_scan || link_changed || error != status_error || memcmp(&next, &snapshot, sizeof(next)))
    {
        snapshot = next;
        status_error = error;
        address_state = address;
        if (page >= page_count()) page = page_count() - 1;
        if (dialog.open && (!may_join() || new_scan || error))
        {
            cm_wifi_modal_close();
            notice = "ctrlmenu.wifi.stale_scan";
        }
        // Keep the modal buttons stable if a status update arrived behind it.
        if (!dialog.open) renew_keys();
        ctrlmenu_invalidate(CM_CONTENT);
    }
    return link_changed;
}

int cm_wifi_height()
{
    int height = STATUS_HEIGHT + (hint() ? ACTION_HEIGHT : 0);
    if (!managed()) return height;
    height += TITLE_HEIGHT + ACTION_HEIGHT; // Heading and scan/disconnect toolbar.
    if (!snapshot.count) return height + TITLE_HEIGHT;
    if (page_count() > 1) height += ACTION_HEIGHT;
    // Keep the following settings at the same offset on every page of a scan.
    return height + (page_count() > 1 ? PAGE_SIZE : row_count()) * ROW_HEIGHT;
}

void cm_wifi_draw(int y, int left, int right, int top, int bottom)
{
    int width = right - left, pad = 12;
    if (width <= 2 * pad) return;
    HDLE surface = ctrlmenu_draw_handle();
    if (fits(y, STATUS_HEIGHT, top, bottom))
    {
        xapi_DrawRect(surface, left, y, right, y + STATUS_HEIGHT - 4, CARD, true);
        char adapter[sizeof(snapshot.adapter) + 1];
        memcpy(adapter, snapshot.adapter, sizeof(snapshot.adapter));
        adapter[sizeof(snapshot.adapter)] = 0;
        char name[XNET_WIFI_MAX_SSID * 4 + 1], title[192];
        if (snapshot.target.ssid_bytes)
            snprintf(title, sizeof(title), "%s  ·  %s", adapter, ssid_text(snapshot.target, name));
        else
            snprintf(title, sizeof(title), "%s", *adapter ? adapter : "Wi-Fi");
        xtext_draw_ui_rect(surface, left + pad, y + 6, width - 2 * pad, 27, title, 14, WHITE,
                           XTEXT_ALIGN_LEFT, 10);
        xtext_draw_ui_wrapped_rect(surface, left + pad, y + 34, width - 2 * pad, 48, tr(status_key()), 11, DIM, 9);
    }
    y += STATUS_HEIGHT;
    if (const char *key = hint())
    {
        if (fits(y, ACTION_HEIGHT, top, bottom))
            xtext_draw_ui_wrapped_rect(surface, left, y, width, ACTION_HEIGHT, tr(key), 11, ACCENT, 9);
        y += ACTION_HEIGHT;
    }
    if (!managed()) return;

    if (can_change && fits(y, ACTION_HEIGHT, top, bottom))
    {
        const char *label = may_scan() ? tr("ctrlmenu.wifi.scan") :
                            snapshot.state == XNET_WIFI_CONNECTING ? tr("ctrlmenu.wifi.cancel_connection") :
                            snapshot.state == XNET_WIFI_CONNECTED ? tr("ctrlmenu.wifi.disconnect") : nullptr;
        if (label && button_width(label) <= width) button(may_scan() ? SCAN : DISCONNECT, left, y + 8, label);
    }
    y += ACTION_HEIGHT;
    if (fits(y, TITLE_HEIGHT, top, bottom))
        xtext_draw_ui_rect(surface, left, y, width, TITLE_HEIGHT, tr("ctrlmenu.wifi.networks"), 14, WHITE);
    y += TITLE_HEIGHT;
    if (!snapshot.count)
    {
        if (fits(y, TITLE_HEIGHT, top, bottom))
            xtext_draw_ui_rect(surface, left, y, width, TITLE_HEIGHT,
                               tr(snapshot.scan_generation ? "ctrlmenu.wifi.empty" : "ctrlmenu.wifi.no_scan"), 11, DIM);
        return;
    }
    if (page_count() > 1)
    {
        if (fits(y, ACTION_HEIGHT, top, bottom))
        {
            const char *prev = tr("ctrlmenu.wifi.previous"), *next = tr("ctrlmenu.wifi.next");
            int prev_space = button_width(prev) + 8, next_space = button_width(next) + 8;
            const int count_width = 62;
            char count[16];
            snprintf(count, sizeof(count), "%u / %u", page + 1, page_count());
            if (prev_space + count_width + next_space <= width)
            {
                if (page) button(PREVIOUS, left, y + 8, prev);
                xtext_draw_ui_rect(surface, left + prev_space, y, count_width, ACTION_HEIGHT, count, 10, DIM,
                                   XTEXT_ALIGN_CENTER);
                if (page + 1 < page_count()) button(NEXT, left + prev_space + count_width, y + 8, next);
            }
        }
        y += ACTION_HEIGHT;
    }
    for (unsigned i = 0; i < row_count(); ++i, y += ROW_HEIGHT)
        if (fits(y, ROW_HEIGHT, top, bottom)) draw_point(y, left, right, i, snapshot.points[page * PAGE_SIZE + i]);
}

bool cm_wifi_control(UINT64 id)
{
    if (id < FIRST_KEY || id > LAST_KEY) return false;
    if (!ctrlmenu_settings_network_visible() || !managed() || id < keys || id >= keys + KEYS_PER_FRAME) return true;
    UINT64 action = id - keys;
    if ((action == PREVIOUS && page) || (action == NEXT && page + 1 < page_count()))
    {
        page = action == PREVIOUS ? page - 1 : page + 1;
        renew_keys();
        ctrlmenu_invalidate(CM_CONTENT);
    }
    else if (action == SCAN && can_change && may_scan())
        action_finished(xapi_NetWifiScan());
    else if (action == DISCONNECT && can_change && may_disconnect())
        action_finished(xapi_NetWifiDisconnect());
    else if (action < row_count() && may_join())
    {
        const auto &point = snapshot.points[page * PAGE_SIZE + action];
        if (point.connectable && !(snapshot.state == XNET_WIFI_CONNECTED && is_target(point)))
            open_password(point);
    }
    return true;
}

bool cm_wifi_modal_active() { return dialog.open; }
bool cm_wifi_stale_event(UINT64 timestamp) { return input_after && timestamp <= input_after; }

void cm_wifi_modal_committed()
{
    if (!dialog.open || dialog.ready) return;
    // Accept keys only once the visible frame has removed all native inputs.
    dialog.ready = true;
    input_after = ctrlmenu_clock_ns();
}

void cm_wifi_modal_close()
{
    erase_password();
    if (!dialog.open) return;
    (void)password_context(false);
    dialog.open = dialog.ready = false;
    input_after = ctrlmenu_clock_ns();
    next_poll = 0;
    renew_keys();
    ctrlmenu_invalidate(CM_BODY);
}

bool cm_wifi_modal_event(UINT64 type, UINT64 id, UINT64 value)
{
    if (!dialog.open || type == MSG_RESIZE) return false;
    if (ctrlmenu_clock_ns() >= dialog.deadline)
    {
        cm_wifi_modal_close();
        notice = "ctrlmenu.wifi.password_expired";
        return true;
    }
    if (!dialog.ready) return true;
    if (type == MSG_CRL)
    {
        if (id == keys + AUTOCONNECT)
        {
            dialog.autoconnect = value != 0;
            ctrlmenu_invalidate(CM_BODY);
        }
        else if (id == keys + CANCEL_PASSWORD) cm_wifi_modal_close();
        else if (id == keys + SUBMIT_PASSWORD) submit_password();
    }
    else if (type == MSG_CHAR || type == MSG_SPCHAR)
    {
        if (value == XKEY_ESC || value == 27) cm_wifi_modal_close();
        else if (value == XKEY_ENTER || value == '\n' || value == '\r') submit_password();
        else
        {
            auto &length = dialog.request.password_bytes;
            if ((value == XKEY_BACKSPACE || value == '\b') && length)
                dialog.request.password[--length] = 0;
            else if (((type == MSG_CHAR && value >= 32 && value <= 126) || value == XKEY_SPACE) &&
                     length < sizeof(dialog.request.password))
                dialog.request.password[length++] = value == XKEY_SPACE ? ' ' : (uint8_t)value;
            else return true;
            dialog.invalid = false;
            ctrlmenu_invalidate(CM_WIFI_PASSWORD);
        }
    }
    return true;
}

bool cm_wifi_password_paint(int &x, int &y, int &width, int &height)
{
    if (!dialog.open || !dialog_rect(x, y, width)) return false;
    x += DIALOG_PAD;
    y += PASSWORD_TOP;
    width -= 2 * DIALOG_PAD;
    height = PASSWORD_HELP_TOP - PASSWORD_TOP + PASSWORD_HELP_HEIGHT;
    HDLE surface = ctrlmenu_draw_handle();
    xapi_DrawRect(surface, x, y, x + width, y + PASSWORD_FIELD_HEIGHT, 0x1d4c69ff, true);
    char masked[XNET_WIFI_MAX_PASSWORD + 1] = {};
    memset(masked, '*', dialog.request.password_bytes);
    xtext_draw_ui_rect(surface, x + 6, y, width - 12, PASSWORD_FIELD_HEIGHT, masked, 14, WHITE,
                       XTEXT_ALIGN_LEFT, 8);
    const int help_y = y + PASSWORD_HELP_TOP - PASSWORD_TOP;
    xapi_DrawRect(surface, x, help_y, x + width, y + height, DIALOG_BACKGROUND, true);
    xtext_draw_ui_wrapped_rect(surface, x, help_y, width, PASSWORD_HELP_HEIGHT,
                               tr(dialog.invalid ? "ctrlmenu.wifi.invalid_password" : "ctrlmenu.wifi.password_help"),
                               11, DIM, 9);
    return true;
}

void cm_wifi_modal_paint()
{
    ctrlmenu_reset_controls();
    int x, y, width;
    if (!dialog_rect(x, y, width)) return;
    HDLE surface = ctrlmenu_draw_handle();
    constexpr int pad = DIALOG_PAD;
    int content = width - 2 * pad;
    xapi_DrawRect(surface, x, y, x + width, y + DIALOG_HEIGHT, DIALOG_BACKGROUND, true);
    xtext_draw_ui_rect(surface, x + pad, y + 6, content, 32, tr("ctrlmenu.wifi.password"), 17, WHITE);
    char safe[XNET_WIFI_MAX_SSID * 4 + 1], bssid[18], network[160];
    bssid_text(dialog.target, bssid);
    snprintf(network, sizeof(network), "%s  ·  %s", ssid_text(dialog.target, safe), bssid);
    xtext_draw_ui_rect(surface, x + pad, y + 40, content, 28, network, 12, ACCENT, XTEXT_ALIGN_LEFT, 9);
    int password_x, password_y, password_width, password_height;
    cm_wifi_password_paint(password_x, password_y, password_width, password_height);
    XPaintControl *autoconnect = ctrlmenu_control(XPAINT_CHECKBOX, keys + AUTOCONNECT, x + pad,
                                                 y + AUTOCONNECT_TOP);
    if (autoconnect)
    {
        autoconnect->width = 18;
        autoconnect->height = 18;
        autoconnect->value = dialog.autoconnect;
    }
    xtext_draw_ui_rect(surface, x + pad + 28, y + AUTOCONNECT_TOP - 3, content - 28, 24,
                       tr("ctrlmenu.wifi.autoconnect"), 11, WHITE);
    const char *cancel = tr("ctrlmenu.wifi.cancel"), *connect = tr("ctrlmenu.wifi.connect");
    int cancel_x = x + width - pad - button_width(cancel);
    int submit_x = cancel_x - 8 - button_width(connect);
    if (submit_x >= x + pad)
    {
        button(CANCEL_PASSWORD, cancel_x, y + PASSWORD_BUTTON_TOP, cancel);
        button(SUBMIT_PASSWORD, submit_x, y + PASSWORD_BUTTON_TOP, connect);
    }
}
