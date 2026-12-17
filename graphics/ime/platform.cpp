#include <input_method_platform.h>
#include <errno.h>
#include <fs/vfs/vfs.h>
#include <ime_utf8.h>
#include <krlibc.h>
#include <xapi_json.h>

static const size_t CONFIG_LIMIT = 32768;
static const char *CONFIG_PATH = "/settings.json";
static const char *PENDING_PATH = "/settings.json.ime-new";
static const char *BACKUP_PATH = "/settings.json.ime-backup";

static char *read_config(const char *path)
{
    vfs_node_t node = vfs_open(path);
    if (!node) return NULL;
    size_t size = node->size;
    if (!size || size > CONFIG_LIMIT || (node->type & (file_dir | file_symlink)))
    {
        vfs_close(node);
        return NULL;
    }
    char *text = (char *)malloc(size + 1);
    if (!text)
    {
        vfs_close(node);
        return NULL;
    }
    size_t got = vfs_read(node, text, 0, size);
    vfs_close(node);
    if (got != size)
    {
        free(text);
        return NULL;
    }
    text[size] = 0;
    if (strlen(text) != size)
    {
        free(text);
        return NULL;
    }
    return text;
}

static bool valid_document(const char *text, XJsonDocument *doc)
{
    // Bound recursion before handing data to the existing JSON parser.
    int  depth  = 0;
    bool quoted = false, escaped = false;
    for (const char *p = text; *p; ++p)
    {
        if (quoted)
        {
            if (escaped)
                escaped = false;
            else if (*p == '\\')
                escaped = true;
            else if (*p == '"')
                quoted = false;
        }
        else if (*p == '"')
            quoted = true;
        else if (*p == '{' || *p == '[')
        {
            if (++depth > 24) return false;
        }
        else if (*p == '}' || *p == ']')
        {
            if (--depth < 0) return false;
        }
    }
    if (depth || quoted || xapi_parseJson(text, doc) != XAPI_JSON_PARSE_OK) return false;
    if (!doc->root || doc->root->type != XAPI_JSON_VALUE_OBJECT)
    {
        xapi_freeJsonDocument(doc);
        return false;
    }
    return true;
}

static const char *json_string(const XJsonValue *obj, const char *key)
{
    XJsonValue *v = xapi_jsonObjectGet(obj, key);
    return v && v->type == XAPI_JSON_VALUE_STRING ? v->as.stringValue : NULL;
}

static bool parse_registry(const char *text, ImeRegistry *out)
{
    XJsonDocument doc = {};
    if (!valid_document(text, &doc)) return false;
    memset(out, 0, sizeof(*out));
    out->mode                   = XIME_MODE_CHINESE;
    XJsonValue *ime         = xapi_jsonObjectGet(doc.root, "input_method");
    bool        ok          = true;
    unsigned    occurrences = 0;
    for (XJsonObjectEntry *e = doc.root->as.objectValue; e; e = e->next)
        if (!strcmp(e->key, "input_method")) ++occurrences;
    if (occurrences > 1) ok = false;
    if (ime && ok)
    {
        out->provisioned          = true;
        XJsonValue *version   = xapi_jsonObjectGet(ime, "version");
        XJsonValue *installed = xapi_jsonObjectGet(ime, "installed");
        const char *active    = json_string(ime, "active"), *mode = json_string(ime, "mode");
        if (ime->type != XAPI_JSON_VALUE_OBJECT || !version || version->type != XAPI_JSON_VALUE_NUMBER ||
            version->as.numberValue != 1 || !installed || installed->type != XAPI_JSON_VALUE_ARRAY)
            ok = false;
        if (active && (strlen(active) >= XIME_ID_BYTES || (active[0] && !ime_valid_id(active)))) ok = false;
        if (ok)
        {
            if (active) strcpy(out->active, active);
            if (mode && !strcmp(mode, "en")) out->mode = XIME_MODE_ENGLISH;
            for (XJsonValue *v = installed->as.arrayValue; v; v = v->next)
            {
                const char *id = json_string(v, "id"), *name = json_string(v, "name"),
                           *exe = json_string(v, "executable");
                if (out->count == XIME_MAX_INSTALLED || !id || !name || !exe || !ime_valid_id(id) ||
                    strlen(id) >= XIME_ID_BYTES || strlen(name) >= XIME_NAME_BYTES || !name[0] ||
                    strlen(exe) >= XIME_PATH_BYTES || exe[0] != '/' || !ime_utf8_valid(name, XIME_NAME_BYTES))
                {
                    ok = false;
                    break;
                }
                for (uint32_t i = 0; i < out->count; ++i)
                    if (!strcmp(out->entries[i].id, id)) ok = false;
                if (!ok) break;
                XImeInfo *info = &out->entries[out->count++];
                strcpy(info->id, id);
                strcpy(info->name, name);
                strcpy(info->executable, exe);
            }
        }
    }
    xapi_freeJsonDocument(&doc);
    return ok;
}

struct JsonWriter
{
    char  *text;
    size_t used;
    bool   ok;
    void   append(const char *s, size_t n)
    {
        if (n > CONFIG_LIMIT - used)
        {
            ok = false;
            return;
        }
        memcpy(text + used, s, n);
        used       += n;
        text[used]  = 0;
    }
    void put(const char *s)
    {
        append(s, strlen(s));
    }
    void string(const char *s)
    {
        put("\"");
        while (*s)
        {
            unsigned char c = *s++;
            if (c == '\\' || c == '"')
            {
                char escaped[2] = {'\\', (char)c};
                append(escaped, 2);
            }
            else if (c < 32)
            {
                char esc[7];
                sprintf(esc, "\\u%04x", c);
                put(esc);
            }
            else
            {
                char value = (char)c;
                append(&value, 1);
            }
        }
        put("\"");
    }
};

static const char *skip_space(const char *p)
{
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
        ++p;
    return p;
}

static const char *skip_value(const char *p)
{
    int  depth  = 0;
    bool quoted = false, escaped = false;
    for (; *p; ++p)
    {
        if (quoted)
        {
            if (escaped)
                escaped = false;
            else if (*p == '\\')
                escaped = true;
            else if (*p == '"')
                quoted = false;
            continue;
        }
        if (*p == '"')
            quoted = true;
        else if (*p == '{' || *p == '[')
            ++depth;
        else if (*p == '}' || *p == ']')
        {
            if (!depth) return p;
            --depth;
        }
        else if (*p == ',' && !depth)
            return p;
    }
    return p;
}

static bool write_verified(const char *path, const char *text)
{
    size_t     length = strlen(text);
    vfs_node_t node   = vfs_open(path);
    if (!node && vfs_mkfile(path) == 0) node = vfs_open(path);
    if (!node || node->type & (file_dir | file_symlink))
    {
        if (node) vfs_close(node);
        return false;
    }
    bool ok = vfs_resize(node, length) == 0 && vfs_write(node, (void *)text, 0, length) == length;
    vfs_close(node);
    char *check = read_config(path);
    ok          = ok && check && !strcmp(check, text);
    free(check);
    return ok;
}

static void remove_journal(const char *path)
{
    vfs_node_t node = vfs_open(path);
    if (node) vfs_delete(node); // vfs_delete releases the acquired reference.
}

static int load_registry(ImeRegistry *registry)
{
    char       *pending   = read_config(PENDING_PATH);
    ImeRegistry recovered = {};
    if (pending && parse_registry(pending, &recovered))
    {
        if (!write_verified(CONFIG_PATH, pending))
        {
            free(pending);
            return -EIO;
        }
        remove_journal(PENDING_PATH);
    }
    free(pending);
    char *text = read_config(CONFIG_PATH);
    bool  ok   = text && parse_registry(text, registry);
    free(text);
    if (!ok)
    {
        char *backup = read_config(BACKUP_PATH);
        if (backup && parse_registry(backup, registry) && write_verified(CONFIG_PATH, backup)) ok = true;
        free(backup);
    }
    if (!ok)
    {
        vfs_node_t existing = vfs_open(CONFIG_PATH);
        if (existing)
        {
            vfs_close(existing);
            return -EINVAL;
        }
        memset(registry, 0, sizeof(*registry));
        registry->mode = XIME_MODE_CHINESE;
    }
    return 0;
}

static int save_registry(const ImeRegistry *registry)
{
    char       *old = read_config(CONFIG_PATH);
    if (!old) old = strdup("{}");
    XJsonDocument doc = {};
    if (!old || !valid_document(old, &doc))
    {
        free(old);
        return -EINVAL;
    }
    char *buffer = (char *)malloc(CONFIG_LIMIT + 1);
    if (!buffer)
    {
        free(old);
        xapi_freeJsonDocument(&doc);
        return -ENOMEM;
    }
    JsonWriter w = {buffer, 0, true};
    w.put("{");
    const char *p = skip_space(old) + 1;
    // Copy unrelated members byte for byte, preserving numeric precision and
    // application settings unknown to this service.
    for (XJsonObjectEntry *e = doc.root->as.objectValue; e; e = e->next)
    {
        p               = skip_space(p);
        const char *end = skip_value(p);
        if (strcmp(e->key, "input_method"))
        {
            w.append(p, (size_t)(end - p));
            w.put(",");
        }
        p = *end == ',' ? end + 1 : end;
    }
    w.put("\"input_method\":{\"version\":1,\"active\":");
    w.string(registry->active);
    w.put(",\"mode\":");
    w.string(registry->mode == XIME_MODE_CHINESE ? "zh" : "en");
    w.put(",\"installed\":[");
    for (uint32_t i = 0; i < registry->count; ++i)
    {
        if (i) w.put(",");
        const XImeInfo *entry = &registry->entries[i];
        w.put("{\"id\":");
        w.string(entry->id);
        w.put(",\"name\":");
        w.string(entry->name);
        w.put(",\"executable\":");
        w.string(entry->executable);
        w.put(",\"abi_version\":1}");
    }
    w.put("]}}");
    xapi_freeJsonDocument(&doc);
    int result = -EIO;
    // A bounded redo journal is needed because FAT rename is not atomic here.
    // Keep the old document until the replacement has been read back successfully.
    if (!w.ok)
        result = -ENOSPC;
    else if (write_verified(BACKUP_PATH, old) && write_verified(PENDING_PATH, buffer))
    {
        if (write_verified(CONFIG_PATH, buffer))
        {
            remove_journal(PENDING_PATH);
            result = 0;
        }
        else
        {
            write_verified(CONFIG_PATH, old);
            remove_journal(PENDING_PATH);
        }
    }
    if (result) remove_journal(PENDING_PATH);
    free(buffer);
    free(old);
    return result;
}

// Product installation, JSON field names and upgrade policy belong here,
// outside the reusable OpenXJ380 session/security implementation.
static const ImeProviderPolicy providers[] = {
    {"xingji.pinyin", "/apps/xingji-pinyin/inmeth_pinyin.elf", "/apps/xingji-pinyin/settings.elf",
     "/config/xingji-pinyin/users", XIME_DATA_PREDICTION | XIME_DATA_PUNCTUATION,
     XIME_DATA_ENABLED | XIME_DATA_PUNCTUATION},
};

static const ImePathRule protected_paths[] = {
    {"/system/config/usereg.dat", IME_PATH_PRIVATE},
    {"/system/config/usereg.dat.pending", IME_PATH_PRIVATE},
    {"/system/config/usereg.dat.commit", IME_PATH_PRIVATE},
    {"/settings.json", IME_PATH_PRIVATE},
    {"/settings.json.ime-new", IME_PATH_PRIVATE},
    {"/settings.json.ime-backup", IME_PATH_PRIVATE},
    {"/apps/system/ctrlmenu/ctrlmenu.elf", IME_PATH_READ_ONLY},
    {"/apps/xingji-pinyin", IME_PATH_READ_ONLY},
    {"/config/xingji-pinyin", IME_PATH_PRIVATE},
    {"/users/*/ime", IME_PATH_PRIVATE},
};

static int load_product_registry(ImeRegistry *registry)
{
    int error = load_registry(registry);
    if (error) return error;
    const ImeProviderPolicy &pinyin = providers[0];
    bool changed = false;
    if (!registry->provisioned)
    {
        vfs_node_t file = vfs_open(pinyin.executable);
        if (file)
        {
            vfs_close(file);
            registry->provisioned = true;
            registry->count = 1;
            strcpy(registry->entries[0].id, pinyin.id);
            strcpy(registry->entries[0].name, "星际拼音");
            strcpy(registry->entries[0].executable, pinyin.executable);
            strcpy(registry->active, pinyin.id);
            changed = true;
        }
    }
    for (uint32_t i = 0; i < registry->count; ++i)
    {
        XImeInfo &entry = registry->entries[i];
        // The engine and settings program share one application directory.
        // Only known previous locations migrate; the current path stays intact.
        if (strcmp(entry.id, pinyin.id) ||
            (strcmp(entry.executable, "/apps/system/inmeth_pinyin.elf") &&
             strcmp(entry.executable, "/apps/system/inmeth_pinyin/inmeth_pinyin.elf") &&
             strcmp(entry.executable, "/apps/xingji-pinyin/inmeth_pinyin/inmeth_pinyin.elf"))) continue;
        vfs_node_t file = vfs_open(pinyin.executable);
        if (!file) continue;
        vfs_close(file);
        strcpy(entry.executable, pinyin.executable);
        changed = true;
    }
    return changed ? save_registry(registry) : 0;
}

static const ImePlatform product_platform = {
    sizeof(ImePlatform), 1, "/apps/system/ctrlmenu/ctrlmenu.elf", "/users/*/ime",
    providers, sizeof(providers) / sizeof(providers[0]),
    protected_paths, sizeof(protected_paths) / sizeof(protected_paths[0]), load_product_registry, save_registry,
};

int xj380_ime_install_platform()
{
    return ime_install_platform(&product_platform);
}
