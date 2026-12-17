#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "environment_api.inc"
#include "environment_format.inc"

#define EOK 0
#define ENVP_SYSTEM_VERSION "SYSTEM_VERSION=test"
#define SPIN_INIT {}
using spin_t = std::mutex;
static void spin_lock(spin_t *lock) { lock->lock(); }
static void spin_unlock(spin_t *lock) { lock->unlock(); }
enum { file_none = 1, file_dir = 2, file_block = 4, file_stream = 8, file_symlink = 16 };
struct Node { Node *linkto = nullptr; unsigned type = 0; size_t size = 0; std::string text; };
using vfs_node_t = Node *;
static std::map<std::string, std::unique_ptr<Node>> files;
static thread_local int file_error;
static uint64_t clock_value = 1000000000ULL;
static bool scheduling = true;
static unsigned workers;
static std::string logged_in;
static Node *put(const std::string &path, const std::string &text, unsigned type = 0)
{
    auto &node = files[path];
    if (!node) node = std::make_unique<Node>();
    node->text = text;
    node->size = text.size();
    node->type = type;
    return node.get();
}
static vfs_node_t vfs_open_no_follow(const char *path)
{
    auto found = files.find(path);
    file_error = found == files.end() ? ENOENT : 0;
    return found == files.end() ? nullptr : found->second.get();
}
static void vfs_close(vfs_node_t) {}
static int permissions_file_error() { return file_error; }
struct PermissionProfileScope { explicit PermissionProfileScope(const char *) {} };
static size_t vfs_read(vfs_node_t node, void *out, size_t offset, size_t count)
{
    if (offset >= node->size) return 0;
    count = std::min(count, node->size - offset);
    memcpy(out, node->text.data() + offset, count);
    return count;
}
static size_t vfs_write(vfs_node_t node, void *data, size_t offset, size_t count)
{
    node->text.resize(std::max(node->size, offset + count));
    memcpy(node->text.data() + offset, data, count);
    node->size = node->text.size();
    return count;
}
static int vfs_resize(vfs_node_t node, size_t size) { node->text.resize(size); node->size = size; return 0; }
static int vfs_mkfile(const char *path)
{
    if (!files.count(path)) put(path, "");
    return 0;
}
static bool scheduler_is_enabled() { return scheduling; }
static uint64_t nanoTime() { return clock_value; }
static void write_serial_fmt(const char *, ...) {}
struct StopPass {};
static void scheduler_sleep_ns(uint64_t) { throw StopPass{}; }
static size_t create_kernel_thread(void *, void *, char *, void *) { ++workers; return 1; }
static bool permissions_session_name(char *out, size_t size)
{
    snprintf(out, size, "%s", logged_in.c_str());
    return !logged_in.empty();
}
enum { XAPI_JSON_PARSE_OK = 0, XAPI_JSON_VALUE_NUMBER = 2 };
struct XJsonValue { int type; struct { double numberValue; } as; };
struct XJsonDocument { XJsonValue *root; };
static XJsonValue json_number;
static int xapi_parseJson(const char *text, XJsonDocument *document)
{
    const char *key = strstr(text, "linux_env_sync_interval_seconds");
    const char *colon = key ? strchr(key, ':') : nullptr;
    if (colon) { json_number = {XAPI_JSON_VALUE_NUMBER, {strtod(colon + 1, nullptr)}}; document->root = &json_number; }
    return 0;
}
static XJsonValue *xapi_jsonObjectGet(XJsonValue *root, const char *) { return root; }
static void xapi_freeJsonDocument(XJsonDocument *) {}
#include "environment_service.inc"

static std::string value(char **environment, const char *name)
{
    for (size_t i = 0; environment && environment[i]; ++i)
    {
        const char *equal = strchr(environment[i], '=');
        if (equal && std::string(environment[i], (size_t)(equal - environment[i])) == name) return equal + 1;
    }
    return "<absent>";
}

static void poll_once()
{
    try { environment_worker(nullptr); } catch (const StopPass &) {}
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    put("/users/alice", "", file_dir);
    put("/users/bob", "", file_dir);
    put("/system/system.env", "BOTH=system\nSYSTEM_ONLY=yes\nPATH=/bin:/system\n");
    put("/users/alice/user.env", "BOTH=alice\nPATH=/alice/bin\nEMPTY=\n");
    put("/users/alice/.bashrc", "# user bytes\nexport LINUX=mine\n");
    size_t count = 0;
    char **old = environment_for_user("alice", &count);
    assert(old && count == 5 && old[count] == nullptr);
    assert(value(old, "BOTH") == "alice" && value(old, "PATH") == "/alice/bin");
    assert(value(old, "SYSTEM_ONLY") == "yes" && value(old, "EMPTY") == "");
    char **bob = environment_for_user("bob", &count);
    assert(bob && value(bob, "BOTH") == "system" && value(bob, "EMPTY") == "<absent>");
    environment_free(bob);
    assert(!environment_for_user("../bob", &count));
    assert(!environment_for_user("alice/bob", &count));
    put("/users/alice/user.env", "BOTH='unterminated\n");
    assert(environment_reload("alice") == -EINVAL);
    char **unchanged = environment_for_user("alice", &count);
    assert(unchanged && value(unchanged, "BOTH") == "alice");
    environment_free(unchanged);
    put("/users/alice/user.env", "BOTH=updated\nLITERAL=\"$(touch /tmp/xj380-env-injection) ' \\\\ literal\"\n");
    assert(!environment_reload("alice"));
    char **updated = environment_for_user("alice", &count);
    assert(value(updated, "BOTH") == "updated" && value(updated, "PATH") == "/bin:/system");
    assert(value(old, "BOTH") == "alice");
    environment_free(updated);
    environment_free(old);
    assert(environment_init_profile("bob"));
    put("/users/bob/user.env", "# intentionally empty\n");
    assert(environment_init_profile("bob") && files["/users/bob/user.env"]->text == "# intentionally empty\n");
    put("/users/bob/user.env", "elsewhere", file_symlink);
    assert(!environment_init_profile("bob"));
    assert(environment_reload("bob") == -EINVAL);
    files.erase("/users/bob/user.env");

    environment_start_worker();
    environment_start_worker();
    assert(workers == 1);
    poll_once();
    AccountEnvironment *alice = account_for("alice");
    assert(alice->interval == 120 && alice->published_generation == 1);
    std::string original_rc = files["/users/alice/.bashrc"]->text;
    assert(original_rc.find("# user bytes\nexport LINUX=mine\n") == 0);
    assert(original_rc.find("# XJ380 environment bridge v1") != std::string::npos);
    assert(files["/users/alice/.xj380-env.1"]->text.find("# end 1\n") != std::string::npos);
    auto first = files["/users/alice/.xj380-env.1"]->text;
    put("/system/system.env", "BOTH=system-new\nSYSTEM_ONLY=changed\nPATH=/bin:/system\n");
    clock_value += 119000000000ULL;
    poll_once();
    assert(alice->published_generation == 1); // Default is two minutes.
    clock_value += 1000000000ULL;
    poll_once();
    assert(alice->published_generation == 2);
    assert(files["/users/alice/.xj380-env.1"]->text == first); // Previous complete slot survives.
    assert(files["/users/alice/.bashrc"]->text == original_rc); // Idempotent hooks.
    put("/users/alice/settings.json", "{\"linux_env_sync_interval_seconds\":1}");
    put("/system/system.env", "SYSTEM_ONLY=fast\n");
    ++clock_value;
    poll_once();
    assert(alice->interval == 1 && alice->published_generation == 3);
    put("/users/alice/settings.json", "{\"linux_env_sync_interval_seconds\":0}");
    assert(read_interval("alice") == 120);
    put("/users/alice/settings.json", "{\"linux_env_sync_interval_seconds\":1.5}");
    assert(read_interval("alice") == 120);
    std::ofstream(std::string(argv[1]) + "/generated.env") << files["/users/alice/.xj380-env.1"]->text;

    // A non-writable hook must not cause a new data-slot write every second.
    put("/users/bob/.bashrc", "elsewhere", file_symlink);
    put("/system/system.env", "SYSTEM_ONLY=retry\n");
    assert(!environment_reload("bob"));
    poll_once();
    AccountEnvironment *bob_account = account_for("bob");
    uint64_t attempted_generation = bob_account->published_generation;
    clock_value += 1000000000ULL;
    poll_once();
    assert(bob_account->published_generation == attempted_generation);
    clock_value += 120000000000ULL;
    poll_once();
    assert(bob_account->published_generation == attempted_generation + 1);

    std::vector<std::thread> readers;
    for (unsigned n = 0; n < 8; ++n) readers.emplace_back([] {
        for (unsigned i = 0; i < 100; ++i)
        {
            size_t count;
            char **copy = environment_for_user("alice", &count);
            assert(copy && value(copy, "BOTH") == "updated");
            environment_free(copy);
        }
    });
    for (auto &reader : readers) reader.join();
    return 0;
}
