#pragma once

#include <stdint.h>
#include <string.h>

enum DockNetworkState
{
    DOCK_NETWORK_UNKNOWN,
    DOCK_NETWORK_OFFLINE,
    DOCK_NETWORK_CONNECTING,
    DOCK_NETWORK_ONLINE_ETHERNET,
    DOCK_NETWORK_ONLINE_WIFI,
};

static inline bool dock_network_read_value(const char *text, const char *section, const char *key,
                                           char *value, size_t capacity)
{
    if (!text || !section || !key || !value || !capacity) return false;

    const size_t section_length = strlen(section);
    const size_t key_length = strlen(key);
    bool in_section = false;
    bool found = false;
    value[0] = '\0';

    while (*text)
    {
        const char *line = text;
        while (*text && *text != '\r' && *text != '\n') ++text;
        const size_t line_length = (size_t)(text - line);
        while (*text == '\r' || *text == '\n') ++text;

        if (line_length >= 2 && line[0] == '[' && line[line_length - 1] == ']')
        {
            in_section = line_length == section_length + 2 &&
                         memcmp(line + 1, section, section_length) == 0;
            continue;
        }
        if (!in_section || line_length <= key_length || memcmp(line, key, key_length) != 0 ||
            line[key_length] != '=')
            continue;

        const size_t value_length = line_length - key_length - 1;
        if (found || !value_length || value_length >= capacity) return false;
        memcpy(value, line + key_length + 1, value_length);
        value[value_length] = '\0';
        found = true;
    }
    return found;
}

static inline bool dock_network_named_interface(const char *name, char kind)
{
    return name[0] == kind && name[1] >= '0' && name[1] <= '9' && name[2] == '\0';
}

static inline DockNetworkState dock_parse_network_status(const char *text)
{
    char interface[16] = {};
    char device_state[24] = {};
    char connectivity_state[16] = {};
    const bool have_interface = dock_network_read_value(text, "device", "interface", interface, sizeof(interface));
    const bool have_device_state = dock_network_read_value(text, "device", "state", device_state, sizeof(device_state));
    const bool have_connectivity = dock_network_read_value(text, "connectivity", "state", connectivity_state,
                                                            sizeof(connectivity_state));

    if ((have_device_state && (!strcmp(device_state, "connected") || !strcmp(device_state, "configuring") ||
                               !strcmp(device_state, "starting") || !strcmp(device_state, "disconnected"))) ||
        (have_connectivity && (!strcmp(connectivity_state, "full") || !strcmp(connectivity_state, "none"))))
    {
        if ((have_device_state && (!strcmp(device_state, "configuring") || !strcmp(device_state, "starting"))))
            return DOCK_NETWORK_CONNECTING;
        if ((have_device_state && !strcmp(device_state, "disconnected")) ||
            (have_connectivity && !strcmp(connectivity_state, "none")))
            return DOCK_NETWORK_OFFLINE;

        const bool connected = (have_device_state && !strcmp(device_state, "connected")) ||
                               (have_connectivity && !strcmp(connectivity_state, "full"));
        if (connected && have_interface)
        {
            if (dock_network_named_interface(interface, 'e')) return DOCK_NETWORK_ONLINE_ETHERNET;
            if (dock_network_named_interface(interface, 'w')) return DOCK_NETWORK_ONLINE_WIFI;
        }
    }
    return DOCK_NETWORK_UNKNOWN;
}

static inline const char *dock_network_icon_path(DockNetworkState state)
{
    if (state == DOCK_NETWORK_ONLINE_ETHERNET) return "/system/resources/icon/net_full.png";
    if (state == DOCK_NETWORK_ONLINE_WIFI) return "/system/resources/icon/wifi.png";
    return "/system/resources/icon/net_blank.png";
}
