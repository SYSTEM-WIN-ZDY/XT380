// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <tuple>
#include <vector>
#include "mm/boot_memory.h"

static constexpr uint64_t PAGE_SIZE = 4096;
static constexpr uint32_t EfiConventionalMemory = 7;
using EFI_PHYSICAL_ADDRESS = uint64_t;
using EFI_VIRTUAL_ADDRESS = uint64_t;
#define __packed __attribute__((packed))
#include "memory_types.inc"
#include "bitmap_types.inc"
#include "frame_types.inc"
static_assert(sizeof(MEMORY_MAP) == 36, "Existing packed handoff ABI");
static_assert(sizeof(EfiMemoryDesc) == 48, "Host must reproduce the original aligned struct stride");
#undef PAGE_SIZE

using spin_t = unsigned;
#define SPIN_INIT 0
static void spin_lock(spin_t *) {}
static void spin_unlock(spin_t *) {}
#define PADDING_UP(value, alignment) (((value) + (alignment) - 1) & ~((alignment) - 1))
#define PADDING_DOWN(value, alignment) ((value) & ~((alignment) - 1))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
enum zone_type { ZONE_DMA, ZONE_DMA32, ZONE_NORMAL };
static constexpr uint64_t ZONE_DMA_END = 16ULL << 20;
static constexpr uint64_t ZONE_DMA32_END = 4ULL << 30;
static zone_type phys_to_zone_type(uint64_t address)
{
    return address < ZONE_DMA_END ? ZONE_DMA : address < ZONE_DMA32_END ? ZONE_DMA32 : ZONE_NORMAL;
}

struct FrameHalt {};
static std::vector<uint8_t> ram;
static std::vector<std::tuple<uint64_t, uint64_t, zone_type>> buddy_ranges;
static unsigned page_setup_calls, page_init_calls, buddy_init_calls;
static bool consume_metadata;
static uint64_t physical_offset;
static uint64_t get_physical_memory_offset() { return physical_offset; }
static void *phys_to_virt(uint64_t physical)
{
    assert(physical < ram.size());
    return ram.data() + physical;
}
static void write_serial_string(const char *) {}
static void write_serial_dec(uint64_t) {}
static void serial_wprintf(const char *, ...) {}
uint64_t alloc_frames_l(size_t count);
static void page_setup()
{
    ++page_setup_calls;
    if (consume_metadata) assert(alloc_frames_l(2));
}
static void page_init()
{
    ++page_init_calls;
    if (consume_metadata) assert(alloc_frames_l(3));
}
static void buddy_init()
{
    ++buddy_init_calls;
    if (consume_metadata) assert(alloc_frames_l(1));
}
static void add_memory_region(uint64_t start, uint64_t end, zone_type type)
{
    buddy_ranges.emplace_back(start, end, type);
}
#include "bitmap_production.inc"
#include "frame_production.inc"

using boot_memory::Descriptor;
using boot_memory::MapView;
using boot_memory::SpanPolicy;
static unsigned checks;
static void expect(bool condition) { assert(condition); ++checks; }

static Descriptor record(uint32_t type, uint64_t start, uint64_t pages)
{
    return {type, start, 0, pages, 0};
}

struct Map
{
    uint64_t stride;
    std::vector<uint8_t> storage;
    explicit Map(std::vector<Descriptor> records, uint64_t record_stride = 48) : stride(record_stride)
    {
        storage.resize(3 + records.size() * stride, 0xA5);
        for (size_t index = 0; index < records.size(); ++index)
        {
            uint8_t *destination = storage.data() + 3 + index * stride;
            const Descriptor &descriptor = records[index];
            memcpy(destination, &descriptor.type, 4);
            memset(destination + 4, 0xCC, 4);
            memcpy(destination + 8, &descriptor.physical_start, 8);
            memcpy(destination + 16, &descriptor.virtual_start, 8);
            memcpy(destination + 24, &descriptor.pages, 8);
            memcpy(destination + 32, &descriptor.attributes, 8);
        }
    }
    MapView view() const { return {storage.data() + 3, storage.size() - 3, storage.size() - 3, stride}; }
};

static void invalid(const MapView &view)
{
    boot_memory::Summary summary = {1, 1, 1, 1};
    expect(!boot_memory::validate_map(view, &summary));
    expect(!summary.descriptor_count && !summary.total_bytes && !summary.conventional_top &&
           !summary.allocatable_pages);
    Descriptor descriptor = {1, 1, 1, 1, 1};
    expect(!boot_memory::find_region(view, 0x100000, &descriptor));
    expect(!descriptor.type && !descriptor.physical_start && !descriptor.pages);
    boot_memory::PhysicalSpan span = {1, 1};
    expect(!boot_memory::covered_span(view, 0x200000, 1, SpanPolicy::loader_data_only, &span));
    expect(!span.start && !span.end);
    boot_memory::FrameBitmapLayout layout = {1, 1, 1, 1, 1};
    expect(!boot_memory::plan_frame_bitmaps(view, &layout));
    expect(!layout.bitmap_bytes && !layout.storage_bytes && !layout.first && !layout.second && !layout.reserved_end);
}

static void test_pure_validation()
{
    for (uint64_t stride : {40, 48, 64})
    {
        Map map({record(11, 0xF0000000, 1), record(2, 0x80000, 4), record(7, 0x100000, 256),
                 record(7, 0x100000000, 16)}, stride);
        auto view = map.view();
        boot_memory::Summary summary = {};
        expect(boot_memory::validate_map(view, &summary));
        expect(summary.descriptor_count == 4 && summary.total_bytes == (1 + 4 + 256 + 16) * PAGE_SIZE);
        expect(summary.conventional_top == 0x100010000 && summary.allocatable_pages == 272);
        expect(summary.total_bytes < summary.conventional_top);
        Descriptor descriptor = {};
        expect(boot_memory::descriptor_at(view, 3, &descriptor));
        expect(descriptor.type == 7 && descriptor.physical_start == 0x100000000 && descriptor.pages == 16);
        expect(!boot_memory::descriptor_at(view, 4, &descriptor) && !descriptor.pages);
        expect(boot_memory::find_region(view, 0x100000001, &descriptor) && descriptor.type == 7);
        expect(!boot_memory::find_region(view, 0x300000, &descriptor));
        boot_memory::FrameBitmapLayout layout = {};
        expect(boot_memory::plan_frame_bitmaps(view, &layout));
        expect(layout.bitmap_bytes == ((summary.conventional_top / PAGE_SIZE + 7) / 8));
        expect(layout.storage_bytes % PAGE_SIZE == 0 && layout.first % PAGE_SIZE == 0 &&
               layout.second % PAGE_SIZE == 0);
        expect(layout.second == layout.first + layout.storage_bytes &&
               layout.reserved_end == layout.second + layout.storage_bytes);
        MapView bad = view;
        bad.bytes = nullptr; invalid(bad);
        bad = view; bad.descriptor_bytes = 0; invalid(bad);
        bad = view; bad.descriptor_bytes = 39; invalid(bad);
        bad = view; --bad.map_bytes; invalid(bad);
        bad = view; --bad.buffer_bytes; invalid(bad);
        bad = view; bad.map_bytes = 0; invalid(bad);
        bad = view; bad.buffer_bytes = __UINT64_MAX__; invalid(bad);
        bad = {reinterpret_cast<const void *>(__UINTPTR_MAX__ - 2), 40, 40, 40}; invalid(bad);
    }
    Map cap({record(2, 0x80000, 1)});
    MapView too_many = cap.view();
    too_many.map_bytes = too_many.buffer_bytes = (boot_memory::maximum_descriptors + 1) * 48;
    invalid(too_many); // Rejected before touching any beyond-buffer record.
    for (auto records : std::vector<std::vector<Descriptor>>{
             {record(7, 0x100000, 0)}, {record(7, 0x100001, 1)},
             {record(7, 0x100000, __UINT64_MAX__ / PAGE_SIZE + 1)},
             {record(7, 0xFFFFFFFFFFFFF000, 1)},
             {record(2, 0x80000, 4), record(2, 0x80000, 4)},
             {record(7, 0x100000, 16), record(2, 0x108000, 16)},
             {record(0, 0, __UINT64_MAX__ / PAGE_SIZE), record(2, 0x80000, 1)}})
    {
        Map bad(records); invalid(bad.view());
    }
    Descriptor unaligned_virtual = record(2, 0x80000, 1);
    unaligned_virtual.virtual_start = 3;
    Map bad_virtual({unaligned_virtual}); invalid(bad_virtual.view());
    Map no_conventional({record(2, 0x80000, 1)});
    boot_memory::Summary summary = {};
    expect(boot_memory::validate_map(no_conventional.view(), &summary) && !summary.conventional_top);
    boot_memory::FrameBitmapLayout layout = {};
    expect(!boot_memory::plan_frame_bitmaps(no_conventional.view(), &layout));
    Map too_small({record(2, 0x80000, 1), record(7, 0x100000, 1)});
    expect(!boot_memory::plan_frame_bitmaps(too_small.view(), &layout));
    Map exact_fit({record(2, 0x80000, 1), record(7, 0x100000, 2)});
    expect(boot_memory::plan_frame_bitmaps(exact_fit.view(), &layout) && layout.reserved_end == 0x102000);
    Map skip_small({record(7, 0x100000, 1), record(2, 0x80000, 1), record(7, 0x200000, 2)});
    expect(boot_memory::plan_frame_bitmaps(skip_small.view(), &layout) && layout.first == 0x200000);
    Map low_only({record(7, 0x10000, 2), record(2, 0x80000, 1)});
    expect(!boot_memory::plan_frame_bitmaps(low_only.view(), &layout));
}

static void test_span_ownership()
{
    // Deliberately unsorted; adjacent LoaderData descriptors cover a rounded span.
    Map map({record(2, 0x202000, 2), record(2, 0x200000, 2), record(3, 0x204000, 1),
             record(1, 0x205000, 1), record(4, 0x206000, 1), record(7, 0x207000, 1), record(11, 0x209000, 1)});
    boot_memory::PhysicalSpan span = {};
    expect(boot_memory::covered_span(map.view(), 0x200003, 0x3FFC, SpanPolicy::loader_data_only, &span));
    expect(span.start == 0x200000 && span.end == 0x204000);
    expect(!boot_memory::covered_span(map.view(), 0x203FFF, 2, SpanPolicy::loader_data_only, &span));
    expect(!span.start && !span.end);
    expect(boot_memory::covered_span(map.view(), 0x203FFF, 0x3001, SpanPolicy::loader_and_boot_services, &span));
    expect(!boot_memory::covered_span(map.view(), 0x206FFF, 2, SpanPolicy::loader_and_boot_services, &span));
    expect(!boot_memory::covered_span(map.view(), 0x208000, 1, SpanPolicy::loader_and_boot_services, &span));
    expect(!boot_memory::covered_span(map.view(), 0x209000, 1, SpanPolicy::loader_and_boot_services, &span));
    expect(!boot_memory::covered_span(map.view(), 0x200000, 1, static_cast<SpanPolicy>(99), &span));
    expect(!boot_memory::covered_span(map.view(), 0x200000, 0, SpanPolicy::loader_data_only, &span));
    expect(!boot_memory::covered_span(map.view(), __UINT64_MAX__ - 2, 4, SpanPolicy::loader_data_only, &span));
    expect(!boot_memory::covered_span(map.view(), __UINT64_MAX__ - 2, 1, SpanPolicy::loader_data_only, &span));
    Map hole({record(2, 0x200000, 1), record(2, 0x202000, 1)});
    expect(!boot_memory::covered_span(hole.view(), 0x200FFF, 0x1002, SpanPolicy::loader_data_only, &span));
    Map overlap({record(2, 0x200000, 2), record(2, 0x201000, 2)});
    expect(!boot_memory::covered_span(overlap.view(), 0x200000, 1, SpanPolicy::loader_data_only, &span));
}

static MEMORY_MAP install_map(const Map &map)
{
    ram.assign(8 * 1024 * 1024, 0xA5);
    memcpy(ram.data() + 0x80003, map.view().bytes, map.view().map_bytes);
    frame_allocator = {};
    usable_regions = {};
    memory_size = memory_total_size = 0;
    buddy_ranges.clear();
    page_setup_calls = page_init_calls = buddy_init_calls = 0;
    physical_offset = 0;
    return {map.view().map_bytes, reinterpret_cast<void *>(0x80003), 0, map.stride, 1};
}

static void test_actual_frame_init()
{
    for (uint64_t stride : {40, 48, 64})
    {
        Map map({record(11, 0xF0000000, 1), record(2, 0x80000, 4), record(7, 0x100000, 512),
                 record(2, 0x300000, 16), record(7, 0x310000, 256), record(7, 0x100000000, 16)}, stride);
        MEMORY_MAP handoff = install_map(map);
        consume_metadata = true;
        boot_memory::FrameBitmapLayout layout = {};
        expect(boot_memory::plan_frame_bitmaps(map.view(), &layout));
        init_frame(handoff);
        expect(memory_size == 0x100010000 && memory_total_size == get_memory_all_size(handoff));
        expect(memory_size > memory_total_size);
        expect(frame_allocator.bitmap.buffer == ram.data() + layout.first);
        expect(usable_regions.buffer == ram.data() + layout.second);
        expect(page_setup_calls == 1 && page_init_calls == 1 && buddy_init_calls == 1);
        expect(frame_allocator.origin_frames == 512 + 256 + 16);
        expect(frame_allocator.usable_frames == 512 + 256 + 16 - (layout.reserved_end - layout.first) / PAGE_SIZE - 6);
        for (uint64_t page = 0; page < 0x100000 / PAGE_SIZE; ++page)
            expect(!bitmap_get(&frame_allocator.bitmap, page) && !bitmap_get(&usable_regions, page));
        for (uint64_t address = 0x300000; address < 0x310000; address += PAGE_SIZE)
            expect(!bitmap_get(&frame_allocator.bitmap, address / PAGE_SIZE) &&
                   !bitmap_get(&usable_regions, address / PAGE_SIZE));
        for (uint64_t address = layout.first; address < layout.reserved_end; address += PAGE_SIZE)
            expect(!bitmap_get(&frame_allocator.bitmap, address / PAGE_SIZE) &&
                   !bitmap_get(&usable_regions, address / PAGE_SIZE));
        expect(bitmap_get(&frame_allocator.bitmap, 0x100000000 / PAGE_SIZE));
        expect(!bitmap_get(&frame_allocator.bitmap, 0x80000000 / PAGE_SIZE));
        uint64_t buddy_pages = 0;
        for (auto [start, end, type] : buddy_ranges)
        {
            expect(start % PAGE_SIZE == 0 && end % PAGE_SIZE == 0 && start < end);
            expect(type == phys_to_zone_type(start) && type == phys_to_zone_type(end - 1));
            for (uint64_t address = start; address < end; address += PAGE_SIZE)
            {
                Descriptor descriptor = {};
                expect(boot_memory::find_region(map.view(), address, &descriptor) && descriptor.type == 7);
                expect(bitmap_get(&frame_allocator.bitmap, address / PAGE_SIZE));
                expect(address < layout.first || address >= layout.reserved_end);
                ++buddy_pages;
            }
        }
        expect(buddy_pages == frame_allocator.usable_frames);
        // Exercise the real frame allocation path to exhaustion, proving LoaderData
        // and both full bitmap reservations cannot reappear in returned frames.
        uint64_t allocated = 0;
        while (uint64_t address = alloc_frames_l(1))
        {
            Descriptor descriptor = {};
            expect(boot_memory::find_region(map.view(), address, &descriptor) && descriptor.type == 7);
            expect(address < layout.first || address >= layout.reserved_end);
            ++allocated;
        }
        expect(allocated == buddy_pages && frame_allocator.usable_frames == 0);
    }
}

static void test_frame_fail_closed()
{
    consume_metadata = false;
    std::vector<Map> bad_maps;
    bad_maps.emplace_back(std::vector<Descriptor>{record(2, 0x80000, 1), record(7, 0x100000, 1)});
    bad_maps.emplace_back(std::vector<Descriptor>{record(2, 0x80000, 1)});
    bad_maps.emplace_back(std::vector<Descriptor>{record(2, 0x80000, 1), record(7, 0x100000, 128),
                                                 record(2, 0x100000, 1)});
    bad_maps.emplace_back(std::vector<Descriptor>{record(7, 0x80000, 1), record(7, 0x100000, 128)});
    bad_maps.emplace_back(std::vector<Descriptor>{record(11, 0x80000, 1), record(7, 0x100000, 128)});
    for (const Map &map : bad_maps)
    {
        MEMORY_MAP handoff = install_map(map);
        std::vector<uint8_t> before = ram;
        bool halted = false;
        try { init_frame(handoff); } catch (FrameHalt &) { halted = true; }
        expect(halted);
        expect(ram == before);
        expect(!frame_allocator.bitmap.buffer && !usable_regions.buffer && !memory_size && !memory_total_size);
        expect(!page_setup_calls && !page_init_calls && !buddy_init_calls && buddy_ranges.empty());
    }
    Map valid({record(2, 0x80000, 1), record(7, 0x100000, 128)});
    for (unsigned mode = 0; mode < 7; ++mode)
    {
        MEMORY_MAP handoff = install_map(valid);
        if (mode == 0) handoff.DescriptorSize = 0;
        if (mode == 1) --handoff.MapSize;
        if (mode == 2) handoff.Buffer = nullptr;
        if (mode == 3) handoff.Buffer = reinterpret_cast<void *>(__UINTPTR_MAX__ - 2);
        if (mode == 4) handoff.DescriptorSize = 39;
        if (mode == 5) physical_offset = __UINT64_MAX__;
        if (mode == 6) physical_offset = __UINT64_MAX__ - 0x90000;
        std::vector<uint8_t> before = ram;
        bool halted = false;
        try { init_frame(handoff); } catch (FrameHalt &) { halted = true; }
        expect(halted && ram == before && !page_setup_calls && !page_init_calls && !buddy_init_calls);
    }
    Map exact_fit({record(2, 0x80000, 1), record(7, 0x100000, 2)});
    init_frame(install_map(exact_fit));
    expect(frame_allocator.origin_frames == 2 && frame_allocator.usable_frames == 0 && buddy_ranges.empty());
    expect(!alloc_frames_l(1));
}

int main()
{
    test_pure_validation();
    test_span_ownership();
    test_actual_frame_init();
    test_frame_fail_closed();
    printf("boot_memory: %u checks passed; production frame/bitmap and pure map helpers, ASan/UBSan\n", checks);
}
