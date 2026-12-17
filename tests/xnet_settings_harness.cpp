// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/kernel/net/xnet_settings.h"
#include "vectors.inc"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fs/vfs/vfs.h>
#include <map>
#include <string>

static std::map<std::string, Node> files;
static int                         error_code, write_index, write_fail = -1, write_prefix, sync_index, sync_fail = -1;
static bool                        read_fail, resize_fail, close_fail, create_fail, unsupported, fat;
static const char *slot0 = "/config/network/settings.0.conf", *slot1 = "/config/network/settings.1.conf";

static Node *put(const char *path, const std::string &data = "", bool directory = false)
{
    Node &node = files[path];
    node.path  = path;
    node.data  = data;
    node.size  = data.size();
    node.type  = directory ? file_dir : file_none;
    return &node;
}
static void reset()
{
    files.clear();
    error_code  = 0;
    write_index = sync_index = 0;
    write_fail = sync_fail = -1;
    read_fail = resize_fail = close_fail = create_fail = unsupported = fat = false;
    put("/config", "", true);
    put("/config/network", "", true);
}
int permissions_file_error()
{
    return error_code;
}
int vfs_last_error()
{
    return error_code ? error_code : EIO;
}
vfs_node_t vfs_open_no_follow(const char *path)
{
    error_code = 0; // Exercise the legacy FAT missing-without-errno path too.
    auto it    = files.find(path);
    return it == files.end() ? nullptr : &it->second;
}
int vfs_mkdir(const char *path)
{
    if (create_fail)
    {
        error_code = ENOSPC;
        return -1;
    }
    put(path, "", true);
    return 0;
}
int vfs_mkfile(const char *path)
{
    if (create_fail)
    {
        error_code = ENOSPC;
        return -1;
    }
    put(path);
    return 0;
}
int vfs_close(vfs_node_t)
{
    return close_fail ? -EIO : 0;
}
char *vfs_get_fullpath(vfs_node_t node)
{
    return strdup(node->path.c_str());
}
size_t vfs_read(vfs_node_t node, void *out, size_t offset, size_t bytes)
{
    if (read_fail) return size_t(-1);
    if (offset >= node->data.size()) return 0;
    size_t n = node->data.size() - offset;
    if (n > bytes) n = bytes;
    std::memcpy(out, node->data.data() + offset, n);
    return n;
}
size_t vfs_write(vfs_node_t node, void *data, size_t offset, size_t bytes)
{
    size_t n = bytes;
    if (write_index++ == write_fail && n > unsigned(write_prefix)) n = unsigned(write_prefix);
    if (node->data.size() < offset + n) node->data.resize(offset + n);
    std::memcpy(&node->data[0] + offset, data, n);
    node->size = node->data.size();
    return n;
}
int vfs_resize(vfs_node_t node, uint64_t bytes)
{
    if (resize_fail)
    {
        error_code = ENOSPC;
        return -ENOSPC;
    }
    node->data.resize(size_t(bytes));
    node->size = bytes;
    return 0;
}
bool ext4fs_owns_node(vfs_node_t)
{
    return !fat && !unsupported;
}
int ext4fs_sync(vfs_node_t)
{
    return sync_index++ == sync_fail ? -EIO : 0;
}
vfs_filesystem_t get_filesystem_node(vfs_node_t)
{
    static FileSystem fatfs = {"fatfs"}, tmpfs = {"tmpfs"};
    return unsupported ? &tmpfs : &fatfs;
}

static XNetSavedConfig read_config()
{
    XNetSavedConfig result = {};
    assert(!xnet_settings_read(&result));
    return result;
}
static XNetSavedConfig profile()
{
    auto result                = read_config();
    result.flags               = XNET_SAVED_ENABLED;
    result.ipv4.method         = XNET_CONFIG_STATIC;
    result.ipv4.address.family = result.ipv4.gateway.family = XNET_IPV4;
    const uint8_t ip[] = {192, 0, 2, 10}, gw[] = {192, 0, 2, 1}, dns[] = {223, 5, 5, 5};
    std::memcpy(result.ipv4.address.bytes, ip, 4);
    std::memcpy(result.ipv4.gateway.bytes, gw, 4);
    result.ipv4.prefix_bits      = 24;
    result.dns.method            = XNET_DNS_MANUAL;
    result.dns.server_count      = 1;
    result.dns.servers[0].family = XNET_IPV4;
    std::memcpy(result.dns.servers[0].bytes, dns, 4);
    return result;
}
static void valid_previous(const XNetSavedConfig &current)
{
    auto actual = read_config();
    assert(actual.revision == current.revision && actual.ipv4.address.bytes[3] == current.ipv4.address.bytes[3]);
}

int main()
{
    reset();
    files.erase("/config/network");
    auto empty = read_config();
    assert(!empty.flags && !empty.revision && empty.ipv4.method == XNET_CONFIG_DHCP &&
           empty.dns.method == XNET_DNS_AUTO);
    assert(!files.count("/config/network")); // Reading never creates storage.
    auto first = profile();
    assert(!xnet_settings_save(first));
    auto saved = read_config();
    assert(saved.revision == 1 && saved.flags == XNET_SAVED_ENABLED && !xnet_settings_validate(saved));
    assert(files[slot0].data == valid_one); // Independent Python/zlib encoding vector.
    auto second                  = saved;
    second.ipv4.address.bytes[3] = 20;
    assert(!xnet_settings_save(second));
    auto latest = read_config();
    assert(latest.revision == 2 && files[slot1].data == valid_two);
    write_index = 0;
    assert(xnet_settings_save(saved) == -ESTALE && write_index == 0);
    const auto baseline = files;

    // Every byte boundary and every single-bit corruption of the latest file
    // must recover the previous complete policy, never a partially parsed one.
    for (size_t cut = 0; cut < std::strlen(valid_two); ++cut)
    {
        files = baseline;
        files[slot1].data.resize(cut);
        files[slot1].size = cut;
        auto recovered    = read_config();
        assert(recovered.revision == 1 && (recovered.flags & XNET_SAVED_RECOVERED));
        files                   = baseline;
        files[slot1].data[cut] ^= 1;
        recovered               = read_config();
        assert(recovered.revision == 1 && (recovered.flags & XNET_SAVED_RECOVERED));
    }
    for (const char *bad : invalid_records)
    {
        reset();
        put(slot0, bad);
        XNetSavedConfig sentinel = {};
        sentinel.revision        = 987;
        assert(xnet_settings_read(&sentinel) == -EBADMSG && sentinel.revision == 987);
    }
    reset();
    put(slot0, valid_v6);
    auto external_v6 = read_config();
    assert(external_v6.dns.server_count == 2 && external_v6.dns.servers[0].scope_id == 1 &&
           external_v6.dns.servers[1].family == XNET_IPV6);
    assert(!xnet_settings_save(external_v6));
    auto external_roundtrip = read_config();
    assert(!std::memcmp(&external_roundtrip.dns, &external_v6.dns, sizeof(external_v6.dns)));
    // A disabled snapshot is a durable tombstone, including after corruption
    // of an older enabled slot. The store does not silently revive networking.
    files        = baseline;
    latest.flags = 0;
    assert(!xnet_settings_save(latest));
    assert(!(read_config().flags & XNET_SAVED_ENABLED) && read_config().revision == 3);
    const auto disabled = files;
    put(slot1, "partial");
    assert(!(read_config().flags & XNET_SAVED_ENABLED) && (read_config().flags & XNET_SAVED_RECOVERED));
    files = disabled;
    put(slot0, "partial");
    assert(!(read_config().flags & XNET_SAVED_ENABLED) && read_config().revision == 3);

    // Simulate every short-write prefix in invalidation, body and final marker.
    auto next                  = latest;
    next.flags                 = XNET_SAVED_ENABLED;
    next.ipv4.address.bytes[3] = 30;
    for (int operation = 0; operation < 3; ++operation)
        for (unsigned prefix = 0; prefix < (operation == 1 ? std::strlen(valid_two) : 8); ++prefix)
        {
            files        = baseline;
            write_index  = 0;
            write_fail   = operation;
            write_prefix = int(prefix);
            assert(xnet_settings_save(next) == -EIO);
            write_fail = -1;
            valid_previous(latest);
        }
    for (int operation = 0; operation < 6; ++operation)
    {
        files           = baseline;
        write_index     = 0;
        write_fail      = operation;
        write_prefix    = 0;
        auto tombstone  = latest;
        tombstone.flags = 0;
        assert(xnet_settings_save(tombstone) == -EIO);
        write_fail     = -1;
        auto recovered = read_config();
        assert(recovered.revision == 2 || (recovered.revision == 3 && !(recovered.flags & XNET_SAVED_ENABLED)));
        if (operation >= 3) assert(!(recovered.flags & XNET_SAVED_ENABLED));
    }
    files = baseline;
    for (int step = 0; step < 4; ++step)
    {
        files      = baseline;
        sync_index = 0;
        sync_fail  = step;
        assert(xnet_settings_save(next) == -EIO);
        sync_fail    = -1;
        auto current = read_config();
        assert((current.revision == 2 && current.ipv4.address.bytes[3] == 20) ||
               (current.revision == 3 && current.ipv4.address.bytes[3] == 30));
    }
    files       = baseline;
    resize_fail = true;
    assert(xnet_settings_save(next) == -ENOSPC);
    resize_fail = false;
    valid_previous(latest);
    files       = baseline;
    read_fail   = true;
    write_index = 0;
    assert(xnet_settings_save(next) == -EIO && write_index == 0);
    read_fail  = false;
    files      = baseline;
    close_fail = true;
    assert(xnet_settings_save(next) == -EIO);
    close_fail  = false;
    unsupported = true;
    write_index = 0;
    assert(xnet_settings_save(next) == -EOPNOTSUPP && !write_index);
    unsupported = false;

    // Namespace substitutions are rejected before writing any foreign node.
    files                         = baseline;
    files["/config/network"].type = file_symlink;
    assert(xnet_settings_save(next) == -ELOOP);
    files             = baseline;
    files[slot0].type = file_stream;
    assert(xnet_settings_save(next) == -ELOOP);
    files             = baseline;
    files[slot1].path = "/outside/alias";
    assert(xnet_settings_save(next) == -ELOOP);
    files               = baseline;
    files[slot1].linkto = &files[slot0];
    assert(xnet_settings_save(next) == -ELOOP);

    // Corruption requires explicit force, while equal-revision disagreement
    // still advances beyond the conflicting revision during recovery.
    reset();
    put(slot0, "bad");
    put(slot1, "partial");
    assert(xnet_settings_save(first) == -EBADMSG);
    first.revision = XNET_CONFIG_ANY_REVISION;
    assert(!xnet_settings_save(first));
    assert(read_config().revision == 1);
    reset();
    put(slot0, valid_one);
    put(slot1, conflict);
    XNetSavedConfig out = {};
    assert(xnet_settings_read(&out) == -EBADMSG);
    assert(!xnet_settings_save(first) && read_config().revision == 2);
    reset();
    put(slot0, last_revision);
    assert(xnet_settings_save(first) == -EOVERFLOW);

    reset();
    fat            = true;
    first.revision = 0;
    assert(!xnet_settings_save(first));
    auto valid = read_config();
    assert(valid.revision == 1);
    valid.reserved = 1;
    assert(xnet_settings_validate(valid) == -EINVAL);
    valid.reserved              = 0;
    valid.ipv4.gateway.bytes[3] = 255;
    assert(xnet_settings_validate(valid) == -EINVAL);
    valid.ipv4.gateway.bytes[3] = 1;
    valid.ipv4.interface_id     = 2;
    assert(xnet_settings_validate(valid) == -ENODEV);
    // Extended records round-trip two DNS servers and scoped IPv6 values.
    valid                          = read_config();
    valid.dns.server_count         = 2;
    valid.dns.servers[0]           = {};
    valid.dns.servers[0].family    = XNET_IPV6;
    valid.dns.servers[0].bytes[0]  = 0xfe;
    valid.dns.servers[0].bytes[1]  = 0x80;
    valid.dns.servers[0].bytes[15] = 0x53;
    valid.dns.servers[0].scope_id  = 1;
    valid.dns.servers[1]           = first.dns.servers[0];
    assert(!xnet_settings_save(valid));
    auto dual_dns = read_config();
    assert(dual_dns.revision == valid.revision + 1 && !std::memcmp(&dual_dns.dns, &valid.dns, sizeof(valid.dns)));
    assert(files[slot1].data.find("format=xnet-2\n") != std::string::npos);
    auto bad_dns                    = dual_dns;
    bad_dns.dns.servers[0].scope_id = 2;
    assert(xnet_settings_validate(bad_dns) == -EINVAL);
    bad_dns                         = dual_dns;
    bad_dns.dns.servers[0].bytes[0] = 0xff;
    assert(xnet_settings_validate(bad_dns) == -EINVAL);
    dual_dns.dns.server_count = 1;
    dual_dns.dns.servers[1]   = {};
    assert(!xnet_settings_save(dual_dns));
    assert(read_config().dns.servers[0].scope_id == 1);
    reset();
    create_fail = true;
    assert(xnet_settings_save(first) == -ENOSPC);
    files.erase("/config/network");
    assert(xnet_settings_save(first) == -ENOSPC);
    std::puts("Persistent network snapshots: encoding, stale revisions, bytewise corruption, torn writes, tombstones "
              "and recovery: PASS");
}
