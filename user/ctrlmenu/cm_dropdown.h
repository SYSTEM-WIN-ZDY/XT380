#pragma once

struct CmDropdownOptions
{
    const char *labels[XPAINT_DROPDOWN_MAX_ITEMS];
    int values[XPAINT_DROPDOWN_MAX_ITEMS];
    unsigned count;
    char storage[256];
};

// Configuration stores nonnegative numeric values independently of their
// translated labels. Parse without modifying the shared page configuration.
static bool cm_parse_dropdown(const char *text, CmDropdownOptions *out)
{
    memset(out, 0, sizeof(*out));
    if (!text || !*text) return false;
    size_t used = 0;
    while (*text)
    {
        if (out->count == XPAINT_DROPDOWN_MAX_ITEMS) return false;
        int value = 0;
        if (*text < '0' || *text > '9') return false;
        while (*text >= '0' && *text <= '9')
        {
            int digit = *text++ - '0';
            if (value > (0x7fffffff - digit) / 10) return false;
            value = value * 10 + digit;
        }
        if (*text++ != '=') return false;
        const char *end = strchr(text, ';');
        size_t bytes = end ? (size_t)(end - text) : strlen(text);
        if (!bytes || bytes >= 256) return false;
        char label[256];
        memcpy(label, text, bytes);
        label[bytes] = '\0';
        const char *translated = cm_text(label);
        size_t length = strlen(translated);
        if (!length || used + length + 1 > sizeof(out->storage) || strchr(translated, '\n') ||
            strchr(translated, '\r')) return false;
        for (unsigned i = 0; i < out->count; ++i) if (out->values[i] == value) return false;
        out->labels[out->count] = out->storage + used;
        memcpy(out->storage + used, translated, length + 1);
        out->values[out->count++] = value;
        used += length + 1;
        if (!end) break;
        text = end + 1;
        if (!*text) return false;
    }
    return out->count != 0;
}

static int cm_dropdown_selected(CmSettingItem *item, const CmDropdownOptions &options)
{
    char buffer[64] = {};
    if (!item->fields[1] || item->fields[1][0] != '@') return -1;
    if (!strcmp(item->fields[1], "@language")) snprintf(buffer, sizeof(buffer), "%d", read_settings_language());
    else if (!read_settings_dynamic_value(item->fields[1] + 1, buffer, sizeof(buffer))) return -1;
    for (unsigned i = 0; i < options.count; ++i)
    {
        char expected[32];
        snprintf(expected, sizeof(expected), "%d", options.values[i]);
        if (!strcmp(buffer, expected)) return (int)i;
    }
    return -1;
}

static void cm_apply_dropdown(CmSettingItem *item, UINT64 selected)
{
    CmDropdownOptions options;
    if (!cm_parse_dropdown(item->fields[2], &options) || selected >= options.count ||
        (int)selected == cm_dropdown_selected(item, options)) return;
    int value = options.values[selected];
    if (item->fields[3] && item->fields[1] && !strcmp(item->fields[3], "language") &&
        !strcmp(item->fields[1], "@language"))
    {
        if (value < XJ380_LANGUAGE_COUNT) change_settings_language(value);
    }
    else if (item->fields[3] && !strcmp(item->fields[3], "number") && item->fields[1] && item->fields[1][0] == '@')
        change_settings_number(item->fields[1] + 1, value);
    // Repaint also restores the persisted selection after a denied/failed save.
    draw_background_body();
}
