// SPDX-License-Identifier: Apache-2.0
#include "io_cache.h"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

constexpr size_t PAGE_SIZE = 4096;
constexpr size_t bytes = 1024 * 1024;
constexpr uint64_t abundant = (2048ULL << 20) / PAGE_SIZE;
static uint64_t now = 1000000000, available = abundant;
static unsigned live, attempts;
static bool oom;
static void *frames[128];

static uint64_t nanoTime() { return now; }
static uint64_t buddy_free_page_count() { return available; }

// Use opaque, page-aligned physical addresses so that a direct dereference,
// a stale reference, or a second free cannot silently pass this fixture.
static uint64_t alloc_frames(size_t count)
{
    assert(count == bytes / PAGE_SIZE && available >= count);
    ++attempts;
    if (oom) return 0;
    for (unsigned i = 0; i < 128; ++i)
    {
        if (frames[i]) continue;
        frames[i] = std::aligned_alloc(PAGE_SIZE, bytes);
        assert(frames[i]);
        ++live;
        return (i + 1) * bytes;
    }
    assert(false && "large read cache exceeded 128 MiB");
    return 0;
}

static void *phys_to_virt(uint64_t address)
{
    assert(address && !(address % bytes) && address <= 128 * bytes);
    void *pointer = frames[address / bytes - 1];
    assert(pointer);
    return pointer;
}

static void free_frames(uint64_t address, size_t count)
{
    assert(live && count == bytes / PAGE_SIZE);
    std::free(phys_to_virt(address));
    frames[address / bytes - 1] = nullptr;
    --live;
}

#include "large_reads.inc"

enum class Route { Direct, Private, Hit };
static uint8_t output[bytes], expected[bytes];

struct Request
{
    uint64_t offset;
    Route route;
    bool fail;
    bool called = false;

    static bool read(void *context, uint64_t offset, void *target, xjext4::Size length)
    {
        auto &request = *static_cast<Request *>(context);
        assert(!request.called && request.offset == offset && length == bytes);
        assert(request.route != Route::Hit && (target == output) == (request.route == Route::Direct));
        request.called = true;
        // An unsuccessful transfer may have overwritten part of a previous entry.
        std::memcpy(target, expected, request.fail ? bytes / 2 : bytes);
        return !request.fail;
    }
};

static void check(LargeReadCache &cache, uint64_t offset, Route route, unsigned revision = 0, bool fail = false)
{
    Request request{offset, route, fail};
    std::memset(expected, int((offset / bytes + revision) % 251), bytes);
    std::memcpy(expected, &offset, sizeof(offset));
    std::memset(output, 0xab, bytes);
    assert(cache.read(Request::read, &request, offset, output) == !fail);
    assert(request.called == (route != Route::Hit));
    if (!fail) assert(!std::memcmp(output, expected, bytes));
    // No later cache hit may observe caller changes, even immediately after a fill.
    std::memset(output, 0xcd, bytes);
}

static void admit(LargeReadCache &cache, uint64_t offset)
{
    check(cache, offset, Route::Direct);
    check(cache, offset, Route::Private);
    check(cache, offset, Route::Hit);
}

static void invalidation()
{
    LargeReadCache cache = {};
    admit(cache, 0);
    admit(cache, bytes);
    admit(cache, 2 * bytes);
    cache.invalidate(bytes - 1, 1);
    cache.invalidate(bytes, 0);
    cache.invalidate(2 * bytes, 1);
    check(cache, bytes, Route::Hit);
    check(cache, 0, Route::Private, 1);
    check(cache, 2 * bytes, Route::Private, 1);
    cache.invalidate(bytes - 1, 2);
    check(cache, 0, Route::Private, 2);
    check(cache, bytes, Route::Private, 2);
    check(cache, 2 * bytes, Route::Hit, 1);
    cache.invalidate(0, 3 * bytes);
    check(cache, 2 * bytes, Route::Private, 3);
    cache.release();
    assert(!live);
}

static void eviction_and_failure()
{
    available = LargeReadCache::kExtraReservePages;
    LargeReadCache cache = {};
    for (unsigned i = 0; i < 64; ++i) admit(cache, i * bytes);
    assert(live == 64);
    check(cache, 0, Route::Hit);
    admit(cache, 64 * bytes); // The hit protects offset zero, evicting offset 1 MiB.
    check(cache, 0, Route::Hit);
    check(cache, bytes, Route::Private);
    check(cache, 64 * bytes, Route::Hit);
    assert(live == 64);
    // A short replacement of the next victim (3 MiB) must publish neither
    // the partial new contents nor the original tag on the overwritten frame.
    check(cache, 65 * bytes, Route::Direct);
    check(cache, 65 * bytes, Route::Private, 1, true);
    check(cache, 3 * bytes, Route::Private);
    check(cache, 65 * bytes, Route::Private, 2);
    check(cache, 65 * bytes, Route::Hit, 2);
    cache.release();
    assert(!live);

    // The synthetic backend has finished all writes before returning false.
    // Exercise failed publication in isolation from the mount's I/O quarantine.
    check(cache, 0, Route::Direct);
    check(cache, 0, Route::Private, 1, true);
    check(cache, 0, Route::Private, 2);
    check(cache, 0, Route::Hit, 2);
    cache.invalidate(0, 1);
    check(cache, 0, Route::Private, 3, true);
    check(cache, 0, Route::Private, 4);
    check(cache, 0, Route::Hit, 4);
    cache.release();
    assert(!live);
    available = abundant;
}

static void repeated_library_scans()
{
    LargeReadCache cache = {};
    // A cold pass never retains a copy. Subsequent processes can reuse
    // a complete 108 MiB sequential scan rather than thrashing the LRU.
    for (auto route : {Route::Direct, Route::Private, Route::Hit})
        for (unsigned i = 0; i < 108; ++i) check(cache, i * bytes, route);
    assert(live == 108);
    cache.invalidate(100 * bytes - 1, 2);
    check(cache, 99 * bytes, Route::Private, 1);
    check(cache, 100 * bytes, Route::Private, 1);
    check(cache, 101 * bytes, Route::Hit);
    available = LargeReadCache::kExtraReservePages - 1;
    for (unsigned i = 0; i < 128; ++i) cache.trim();
    assert(live == 64);
    check(cache, 0, Route::Hit);
    check(cache, 101 * bytes, Route::Private);
    assert(live == 64);
    available = abundant;
    check(cache, 100 * bytes, Route::Private, 1);
    assert(live == 65);
    available = LargeReadCache::kExtraReservePages - 1;
    check(cache, 100 * bytes, Route::Private, 1);
    assert(live == 64);
    cache.release();
    available = abundant;
    assert(!live);
}

static void pressure_and_idle()
{
    LargeReadCache cache = {};
    unsigned before = attempts;
    oom = true;
    check(cache, 0, Route::Direct);
    assert(attempts == before);
    check(cache, 0, Route::Direct);
    assert(attempts == before + 1 && !live);
    oom = false;
    check(cache, 0, Route::Private);
    check(cache, 0, Route::Hit);
    assert(live == 1);

    // Ordinary I/O samples pressure periodically, even without another large read.
    auto trim = [&] { for (unsigned i = 0; i < 256; ++i) cache.trim(); };
    trim();
    assert(live == 1);
    available = 0;
    trim();
    assert(!live);
    before = attempts;
    check(cache, 0, Route::Direct);
    check(cache, 0, Route::Direct);
    available = LargeReadCache::kReservePages + bytes / PAGE_SIZE - 1;
    check(cache, bytes, Route::Direct);
    check(cache, bytes, Route::Direct);
    assert(!live && attempts == before);
    available = abundant;
    admit(cache, 0);
    now += 29ULL * 1000000000;
    trim();
    assert(live == 1);
    check(cache, 0, Route::Hit);
    now += 2ULL * 1000000000;
    trim();
    assert(live == 1); // The last hit renewed the idle timer.
    now += 30ULL * 1000000000;
    trim();
    assert(!live);
    admit(cache, 0);
    available = 0;
    check(cache, 0, Route::Direct, 1);
    assert(!live);
    available = abundant;
    cache.release();
    assert(!live);
}

int main()
{
    invalidation();
    eviction_and_failure();
    repeated_library_scans();
    pressure_and_idle();
}
