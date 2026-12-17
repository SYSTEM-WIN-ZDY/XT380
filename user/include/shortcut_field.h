#pragma once

#include <string.h>

#include <ime_utf8.h>
#include <xshortcut.h>

// Byte offsets always stay on UTF-8 boundaries. Keep the editor's capacity in
// sync with the shortcut format instead of truncating to native 256-byte inputs.
struct ShortcutField
{
    char     text[XJ380_SHORTCUT_PATH_MAX];
    unsigned cursor, anchor;
    int      scroll;

    bool set(const char *value)
    {
        if (strlen(value) >= sizeof(text) || !ime_utf8_valid(value, sizeof(text))) return false;
        strcpy(text, value);
        cursor = anchor = (unsigned)strlen(text);
        scroll          = 0;
        return true;
    }

    unsigned start() const
    {
        return cursor < anchor ? cursor : anchor;
    }
    unsigned end() const
    {
        return cursor > anchor ? cursor : anchor;
    }

    void move(unsigned position, bool extend)
    {
        cursor = position;
        if (!extend) anchor = cursor;
    }

    bool insert(const char *value, unsigned bytes)
    {
        if (strlen(text) - (end() - start()) + bytes >= sizeof(text)) return false;
        for (unsigned i = 0; i < bytes;)
        {
            size_t scalar = ime_utf8_scalar_bytes(value + i, bytes - i);
            if (!scalar || (unsigned char)value[i] < 0x20 || value[i] == 0x7f) return false;
            i += (unsigned)scalar;
        }
        unsigned first = start(), last = end();
        memmove(text + first + bytes, text + last, strlen(text + last) + 1);
        memcpy(text + first, value, bytes);
        cursor = anchor = first + bytes;
        return true;
    }

    void erase(bool backward)
    {
        if (cursor == anchor)
        {
            if (backward && cursor) anchor = (unsigned)ime_utf8_previous(text, cursor);
            if (!backward && text[cursor])
                anchor = cursor + (unsigned)ime_utf8_scalar_bytes(text + cursor, strlen(text + cursor));
        }
        insert("", 0);
    }

    void left(bool extend)
    {
        move(!extend && cursor != anchor ? start() : (unsigned)ime_utf8_previous(text, cursor), extend);
    }

    void right(bool extend)
    {
        unsigned next = cursor + (unsigned)ime_utf8_scalar_bytes(text + cursor, strlen(text + cursor));
        move(!extend && cursor != anchor ? end() : next, extend);
    }
};
