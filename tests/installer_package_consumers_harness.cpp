// SPDX-License-Identifier: Apache-2.0
// Original integration seams around extracted, unchanged production functions.
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <sys/mman.h>
#include <installer/package.h>
#include <installer_protocol.h>

constexpr int EOK = 0;
static unsigned effects, allocations;
static bool fail_allocation;
static void *test_malloc(size_t size)
{
    ++allocations;
    return fail_allocation ? nullptr : std::malloc(size);
}

#define malloc test_malloc
#include "validation.inc"
#undef malloc
struct BOOT_CONFIG
{
    uint64_t installer_root_pak, installer_root_pak_size, system_payload_pak, system_payload_pak_size;
};
#include "root_consumer.inc"

static uint64_t installer_normalize_components(uint64_t components) { return components; }
static bool installer_should_skip_payload_path(const char *, uint32_t, uint64_t) { return false; }
#include "space_consumer.inc"

struct installer_copy_context
{
    int dirs;
    uint64_t total_file_count, copy_start_ns, total_file_bytes, current_file_size;
    unsigned last_percent;
};
static uint64_t nanoTime() { return 0; }
static void installer_dir_cache_init(int *, uint64_t) {}
static void installer_dir_cache_add(int *, const char *) {}
static void installer_dir_cache_free(int *) {}
static int installer_write_payload_file(installer_copy_context *, const char *, const uint8_t *, size_t, const char *)
{
    ++effects;
    return 0;
}
#include "repair_consumer.inc"

using Bytes = std::vector<uint8_t>;
static void append(Bytes &bytes, uint64_t value, unsigned width)
{
    for (unsigned i = 0; i < width; ++i) bytes.push_back(uint8_t(value >> (i * 8)));
}

static void entry(Bytes &bytes, const char *name, uint16_t kind, const char *data = "")
{
    size_t length = std::strlen(name), size = std::strlen(data);
    append(bytes, length, 2);
    append(bytes, kind, 2);
    append(bytes, kind == 2 ? 0755 : 0644, 4);
    append(bytes, size, 8);
    bytes.insert(bytes.end(), name, name + length);
    bytes.insert(bytes.end(), data, data + size);
}

static Bytes package(const char *last = "/second")
{
    Bytes bytes{'X','J','P','A','K','1','0',0};
    append(bytes, 2, 8);
    // Deliberately leaves the following wire record unaligned.
    entry(bytes, "/first", 1, "first-data!");
    entry(bytes, last, 1, "second-data");
    return bytes;
}

static void rejected_span_without_effects(const uint8_t *bytes, size_t size, int expected = 0)
{
    effects = 0;
    int result = installer_validate_legacy_pak(bytes, size);
    assert(result < 0 && (!expected || result == expected) && effects == 0);
    uint64_t data = 999, required = 999;
    result = installer_payload_required_space_ex(bytes, size, 0, 0,
                                                  &data, &required, nullptr, nullptr, nullptr);
    assert(result < 0 && (!expected || result == expected) && effects == 0 && data == 0 && required == 0);
    result = installer_copy_payload_file_by_rel(bytes, size, "/first", "/target");
    assert(result < 0 && (!expected || result == expected) && effects == 0);
}

static void rejected_without_effects(const Bytes &bytes, int expected = 0)
{
    rejected_span_without_effects(bytes.data(), bytes.size(), expected);
}

int main()
{
    Bytes good = package();
    assert(installer_validate_legacy_pak(good.data(), good.size()) == 0);
    assert(installer_validate_legacy_pak(good.data(), good.size()) == 0 && effects == 0);
    effects = 0;
    assert(installer_copy_payload_file_by_rel(good.data(), good.size(), "/first", "/target") == 0 && effects == 1);
    Bytes unaligned{0};
    unaligned.insert(unaligned.end(), good.begin(), good.end());
    effects = 0;
    assert(installer_validate_legacy_pak(unaligned.data() + 1, good.size()) == 0 && effects == 0);
    uint64_t checked_data = 0, checked_required = 0;
    assert(installer_payload_required_space_ex(unaligned.data() + 1, good.size(), 0, 0,
                                               &checked_data, &checked_required, nullptr, nullptr, nullptr) == 0);
    effects = 0;
    assert(installer_copy_payload_file_by_rel(unaligned.data() + 1, good.size(), "/first", "/target") == 0 &&
           effects == 1);
    Bytes broken = good;
    broken.pop_back();
    rejected_without_effects(broken);
    broken = good;
    broken.push_back(0);
    rejected_without_effects(broken);
    rejected_without_effects(package("/first"));
    rejected_without_effects(package("/../escape"));
    rejected_without_effects(package("/first/child"));
    rejected_without_effects(package("/missing/child"));
    broken = good;
    broken[16 + 16 + 2] = 0; // Embedded NUL in the first path.
    rejected_without_effects(broken);
    broken = good;
    broken[8] = 0xff; // Bounded header rejection before arena allocation.
    unsigned before = allocations;
    rejected_without_effects(broken);
    assert(allocations == before);
    fail_allocation = true;
    rejected_without_effects(good, -ENOMEM);
    fail_allocation = false;

    // A mapped sparse virtual span exercises the real parser without reading or
    // allocating 4 GiB of payload. FAT32 must reject the unrepresentable size
    // during preflight, rather than after formatting or creating the first file.
    size_t large_size = (size_t(1) << 32) + 38;
    auto *large = static_cast<uint8_t *>(mmap(nullptr, large_size, PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    assert(large != MAP_FAILED);
    Bytes prefix{'X','J','P','A','K','1','0',0};
    append(prefix, 1, 8);
    append(prefix, 6, 2); append(prefix, 1, 2); append(prefix, 0644, 4);
    append(prefix, uint64_t(1) << 32, 8);
    const char large_name[] = "/first";
    prefix.insert(prefix.end(), large_name, large_name + 6);
    std::memcpy(large, prefix.data(), prefix.size());
    rejected_span_without_effects(large, large_size, xjpak2::TooBig);
    assert(munmap(large, large_size) == 0);

    // A well-formed minimal PAK2 directory is still refused by all legacy apply
    // paths: validation support does not authorize dropping its richer metadata.
    Bytes v2(64 + 64 + 1, 0);
    std::memcpy(v2.data(), "XJPAK20", 7);
    auto set = [&](size_t offset, uint64_t value, unsigned width) {
        for (unsigned i = 0; i < width; ++i) v2[offset + i] = uint8_t(value >> (i * 8));
    };
    set(8, 2, 4); set(12, 64, 4); set(16, v2.size(), 8); set(24, 1, 8); set(32, 1, 8);
    set(64, 65, 8); set(72, 1, 4); set(76, 2, 2); set(80, 1, 8); set(96, 0755, 4);
    v2.back() = '/';
    set(56, xjpak2::crc32c(v2.data() + 64, v2.size() - 64), 4);
    set(60, xjpak2::crc32c(v2.data(), 60), 4);
    rejected_without_effects(v2, -EOPNOTSUPP);

    // Legacy boot flags/raw physical pointers now refuse every root apply,
    // even for complete valid packages. The new private-root test exercises the
    // actual session-owned construction/rollback path separately.
    effects = 0;
    BOOT_CONFIG config{1, broken.size(), 2, good.size()};
    unsigned before_legacy = allocations;
    assert(installer_prepare_root(config) == -EOPNOTSUPP && effects == 0 && allocations == before_legacy);
    config = {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};
    assert(installer_prepare_root(config) == -EOPNOTSUPP && effects == 0 && allocations == before_legacy);
    void *guard = mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guard != MAP_FAILED);
    assert(installer_prepare_root(*static_cast<const BOOT_CONFIG *>(guard)) == -EOPNOTSUPP);
    assert(munmap(guard, 4096) == 0);
    std::puts("consumer validation scenarios passed");
}
