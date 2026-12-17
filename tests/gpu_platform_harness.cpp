#include <array>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <graphics/gpu_platform.h>
#include <map>
#include <string>

constexpr uint64_t PTE_PRESENT = 1, PTE_WRITEABLE = 2, PTE_USER = 4, PTE_HUGE = 128;
constexpr uint64_t PTE_NO_EXECUTE = 1ULL << 63, PTE_ADDR_MASK = 0x000ffffffffff000ULL;
constexpr unsigned PCI_DEVICE_MAX = 1;
struct page_directory_t { uint64_t *table; };
struct PciOps {
    uint32_t (*read)(unsigned, unsigned, unsigned, unsigned, unsigned);
    void (*write)(unsigned, unsigned, unsigned, unsigned, unsigned, uint32_t);
};
struct pci_device_t {
    uint16_t vendor_id{}, device_id{}, segment{};
    uint8_t bus{}, slot{}, func{}, revision_id{};
    uint32_t class_code{};
    struct { uint64_t address{}, size{}; bool mmio{}; } bars[6];
    PciOps *op{};
};
static pci_device_t *pci_devices[1];
static unsigned get_pci_num() { return 0; }
static std::map<uint64_t, void *> frames;
static uint64_t next_frame = 0x100000, test_pat = 0x0007040600070406ULL;
static bool refuse_allocation;
static page_directory_t kernel_directory{}, current_directory{};
static page_directory_t *get_kernel_pagedir() { return &kernel_directory; }
static page_directory_t *get_current_directory() { return &current_directory; }
static void *phys_to_virt(uint64_t physical) { return frames.at(physical); }
static uint64_t alloc_frames(size_t count)
{
    assert(count == 1);
    if (refuse_allocation) return 0;
    void *storage = std::aligned_alloc(4096, 4096);
    assert(storage);
    std::memset(storage, 0, 4096);
    const uint64_t physical = next_frame;
    next_frame += 4096;
    assert(frames.emplace(physical, storage).second);
    return physical;
}
static uint64_t alloc_frames_dma32(size_t) { return 0; }
static void free_frames(uint64_t physical, size_t count)
{
    assert(count == 1);
    std::free(frames.at(physical));
    assert(frames.erase(physical) == 1);
}
static uint64_t get_rflags() { return 1ULL << 9; }
static bool scheduler_is_enabled() { return true; }
uint64_t nanoTime() { return 0; }
static void scheduler_sleep_ns(uint64_t) {}
void write_serial_fmt(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    va_end(args);
}
#define EXPORT_SYMBOL(name)
#include "production.inc"

static uint64_t *table(uint64_t entry)
{
    assert((entry & (PTE_PRESENT | PTE_HUGE)) == PTE_PRESENT);
    return static_cast<uint64_t *>(phys_to_virt(entry & PTE_ADDR_MASK));
}

static uint64_t leaf(uint64_t *root, uint64_t address)
{
    for (unsigned shift : {39U, 30U, 21U}) root = table(root[(address >> shift) & 511]);
    return root[(address >> 12) & 511];
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const std::string scenario = argv[1];
    auto *root = static_cast<uint64_t *>(phys_to_virt(alloc_frames(1)));
    auto *child = static_cast<uint64_t *>(phys_to_virt(alloc_frames(1)));
    const uint64_t firmware_frame = alloc_frames(1), heap_frame = alloc_frames(1);
    auto *firmware = static_cast<uint64_t *>(phys_to_virt(firmware_frame));
    auto *heap = static_cast<uint64_t *>(phys_to_virt(heap_frame));
    for (unsigned i = 0; i < 512; ++i) firmware[i] = (uint64_t(i) << 30) | 0x83;
    if (scenario == "sparse-firmware") firmware[508] = 0;
    const std::array<uint64_t, 512> original = [&] {
        std::array<uint64_t, 512> value{};
        std::memcpy(value.data(), firmware, 4096);
        return value;
    }();
    root[256] = child[256] = firmware_frame | 3;
    root[384] = child[384] = heap_frame | 3; // Established by the initial kernel heap, before process clones.
    kernel_directory.table = root;
    current_directory.table = child;
    GpuPciDevice device{};
    device.bars[0] = {0xe0000000, 16 * 1024 * 1024, 1};
    const unsigned slot = (kMmioBase >> 39) & 511, directory_index = (kMmioBase >> 30) & 511;
    auto *directory = table(root[slot]);
    uint64_t previous = 0;
    if (scenario == "occupied-huge")
        previous = directory[directory_index] = 0x40000083;
    if (scenario == "occupied-leaf")
    {
        const uint64_t pd = alloc_frames(1), pt = alloc_frames(1);
        directory[directory_index] = pd | 3;
        table(pd | 3)[(kMmioBase >> 21) & 511] = pt | 3;
        previous = table(pt | 3)[(kMmioBase >> 12) & 511] = 0xc000001b;
    }
    if (scenario == "foreign-root") child[slot] = alloc_frames(1) | 3;
    if (scenario == "allocation-failure") refuse_allocation = true;
    if (scenario == "no-uc-pat") test_pat = 0x0606060606060606ULL;
    void *mapped = reinterpret_cast<void *>(1);
    if (scenario == "invalid-ranges")
    {
        assert(gpu_mmio_map(&device, 6, 0, 1, &mapped) == G2D_INVALID && !mapped);
        assert(gpu_mmio_map(&device, 0, 0, 0, &mapped) == G2D_INVALID && !mapped);
        assert(gpu_mmio_map(&device, 0, 0xffffff, 2, &mapped) == G2D_INVALID && !mapped);
        assert(gpu_mmio_map(&device, 0, UINT64_MAX, 2, &mapped) == G2D_INVALID && !mapped);
        assert(mmio_cursor == 0);
    }
    else if (scenario == "no-uc-pat")
        assert(gpu_mmio_map(&device, 0, 0, 4096, &mapped) == G2D_UNSUPPORTED && !mapped);
    else if (scenario != "sparse-firmware" && scenario != "dense-firmware")
    {
        assert(gpu_mmio_map(&device, 0, 0, 4096, &mapped) == G2D_NO_MEMORY && !mapped);
        if (scenario == "occupied-huge") assert(directory[directory_index] == previous);
        if (scenario == "occupied-leaf") assert(leaf(root, kMmioBase) == previous);
    }
    else
    {
        assert(gpu_mmio_map(&device, 0, 0x123, 8192, &mapped) == G2D_OK);
        assert(uint64_t(mapped) == kMmioBase + 0x123);
        for (unsigned page = 0; page < 3; ++page)
        {
            const uint64_t address = kMmioBase + uint64_t(page) * 4096;
            const uint64_t expected = 0xe0000000 + uint64_t(page) * 4096 + PTE_NO_EXECUTE + 0x1b;
            assert(leaf(root, address) == expected && leaf(child, address) == expected);
        }
        if (scenario == "dense-firmware") assert(std::memcmp(original.data(), firmware, 4096) == 0);
        assert(gpu_mmio_map(&device, 0, 0x800000, 4096, &mapped) == G2D_OK);
        assert(uint64_t(mapped) == kMmioBase + 12288);
        assert(leaf(child, uint64_t(mapped)) == (0xe0800000ULL | PTE_NO_EXECUTE | 0x1b));
    }
    (void)heap;
    while (!frames.empty()) free_frames(frames.begin()->first, 1);
    std::printf("PASS production GPU MMIO: %s\n", argv[1]);
}
