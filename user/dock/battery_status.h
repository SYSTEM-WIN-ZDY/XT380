#pragma once

#include <stdint.h>

struct DockBatteryStatus
{
    bool     present;
    bool     valid;
    uint32_t percent;
    bool     charging;
};

// Match complete keys and bounded decimal fields, so a partial read or an
// unsupported protocol never turns an unknown charge into a red 0% battery.
static inline bool dock_battery_field(const char *text, const char *key, int *result)
{
    bool found = false;
    while (*text)
    {
        const char *line = text;
        while (*text && *text != '\n') ++text;
        const char *end = text;
        if (*text) ++text;
        const char *name = key;
        while (*name && line < end && *line == *name) { ++line; ++name; }
        if (*name || line == end || *line++ != '=') continue;
        if (found || line == end) return false;
        bool negative = *line == '-';
        if (negative) ++line;
        if (line == end) return false;
        unsigned value = 0;
        for (; line != end; ++line)
        {
            if (*line < '0' || *line > '9' || value > 100) return false;
            value = value * 10 + (unsigned)(*line - '0');
        }
        if (value > 100) return false;
        *result = negative ? -(int)value : (int)value;
        found = true;
    }
    return found;
}

static inline bool dock_parse_battery_status(const char *text, DockBatteryStatus *status)
{
    if (!text || !status) return false;
    const char *end = text;
    while (*end) ++end;
    if (end == text || end[-1] != '\n') return false;
    int version = 0, present = 0, valid = 0, percent = -1;
    if (!dock_battery_field(text, "version", &version) || version != 1 ||
        !dock_battery_field(text, "present", &present) || (present != 0 && present != 1) ||
        !dock_battery_field(text, "valid", &valid) || (valid != 0 && valid != 1) ||
        !dock_battery_field(text, "capacity_percent", &percent) ||
        (valid && (!present || percent < 0)) || (!valid && percent != -1))
        return false;
    status->present = present != 0;
    status->valid   = valid != 0;
    status->percent = valid ? (uint32_t)percent : 0;
    // Invalid snapshots can still carry an old charging flag.
    int charging = 0;
    status->charging = status->valid && dock_battery_field(text, "charging", &charging) && charging == 1;
    return true;
}

enum DockBatteryLevel
{
    DOCK_BATTERY_UNKNOWN,
    DOCK_BATTERY_GREEN,
    DOCK_BATTERY_ORANGE,
    DOCK_BATTERY_RED,
};

static inline DockBatteryLevel dock_battery_level(const DockBatteryStatus &status)
{
    if (!status.valid) return DOCK_BATTERY_UNKNOWN;
    if (status.percent > 20) return DOCK_BATTERY_GREEN;
    if (status.percent > 10) return DOCK_BATTERY_ORANGE;
    return DOCK_BATTERY_RED;
}
