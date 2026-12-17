// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>
#if __STDC_HOSTED__
#include <stddef.h>
#endif
#include <string.h>

namespace linuxgui
{
// Bounded Desktop Entry subset. Exec is an argv template, never a shell
// command. Unsupported field codes fail explicitly instead of being executed.
struct DesktopEntry
{
    char name[512], icon[1024], command[4096], directory[4096], try_exec[4096];
    bool terminal, hidden;

    static bool decode(const char *text, size_t length, char *out, size_t capacity)
    {
        size_t used = 0;
        for (size_t i = 0; i < length; ++i)
        {
            char c = text[i];
            if (c == '\\')
            {
                if (++i == length) return false;
                switch (text[i])
                {
                case 's': c = ' '; break;
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case '\\': c = '\\'; break;
                default: return false;
                }
            }
            if (used + 1 >= capacity || !c) return false;
            out[used++] = c;
        }
        out[used] = 0;
        return true;
    }

    bool parse(const char *text, size_t length)
    {
        memset(this, 0, sizeof(*this));
        if (!text || !length || length > 16384 || memchr(text, 0, length)) return false;
        bool group = false, found = false, application = false;
        unsigned seen = 0;
        for (size_t offset = 0; offset < length;)
        {
            size_t end = offset;
            while (end < length && text[end] != '\n') ++end;
            const char *line = text + offset; size_t count = end - offset;
            offset = end < length ? end + 1 : end;
            if (count && line[count - 1] == '\r') --count;
            if (!count || line[0] == '#') continue;
            if (line[0] == '[')
            {
                group = count == 15 && !memcmp(line, "[Desktop Entry]", 15);
                if (group && found) return false;
                found |= group; continue;
            }
            if (!group) continue;
            const char *equal = static_cast<const char *>(memchr(line, '=', count));
            if (!equal) return false;
            size_t key_length = size_t(equal - line), value_length = count - key_length - 1;
            const char *value = equal + 1;
            const char *keys[] = {"Type", "Name", "Icon", "Exec", "Path", "TryExec", "Terminal", "Hidden"};
            for (unsigned key = 0; key < 8; ++key)
            {
                if (strlen(keys[key]) != key_length || memcmp(keys[key], line, key_length)) continue;
                if (seen & (1U << key)) return false;
                seen |= 1U << key;
                if (key == 0) application = value_length == 11 && !memcmp(value, "Application", 11);
                else if (key == 6 || key == 7)
                {
                    bool yes = value_length == 4 && !memcmp(value, "true", 4);
                    if (!yes && !(value_length == 5 && !memcmp(value, "false", 5))) return false;
                    if (key == 6) terminal = yes; else hidden = yes;
                }
                else
                {
                    char *values[] = {nullptr, name, icon, command, directory, try_exec};
                    const size_t sizes[] = {0, sizeof(name), sizeof(icon), sizeof(command), sizeof(directory), sizeof(try_exec)};
                    if (!decode(value, value_length, values[key], sizes[key])) return false;
                }
            }
        }
        return found && application && !hidden && name[0] && command[0] && (!directory[0] || directory[0] == '/');
    }

    bool arguments(const char *descriptor, char *const files[], char *storage, size_t capacity,
                   char **argv, size_t maximum) const
    {
        size_t used = 0, count = 0;
        auto add = [&](const char *value) -> bool
        {
            size_t bytes = strlen(value) + 1;
            if (count + 1 >= maximum || bytes > capacity - used) return false;
            argv[count++] = storage + used; memcpy(storage + used, value, bytes); used += bytes; return true;
        };
        bool file_code = false;
        for (size_t p = 0; command[p];)
        {
            while (command[p] == ' ' || command[p] == '\t') ++p;
            if (!command[p]) break;
            char token[4096]; size_t n = 0; bool quoted = false, had_quote = false;
            while (command[p] && (quoted || (command[p] != ' ' && command[p] != '\t')))
            {
                char c = command[p++];
                if (c == '"') { quoted = !quoted; had_quote = true; continue; }
                if (c == '\\') { if (!command[p]) return false; c = command[p++]; }
                if (n + 1 >= sizeof(token) || uint8_t(c) < 32) return false;
                token[n++] = c;
            }
            if (quoted) return false;
            token[n] = 0;
            if (n == 2 && token[0] == '%' && strchr("fFuUi", token[1]))
            {
                if (had_quote || count == 0) return false;
                char code = token[1];
                if (code == 'i') { if (icon[0] && (!add("--icon") || !add(icon))) return false; continue; }
                if (file_code) return false;
                file_code = true;
                for (size_t i = 0; files && files[i]; ++i)
                { if (!add(files[i])) return false; if (code == 'f' || code == 'u') break; }
                continue;
            }
            char expanded[4096]; size_t bytes = 0;
            for (size_t i = 0; i < n; ++i)
            {
                const char *value = nullptr; char literal[2] = {token[i], 0};
                if (token[i] == '%')
                {
                    if (++i == n) return false;
                    if (token[i] == '%') literal[0] = '%';
                    else if (token[i] == 'c' && !had_quote) value = name;
                    else if (token[i] == 'k' && !had_quote) value = descriptor;
                    else return false;
                }
                if (!value) value = literal;
                size_t extra = strlen(value);
                if (extra >= sizeof(expanded) - bytes) return false;
                memcpy(expanded + bytes, value, extra); bytes += extra;
            }
            expanded[bytes] = 0;
            if (!add(expanded)) return false;
        }
        argv[count] = nullptr;
        return count && argv[0][0];
    }
};
}
