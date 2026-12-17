#pragma once

// Shared with the host harness: bounded tokenization and deterministic PATH
// lookup have no window, syscall or global parser state.
static bool shell_parse_words(const char *input, char *storage, size_t capacity, char **words,
                              size_t maximum, const char *(*variable)(const char *))
{
    size_t used = 0, count = 0;
    bool in_word = false;
    char quote = 0;
    for (size_t i = 0;; ++i)
    {
        char c = input[i];
        if (!c || (!quote && (c == ' ' || c == '\t')))
        {
            if (in_word)
            {
                if (used == capacity) return false;
                storage[used++] = 0;
                in_word = false;
            }
            if (!c) break;
            continue;
        }
        if (!in_word)
        {
            if (count + 1 >= maximum || used == capacity) return false;
            words[count++] = storage + used;
            in_word = true;
        }
        if ((c == '\'' || c == '"') && (!quote || quote == c))
        {
            quote = quote ? 0 : c;
            continue;
        }
        if (c == '\\' && quote != '\'')
        {
            c = input[++i];
            if (!c) return false;
        }
        else if (c == '$' && quote != '\'')
        {
            char name[128];
            size_t length = 0;
            bool braces = input[i + 1] == '{';
            size_t p = i + (braces ? 2 : 1);
            while (input[p] == '_' || (input[p] >= 'A' && input[p] <= 'Z') ||
                   (input[p] >= 'a' && input[p] <= 'z') || (length && input[p] >= '0' && input[p] <= '9'))
            {
                if (length + 1 == sizeof(name)) return false;
                name[length++] = input[p++];
            }
            if (braces && (!length || input[p] != '}')) return false;
            if (length)
            {
                name[length] = 0;
                const char *value = variable(name);
                size_t add = value ? strlen(value) : 0;
                if (add >= capacity - used) return false;
                if (add) memcpy(storage + used, value, add);
                used += add;
                i = braces ? p : p - 1;
                continue;
            }
        }
        if (used + 1 >= capacity) return false;
        storage[used++] = c;
    }
    if (quote) return false;
    words[count] = NULL;
    return true;
}

static bool shell_path_candidate(const char *directory, size_t length, const char *command, const char *cwd,
                                 char *out, size_t capacity, bool (*exists)(const char *, void *), void *context)
{
    const char *suffixes[] = {"", ".elf", ".epf", ".sh"};
    const char *extension = strrchr(command, '.');
    size_t attempts = extension && (!strcmp(extension, ".elf") || !strcmp(extension, ".epf") ||
                                   !strcmp(extension, ".sh")) ? 1 : 4;
    size_t prefix = 0;
    if (!length || directory[0] != '/')
    {
        prefix = strlen(cwd);
        if (prefix + 1 >= capacity) return false;
        memcpy(out, cwd, prefix);
        if (!prefix || out[prefix - 1] != '/') out[prefix++] = '/';
    }
    if (prefix + length + strlen(command) + 7 > capacity) return false;
    memcpy(out + prefix, directory, length);
    prefix += length;
    if (prefix && out[prefix - 1] != '/') out[prefix++] = '/';
    size_t command_length = strlen(command);
    memcpy(out + prefix, command, command_length);
    prefix += command_length;
    for (size_t i = 0; i < attempts; ++i)
    {
        strcpy(out + prefix, suffixes[i]);
        if (exists(out, context)) return true;
    }
    return false;
}

static bool shell_resolve_command(const char *command, const char *path, const char *cwd, char *out,
                                  size_t capacity, bool (*exists)(const char *, void *), void *context)
{
    if (!command || !*command || !capacity) return false;
    if (strchr(command, '/'))
    {
        // Explicit paths retain their exact filename and do not search PATH.
        size_t length = strlen(command), prefix = command[0] == '/' ? 0 : strlen(cwd) + 1;
        if (prefix + length + 1 > capacity) return false;
        if (prefix) { memcpy(out, cwd, prefix - 1); out[prefix - 1] = '/'; }
        memcpy(out + prefix, command, length + 1);
        return exists(out, context);
    }
    if (!path) path = "/usr/bin:/bin:/apps:/system";
    const char *directory = path;
    do
    {
        const char *end = strchr(directory, ':');
        size_t length = end ? (size_t)(end - directory) : strlen(directory);
        if (shell_path_candidate(directory, length, command, cwd, out, capacity, exists, context)) return true;
        if (!end) break;
        directory = end + 1;
    } while (true);
    return false;
}
