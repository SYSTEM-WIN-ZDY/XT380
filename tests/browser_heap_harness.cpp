#include "../user/xapi/heap_bins.h"

#include <cassert>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

extern "C" void *xapi_test_malloc(size_t);
extern "C" void *xapi_test_calloc(size_t, size_t);
extern "C" void *xapi_test_realloc(void *, size_t);
extern "C" void xapi_test_free(void *);
extern "C" { int xapi_test_errno; }

namespace {
alignas(4096) unsigned char arena[32 * 1024 * 1024];
uintptr_t current_break = reinterpret_cast<uintptr_t>(arena);
size_t permitted = sizeof(arena);

xapi_heap::Statistics statistics()
{
    xapi_heap::Statistics stats {};
    assert(!xapi_browser_heap_stats(&stats));
    return stats;
}

void check(const void *memory, size_t size, unsigned char value)
{
    auto *bytes = static_cast<const unsigned char *>(memory);
    for (size_t i = 0; i < size; ++i) assert(bytes[i] == value);
}

void *allocate(size_t size, unsigned char value)
{
    void *memory = xapi_test_malloc(size);
    assert(memory && reinterpret_cast<uintptr_t>(memory) % 16 == 0);
    std::memset(memory, value, size);
    return memory;
}

// Allocation is valid before main, without depending on constructor order.
void *early = xapi_test_malloc(31);
} // namespace

extern "C" uint64_t enter_syscall(uint64_t number, uint64_t address, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
    if (number == 7430) { assert(address == 0); std::this_thread::yield(); return 0; }
    assert(number == 12);
    const uintptr_t first = reinterpret_cast<uintptr_t>(arena);
    if (address && address >= first && address <= first + permitted) current_break = address;
    return current_break;
}

int main()
{
    assert(early && reinterpret_cast<uintptr_t>(early) % 16 == 0);

    // With growth disabled and every other block occupied, only coalescing
    // these adjacent frees can satisfy a larger request.
    void *a = allocate(4096, 1), *b = allocate(4096, 2), *guard = allocate(4096, 3);
    permitted = current_break - reinterpret_cast<uintptr_t>(arena);
    std::vector<void *> fill;
    while (void *memory = xapi_test_malloc(512)) fill.push_back(memory);
    xapi_test_free(b);
    xapi_test_free(a);
    void *merged = allocate(7000, 4);
    assert(merged == a);
    check(guard, 4096, 3);
    xapi_test_free(merged);
    xapi_test_free(guard);
    for (void *memory : fill) xapi_test_free(memory);
    permitted = sizeof(arena);
    xapi_test_free(early);

    for (size_t size = 0; size < 2048; ++size)
    {
        void *memory = allocate(size, 0x5a);
        void *grown = xapi_test_realloc(memory, size + 33);
        assert(grown && reinterpret_cast<uintptr_t>(grown) % 16 == 0);
        check(grown, size, 0x5a);
        xapi_test_free(grown);
    }
    auto *zero = static_cast<unsigned char *>(xapi_test_calloc(41, 13));
    assert(zero);
    check(zero, 41 * 13, 0);
    xapi_test_free(zero);
    assert(xapi_test_malloc(std::numeric_limits<size_t>::max()) == nullptr && xapi_test_errno == ENOMEM);
    assert(xapi_test_calloc(std::numeric_limits<size_t>::max(), 2) == nullptr && xapi_test_errno == ENOMEM);

    a = allocate(64, 0x31); b = allocate(1024, 0x42); guard = allocate(64, 0x53);
    xapi_test_free(b);
    assert(xapi_test_realloc(a, 512) == a);
    check(a, 64, 0x31);
    assert(xapi_test_realloc(a, 16) == a);
    check(a, 16, 0x31);
    check(guard, 64, 0x53);
    const size_t committed = statistics().committed_bytes;
    assert(xapi_test_realloc(a, sizeof(arena) * 2) == nullptr && xapi_test_errno == ENOMEM);
    assert(statistics().committed_bytes == committed);
    check(a, 16, 0x31); // Failed realloc leaves the caller's original allocation alive.
    assert(xapi_test_realloc(a, 0) == nullptr);
    xapi_test_free(guard);
    xapi_test_free(nullptr);

    struct Item { void *memory = nullptr; size_t size = 0; unsigned char value = 0; };
    std::vector<Item> slots(512);
    uint32_t random = 0x58333830;
    for (unsigned step = 0; step < 20000; ++step)
    {
        random = random * 1664525U + 1013904223U;
        Item &item = slots[(random >> 16) % slots.size()];
        if (item.memory) check(item.memory, item.size, item.value);
        if ((random & 3) == 0)
        {
            xapi_test_free(item.memory);
            item = {};
            continue;
        }
        const size_t size = 1 + (random % 8192);
        void *memory = xapi_test_realloc(item.memory, size);
        assert(memory && reinterpret_cast<uintptr_t>(memory) % 16 == 0);
        if (item.memory) check(memory, item.size < size ? item.size : size, item.value);
        item.memory = memory; item.size = size; item.value = static_cast<unsigned char>(random);
        std::memset(item.memory, item.value, item.size);
    }
    for (const auto &item : slots)
    {
        if (item.memory) check(item.memory, item.size, item.value);
        xapi_test_free(item.memory);
    }

    // Reusing a size class must not walk the twenty thousand intervening live
    // allocations that caused the browser's original first-fit slowdown.
    std::vector<void *> nodes;
    for (unsigned i = 0; i < 20000; ++i) nodes.push_back(allocate(32, static_cast<unsigned char>(i)));
    for (unsigned i = 0; i < nodes.size(); i += 2) xapi_test_free(nodes[i]);
    const size_t before = statistics().search_steps;
    for (unsigned i = 0; i < nodes.size(); i += 2) nodes[i] = allocate(32, static_cast<unsigned char>(i));
    assert(statistics().search_steps - before == 10000);
    for (unsigned i = 0; i < nodes.size(); ++i)
    {
        check(nodes[i], 32, static_cast<unsigned char>(i));
        xapi_test_free(nodes[i]);
    }

    // The producer hands ownership to another thread for freeing, while two
    // unrelated threads fragment and grow the same heap concurrently.
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Item> queue;
    bool done = false;
    std::thread producer([&] {
        for (unsigned i = 0; i < 5000; ++i)
        {
            const size_t size = 1 + i % 1024;
            Item item;
            item.memory = allocate(size, static_cast<unsigned char>(i));
            item.size = size; item.value = static_cast<unsigned char>(i);
            { std::lock_guard<std::mutex> lock(mutex); queue.push_back(item); }
            ready.notify_one();
        }
        { std::lock_guard<std::mutex> lock(mutex); done = true; }
        ready.notify_one();
    });
    std::thread consumer([&] {
        for (;;)
        {
            std::unique_lock<std::mutex> lock(mutex);
            ready.wait(lock, [&] { return done || !queue.empty(); });
            if (queue.empty() && done) break;
            Item item = queue.front(); queue.pop_front(); lock.unlock();
            check(item.memory, item.size, item.value);
            xapi_test_free(item.memory);
        }
    });
    auto churn = [] {
        for (unsigned i = 0; i < 3000; ++i)
        {
            void *memory = allocate(17 + i % 2048, 0xac);
            void *grown = xapi_test_realloc(memory, 4096 + i % 1024);
            assert(grown); check(grown, 17 + i % 2048, 0xac);
            xapi_test_free(grown);
        }
    };
    std::thread first(churn), second(churn);
    producer.join(); consumer.join(); first.join(); second.join();
    const auto stats = statistics();
    assert(!stats.live_bytes && !stats.live_allocations);
    assert(stats.peak_live_bytes && stats.peak_allocations && stats.committed_bytes <= sizeof(arena));
    std::printf("browser heap checks passed: committed=%zu peak_live=%zu peak_allocations=%zu\n",
                stats.committed_bytes, stats.peak_live_bytes, stats.peak_allocations);
}
