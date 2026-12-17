// Host-side fake VFS; the registry serialization and permission code under
// test are the production kernel boundary and graphics/ime/platform.cpp.
#include "ime_internal.h"
#include <graphics/ime_platform.h>
#include <cassert>
#include <errno.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fs/vfs/vfs.h>
#include <map>
#include <string>
#include <vector>

static thread_control_block              task    = {TASK_APPLICATION_LEVEL, 0, 0};
static vfs_node                          root    = {};
vfs_node_t                               rootdir = &root;
static std::map<std::string, vfs_node *> nodes;
static std::map<vfs_node *, std::string> contents;
static bool                              fail_config_write;
static bool                              fail_store_write;

tcb_t get_current_task()
{
    return &task;
}
char *normalize_path(const char *path)
{
    if (!path) return nullptr;
    std::vector<std::string> parts;
    const char              *begin = path;
    for (const char *p = path;; ++p)
    {
        if (*p != '/' && *p) continue;
        std::string part(begin, p);
        if (part == "..")
        {
            if (!parts.empty()) parts.pop_back();
        }
        else if (!part.empty() && part != ".")
            parts.push_back(part);
        begin = p + 1;
        if (!*p) break;
    }
    std::string full;
    for (auto &part : parts)
        full += "/" + part;
    return strdup(full.empty() ? "/" : full.c_str());
}
vfs_node_t vfs_open(const char *path)
{
    char       *p = normalize_path(path);
    std::string key(p);
    free(p);
    if (key == "/") return rootdir;
    auto found = nodes.find(key);
    if (found == nodes.end()) return nullptr;
    vfs_node_t node = found->second;
    return ime_vfs_access(node, nullptr, IME_FILE_LOOKUP) ? node : nullptr;
}
int vfs_close(vfs_node_t)
{
    return 0;
}
int vfs_mkfile(const char *path)
{
    if (!ime_vfs_access(nullptr, path, IME_FILE_WRITE)) return -1;
    auto        node = new vfs_node{};
    std::string key(path);
    size_t      slash = key.rfind('/');
    node->name        = strdup(key.substr(slash + 1).c_str());
    node->parent      = slash ? nodes[key.substr(0, slash)] : rootdir;
    nodes[key]        = node;
    contents[node]    = "";
    return 0;
}
int vfs_resize(vfs_node_t node, size_t size)
{
    if (!ime_vfs_access(node, nullptr, IME_FILE_WRITE)) return -1;
    contents[node].resize(size);
    node->size = size;
    return 0;
}
size_t vfs_read(vfs_node_t node, void *data, size_t offset, size_t size)
{
    if (!ime_vfs_access(node, nullptr, IME_FILE_READ)) return (size_t)-1;
    auto &text = contents[node];
    if (offset > text.size()) return 0;
    size = std::min(size, text.size() - offset);
    memcpy(data, text.data() + offset, size);
    return size;
}
size_t vfs_write(vfs_node_t node, void *data, size_t offset, size_t size)
{
    if (!ime_vfs_access(node, nullptr, IME_FILE_WRITE)) return (size_t)-1;
    if (fail_config_write && !strcmp(node->name, "settings.json")) return 0;
    if (fail_store_write && node->name[0] == 'u') return 0;
    auto &text = contents[node];
    if (text.size() < offset + size) text.resize(offset + size);
    memcpy(text.data() + offset, data, size);
    node->size = text.size();
    return size;
}
int vfs_delete(vfs_node_t node)
{
    if (!ime_vfs_access(node, nullptr, IME_FILE_REMOVE)) return -1;
    for (auto it = nodes.begin(); it != nodes.end(); ++it)
    {
        if (it->second == node)
        {
            nodes.erase(it);
            break;
        }
    }
    contents.erase(node);
    free(node->name);
    delete node;
    return 0;
}
static void seed(const char *path, const char *text)
{
    task.ime_config_depth++;
    vfs_node_t node = vfs_open(path);
    if (!node)
    {
        assert(vfs_mkfile(path) == 0);
        node = vfs_open(path);
    }
    contents[node] = text;
    node->size     = strlen(text);
    task.ime_config_depth--;
}
static std::string disk(const char *path)
{
    return contents[nodes.at(path)];
}

static ImeRegistry generic_registry;
static int generic_load(ImeRegistry *out) { *out = generic_registry; return 0; }
static int generic_save(const ImeRegistry *value) { generic_registry = *value; return 0; }
static const ImeProviderPolicy generic_provider = {
    "acme.compose", "/pkg/method/core.elf", "/pkg/method/preferences.elf", "/data/private/people", 128, 129
};
static const ImePathRule generic_paths[] = {
    {"/registry/custom.json", IME_PATH_PRIVATE}, {"/pkg/method", IME_PATH_READ_ONLY},
    {"/pkg/manager.elf", IME_PATH_READ_ONLY}, {"/data/private", IME_PATH_PRIVATE},
    {"/people/*/secret", IME_PATH_PRIVATE},
};
static const ImePlatform generic_platform = {
    sizeof(ImePlatform), 1, "/pkg/manager.elf", "/people/*/secret",
    &generic_provider, 1, generic_paths, 5, generic_load, generic_save
};

static int generic_platform_test()
{
    root.type = file_dir;
    assert(!ime_platform());
    ImeRegistry result = {};
    assert(ime_config_load(&result) == -ENODEV);
    auto invalid = generic_platform;
    auto unprotected = generic_provider;
    unprotected.settings = "/tmp/copied.elf";
    invalid.providers = &unprotected;
    assert(ime_install_platform(&invalid) == -EINVAL && !ime_platform());
    unprotected = generic_provider;
    unprotected.option_mask |= XIME_DATA_ASYNC;
    assert(ime_install_platform(&invalid) == -EINVAL && !ime_platform());
    assert(ime_install_platform(&generic_platform) == 0);
    assert(ime_install_platform(&generic_platform) == 0);
    invalid = generic_platform;
    assert(ime_install_platform(&invalid) == -EBUSY);
    assert(ime_provider("xingji.pinyin") == nullptr);
    assert(ime_provider("acme.compose") == &generic_provider);
    assert(ime_settings_provider("/tmp/copied.elf") == nullptr);
    assert(ime_settings_provider(generic_provider.settings) == &generic_provider);
    assert(!ime_vfs_access(nullptr, "/REGISTRY/CUSTOM.JSON", IME_FILE_READ));
    assert(!ime_vfs_access(nullptr, "/data/private/new", IME_FILE_WRITE));
    assert(ime_vfs_access(nullptr, "/data/private-extra/new", IME_FILE_WRITE));
    assert(!ime_vfs_access(nullptr, "/people/alice/secret/model", IME_FILE_READ));
    assert(ime_vfs_access(nullptr, "/people/alice/other", IME_FILE_WRITE));
    vfs_node data = {}, private_alias = {}, child = {};
    data.name = (char *)"DATA~1"; data.parent = rootdir;
    ime_vfs_resolved_name(&data, "data");
    private_alias.name = (char *)"PRIVAT~1"; private_alias.parent = &data;
    ime_vfs_resolved_name(&private_alias, "private");
    child.name = (char *)"snapshot"; child.parent = &private_alias;
    assert(!ime_vfs_access(&child, nullptr, IME_FILE_READ));
    generic_registry.provisioned = true;
    generic_registry.count = 1;
    strcpy(generic_registry.active, generic_provider.id);
    strcpy(generic_registry.entries[0].id, generic_provider.id);
    strcpy(generic_registry.entries[0].name, "Example");
    strcpy(generic_registry.entries[0].executable, generic_provider.executable);
    assert(ime_config_load(&result) == 0 && !strcmp(result.active, generic_provider.id));
    strcpy(generic_registry.entries[0].executable, "/tmp/forged.elf");
    assert(ime_config_load(&result) == -EINVAL); // Reserved IDs cannot be rebound by stored metadata.
    strcpy(generic_registry.entries[0].executable, generic_provider.executable);
    puts("Generic platform policy, opaque identity, path aliases and immutable installation passed");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--generic")) return generic_platform_test();
    root.type = file_dir;
    ImeRegistry absent = {};
    assert(ime_config_load(&absent) == -ENODEV);
    assert(xj380_ime_install_platform() == 0);
    assert(xj380_ime_install_platform() == 0); // Resident policy installation is idempotent.
    assert(!ime_vfs_access(nullptr, "/settings.json", IME_FILE_READ));
    assert(!ime_vfs_access(nullptr, "/tmp/../SETTINGS.JSON", IME_FILE_WRITE));
    assert(!ime_vfs_access(nullptr, "/settings.json.ime-new", IME_FILE_READ));
    assert(!ime_vfs_access(nullptr, "/settings.json.ime-backup", IME_FILE_WRITE));
    vfs_node raw = {};
    raw.type     = file_block;
    assert(!ime_vfs_access(&raw, nullptr, IME_FILE_READ));
    task.ime_storage_depth++;
    assert(ime_vfs_access(&raw, nullptr, IME_FILE_READ));
    task.ime_storage_depth--;
    assert(!ime_vfs_access(nullptr, nullptr, IME_FILE_MOUNT));
    assert(!ime_vfs_access(nullptr, "/apps", IME_FILE_WRITE));
    assert(!ime_vfs_access(nullptr, "/apps/system", IME_FILE_WRITE));
    assert(!ime_vfs_access(nullptr, "/apps/system/ctrlmenu/ctrlmenu.elf", IME_FILE_WRITE));
    assert(ime_vfs_access(nullptr, "/apps/system/ctrlmenu/ctrlmenu.elf", IME_FILE_READ));
    assert(!ime_vfs_access(nullptr, "/apps/xingji-pinyin/settings.elf", IME_FILE_WRITE));
    assert(!ime_vfs_access(nullptr, "/apps/xingji-pinyin/inmeth_pinyin.elf", IME_FILE_REMOVE));
    assert(ime_vfs_access(nullptr, "/apps/xingji-pinyin/settings.elf", IME_FILE_READ));
    assert(!ime_vfs_access(nullptr, "/apps/xingji-pinyin", IME_FILE_WRITE));
    assert(!ime_vfs_access(nullptr, "/config", IME_FILE_WRITE));
    assert(!ime_vfs_access(nullptr, "/CONFIG/XINGJI-PINYIN/new", IME_FILE_READ));
    assert(ime_vfs_access(nullptr, "/config/README.md", IME_FILE_READ));
    vfs_node apps = {}, pinyin_alias = {}, settings_file = {};
    apps.name = (char *)"apps"; apps.parent = rootdir;
    pinyin_alias.name = (char *)"XINGJI~1"; pinyin_alias.parent = &apps;
    ime_vfs_resolved_name(&pinyin_alias, "xingji-pinyin");
    settings_file.name = (char *)"SETTIN~1.ELF"; settings_file.parent = &pinyin_alias;
    assert(ime_vfs_access(&settings_file, nullptr, IME_FILE_READ));
    assert(!ime_vfs_access(&settings_file, nullptr, IME_FILE_WRITE));
    vfs_node short_alias = {};
    short_alias.parent   = rootdir;
    short_alias.name     = strdup("SETTIN~1.JSO");
    ime_vfs_resolved_name(&short_alias, "settings.json");
    assert(!ime_vfs_access(&short_alias, nullptr, IME_FILE_READ));
    vfs_node proxy = {};
    proxy.linkto   = &short_alias;
    assert(!ime_vfs_access(&proxy, nullptr, IME_FILE_WRITE));
    free(short_alias.name);
    assert(ime_vfs_access(nullptr, "/users/alice/settings.json", IME_FILE_WRITE));
    assert(ime_valid_id("vendor.pinyin") && !ime_valid_id("../pinyin"));
    seed("/settings.json", "{\"keep\":{\"number\":9007199254740993,\"array\":[true,null,\"x,y\\\"z\"]}}");
    ImeRegistry registry = {};
    assert(ime_config_load(&registry) == 0 && !registry.provisioned);
    registry.count       = 1;
    registry.mode        = 1;
    registry.provisioned = true;
    strcpy(registry.active, "vendor.pinyin");
    strcpy(registry.entries[0].id, "vendor.pinyin");
    strcpy(registry.entries[0].name, "拼音\"测试");
    strcpy(registry.entries[0].executable, "/apps/pinyin/pinyin.elf");
    assert(ime_config_save(&registry) == 0);
    assert(disk("/settings.json").find("9007199254740993") != std::string::npos);
    assert(disk("/settings.json").find("x,y\\\"z") != std::string::npos);
    assert(!vfs_open("/settings.json")); // Registration grants no subsequent access.
    ImeRegistry loaded = {};
    assert(ime_config_load(&loaded) == 0 && loaded.count == 1 && loaded.provisioned);
    assert(!strcmp(loaded.entries[0].name, registry.entries[0].name));
    assert(task.ime_config_depth == 0);
    std::string committed = disk("/settings.json");
    // Simulate power loss between journal verification and root replacement.
    seed("/settings.json.ime-new", committed.c_str());
    seed("/settings.json", "{broken");
    assert(ime_config_load(&loaded) == 0 && disk("/settings.json") == committed);
    assert(nodes.count("/settings.json.ime-new") == 0);
    fail_config_write = true;
    loaded.mode       = 0;
    assert(ime_config_save(&loaded) < 0);
    assert(nodes.count("/settings.json.ime-new") == 0);
    fail_config_write = false;
    seed("/settings.json", "{broken");
    assert(ime_config_load(&loaded) == 0); // Recover last verified backup.
    seed("/settings.json", "{\"input_method\":{\"version\":2,\"installed\":[]}}");
    task.ime_config_depth++;
    vfs_delete(vfs_open("/settings.json.ime-backup"));
    task.ime_config_depth--;
    assert(ime_config_load(&loaded) < 0); // Never silently overwrite unknown format.
    seed("/settings.json", "{\"keep\":9007199254740993}");
    seed("/apps/xingji-pinyin/inmeth_pinyin.elf", "ELF");
    assert(ime_config_load(&loaded) == 0 && loaded.count == 1 && loaded.provisioned);
    assert(!strcmp(loaded.active, "xingji.pinyin"));
    loaded.active[0] = 0;
    for (const char *old_path : {"/apps/system/inmeth_pinyin.elf", "/apps/system/inmeth_pinyin/inmeth_pinyin.elf",
                                 "/apps/xingji-pinyin/inmeth_pinyin/inmeth_pinyin.elf"})
    {
        strcpy(loaded.entries[0].executable, old_path);
        assert(ime_config_save(&loaded) == 0);
        assert(ime_config_load(&loaded) == 0 && !loaded.active[0]);
        assert(!strcmp(loaded.entries[0].executable, "/apps/xingji-pinyin/inmeth_pinyin.elf"));
    }
    fail_config_write = true;
    assert(ime_config_load(&loaded) == 0); // The current path must not trigger a registry rewrite.
    assert(!strcmp(loaded.entries[0].executable, "/apps/xingji-pinyin/inmeth_pinyin.elf"));
    fail_config_write = false;
    assert(disk("/settings.json").find("9007199254740993") != std::string::npos);
    puts("Settings policy, preservation, journal and recovery tests passed");
    return 0;
}
