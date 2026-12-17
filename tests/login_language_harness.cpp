#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include "include/user/settings.h"
#include "include/xapi_json.h"
#include "OpenXJ380/lib/xapi_json_impl.inc"
#include "user/xapi/include/xi18n.h"

using UINT64 = uint64_t;
using INT64 = int64_t;
enum { file_dir = 2, file_block = 4, file_stream = 8, file_symlink = 16, file_pipe = 256, file_socket = 512 };
struct UserInfo { char name[64]; };
struct Node { unsigned type; uint64_t size; std::string data; };
using vfs_node_t = Node *;
static std::map<std::string, Node> files;
static std::string scope_owner;
static bool ready, close_during_read, partial_read, grow_during_read;
static bool forced_syscall;
static uint64_t forced_result;
static int list_error;
static unsigned opens, reads, copies;

struct PermissionProfileScope
{
    std::string previous;
    explicit PermissionProfileScope(const char *owner) : previous(scope_owner) { scope_owner = owner; }
    ~PermissionProfileScope() { scope_owner = previous; }
};

static bool user_session_is_ready() { return ready; }

static int xapi_copy_string_from_user(char **out, const char *source, size_t limit)
{
    ++copies;
    if ((uintptr_t)source == 1) return -EFAULT;
    if (strlen(source) >= limit) return -ENAMETOOLONG;
    *out = strdup(source);
    return *out ? 0 : -ENOMEM;
}

static int user_session_list(UserInfo *users, int count)
{
    assert(count == 128);
    if (list_error) return list_error;
    strcpy(users[0].name, "alpha");
    strcpy(users[1].name, "beta");
    return 2;
}

static vfs_node_t vfs_open_no_follow(const char *path)
{
    assert(!scope_owner.empty());
    assert(path == std::string(XJ380_LANGUAGE_SEED_PATH) ||
           path == "/users/" + scope_owner + "/settings.json" ||
           path == "/users/" + scope_owner + "/settings.dat");
    ++opens;
    auto found = files.find(path);
    return found == files.end() ? nullptr : &found->second;
}

static void vfs_close(vfs_node_t) {}

static size_t vfs_read(vfs_node_t node, void *out, size_t offset, size_t length)
{
    assert(!scope_owner.empty() && !(node->type & file_symlink));
    ++reads;
    if (close_during_read) ready = true;
    if (grow_during_read) node->size += 4096;
    size_t amount = std::min(length, node->data.size() - offset);
    if (partial_read && amount) --amount;
    memcpy(out, node->data.data() + offset, amount);
    return amount;
}

#include "native.inc"

static uint64_t enter_syscall(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                              uint64_t d, uint64_t e, uint64_t f)
{
    assert(number == XJ380_GET_LOGIN_LANGUAGE_SYSCALL && !(b | c | d | e | f));
    return forced_syscall ? forced_result : do_xapi_GetLoginLanguage(a);
}

#include "runtime.inc"

static void put(const char *path, const std::string &data, unsigned type = 0)
{
    files[path] = {type, data.size(), data};
}

static void reset()
{
    files.clear();
    scope_owner.clear();
    ready = close_during_read = partial_read = grow_during_read = forced_syscall = false;
    list_error = 0;
    opens = reads = copies = 0;
    put(XJ380_LANGUAGE_SEED_PATH, "fr");
}

int main()
{
    for (int language = 0; language < XJ380_LANGUAGE_COUNT; ++language)
    {
        reset();
        put(XJ380_LANGUAGE_SEED_PATH, xj380_language_code(language));
        assert(xapi_GetLoginLanguage(nullptr) == language);
        assert(xapi_GetLoginLanguage("") == language);
        put("/users/alpha/settings.json", "{\"language\":" + std::to_string(language) +
            ",\"private_setting\":\"not returned\"}");
        put("/users/beta/settings.json", "{\"language\":" + std::to_string((language + 1) % 7) + "}");
        assert(xapi_GetLoginLanguage("alpha") == language);
        assert(xapi_GetLoginLanguage("beta") == (language + 1) % 7);
        assert(scope_owner.empty() && !ready);
        SettingsDataFileFormat legacy = {};
        legacy.Language = language;
        files.erase("/users/alpha/settings.json");
        put("/users/alpha/settings.dat", std::string((char *)&legacy, sizeof(legacy)));
        assert(xapi_GetLoginLanguage("alpha") == language);
    }
    reset();
    assert(xapi_GetLoginLanguage("alpha") == XJ380_LANGUAGE_FR);
    for (const char *value : {"-1", "7", "1.5", "1e100"})
    {
        put("/users/alpha/settings.json", std::string("{\"language\":") + value + "}");
        assert(xapi_GetLoginLanguage("alpha") == XJ380_LANGUAGE_ZH_CN);
    }
    for (const char *text : {"{", "{}", "[]", "{\"language\":\"de\"}", "{\"language\":null}"})
    {
        put("/users/alpha/settings.json", text);
        assert(xapi_GetLoginLanguage("alpha") == XJ380_LANGUAGE_FR);
    }
    for (unsigned type : {file_dir, file_symlink, file_block, file_stream, file_pipe, file_socket})
    {
        put("/users/alpha/settings.json", "{\"language\":6}", type);
        assert(xapi_GetLoginLanguage("alpha") == XJ380_LANGUAGE_FR);
    }
    put("/users/alpha/settings.json", "{\"language\":6,\"custom\":" + std::string(20000, '[') +
        "0" + std::string(20000, ']') + "}");
    assert(xapi_GetLoginLanguage("alpha") == XJ380_LANGUAGE_FR);
    put("/users/alpha/settings.json", "{\"language\":6,\"custom\":\"" + std::string(40000, '[') + "\"}");
    assert(xapi_GetLoginLanguage("alpha") == XJ380_LANGUAGE_DE);
    put("/users/alpha/settings.json", std::string("{\"language\":6}\0{}", 17));
    assert(xapi_GetLoginLanguage("alpha") == XJ380_LANGUAGE_FR);
    put("/users/alpha/settings.json", std::string(65536, ' '));
    assert(xapi_GetLoginLanguage("alpha") == XJ380_LANGUAGE_FR);
    put("/users/alpha/settings.json", "{\"language\":6}");
    partial_read = true;
    assert(xapi_GetLoginLanguage("alpha") == XJ380_LANGUAGE_ZH_CN);
    partial_read = false;
    grow_during_read = true;
    assert(xapi_GetLoginLanguage("alpha") == XJ380_LANGUAGE_DE);
    grow_during_read = false;

    reset();
    unsigned before = opens;
    for (const char *name : {"missing", "../beta", "alpha/../beta", "alpha\\settings.json"})
    {
        assert((int64_t)do_xapi_GetLoginLanguage((uint64_t)name) == -ENOENT);
        assert(xapi_GetLoginLanguage(name) == 0);
        assert(opens == before && scope_owner.empty());
    }
    assert((int64_t)do_xapi_GetLoginLanguage(1) == -EFAULT);
    std::string long_name(64, 'a');
    assert((int64_t)do_xapi_GetLoginLanguage((uint64_t)long_name.c_str()) == -ENAMETOOLONG);
    list_error = -EIO;
    assert((int64_t)do_xapi_GetLoginLanguage((uint64_t)"alpha") == -EIO);
    list_error = 0;
    ready = true;
    before = copies;
    assert((int64_t)do_xapi_GetLoginLanguage((uint64_t)"alpha") == -EACCES);
    assert(copies == before && opens == 0);
    ready = false;
    close_during_read = true;
    assert((int64_t)do_xapi_GetLoginLanguage((uint64_t)"alpha") == -EACCES);
    assert(scope_owner.empty());

    reset();
    forced_syscall = true;
    for (uint64_t value : {(uint64_t)-ENOSYS, (uint64_t)-EACCES, uint64_t(7), __UINT64_MAX__})
    {
        forced_result = value;
        assert(xapi_GetLoginLanguage("alpha") == 0);
    }
    puts("pre-login languages: seven locales, legacy/seed fallback, file bounds and session isolation passed");
}
