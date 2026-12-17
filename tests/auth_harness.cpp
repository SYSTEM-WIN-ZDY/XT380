// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <sys/random.h>
#include <errno.h>
#include "permission_types.h"
#include "xauth.h"
#include "auth_store.h"
#include "auth_crypto.h"
#include <mbedtls/hmac_drbg.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/rsa.h>

struct UserInfo
{
    char name[64];
    UserType user_type;
    UserPermisson user_prms;
    char **envp;
    size_t envc;
    int fgproc;
    char password[64];
};
struct UserRegisterList { int user_count; UserInfo uinf[128]; };
static_assert(sizeof(UserInfo) == 168 && sizeof(UserRegisterList) == 21512, "Legacy x86_64 ABI");
struct process_control_block { uint64_t pid; UserInfo permission_user; };
struct Task { process_control_block *parent_group; unsigned ime_config_depth; };
using pcb_t = process_control_block *;
using tcb_t = Task *;
static process_control_block process = {10, {}};
static Task task = {&process, 0};
static tcb_t get_current_task() { return &task; }
static uint64_t clock_ns = 100000000000ULL, session_id = 1;
static uint64_t nanoTime() { return clock_ns; }
static UserInfo session_user = {};
static UserInfo *current_user = &session_user;
static unsigned profile_initializations, special_initializations;
static bool ready;
static void user_session_set_ready(bool value) { ready = value; }
static bool permissions_session_snapshot(UserInfo *out, uint64_t *generation)
{
    *generation = session_id;
    if (ready) *out = session_user;
    return ready;
}
static constexpr int SPIN_INIT = 0, MUTEX_UNLOCKED = 0;
struct mutex_t { int lock, state; void *owner, *queue; size_t count; bool recursive; };
static std::recursive_mutex host_mutex;
static bool abandoned;
static int mutex_lock_recoverable(mutex_t *, bool *recovered)
{
    host_mutex.lock();
    *recovered = abandoned;
    abandoned = false;
    return 0;
}
static int mutex_unlock(mutex_t *) { host_mutex.unlock(); return 0; }

enum { file_dir = 2, file_block = 4, file_symlink = 16 };
struct Node
{
    unsigned type = 0;
    Node *linkto = nullptr;
    size_t size = 0;
    std::string path;
    std::vector<uint8_t> data;
};
using vfs_node_t = Node *;
static std::map<std::string, Node> files;
static int file_error;
static std::string fail_path;
static bool fail_entropy;
static int permissions_file_error() { return file_error; }
static vfs_node_t vfs_open_no_follow(const char *path)
{
    assert(task.ime_config_depth);
    auto entry = files.find(path);
    file_error = entry == files.end() ? ENOENT : 0;
    return entry == files.end() ? nullptr : &entry->second;
}
static char *vfs_get_fullpath(Node *node) { return strdup(node->path.c_str()); }
static int vfs_close(Node *) { return 0; }
static int vfs_mkfile(const char *path)
{
    assert(task.ime_config_depth);
    Node &node = files[path];
    node.path = path;
    return 0;
}
static int vfs_mkdir(const char *path) { vfs_mkfile(path); files[path].type = file_dir; return 0; }
static size_t vfs_read(Node *node, void *buffer, size_t offset, size_t bytes)
{
    assert(task.ime_config_depth);
    if (offset > node->data.size()) return 0;
    bytes = std::min(bytes, node->data.size() - offset);
    if (bytes) memcpy(buffer, node->data.data() + offset, bytes);
    return bytes;
}
static size_t vfs_write(Node *node, void *buffer, size_t offset, size_t bytes)
{
    assert(task.ime_config_depth);
    if (node->path == fail_path) return 0;
    if (node->data.size() < offset + bytes) node->data.resize(offset + bytes);
    memcpy(node->data.data() + offset, buffer, bytes);
    node->size = node->data.size();
    return bytes;
}
static int vfs_resize(Node *node, size_t bytes)
{
    if (node->path == fail_path) return EIO;
    node->data.resize(bytes);
    node->size = bytes;
    return 0;
}
static bool ext4fs_owns_node(Node *) { return true; }
static int ext4fs_sync(Node *node) { return node->path == fail_path ? -EIO : 0; }
static bool get_hardware_random_bytes(void *data, size_t bytes)
{
    return !fail_entropy && ::getrandom(data, bytes, 0) == (ssize_t)bytes;
}
static bool get_secure_random_bytes(void *data, size_t bytes) { return get_hardware_random_bytes(data, bytes); }
int user_session_login(const char *, const char *);
int user_session_create_first(const char *, const char *);
#include "auth_crypto_production.inc"
#include "user_auth_production.inc"

static void set_current_user_from_info(UserInfo *info)
{
    assert(!info->password[0]);
    session_user = *info;
    process.permission_user = *info;
    ++session_id;
}
static bool init_user_profile(const char *name)
{
    assert(!ready && !strcmp(name, session_user.name));
    ++profile_initializations;
    return true;
}
static int special_permissions_load_user(const char *name)
{
    assert(!ready && !strcmp(name, session_user.name));
    ++special_initializations;
    return 0;
}
#include "auth_activation_production.inc"

static int encrypt_random(void *, unsigned char *data, size_t bytes)
{
    return get_hardware_random_bytes(data, bytes) ? 0 : -1;
}
static XAuthRequest seal(const XAuthChallenge &challenge, const char *password, const uint8_t *authorization = nullptr,
                         bool wrong_nonce = false)
{
    XAuthPlaintext plain = {};
    plain.version = XAUTH_VERSION;
    plain.operation = challenge.operation;
    plain.id = challenge.id;
    memcpy(plain.nonce, challenge.nonce, 32);
    if (wrong_nonce) plain.nonce[0] ^= 1;
    memcpy(plain.username, challenge.username, 64);
    strcpy(plain.password, password);
    if (authorization) memcpy(plain.grant, authorization, 32);
    XAuthRequest request = {sizeof(request), XAUTH_VERSION, challenge.id, {}};
    mbedtls_rsa_context key;
    mbedtls_rsa_init(&key);
    const unsigned char exponent[] = {1, 0, 1};
    const unsigned char label[] = "XJ380 auth v1";
    assert(!mbedtls_rsa_import_raw(&key, challenge.modulus, 384, nullptr, 0, nullptr, 0, nullptr, 0,
                                    exponent, sizeof(exponent)));
    assert(!mbedtls_rsa_complete(&key));
    assert(!mbedtls_rsa_set_padding(&key, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA256));
    assert(!mbedtls_rsa_rsaes_oaep_encrypt(&key, encrypt_random, nullptr, label, sizeof(label) - 1,
                                          sizeof(plain), (unsigned char *)&plain, request.ciphertext));
    mbedtls_rsa_free(&key);
    auth_erase(&plain, sizeof(plain));
    return request;
}

static XAuthChallenge begin_auth(unsigned op, const char *name, const uint8_t *authorization = nullptr)
{
    XAuthBegin input = {sizeof(input), XAUTH_VERSION, op, 0, {}, {}};
    strcpy(input.username, name);
    if (authorization) memcpy(input.grant, authorization, 32);
    XAuthChallenge output = {};
    assert(user_auth_begin(&input, &output) == 0);
    return output;
}

static int finish_auth(unsigned op, const char *name, const char *password, XAuthResult *result = nullptr,
                       const uint8_t *authorization = nullptr)
{
    auto challenge = begin_auth(op, name, authorization);
    auto request = seal(challenge, password, authorization);
    XAuthResult local = {};
    unsigned operation = 0;
    int error = user_auth_finish(&request, result ? result : &local, &operation);
    assert(error || operation == op);
    return error;
}

static void reset()
{
    files.clear();
    fail_path.clear();
    ready = false;
    process.pid = 10;
    retry_after = 0;
    failed_attempts = 0;
    memset(slots, 0, sizeof(slots));
    ++session_id;
    clock_ns += 100000000000ULL;
}

static void assert_private(const char *secret)
{
    for (const auto &entry : files)
    {
        const auto &bytes = entry.second.data;
        std::string text(bytes.begin(), bytes.end());
        assert(text.find(secret) == std::string::npos);
    }
    assert(task.ime_config_depth == 0);
}

static void legacy(const char *password)
{
    UserRegisterList registry = {};
    registry.user_count = 3;
    strcpy(registry.uinf[0].name, "Root");
    registry.uinf[0].user_type = XUT_Root;
    strcpy(registry.uinf[1].name, "existing-user");
    strcpy(registry.uinf[1].password, password);
    registry.uinf[1].user_type = XUT_Custom;
    registry.uinf[1].user_prms = user_permissions_from_mask(XPERM_R | XPERM_CS | XPERM_SR);
    registry.uinf[1].envp = (char **)0xdeadbeef;
    strcpy(registry.uinf[2].name, "empty-password");
    registry.uinf[2].user_type = XUT_Visitor;
    Node &node = files[primary_path];
    node.path = primary_path;
    node.data.resize(sizeof(registry));
    memcpy(node.data.data(), &registry, sizeof(registry));
    node.size = sizeof(registry);
    auth_erase(&registry, sizeof(registry));
}

int main(int argc, char **)
{
    if (argc > 1)
    {
        fail_entropy = true;
        legacy("entropy-protected");
        auto before = files[primary_path].data;
        assert(user_auth_oobe_state() == -ENODATA);
        assert(files[primary_path].data == before && !files.count(commit_path));
        puts("entropy failure preserves legacy accounts: passed");
        return 0;
    }
    uint8_t salt[32], digest[32];
    memset(salt, 0x42, sizeof(salt));
    assert(!auth_password_hash("test-password", salt, 600000, digest));
    for (uint8_t byte : digest) printf("%02x", byte);
    puts("");

    assert(user_auth_oobe_state() == 1);
    assert(!finish_auth(XAUTH_CREATE_FIRST, "alice", "first-password"));
    assert(profile_initializations == 1 && special_initializations == 1);
    assert_private("first-password");
    assert(user_auth_oobe_state() == 0);
    XAccountInfo info = {};
    process.permission_user.user_type = XUT_Visitor;
    assert(!user_auth_account_info(&info) && info.user_type == XUT_Admin);
    assert(info.permissions == user_type_permission_mask(XUT_Admin));
    auto challenge = begin_auth(XAUTH_LOGIN, "alice");
    auto request = seal(challenge, "first-password");
    auto encrypted_again = seal(challenge, "first-password");
    assert(memcmp(request.ciphertext, encrypted_again.ciphertext, XAUTH_RSA_BYTES));
    XAuthResult result = {};
    unsigned operation = 0;
    ++process.pid;
    assert(user_auth_finish(&request, &result, &operation) == -EACCES);
    --process.pid;
    assert(!user_auth_finish(&request, &result, &operation));
    assert(user_auth_finish(&request, &result, &operation) == -EACCES);
    challenge = begin_auth(XAUTH_LOGIN, "alice");
    request = seal(challenge, "first-password", nullptr, true);
    assert(user_auth_finish(&request, &result, &operation) == -EACCES);
    request = seal(challenge, "first-password");
    assert(user_auth_finish(&request, &result, &operation) == -EACCES);
    challenge = begin_auth(XAUTH_LOGIN, "alice");
    request = seal(challenge, "first-password");
    request.ciphertext[21] ^= 0x80;
    assert(user_auth_finish(&request, &result, &operation) == -EACCES);
    challenge = begin_auth(XAUTH_LOGIN, "alice");
    request = seal(challenge, "first-password");
    clock_ns += challenge_lifetime + 1;
    assert(user_auth_finish(&request, &result, &operation) == -EACCES);

    assert(finish_auth(XAUTH_VERIFY_PASSWORD, "", "incorrect") == -EACCES);
    XAuthBegin input = {sizeof(input), XAUTH_VERSION, XAUTH_VERIFY_PASSWORD, 0, {}, {}};
    assert(user_auth_begin(&input, &challenge) == -EAGAIN);
    clock_ns += 100000000000ULL;
    assert(!finish_auth(XAUTH_VERIFY_PASSWORD, "", "first-password", &result));
    uint8_t authorization[32];
    memcpy(authorization, result.grant, 32);
    input.operation = XAUTH_CHANGE_PASSWORD;
    assert(user_auth_begin(&input, &challenge) == -EACCES);
    assert(!finish_auth(XAUTH_CHANGE_PASSWORD, "", "second-password", nullptr, authorization));
    assert_private("first-password");
    assert_private("second-password");
    assert(user_auth_begin(&input, &challenge) == -EACCES);
    auto committed_new = files[primary_path].data;
    assert(finish_auth(XAUTH_LOGIN, "alice", "first-password") == -EACCES);
    clock_ns += 100000000000ULL;
    assert(!finish_auth(XAUTH_LOGIN, "alice", "second-password"));

    // Corrupt primary recovers only the current committed journal. Losing both
    // copies or the commit record fails closed and never reopens registration.
    files[primary_path].data[0] ^= 1;
    assert(user_auth_oobe_state() == 0 && files[primary_path].data == committed_new);
    files[primary_path].data[0] ^= 1;
    files[pending_path].data[0] ^= 1;
    assert(user_auth_oobe_state() == -EIO);
    reset();
    legacy("legacy-password");
    assert(user_auth_oobe_state() == 0);
    assert_private("legacy-password");
    UserInfo users[4] = {};
    assert(user_auth_list(users, 4) == 2 && users[0].user_type == XUT_Custom);
    assert(user_permission_mask(users[0].user_prms) == (XPERM_R | XPERM_CS | XPERM_SR));
    assert(!users[0].password[0] && !users[0].envp);
    assert(!finish_auth(XAUTH_LOGIN, "existing-user", "legacy-password"));
    assert(!user_auth_account_info(&info) && info.permissions == (XPERM_R | XPERM_CS | XPERM_SR));
    assert(user_auth_create_first("replacement", "replacement-password", &users[0]) == -EEXIST);
    assert(!user_auth_login("empty-password", "", &users[0]));
    auto snapshot = files;
    files.erase(commit_path);
    assert(user_auth_oobe_state() == -EIO);
    files = snapshot;
    files[commit_path].data[0] ^= 1;
    assert(user_auth_oobe_state() == -EIO);
    files = snapshot;
    files[primary_path].type = file_symlink;
    fail_path = primary_path;
    assert(user_auth_oobe_state() == -EIO);
    fail_path.clear();

    reset();
    legacy("keep-existing");
    auto original = files[primary_path].data;
    fail_path = pending_path;
    assert(user_auth_oobe_state() == -EIO);
    assert(files[primary_path].data == original && !files.count(commit_path));
    fail_path.clear();
    assert(user_auth_oobe_state() == 0);
    assert(!finish_auth(XAUTH_LOGIN, "existing-user", "keep-existing"));
    assert(!finish_auth(XAUTH_VERIFY_PASSWORD, "", "keep-existing", &result));
    fail_path = primary_path;
    assert(finish_auth(XAUTH_CHANGE_PASSWORD, "", "committed-recovery", nullptr, result.grant) == -EIO);
    fail_path.clear();
    assert(user_auth_oobe_state() == 0);
    assert(!user_auth_login("existing-user", "committed-recovery", &users[0]));
    assert(user_auth_login("existing-user", "keep-existing", &users[0]) == -EACCES);
    clock_ns += 100000000000ULL;
    assert(!finish_auth(XAUTH_VERIFY_PASSWORD, "", "committed-recovery", &result));
    abandoned = true;
    memcpy(input.grant, result.grant, 32);
    assert(user_auth_begin(&input, &challenge) == -EACCES);
    assert(!finish_auth(XAUTH_VERIFY_PASSWORD, "", "committed-recovery", &result));
    memcpy(input.grant, result.grant, 32);
    user_auth_process_exit(&process);
    assert(user_auth_begin(&input, &challenge) == -EACCES);
    assert(task.ime_config_depth == 0);
    reset();
    legacy("malformed-account");
    auto legacy_bytes = files[primary_path].data;
    uint32_t invalid_role = 0xffffffffU;
    memcpy(files[primary_path].data.data() + offsetof(UserRegisterList, uinf) + sizeof(UserInfo) +
           offsetof(UserInfo, user_type), &invalid_role, sizeof(invalid_role));
    assert(user_auth_oobe_state() == -EIO && !files.count(commit_path));
    files[primary_path].data = legacy_bytes;
    files[primary_path].data[offsetof(UserRegisterList, uinf) + sizeof(UserInfo) + offsetof(UserInfo, user_prms)] = 2;
    assert(user_auth_oobe_state() == -EIO && !files.count(commit_path));
    puts("account migration, KDF, OAEP, replay, session, permissions, change and recovery: passed");
}
