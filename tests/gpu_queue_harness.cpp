// Exercise the production DMA queue against a device-side ring consumer, including corrupt completions.
#include "../kmod/gpu/virtio/split_queue.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

namespace {
std::map<uint64_t, GpuDmaBuffer> allocations;
uint64_t                         next_physical = 0x100000;
uint64_t                         allocation_count;
bool                             fail_allocate;
void                            *physical(uint64_t address)
{
    auto i = allocations.upper_bound(address);
    assert(i != allocations.begin());
    --i;
    assert(address - i->first < i->second.bytes);
    return static_cast<uint8_t *>(i->second.data) + address - i->first;
}
struct Descriptor
{
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
};
struct Used
{
    uint32_t id, length;
};

void complete(gpu::SplitQueue &queue, unsigned available_index, uint32_t value, unsigned fault = 0,
              uint32_t response_capacity = 4)
{
    auto    *desc  = static_cast<Descriptor *>(physical(queue.descriptors()));
    auto    *avail = static_cast<uint16_t *>(physical(queue.available()));
    unsigned head  = avail[2 + available_index % queue.size()];
    assert(desc[head].flags == 1 && desc[head].next == head + 1);
    assert(desc[head + 1].flags == 2 && desc[head].length == 4 && desc[head + 1].length == response_capacity);
    assert(*static_cast<uint32_t *>(physical(desc[head].address)) == value);
    auto *response = static_cast<uint32_t *>(physical(desc[head + 1].address));
    assert(*response == 0);
    *response = value ^ 0xa5a5a5a5;
    auto *used = static_cast<uint16_t *>(physical(queue.used()));
    auto *element   = reinterpret_cast<Used *>(used + 2) + used[1] % queue.size();
    element->id     = fault == 1 ? queue.size() : fault == 2 ? head + 1 : head;
    element->length = fault == 3 ? 5 : 4;
    __atomic_store_n(used + 1, uint16_t(used[1] + (fault == 4 ? 2 : 1)), __ATOMIC_RELEASE);
}

void test_backpressure_and_out_of_order()
{
    gpu::SplitQueue queue;
    assert(queue.initialize(3) == G2D_INVALID);
    fail_allocate = true;
    assert(queue.initialize(8) == G2D_NO_MEMORY);
    fail_allocate = false;
    assert(queue.initialize(8) == G2D_OK);
    std::vector<uint64_t> tokens;
    for (uint32_t request = 0; request < 4; ++request)
    {
        uint64_t token = 0;
        assert(queue.submit(&request, 4, 4, &token) == G2D_OK && token);
        tokens.push_back(token);
    }
    uint32_t value = 8, bytes = 0, output = 0;
    uint64_t token = 123;
    assert(queue.submit(&value, 4, 4, &token) == G2D_BUSY && !token);
    assert(allocations.size() == 5);
    assert(!queue.completion_visible());
    assert(queue.collect(tokens[0], &output, 4, &bytes) == G2D_PENDING);
    complete(queue, 3, 3);
    complete(queue, 1, 1);
    assert(queue.submit(&value, 4, 4, &token) == G2D_BUSY && !token);
    assert(queue.collect(tokens[3], &output, 3, &bytes) == G2D_INVALID);
    assert(queue.collect(tokens[3], &output, 4, &bytes) == G2D_OK && output == (3 ^ 0xa5a5a5a5U));
    assert(queue.collect(tokens[0], &output, 4, &bytes) == G2D_PENDING);
    assert(queue.collect(tokens[1], &output, 4, &bytes) == G2D_OK && bytes == 4);
    complete(queue, 0, 0);
    complete(queue, 2, 2);
    assert(queue.collect(tokens[0], &output, 4, &bytes) == G2D_OK);
    assert(queue.collect(tokens[2], &output, 4, &bytes) == G2D_OK);
    assert(allocations.size() == 5);
    fail_allocate = true;
    assert(queue.submit(&value, 4, 4096, &token) == G2D_NO_MEMORY && !token);
    fail_allocate = false;
    assert(*static_cast<uint16_t *>(physical(queue.available() + 2)) == 4);
    queue.release_after_reset();
    assert(allocations.empty());
    assert(queue.initialize(2) == G2D_OK);
    assert(queue.submit(&value, 4, 4, &token) == G2D_OK && token > tokens.back());
    assert(queue.collect(tokens[0], &output, 4, &bytes) == G2D_INVALID);
    // Timeout has no release method: the request remains reachable until a device reset proof.
    assert(queue.collect(token, &output, 4, &bytes) == G2D_PENDING && allocations.size() == 2);
    queue.release_after_reset();
}

void test_large_packets_preserve_the_cached_page()
{
    gpu::SplitQueue queue;
    assert(queue.initialize(2) == G2D_OK);
    const auto *desc = static_cast<const Descriptor *>(physical(queue.descriptors()));
    uint32_t value = 42, output = 0, bytes = 0;
    uint64_t first = 0, large = 0, last = 0;
    assert(queue.submit(&value, 4, 4088, &first) == G2D_OK);
    const uint64_t page = desc[0].address;
    assert(allocations.at(page).bytes == 4096);
    complete(queue, 0, value, 0, 4088);
    assert(queue.collect(first, &output, 4, &bytes) == G2D_OK && bytes == 4);
    assert(allocations.size() == 2 && allocations.count(page) == 1);

    assert(queue.submit(&value, 4, 4096, &large) == G2D_OK && large > first);
    const uint64_t temporary = desc[0].address;
    assert(temporary != page && allocations.at(temporary).bytes == 8192 && allocations.size() == 3);
    complete(queue, 1, value, 0, 4096);
    assert(queue.collect(large, &output, 4, &bytes) == G2D_OK && bytes == 4);
    assert(allocations.count(temporary) == 0 && allocations.size() == 2);

    fail_allocate = true;
    assert(queue.submit(&value, 4, 4, &last) == G2D_OK && last > large && desc[0].address == page);
    fail_allocate = false;
    assert(queue.collect(first, &output, 4, &bytes) == G2D_INVALID);
    complete(queue, 2, value);
    assert(queue.collect(last, &output, 4, &bytes) == G2D_OK && output == (value ^ 0xa5a5a5a5U));
    queue.release_after_reset();
    assert(allocations.empty());
}

void test_hostile_completions()
{
    for (unsigned fault = 1; fault <= 4; ++fault)
    {
        gpu::SplitQueue queue;
        assert(queue.initialize(8) == G2D_OK);
        uint32_t value = 123, output = 0, bytes = 0;
        uint64_t token = 0;
        assert(queue.submit(&value, 4, 4, &token) == G2D_OK);
        complete(queue, 0, value, fault);
        assert(queue.collect(token, &output, 4, &bytes) == G2D_DEVICE_LOST);
        assert(allocations.size() == 2 && !output);
        uint64_t other = 0;
        assert(queue.submit(&value, 4, 4, &other) == G2D_DEVICE_LOST && !other);
        queue.release_after_reset();
        assert(allocations.empty());
    }
}

void test_index_wraparound()
{
    gpu::SplitQueue queue;
    const auto before = allocation_count;
    assert(queue.initialize(8) == G2D_OK);
    for (uint32_t request = 0; request < 65540; ++request)
    {
        uint32_t output = 0, bytes = 0;
        uint64_t token = 0;
        assert(queue.submit(&request, 4, 4, &token) == G2D_OK);
        assert(!queue.completion_visible());
        complete(queue, request, request);
        // The preemptible scanout poll must observe a reply even across the
        // 16-bit wrap without consuming it before validation and collection.
        assert(queue.completion_visible());
        assert(queue.completion_visible());
        assert(queue.collect(token, &output, 4, &bytes) == G2D_OK && bytes == 4);
        assert(!queue.completion_visible());
        assert(output == (request ^ 0xa5a5a5a5U));
    }
    const auto allocated = allocation_count - before;
    std::printf("GPU DMA queue: 65540 short requests, %llu allocations including the ring\n",
                static_cast<unsigned long long>(allocated));
    std::fflush(stdout);
    assert(allocated == 2);
    queue.release_after_reset();
}
} // namespace

extern "C" G2DStatus gpu_dma_allocate(uint64_t bytes, GpuDmaBuffer *buffer)
{
    *buffer = {};
    if (fail_allocate) return G2D_NO_MEMORY;
    bytes        = (bytes + 4095) & ~4095ULL;
    void *memory = std::aligned_alloc(4096, bytes);
    assert(memory);
    std::memset(memory, 0, bytes);
    *buffer = {next_physical, bytes, memory};
    allocations.emplace(next_physical, *buffer);
    next_physical += bytes;
    ++allocation_count;
    return G2D_OK;
}

extern "C" void gpu_dma_release(GpuDmaBuffer *buffer)
{
    if (!buffer->data) return;
    assert(allocations.erase(buffer->physical) == 1);
    std::free(buffer->data);
    *buffer = {};
}

int main()
{
    test_backpressure_and_out_of_order();
    test_large_packets_preserve_the_cached_page();
    test_hostile_completions();
    test_index_wraparound();
    assert(allocations.empty());
    std::puts("GPU DMA queue: backpressure, ownership, corrupt completions, reset and 16-bit wraparound passed");
}
