#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fs/vfs/vfs.h>
#include <graphics/accel2d_device_frame.h>
#include <graphics/accel2d_display.h>
#include <graphics/accel2d_image.h>
#include <graphics/diagnostic_log.h>

#include "../kmod/gpu/nvidia/copy_backend.h"
#include "../kmod/gpu/nvidia/copy_engine.h"
#include "../kmod/gpu/nvidia/copy_probe.h"
#include "../kmod/gpu/nvidia/compute_engine.h"
#include "../kmod/gpu/nvidia/compute_pixels_ada_binary.h"
#include "../kmod/gpu/nvidia/compute_pixels_ampere_binary.h"
#include "../kmod/gpu/nvidia/compute_pixels_binary.h"
#include "../kmod/gpu/nvidia/compute_pixels_turing_binary.h"
#include "../kmod/gpu/nvidia/gr_probe.h"
#include "../kmod/gpu/nvidia/probe.h"
#include "gpu_paint_batch_cases.h"
#include "gpu_live_paint_cases.h"

using namespace gpu::nvidia;

void g2d_platform_sleep(uint64_t ns);

namespace {
using Bytes = std::vector<uint8_t>;
thread_local size_t scanout_heap_limit = size_t(-1);
thread_local size_t scanout_heap_requested{};

struct ProbeInventory
{
    std::vector<GpuPciDevice> devices;
    std::string reports;
    unsigned workers{};
};
ProbeInventory *inventory{};

GpuPciDevice display_pci(uint16_t vendor, uint16_t id, uint8_t slot, uint64_t bar1)
{
    GpuPciDevice pci{};
    pci.vendor = vendor;
    pci.device = id;
    pci.bus = 3;
    pci.slot = slot;
    pci.class_code = 0x030000;
    pci.bars[0] = {0x400000000ULL + uint64_t(slot) * 0x04000000, 16U << 20, 1};
    pci.bars[1] = {bar1, 128U << 20, 1};
    pci.bars[3] = {pci.bars[0].address + 0x02000000, 32U << 20, 1};
    return pci;
}

void expect_probe(std::initializer_list<GpuPciDevice> devices, uint64_t gop, const GpuPciDevice *expected,
                  const char *stage, bool render = true, const char *owner = nullptr)
{
    ProbeInventory test{devices, {}, 0};
    for (auto &pci : test.devices) pci.cookie = &pci;
    std::array<uint32_t, 160 * 64> pixels{};
    const FrameBufferConfig framebuffer{reinterpret_cast<uint8_t *>(pixels.data()), 160, 128, 64, kBGRR};
    inventory = &test;
    const bool scheduled = start_nvidia(framebuffer, gop, render);
    inventory = nullptr;
    assert(scheduled == (expected != nullptr) && test.workers == unsigned(expected != nullptr));
    if (expected)
    {
        char report[112];
        snprintf(report, sizeof(report), "pci=0000:%02x:%02x.0 id=%04x:%04x stage=probe-scheduled",
                 expected->bus, expected->slot, expected->vendor, expected->device);
        assert(test.reports.find(report) != std::string::npos);
    }
    if (stage) assert(test.reports.find(stage) != std::string::npos);
    if (owner)
    {
        assert(test.reports.find("width=128 height=64 pitch_pixels=160") != std::string::npos);
        assert(test.reports.find(owner) != std::string::npos);
    }
}

void desktop_probe_selection()
{
    constexpr uint64_t bar = 0x80000000, gop = bar + 0x2200;
    const auto compute = display_pci(kVendor, 0x2d59, 1, 0x90000000);
    const auto console = display_pci(kVendor, 0x2d59, 2, bar);
    const auto ada = display_pci(kVendor, 0x2803, 3, bar);
    const auto ampere = display_pci(kVendor, 0x2484, 4, 0xa0000000);
    expect_probe({compute, console}, gop, &console, "stage=desktop-console-target");
    expect_probe({console, compute}, gop, &console, "stage=desktop-console-target");
    expect_probe({compute, ada}, gop, &ada, "stage=desktop-console-target");

    auto intel = display_pci(0x8086, 0x5917, 5, 0);
    intel.bars[2] = {bar, 128U << 20, 1};
    expect_probe({intel, ampere, compute}, gop, &compute, "stage=desktop-hybrid-target", true,
                 "gop-owner result=unique pci=0000:03:05.0 id=8086:5917 bar=2");
    auto too_short = compute;
    too_short.bars[0].bytes = kBootBarBytes; // GSP fits, the CE doorbell does not.
    expect_probe({too_short, ampere, intel}, gop, &ampere, "stage=desktop-hybrid-target");
    expect_probe({too_short, console}, gop, &console, "stage=desktop-console-target");

    auto another_compute = display_pci(kVendor, 0x2d19, 6, 0xb0000000);
    expect_probe({intel, another_compute, ampere, compute}, gop, nullptr, "stage=desktop-multiple-targets");
    // Even an unsupported display function's overlap makes direct ownership
    // ambiguous. A different card can render to the existing firmware output.
    expect_probe({console, intel, ampere}, gop, &ampere, "stage=desktop-ambiguous-gop", true,
                 "gop-owner result=ambiguous overlapping_bars=2");
    expect_probe({console, intel}, gop, nullptr, "stage=desktop-ambiguous-gop");
    auto crossing = console;
    crossing.bars[1].bytes = 128U << 20;
    const uint64_t visible_tail = bar + crossing.bars[1].bytes - 4096;
    expect_probe({crossing}, visible_tail, nullptr, "stage=gop-console-offset");
    auto split = console;
    split.bars[1].bytes = 16U << 10; // GOP starts inside the window and extends beyond it.
    expect_probe({split, ampere}, gop, &ampere, "stage=gop-on-target", true,
                 "gop-owner result=partial overlapping_bars=1");
    expect_probe({compute}, __UINT64_MAX__ - 128, nullptr, "reason=gop-layout");

    // The diagnostic policy keeps its original multi-target and GOP rules.
    expect_probe({compute, console}, gop, nullptr, "stage=multiple-targets", false);
    expect_probe({console}, gop, nullptr, "stage=gop-on-target", false);
    expect_probe({ada, compute}, gop, &compute, nullptr, false);
    puts("PASS NVIDIA desktop selection checks the full GOP range and starts exactly one eligible PCI function");
}

template <class T>
T read(const uint8_t *data, size_t offset)
{
    T value;
    memcpy(&value, data + offset, sizeof(value));
    return value;
}

template <class T>
void write(uint8_t *data, size_t offset, T value)
{
    memcpy(data + offset, &value, sizeof(value));
}

uint32_t checksum(const uint8_t *data, size_t bytes)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < bytes; i += 4)
    {
        uint32_t word = 0;
        memcpy(&word, data + i, std::min(size_t(4), bytes - i));
        sum ^= word;
    }
    return sum;
}

enum class Case
{
    Success,
    FullSubmitToken,
    NoDedicatedEngine,
    FifoPaged,
    FifoPagedShared,
    FifoPagedBadCount,
    FifoPagedOverLimit,
    FifoCopyCaps,
    FifoCopyCapsUnknown,
    FifoCopyCapsTimeout,
    RmAllocError,
    BadVideoRange,
    PdbTimeout,
    PdbFaultWithReply,
    PdbFaultWithoutReply,
    ScheduleFaultWithReply,
    BadVector,
    FenceTimeout,
    ChannelFault,
    FaultFreeTimeout,
    BrokenStatusQueue,
    PixelMismatch,
    FreeError,
    Desktop,
    GrDesktop,
    GrInvalidLayout,
    GrPromoteReject,
    GrPromoteTimeout,
    GrPdeConflict,
    GrPixelMismatch,
    GrLateFence,
    GrFaultBehindNotification,
    GrRootFaultWithReply,
    GrScheduleFaultWithReply
};

enum class ReadbackFailure
{
    None,
    ReadbackFragmented,
    ReadbackAllocation,
    CopyPageDirectory,
    GrDmaAllocation,
    GrRmAllocation,
    GrPageDirectory,
    GrPageDirectoryFreeError,
    GrPageDirectoryFreeBusy,
    GrPageDirectoryFreeStaysBusy
};

enum class ConsoleRoute { Same, Different, Corrupted, Remapped };

struct Model
{
    explicit Model(Case scenario, GspArchitecture arch = GspArchitecture::Blackwell)
        : scenario(scenario), architecture(arch), commands(0x40000), status(0x40000) {}

    Case scenario;
    const GspArchitecture architecture;
    Bytes commands, status, console, console_alias;
    std::map<uint64_t, std::array<uint8_t, 4096>> video;
    std::vector<GpuDmaBuffer> dma;
    std::atomic<uint64_t> now{};
    uint64_t delay_next_sleep{}, sequence_write_ns{}, expose_status_at{};
    uint64_t expose_command_read_at{};
    uint64_t next_physical{0x1000000}, pdb{}, fifo{}, userd{}, video_bytes{};
    uint64_t video_base{}, arena_start{}, gr_pdb{}, gr_fifo{}, gr_userd{};
    uint64_t console_base{}, copied_bytes{};
    uint64_t reject_dma_size{}, reject_dma_tail_size{}, readback_pressure{};
    ReadbackFailure readback_failure{};
    uint32_t request_index{}, reply_index{}, status_sequence{}, submitted{}, writes{}, gfx_mask{1};
    uint32_t hold_ce_at_write{};
    uint32_t gr_writes{}, gr_submitted{}, gr_phases{}, gr_jobs{};
    static constexpr uint32_t sequence_register = 0x400000, bar_bytes = 16U << 20;
    static constexpr uint32_t bar0_config = 0x10 / 4, bar1_high_config = 0x18 / 4;
    static constexpr uint64_t status_delay = 2000000;
    static constexpr uint32_t pm_bytes = 0x7800, pm_alignment = 0x4000;
    static constexpr uint32_t fecs_bytes = 0x9000, fecs_alignment = 0x10000;
    GspQueue::ReceiveStorage status_snapshot{};
    uint32_t sequence_value{}, sequence_writes{};
    uint32_t refill_sequences{};
    uint64_t gr_context_physical[3]{};
    bool rm_freed{}, scheduled{}, hold_ce{}, hold_gr{}, golden{}, graphics{}, gr_scheduled{};
    bool reject_gr_free{};
    bool busy_before_free{};
    bool hold_live_free{};
    bool corrupt_next_copy{};
    bool release_commands_on_sequence{};
    bool missing_optional_gr_contexts{};
    std::array<uint32_t, 64> pci_config{};
    std::array<uint32_t, 64> gop_pci_config{};
    uint32_t bar1_block{};
    bool move_bar1_on_ce{}, move_bar1_on_sequence{}, move_bar0_on_sequence{};
    bool move_gop_bar_on_ce{};
    uint64_t corrupt_copy_address = UINT64_MAX;
    uint32_t display_messages{};
    uint32_t console_probe_messages{};
    uint32_t allocation_rejections{};
    char display_log[200]{};
    char previous_display_log[200]{};
    char console_probe_log[160]{};
    std::string transfer_log, binding_log;
    std::vector<uint32_t> requests;
    std::vector<uint32_t> copy_caps_engines;
    std::vector<uint32_t> freed;
    std::vector<uint32_t> busy_frees;
    std::vector<uint32_t> fifo_bases;

    bool gr_case() const { return scenario >= Case::GrDesktop; }
    bool ver2() const { return architecture != GspArchitecture::Blackwell; }
    bool turing() const { return architecture == GspArchitecture::Turing; }
    uint32_t gr_object_class() const
    {
        if (turing()) return 0xc5c0;
        if (architecture == GspArchitecture::Ampere) return 0xc7c0;
        return ver2() ? 0xc9c0 : 0xcec0;
    }
    uint32_t fifo_class() const { return turing() ? 0xc46f : ver2() ? 0xc56f : 0xca6f; }
    uint32_t copy_class() const { return turing() ? 0xc5b5 : ver2() ? 0xc7b5 : 0xcab5; }
    uint32_t copy_engine() const
    {
        return scenario == Case::FifoCopyCaps ? 0x3b : turing() ? 9 : ver2() ? 0xb : 0x38;
    }
    uint32_t copy_token() const
    {
        return scenario == Case::FifoCopyCaps ? 0x40040008 : ver2() ? 0x00030008 : 0x40030008;
    }
    uint32_t gr_token() const { return ver2() ? 0x00010010 : 0x40010010; }

    bool allocated_shared_arena() const { return gr_case() && scenario != Case::GrInvalidLayout; }

    uint32_t submissions() const { return writes + gr_writes; }

    GpuPciDevice device()
    {
        GpuPciDevice pci{};
        pci.vendor = 0x10de;
        pci.device = ver2() ? 0x2782 : 0x2d59;
        pci.bars[0] = {0xf0000000, bar_bytes, 1};
        pci.bars[1] = {0x1d0000000ULL, kMaxScanoutBytes, 1};
        pci.bars[3] = {0xe0000000, 32U << 20, 1};
        pci.cookie = this;
        return pci;
    }

    bool reject_under_readback_pressure(ReadbackFailure failure)
    {
        if (readback_failure != failure ||
            std::none_of(dma.begin(), dma.end(), [&](const auto &page) { return page.bytes == readback_pressure; }))
            return false;
        ++allocation_rejections;
        return true;
    }

    uint8_t *physical(uint64_t address, uint64_t bytes)
    {
        for (const auto &buffer : dma)
        {
            if (address < buffer.physical) continue;
            const uint64_t offset = address - buffer.physical;
            if (offset < buffer.bytes && bytes <= buffer.bytes - offset)
                return static_cast<uint8_t *>(buffer.data) + offset;
        }
        assert(false && "DMA outside the test allocations");
        return nullptr;
    }

    uint8_t *virtual_address(uint64_t address, size_t bytes)
    {
        assert((address & 4095) + bytes <= 4096);
        uint64_t table = address >= 0x5000000000ULL ? gr_pdb : pdb;
        const unsigned shifts[] = {56, 47, 38, 29, 21};
        for (unsigned level = ver2() ? 1 : 0; level < std::size(shifts); ++level)
        {
            const unsigned shift = shifts[level];
            unsigned index = (address >> shift) & 511;
            if (shift == 21)
            {
                const uint64_t big = read<uint64_t>(physical(table, 4096), index * 16);
                assert(!big);
                index = index * 2 + 1;
            }
            const uint64_t directory = read<uint64_t>(physical(table, 4096), index * 8);
            if (ver2())
            {
                assert((directory & 255) == 0xc);
                table = (directory >> 8) << 12;
            }
            else
            {
                assert((directory & 4095) == 0x14);
                table = directory & ~4095ULL;
            }
        }
        const uint64_t pte = read<uint64_t>(physical(table, 4096), ((address >> 12) & 511) * 8);
        assert(pte & 1);
        uint64_t page = pte & ~4095ULL;
        if (ver2())
        {
            assert(pte >> 56 == 6);
            assert((pte & 255) == ((pte & 6) == 4 ? 0x8d : 0x81));
            const unsigned high_bit = (pte & 6) == 4 ? 54 : 33;
            assert((pte & ((1ULL << 56) - (1ULL << high_bit))) == 0);
            page = ((pte & ((1ULL << high_bit) - 1)) >> 8) << 12;
        }
        else
        {
            assert(((pte >> 8) & 15) == 6);
        }
        const uint64_t offset = page | (address & 4095);
        if ((pte & 6) == 4) return physical(offset, bytes);
        constexpr uint64_t visible = 0x1010200000ULL;
        if (address >= visible && address - visible < console.size())
        {
            assert((pte & 6) == 0 && offset == console_base + address - visible);
            assert(bytes <= console.size() - (address - visible));
            auto &mapping = console_alias.empty() ? console : console_alias;
            return mapping.data() + (address - visible);
        }
        assert((pte & 6) == 0 && offset >= video_base && offset - video_base < video_bytes);
        assert(bytes <= video_bytes - (offset - video_base));
        // The CE instance block stays outside both pixel address spaces.
        assert(offset >= arena_start);
        return video[offset >> 12].data() + (offset & 4095);
    }

    bool virtual_matches(uint64_t address, const void *expected, size_t bytes)
    {
        const auto *source = static_cast<const uint8_t *>(expected);
        while (bytes)
        {
            const size_t count = std::min(bytes, 4096 - size_t(address & 4095));
            if (memcmp(virtual_address(address, count), source, count)) return false;
            address += count;
            source += count;
            bytes -= count;
        }
        return true;
    }

    void copy_span(uint64_t source, uint64_t target, uint32_t bytes)
    {
        copied_bytes += bytes;
        while (bytes)
        {
            const uint32_t count = std::min({bytes, 4096U - uint32_t(source & 4095), 4096U - uint32_t(target & 4095)});
            auto *pixels = virtual_address(target, count);
            memcpy(pixels, virtual_address(source, count), count);
            if (corrupt_next_copy)
            {
                pixels[0] ^= 0x40;
                corrupt_next_copy = false;
            }
            if (corrupt_copy_address >= target && corrupt_copy_address - target < count)
            {
                pixels[corrupt_copy_address - target] ^= 0x40;
                corrupt_copy_address = UINT64_MAX;
            }
            target += count;
            source += count;
            bytes -= count;
        }
    }

    void fill_span(uint64_t target, uint32_t pixels, uint32_t value)
    {
        while (pixels)
        {
            const uint32_t count = std::min(pixels, (4096U - uint32_t(target & 4095)) / 4);
            auto *page = virtual_address(target, count * 4);
            for (uint32_t i = 0; i < count; ++i)
                write(page, i * 4, value);
            target += count * 4;
            pixels -= count;
        }
    }

    void initialize(GspSession &session)
    {
        const auto pci = device();
        session.pci = pci;
        pci_config[0] = (uint32_t(pci.device) << 16) | pci.vendor;
        pci_config[1] = 6;
        pci_config[bar0_config] = uint32_t(pci.bars[0].address);
        pci_config[bar1_high_config - 1] = uint32_t(pci.bars[1].address) | 4U;
        pci_config[bar1_high_config] = uint32_t(pci.bars[1].address >> 32);
        pci_config[0x1c / 4] = uint32_t(pci.bars[3].address);
        session.architecture = architecture;
        session.queue.initialize(commands.data(), status.data(), status_snapshot);
        const uint32_t header[8]{0, 0x40000, 4096, 63, 0, 1, 32, 4096};
        memcpy(status.data(), header, sizeof(header));
        session.vram_bytes = 8ULL << 30;
        session.internal_client = 0xf0000021;
        session.internal_subdevice = 0xf0000022;
    }

    void reply(uint32_t function, const Bytes &payload, uint32_t result = 0, uint32_t sequence = 0)
    {
        uint8_t *record = status.data() + (reply_index % kGspQueueEntries + 1) * kPageBytes;
        memset(record, 0, 4096);
        write(record, 36, status_sequence++);
        write<uint32_t>(record, 40, 1);
        write<uint32_t>(record, 48, 0x03000000);
        write<uint32_t>(record, 52, 0x43505256);
        write<uint32_t>(record, 56, 32 + payload.size());
        write(record, 60, function);
        write(record, 64, result);
        write(record, 72, sequence);
        if (!payload.empty()) memcpy(record + 80, payload.data(), payload.size());
        write(record, 32, checksum(record, 80 + payload.size()));
        ++reply_index;
        expose_status();
    }

    void expose_status()
    {
        if (now < expose_status_at) return;
        expose_status_at = 0;
        write(status.data(), 16, reply_index % kGspQueueEntries);
    }

    void hold_command_ring()
    {
        assert(read<uint32_t>(commands.data(), 16) == request_index % kGspQueueEntries);
        write(status.data(), 32, (request_index + 1) % kGspQueueEntries);
    }

    void expose_command_read()
    {
        expose_command_read_at = 0;
        write(status.data(), 32, request_index % kGspQueueEntries);
    }

    void repeat_last_status()
    {
        assert(reply_index && !expose_status_at);
        assert(read<uint32_t>(commands.data(), 32) == reply_index % kGspQueueEntries);
        const uint32_t previous = ((reply_index - 1) % kGspQueueEntries + 1) * kPageBytes;
        const uint32_t next = (reply_index % kGspQueueEntries + 1) * kPageBytes;
        memcpy(status.data() + next, status.data() + previous, kPageBytes);
        ++reply_index;
        expose_status();
    }

    void delayed_notification()
    {
        repeat_last_status();
        expose_status_at = now + status_delay;
        sequence({0, sequence_register, 0x12233445});
    }

    void xid(uint32_t code, bool truncated = false)
    {
        Bytes record(truncated ? 4 : 272, 0);
        write(record.data(), 0, code);
        if (!truncated) write<uint32_t>(record.data(), 8, 0xffffffff);
        reply(0x1006, record);
    }

    void sequence(std::initializer_list<uint32_t> commands)
    {
        Bytes record(40 + commands.size() * sizeof(uint32_t), 0);
        write<uint32_t>(record.data(), 0, commands.size() + 1);
        write<uint32_t>(record.data(), 4, commands.size());
        memcpy(record.data() + 40, commands.begin(), commands.size() * sizeof(uint32_t));
        reply(0x1002, record);
    }

    void fill_notification_queue(uint32_t refills = 1)
    {
        assert(!refill_sequences && read<uint32_t>(commands.data(), 32) == reply_index % kGspQueueEntries);
        for (uint32_t i = 1; i < kGspQueueEntries; ++i) sequence({0, sequence_register, i});
        refill_sequences = refills;
    }

    void check_zeroed_context(uint64_t address, uint64_t bytes)
    {
        assert(address >= arena_start + (129ULL << 20) && address % 4096 == 0);
        assert(bytes && address + bytes <= video_base + video_bytes);
        for (uint64_t i = 0; i < bytes; i += 4096)
        {
            const auto &page = video.at((address + i) >> 12);
            assert(std::all_of(page.begin(), page.begin() + std::min<uint64_t>(4096, bytes - i),
                               [](uint8_t pixel) { return pixel == 0; }));
        }
    }

    void allocate_gr(const uint8_t *request, uint32_t type, uint32_t bytes, uint32_t client)
    {
        constexpr uint32_t template_root = 0xc1e00004, live_root = 0xc1230000;
        assert(gr_case() && (client == template_root || client == live_root));
        const bool is_template = client == template_root;
        const uint32_t parent = read<uint32_t>(request, 4), object = read<uint32_t>(request, 8);
        const auto *params = request + 32;
        switch (type)
        {
        case 0:
            assert(bytes == 120 && !parent && object == client && read<uint32_t>(params, 0) == client);
            assert(!memcmp(params + 8, is_template ? "XJ380 GR template" : "XJ380 GR", is_template ? 18 : 9));
            (is_template ? golden : graphics) = true;
            break;
        case 0x80:
            assert(bytes == 56 && parent == client && object == client + 1 && read<uint32_t>(params, 4) == client);
            break;
        case 0x2080:
            assert(bytes == 4 && !read<uint32_t>(params, 0) && parent == client + 1 && object == client + 2);
            break;
        case 0x90f1:
            assert(bytes == 48 && parent == client + 1 && object == client + 3);
            assert(read<uint32_t>(params, 4) == (is_template ? 0 : 8));
            break;
        case 0xc46f: case 0xc56f: case 0xca6f:
        {
            assert(type == fifo_class());
            assert(bytes == 368 && parent == client + 1 && object == client + 4 && gr_pdb);
            const uint64_t expected_fifo = 0x5000000000ULL + (is_template ? 256 : 0);
            assert(read<uint64_t>(params, 8) == expected_fifo && read<uint32_t>(params, 16) == 32);
            assert(read<uint32_t>(params, 20) == (is_template ? 0x200320 : 0x2020c0));
            assert(read<uint32_t>(params, 28) == client + 3 && read<uint32_t>(params, 128) == 1);
            assert(read<uint32_t>(params, 132) == (is_template ? 3 : 16));
            assert(read<uint32_t>(params, 244) == (is_template ? 0x1a : 0x14));
            const uint64_t instance = read<uint64_t>(params, 144), methods = read<uint64_t>(params, 216);
            assert(read<uint64_t>(params, 152) == 4096 && read<uint32_t>(params, 160) == 2);
            assert(read<uint64_t>(params, 192) == instance && read<uint64_t>(params, 200) == 0x200);
            assert(read<uint64_t>(params, 224) == 0x5000 && read<uint32_t>(params, 232) == 2);
            assert(read<uint64_t>(params, 176) == 0x200 && read<uint32_t>(params, 184) == 1);
            check_zeroed_context(instance, 4096);
            check_zeroed_context(methods, 0x5000);
            const uint64_t userd_physical = read<uint64_t>(params, 168);
            physical(userd_physical, 0x200);
            if (!is_template)
            {
                gr_fifo = expected_fifo;
                gr_userd = userd_physical;
            }
            break;
        }
        case 0xc5c0: case 0xc7c0: case 0xc9c0: case 0xcec0:
            assert(type == gr_object_class());
            assert(!bytes && parent == client + 4 && object == client + 5 && gr_phases == 1);
            break;
        case 0xc5b5: case 0xc7b5: case 0xcab5:
            assert(type == copy_class());
            assert(is_template && !bytes && parent == client + 4 && object == client + 6 && gr_phases == 1);
            break;
        default: assert(false);
        }
    }

    void allocate(Bytes &response)
    {
        auto *request = response.data();
        const uint32_t type = read<uint32_t>(request, 12);
        const uint32_t bytes = read<uint32_t>(request, 20);
        assert(response.size() == 32 + bytes);
        const uint8_t *params = request + 32;
        const uint32_t client = read<uint32_t>(request, 0);
        if (client != 0xc1220000)
        {
            if (client == 0xc1230000 && type == fifo_class() &&
                reject_under_readback_pressure(ReadbackFailure::GrRmAllocation))
            {
                write<uint32_t>(request, 16, 0x51); // NV_ERR_NO_MEMORY in RM allocation result.
                return;
            }
            allocate_gr(request, type, bytes, client);
            return;
        }
        switch (type)
        {
        case 0:
            assert(bytes == 120 && read<uint32_t>(request, 4) == 0);
            assert(read<uint32_t>(request, 0) == read<uint32_t>(params, 0));
            assert(!memcmp(params + 8, "XJ380 CE", 9));
            if (rm_freed)
            {
                assert(!graphics && !golden && writes == submitted && gr_writes == gr_submitted && dma.empty());
                pdb = fifo = userd = 0;
                gr_pdb = gr_fifo = gr_userd = gr_phases = 0;
                submitted = writes = 0;
                gr_submitted = gr_writes = 0;
                scheduled = rm_freed = false;
                video.clear();
            }
            break;
        case 0x80:
            assert(bytes == 56 && read<uint32_t>(request, 0) == read<uint32_t>(params, 4));
            if (scenario == Case::RmAllocError) write<uint32_t>(request, 16, 0x42);
            break;
        case 0x90f1:
            assert(bytes == 48 && read<uint32_t>(params, 4) == 8);
            break;
        case 0x40:
        {
            const bool shared = allocated_shared_arena();
            assert(bytes == 128 && read<uint64_t>(params, 72) == (shared ? (2U << 20) : 4096));
            video_bytes = read<uint64_t>(params, 64);
            video_base = (ver2() ? 1ULL << 32 : 0) + (shared ? 0x400000 : 0x300000);
            arena_start = video_base + (shared ? 0x100000 : 0x8000);
            if (shared)
                assert(video_bytes > (130ULL << 20) && video_bytes < (140ULL << 20));
            else
                assert(video_bytes == ((scenario == Case::Desktop || gr_case()) ? (130ULL << 20) + 0x8000 : 0x10000));
            write<uint64_t>(request, 32 + 80, scenario == Case::BadVideoRange ? (8ULL << 30) : video_base);
            break;
        }
        case 0xc46f: case 0xc56f: case 0xca6f:
            assert(bytes == 368 && pdb && !scheduled);
            assert(type == fifo_class());
            fifo = read<uint64_t>(params, 8);
            assert(read<uint32_t>(params, 16) == 32 && read<uint32_t>(params, 128) == copy_engine());
            assert(read<uint32_t>(params, 132) == 8 && read<uint32_t>(params, 20) == 0x2010c0);
            assert(read<uint64_t>(params, 144) == video_base && read<uint32_t>(params, 160) == 2);
            userd = read<uint64_t>(params, 168);
            assert(read<uint64_t>(params, 176) == 0x200 && read<uint32_t>(params, 184) == 1);
            assert(read<uint64_t>(params, 192) == video_base && read<uint64_t>(params, 200) == 0x200);
            assert(read<uint32_t>(params, 232) == 1 && read<uint64_t>(params, 224) == 0x5000);
            physical(read<uint64_t>(params, 216), 0x5000);
            break;
        case 0xc5b5: case 0xc7b5: case 0xcab5:
            assert(type == copy_class());
            assert(!bytes && fifo && userd && !scheduled);
            break;
        default: assert(false);
        }
        requests.push_back(type);
    }

    void control(Bytes &response)
    {
        auto *record = response.data();
        auto *params = record + 24;
        const uint32_t cmd = read<uint32_t>(record, 8);
        const uint32_t bytes = read<uint32_t>(record, 16);
        const uint32_t client = read<uint32_t>(record, 0), object = read<uint32_t>(record, 4);
        assert(response.size() == 24 + bytes);
        requests.push_back(cmd);
        switch (cmd)
        {
        case 0x20801112:
        {
            assert(bytes == 3212);
            assert(read<uint32_t>(record, 0) == 0xf0000021 && read<uint32_t>(record, 4) == 0xf0000022);
            const uint32_t base = read<uint32_t>(params, 0);
            fifo_bases.push_back(base);
            const bool paged = scenario == Case::GrDesktop ||
                               (scenario >= Case::FifoPaged && scenario <= Case::FifoPagedOverLimit);
            const uint32_t dedicated_type = turing() ? 9U : ver2() ? 11U : 23U;
            const auto entry = [&](uint32_t index, uint32_t type, uint32_t runlist, bool host_driven = true) {
                write(params, 12 + index * 100 + 8, type);
                write(params, 12 + index * 100 + 12, runlist);
                write<uint32_t>(params, 12 + index * 100 + 48, host_driven);
            };
            if (paged)
            {
                const uint32_t page = (fifo_bases.size() - 1) % 2;
                if (scenario == Case::FifoPagedOverLimit)
                {
                    assert(base == (fifo_bases.size() - 1) * 32 && base <= 224);
                    write<uint32_t>(params, 4, 32);
                    params[8] = 1;
                    break;
                }
                assert(base == page * 32);
                if (base == 0)
                {
                    // This copy candidate looks independent until the GR
                    // engine sharing runlist one appears on the next page.
                    entry(0, ver2() && !turing() ? 12U : 10U, 1);
                    entry(1, 13, 7, false); // CE owned by firmware.
                    if (scenario == Case::GrDesktop)
                        entry(2, 1, 6, false); // A firmware GR precedes the host GR.
                    write<uint32_t>(params, 4, 32);
                    params[8] = 1;
                }
                else
                {
                    entry(0, 1, 1);
                    entry(1, dedicated_type, 3);
                    const uint32_t count = scenario == Case::FifoPagedBadCount ? 33 :
                                           scenario == Case::FifoPagedShared ? 1 : 2;
                    write(params, 4, count);
                }
                break;
            }
            assert(base == 0);
            if (scenario == Case::FifoCopyCaps)
            {
                entry(0, 1, 1);
                entry(1, 23, 3); // Dedicated LCE with no system-memory transfer support.
                entry(2, 24, 5); // Graphics CE on a separate runlist.
                entry(3, 25, 6); // The firmware rejects a capability query for this LCE.
                entry(4, 26, 4); // Dedicated LCE capable of system-memory transfers.
                write<uint32_t>(params, 4, 5);
                break;
            }
            const uint32_t entries[4][2]{{1, 1}, {turing() ? 11U : 9U, turing() ? 1U : 2U},
                                          {10, ver2() && !turing() ? 4U : 1U},
                                          {dedicated_type, 3}};
            write<uint32_t>(params, 4, scenario == Case::NoDedicatedEngine ? 3 : 4);
            for (uint32_t i = 0; i < 4; ++i)
                entry(i, entries[i][0], entries[i][1]);
            break;
        }
        case 0x20802a07:
        {
            assert(bytes == 8 && client == 0xf0000021 && object == 0xf0000022);
            const uint32_t engine = read<uint32_t>(params, 0);
            copy_caps_engines.push_back(engine);
            if (scenario == Case::FifoCopyCapsUnknown)
                write<uint32_t>(record, 12, 0x24); // NV_ERR_INVALID_COMMAND.
            else if (scenario == Case::FifoCopyCaps && engine == 0x3a)
                write<uint32_t>(record, 12, 0x56); // NV_ERR_NOT_SUPPORTED for this engine.
            else if (scenario == Case::FifoCopyCaps && engine == 0x38)
                params[4] = 0x0c; // Performance flags alone do not establish SYSMEM support.
            else if (scenario == Case::FifoCopyCaps && engine == 0x39)
                params[4] = 0x21; // SYSMEM and GRCE.
            else
            {
                assert(engine == copy_engine());
                params[4] = 0x20; // SYSMEM.
            }
            break;
        }
        case 0x20802a08:
            assert(bytes == 4);
            write<uint32_t>(params, 0, 0x5000);
            break;
        case 0x20800a32:
        {
            assert(gr_case() && bytes == 1664 && client == 0xf0000021 && object == 0xf0000022);
            constexpr uint32_t context[10][2]{{0, 0x10000}, {16, 0x1000}, {17, 0x4000}, {18, 0x6000},
                                              {19, 0x100000}, {20, 0x4000}, {23, fecs_bytes}, {24, 0x4000},
                                              {25, 0x1000}, {15, 0x1000}};
            for (const auto &row : context)
            {
                write(params, row[0] * 8, row[1]);
                write<uint32_t>(params, row[0] * 8 + 4, 4096);
            }
            write(params, 9 * 8, pm_bytes);
            write(params, 9 * 8 + 4, pm_alignment);
            write(params, 23 * 8 + 4, fecs_alignment);
            if (missing_optional_gr_contexts)
            {
                // Older boards can report unsupported slots explicitly.
                // Zero also denotes an empty requirement.
                write<uint32_t>(params, 20 * 8, 0);
                for (const uint32_t id : {9, 23, 24})
                {
                    write<uint32_t>(params, id * 8, UINT32_MAX);
                    write<uint32_t>(params, id * 8 + 4, 0);
                }
            }
            if (scenario == Case::GrInvalidLayout) write<uint32_t>(params, 19 * 8 + 4, 4095);
            break;
        }
        case 0xa06f0104:
            assert(bytes == 4 && read<uint32_t>(params, 0) == (client == 0xc1230000 ? 1 : copy_engine()));
            if (client == 0xc1230000) assert(gr_phases == 3 && object == client + 4);
            break;
        case 0xc36f0108:
            assert(bytes == 4);
            if (client == 0xc1230000)
            {
                assert(gr_phases == 3 && object == client + 4);
                write<uint32_t>(params, 0, 16);
            }
            else if (scenario == Case::FullSubmitToken)
                write<uint32_t>(params, 0, copy_token());
            else
                write<uint32_t>(params, 0, scenario == Case::BadVector ? 9 : 8);
            break;
        case 0xa06f0103:
            assert(bytes == 2 && params[0] == 1 && params[1] == 0);
            if (client == 0xc1230000)
            {
                assert(!gr_scheduled && gr_phases == 3 && object == client + 4);
                gr_scheduled = true;
            }
            else
            {
                assert(!scheduled);
                scheduled = true;
            }
            break;
        default: assert(false);
        }
    }

    void reserve_pdes(const Bytes &response)
    {
        const auto *params = response.data();
        assert(response.size() == 192 && golden && !graphics);
        assert(read<uint32_t>(params, 0) == 0xc1e00004 && read<uint32_t>(params, 4) == 0xc1e00007);
        assert(!read<uint64_t>(params, 8) && read<uint64_t>(params, 16) == (512ULL << 20));
        constexpr uint64_t server_first = 1ULL << 32;
        constexpr uint64_t server_last = server_first + (512ULL << 20) - 1;
        assert(read<uint64_t>(params, 24) == server_first && read<uint64_t>(params, 32) == server_last);
        const uint32_t levels = ver2() ? 2 : 3;
        assert(read<uint32_t>(params, 40) == levels);
        gr_pdb = read<uint64_t>(params, 48);
        constexpr uint8_t shifts[]{56, 47, 38};
        for (uint32_t i = 0; i < levels; ++i)
        {
            assert(read<uint64_t>(params, 48 + i * 24) == gr_pdb + i * 4096);
            assert(read<uint64_t>(params, 56 + i * 24) == (i ? 4096U : ver2() ? 32U : 16U));
            assert(read<uint32_t>(params, 64 + i * 24) == 4 && params[68 + i * 24] == shifts[i + unsigned(ver2())]);
        }
        auto *directory = physical(gr_pdb + (levels - 1) * 4096, 4096);
        assert(read<uint64_t>(directory, 0) == 0); // The server can manage this independent branch.
        const uint64_t child = gr_pdb + levels * 4096;
        assert(read<uint64_t>(directory, 8) == (ver2() ? (child >> 4) | 0xc : child | 0x14));
        // The firmware attaches its separate VRAM page directory in the
        // low 256 GiB branch. Host command and pixel mappings use the next.
        const uint64_t server_directory = 2ULL << 20;
        write<uint64_t>(directory, 0, (ver2() ? server_directory >> 4 : server_directory) | 2);
        if (scenario == Case::GrPdeConflict) directory[8] ^= 8;
    }

    void promote(const Bytes &response)
    {
        const auto *params = response.data();
        assert(response.size() == 568 && golden && !gr_scheduled && gr_phases < 3);
        const uint32_t client = gr_phases == 0 ? 0xc1e00004 : 0xc1230000;
        assert(read<uint32_t>(params, 0) == client && read<uint32_t>(params, 4) == client + 2);
        assert(read<uint32_t>(params, 8) == 1 && read<uint32_t>(params, 20) == client);
        assert(read<uint32_t>(params, 24) == client + 4);
        const uint16_t golden_ids[] = {0, 2, 3, 4, 5, 6, 9, 10, 11};
        const uint16_t no_pm_ids[] = {0, 2};
        const uint16_t live_ids[] = {0, 1, 2};
        const bool template_context = gr_phases == 0;
        assert(graphics != template_context);
        const auto *directory = physical(gr_pdb + (ver2() ? 1 : 2) * 4096, 4096);
        assert(read<uint64_t>(directory, 0) != 0 && read<uint64_t>(directory, 8) != 0);
        const uint32_t count = read<uint32_t>(params, 48);
        assert(count == (template_context ? (missing_optional_gr_contexts ? 5 : 9) :
                                            (missing_optional_gr_contexts ? 2 : 3)));
        const auto *ids = template_context ? golden_ids : missing_optional_gr_contexts ? no_pm_ids : live_ids;
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto *entry = params + 56 + 32 * i;
            const uint16_t id = read<uint16_t>(entry, 28);
            assert(id == ids[i]);
            const bool initialize = template_context ? (id < 3 || id >= 9) : gr_phases == 1;
            const bool bind = template_context ? id != 10 : gr_phases == 2;
            assert(entry[30] == initialize && entry[31] == (initialize && !bind));
            const uint64_t address = read<uint64_t>(entry, 0), va = read<uint64_t>(entry, 8);
            if (template_context && id == 9)
            {
                // PROMOTE_CTX uses its own aperture encoding, distinct from the PTE.
                assert(read<uint32_t>(entry, 24) == 5);
                assert(read<uint64_t>(entry, 16) == fecs_bytes);
                assert(address && address % fecs_alignment == 0 && va && va % fecs_alignment == 0);
                const auto *data = physical(address, fecs_bytes);
                assert(std::all_of(data, data + fecs_bytes, [](uint8_t byte) { return byte == 0; }));
                for (uint32_t offset = 0; offset < fecs_bytes; offset += 4096)
                    assert(virtual_address(va + offset, 4096) == data + offset);
                continue;
            }
            if (initialize)
            {
                assert(read<uint32_t>(entry, 24) == 4);
                const uint64_t bytes = read<uint64_t>(entry, 16);
                if (id == 1) assert(bytes == 0x8000 && address % pm_alignment == 0);
                check_zeroed_context(address, bytes);
                if (!template_context) gr_context_physical[id] = address;
            }
            else
                assert(!address && !read<uint64_t>(entry, 16) && !read<uint32_t>(entry, 24));
            if (bind)
            {
                assert(va >= 0x5000100000ULL + (129ULL << 20) && va % 4096 == 0);
                if (id == 5) assert(va % (2U << 20) == 0);
                if (id == 1) assert(va % pm_alignment == 0);
                if (initialize || !template_context)
                {
                    const uint64_t expected = initialize ? address : gr_context_physical[id];
                    assert(va - 0x5000100000ULL == expected - arena_start);
                }
                (void)virtual_address(va, 4);
            }
            else assert(!va);
        }
        ++gr_phases;
    }

    void mailbox()
    {
        const size_t offset = (request_index % kGspQueueEntries + 1) * kPageBytes;
        const auto *msg = commands.data() + offset;
        assert(read<uint32_t>(commands.data(), 16) == (request_index + 1) % kGspQueueEntries);
        assert(read<uint32_t>(msg, 36) == request_index && read<uint32_t>(msg, 40) == 1);
        const uint32_t function = read<uint32_t>(msg, 60);
        const uint32_t bytes = read<uint32_t>(msg, 56) - 32;
        assert(bytes <= 4096 - 80 && checksum(msg, bytes + 80) == 0);
        ++request_index;
        write(status.data(), 32, request_index % kGspQueueEntries);
        Bytes response(msg + 80, msg + 80 + bytes);
        uint32_t result = 0;
        switch (function)
        {
        case 103:
            allocate(response);
            if (scenario == Case::GrRootFaultWithReply && read<uint32_t>(response.data(), 0) == 0xc1230000 &&
                !read<uint32_t>(response.data(), 12))
                reply(0x1004, {});
            break;
        case 76:
            control(response);
            if (scenario == Case::FifoCopyCapsTimeout && read<uint32_t>(response.data(), 8) == 0x20802a07)
                return;
            if (read<uint32_t>(response.data(), 8) == 0xa06f0103)
            {
                const auto client = read<uint32_t>(response.data(), 0);
                if ((scenario == Case::ScheduleFaultWithReply && client == 0xc1220000) ||
                    (scenario == Case::GrScheduleFaultWithReply && client == 0xc1230000))
                    reply(0x1004, {});
            }
            break;
        case 116: reserve_pdes(response); break;
        case 111:
            promote(response);
            if (scenario == Case::GrPromoteTimeout) return;
            if (scenario == Case::GrPromoteReject)
                result = 0x56;
            break;
        case 54:
        {
            requests.push_back(54);
            const auto *params = response.data();
            const uint32_t client = read<uint32_t>(params, 0);
            assert(bytes == 48 && (client == 0xc1220000 || client == 0xc1230000));
            assert(read<uint32_t>(params, 4) == client + 1 && read<uint32_t>(params, 8) == 0xffffffffU);
            assert(read<uint32_t>(params, 24) == (ver2() ? 4U : 2U) && read<uint32_t>(params, 28) == 9);
            assert(read<uint32_t>(params, 32) == client + (client == 0xc1220000 ? 2 : 3) &&
                   !read<uint32_t>(params, 36));
            assert(read<uint32_t>(params, 40) == 1 && read<uint32_t>(params, 44) == 0xffffffffU);
            const uint64_t root = read<uint64_t>(params, 16);
            if (client == 0xc1220000)
            {
                pdb = root;
                const uint32_t pages = (scenario == Case::Desktop || gr_case()) ? 70 : 6;
                physical(root, (pages - unsigned(ver2())) * 4096);
                if (reject_under_readback_pressure(ReadbackFailure::CopyPageDirectory))
                    result = 0x51;
            }
            else
            {
                assert(root == gr_pdb && gr_phases == 1);
                if (reject_under_readback_pressure(ReadbackFailure::GrPageDirectory))
                    result = 0x51; // Native page-directory RPC carries the status in the reply header.
            }
            if (scenario == Case::PdbTimeout) return;
            if (scenario == Case::PdbFaultWithReply || scenario == Case::PdbFaultWithoutReply)
            {
                reply(0x1004, {});
                // The fault and an old PDB reply cannot retire this RPC.
                reply(54, response, 0, read<uint32_t>(msg, 72) - 1);
                if (scenario == Case::PdbFaultWithoutReply) return;
            }
            break;
        }
        case 10:
        {
            requests.push_back(10);
            const uint32_t client = read<uint32_t>(response.data(), 0);
            assert(bytes == 16 && client == read<uint32_t>(response.data(), 8));
            if (scenario == Case::FaultFreeTimeout)
            {
                // An old success for the same function cannot release this client's memory.
                reply(10, response, 0, read<uint32_t>(msg, 72) - 1);
                return;
            }
            const bool busy_copy_admission = readback_failure == ReadbackFailure::CopyPageDirectory &&
                                             client == 0xc1220000;
            const bool first_busy = (busy_before_free || busy_copy_admission) &&
                                    std::find(busy_frees.begin(), busy_frees.end(), client) == busy_frees.end();
            if (first_busy || (hold_live_free && client == 0xc1230000))
            {
                busy_frees.push_back(client);
                // Exercise BUSY_RETRY in the RPC result and in the free parameters.
                if (client == 0xc1e00004)
                    result = 0x03;
                else
                    write<uint32_t>(response.data(), 12, 0x03);
                break;
            }
            if (client == 0xc1230000)
            {
                assert(graphics && gr_writes == gr_submitted);
                if (reject_gr_free)
                {
                    write<uint32_t>(response.data(), 12, 0x43);
                    break;
                }
                graphics = gr_scheduled = false;
            }
            else if (client == 0xc1e00004)
            {
                assert(golden && !graphics);
                golden = false;
            }
            else
            {
                assert(client == 0xc1220000 && !graphics && !golden);
                if (scenario == Case::FreeError)
                    write<uint32_t>(response.data(), 12, 0x43);
                else
                    rm_freed = true;
            }
            freed.push_back(client);
            break;
        }
        default: assert(false);
        }
        reply(function, response, result, read<uint32_t>(msg, 72));
    }

    void ce_launch()
    {
        assert(scheduled && !rm_freed);
        assert(read<uint32_t>(physical(userd, 0x200), 0x8c) == writes % 32);
        const uint64_t entry = read<uint64_t>(virtual_address(fifo, 256), ((writes - 1) % 32) * 8);
        const unsigned dwords = entry >> 42;
        const uint64_t address = entry & 0xffffffffffULL;
        assert(dwords >= 8 && dwords <= 32768);
        if (writes < 3)
            assert(dwords == (writes == 1 ? 19 : 96));
        uint32_t params[8]{};
        uint64_t semaphore = 0;
        uint32_t release = 0, copies = 0, fills = 0, fill_pixel = 0;
        const auto word = [&](unsigned i) {
            assert(i < dwords);
            return read<uint32_t>(virtual_address(address + i * 4, 4), 0);
        };
        for (unsigned i = 0; i < dwords;)
        {
            const uint32_t method = word(i++);
            const uint32_t count = (method >> 16) & 0xfff;
            const uint32_t reg = (method & 0x1fff) * 4;
            assert(method >> 28 == 2 && ((method >> 13) & 7) == 4 && i + count <= dwords);
            if (reg == 0)
                assert(count == 1 && word(i) == copy_class());
            else if (reg == 0x400)
            {
                assert(count == 8);
                for (unsigned j = 0; j < count; ++j)
                    params[j] = word(i + j);
            }
            else if (reg == 0x700)
            {
                assert(count == 3 && !word(i + 1) && word(i + 2) == 0x30004);
                fill_pixel = word(i);
            }
            else if (reg == 0x408)
            {
                assert(count == 2);
                params[2] = word(i);
                params[3] = word(i + 1);
            }
            else if (reg == 0x418)
            {
                assert(count == 1);
                params[6] = word(i);
            }
            else if (reg == 0x240)
            {
                assert(count == 3);
                semaphore = uint64_t(word(i)) << 32 | word(i + 1);
                release = word(i + 2);
            }
            else
            {
                assert(reg == 0x300 && count == 1);
                const uint32_t launch = word(i);
                if (launch == 0x382)
                {
                    const uint64_t source = uint64_t(params[0]) << 32 | params[1];
                    const uint64_t target = uint64_t(params[2]) << 32 | params[3];
                    for (uint32_t row = 0; row < params[7]; ++row)
                        copy_span(source + uint64_t(row) * params[4], target + uint64_t(row) * params[5], params[6]);
                    ++copies;
                }
                else if (launch == 0x582)
                {
                    const uint64_t target = uint64_t(params[2]) << 32 | params[3];
                    if (writes == 2)
                    {
                        assert(fills <= 1);
                        const uint64_t video_va = 0x1000100000ULL;
                        assert(target == video_va + (fills ? 14 * 256 : 3 * 256 + 38 * 4));
                        assert(params[6] == (fills ? 128 : 17));
                        assert(fill_pixel == (fills ? 0xffa64723U : 0xff327aabU));
                    }
                    fill_span(target, params[6], fill_pixel);
                    ++fills;
                }
                else
                {
                    assert(launch == 0x0c && i + 1 == dwords && release == writes);
                    write(virtual_address(semaphore, 4), 0, release);
                }
            }
            i += count;
        }
        if (writes < 3)
            assert(copies == (writes == 1 ? 1 : 6) && fills == (writes == 1 ? 0 : 2));
        if (scenario == Case::PixelMismatch && writes == 2)
        {
            const uint64_t target = uint64_t(params[2]) << 32 | params[3];
            *virtual_address(target + 4095, 1) ^= 1;
        }
        ++submitted;
    }

    void gr_pixels(const PixelDispatch &job)
    {
        assert(job.width && job.height && job.width <= 8192 && job.height <= 8192);
        if (job.copy_shift)
        {
            assert(valid_aliased_copy(job));
            for (uint32_t y = job.height; y-- > 0;)
                for (uint32_t x = 0; x < job.width; ++x)
                    copy_dispatch_pixels(job, int32_t(x), int32_t(y), [&](uint32_t column, uint32_t row) {
                        const auto *source =
                            virtual_address(job.source + uint64_t(row) * job.source_pitch + column * 4, 4);
                        auto *target = virtual_address(job.target + uint64_t(row) * job.target_pitch + column * 4, 4);
                        write(target, 0, device_pixel(read<uint32_t>(source, 0), read<uint32_t>(target, 0), job));
                    });
            return;
        }
        for (uint32_t y = 0; y < job.height; ++y)
        {
            uint64_t dst = job.target + uint64_t(y) * job.target_pitch;
            uint64_t src = job.source + uint64_t(y) * job.source_pitch;
            for (uint32_t left = job.width; left;)
            {
                uint32_t length = std::min(left, (4096U - uint32_t(dst & 4095)) / 4);
                const bool fill = job.operation == G2D_OP_FILL;
                if (!fill) length = std::min(length, (4096U - uint32_t(src & 4095)) / 4);
                assert(length);
                const auto *source = fill ? nullptr : virtual_address(src, length * 4);
                auto *target = virtual_address(dst, length * 4);
                for (uint32_t i = 0; i < length; ++i)
                {
                    const uint32_t input = source ? read<uint32_t>(source, i * 4) : 0;
                    write(target, i * 4, device_pixel(input, read<uint32_t>(target, i * 4), job));
                }
                dst += length * 4;
                src += length * 4;
                left -= length;
            }
        }
    }

    void gr_launch()
    {
        assert(gr_scheduled && graphics && golden && !rm_freed && gr_writes == gr_submitted + 1);
        assert(read<uint32_t>(physical(gr_userd, 0x200), 0x8c) == gr_writes % 32);
        const uint64_t entry = read<uint64_t>(virtual_address(gr_fifo, 256), ((gr_writes - 1) % 32) * 8);
        assert(entry >> 42 == 12);
        const auto *push = virtual_address(entry & 0xffffffffffULL, 48);
        assert(read<uint32_t>(push, 0) == 0x20012000 && read<uint32_t>(push, 4) == gr_object_class());
        assert(read<uint32_t>(push, 8) == 0x200221ec && read<uint32_t>(push, 12) == 0x7293);
        assert(read<uint32_t>(push, 20) == 0x200220a8 && read<uint32_t>(push, 24) == 0x7294);
        assert(read<uint32_t>(push, 32) == 0x200120ad);
        assert(read<uint32_t>(push, 40) == (turing() ? 0x200120afU : 0x200120b0U));
        assert(read<uint32_t>(push, 44) == (ver2() ? 3U : 9U));
        uint64_t address = uint64_t(read<uint32_t>(push, 36)) << 8;
        gr_jobs = 0;
        while (address)
        {
            ++gr_jobs;
            assert(gr_jobs <= 128);
            uint32_t qmd[96]{};
            for (uint32_t i = 0; i < (ver2() ? 64U : 96U); ++i)
                qmd[i] = read<uint32_t>(virtual_address(address + i * 4, 4), 0);
            const uint64_t next = uint64_t(qmd[ver2() ? 15 : 12]) << 8;
            uint64_t code, cb0, cb2;
            if (ver2())
            {
                assert((qmd[4] & ~(turing() ? 0x6400U : 0U)) == 0x7f);
                // Turing places the completion release barrier in bit 366
                // of the descriptor body. The CWD barrier is a separate field.
                constexpr uint32_t release_sysmembar = 1U << (366 % 32);
                const uint32_t final_order = turing() && !next ? release_sysmembar : 0;
                if (final_order && !(qmd[11] & release_sysmembar))
                    fputs("Turing QMD completion is missing FE_SYSMEMBAR\n", stderr);
                assert(qmd[5] == 0xfc000000 && qmd[11] == (0x04010000 | final_order));
                assert(qmd[18] == (turing() ? 0x00100022U : 0x00100030U));
                const uint32_t registers = turing() ? kTuringPixelRegisters
                    : architecture == GspArchitecture::Ampere ? kAmperePixelRegisters : kAdaPixelRegisters;
                assert(qmd[19] == 0x00010008 && qmd[20] == (0x60005U | registers << 8));
                assert((qmd[33] >> 19) == 23 && (qmd[33] & 0x40000));
                const uint32_t bank_bytes = turing() ? sizeof(kTuringPixelBank2)
                    : architecture == GspArchitecture::Ampere ? sizeof(kAmperePixelBank2) : sizeof(kAdaPixelBank2);
                assert((qmd[37] >> 19) == (bank_bytes + 15) / 16 && (qmd[37] & 0x40000));
                code = (uint64_t(qmd[49] & 0x1ffff) << 32) | qmd[48];
                cb0 = (uint64_t(qmd[33] & 0x1ffff) << 32) | qmd[32];
                cb2 = (uint64_t(qmd[37] & 0x1ffff) << 32) | qmd[36];
                if (turing())
                {
                    assert((qmd[17] >> 25) == 17);
                    assert(virtual_matches(code, kTuringPixelText, sizeof(kTuringPixelText)));
                    assert(virtual_matches(cb2, kTuringPixelBank2, sizeof(kTuringPixelBank2)));
                }
                else if (architecture == GspArchitecture::Ampere)
                {
                    assert(virtual_matches(code, kAmperePixelText, sizeof(kAmperePixelText)));
                    assert(virtual_matches(cb2, kAmperePixelBank2, sizeof(kAmperePixelBank2)));
                }
                else
                {
                    assert(virtual_matches(code, kAdaPixelText, sizeof(kAdaPixelText)));
                    assert(virtual_matches(cb2, kAdaPixelBank2, sizeof(kAdaPixelBank2)));
                }
            }
            else
            {
                assert((qmd[14] & 0xffff00ffU) == 0x3f5000a4U && (qmd[19] >> 16 & 3) == 1);
                assert(qmd[34] == 0x80010 && (qmd[35] & 0x1ffffU) == ((kPixelRegisters << 8) | 1));
                code = ((uint64_t(qmd[33] & 0x1fffff) << 32) | qmd[32]) << 4;
                cb0 = ((uint64_t(qmd[43] & 0x7ffff) << 32) | qmd[42]) << 6;
                cb2 = ((uint64_t(qmd[47] & 0x7ffff) << 32) | qmd[46]) << 6;
                assert(qmd[58] == 0x909);
                assert(virtual_matches(code, kPixelText, sizeof(kPixelText)));
                assert(virtual_matches(cb2, kPixelBank2, sizeof(kPixelBank2)));
            }
            assert(code >= 0x5000100000ULL + (129ULL << 20) && cb2 == code + 20480);
            assert(cb0 == address + 512);
            const auto *parameter = virtual_address(cb0 + (ver2() ? 352 : 896), 8);
            const uint64_t args = read<uint64_t>(parameter, 0);
            assert(args == address + 1536);
            const PixelDispatch job = read<PixelDispatch>(virtual_address(args, 56), 0);
            const uint32_t grid = ver2() ? 12 : 39;
            assert(qmd[grid] == (job.width + 15) / 16 && qmd[grid + 1] == (job.height + 7) / 8 &&
                   qmd[grid + 2] == 1);
            gr_pixels(job);
            if (next)
            {
                assert(next == address + 1792);
                if (turing())
                    assert(qmd[4] == 0x607f && !qmd[16] && !qmd[23] && !qmd[24] && !qmd[25]);
                else if (ver2())
                    assert(qmd[16] == 7 && !qmd[24] && !qmd[25] && !qmd[26]);
                else
                    assert(!(qmd[9] & 15) && (qmd[10] >> 16 & 31) == 0x13);
            }
            else
            {
                if (turing())
                    assert(qmd[4] == 0x47f && !qmd[16] && (qmd[24] & 0xffffff00U) == 0x80000000U);
                else if (ver2())
                    assert(!qmd[16] && (qmd[25] & 0xffffff00U) == 0x40880000U);
                else
                    assert((qmd[9] & 15) == 11);
                const uint32_t fence = qmd[turing() ? 25 : ver2() ? 26 : 17];
                const uint64_t signal = turing() ? (uint64_t(qmd[24] & 0xff) << 32) | qmd[23] :
                                        ver2() ? (uint64_t(qmd[25] & 0xff) << 32) | qmd[24] :
                                                 (uint64_t(qmd[16]) << 32) | qmd[15];
                assert(fence >= gr_writes);
                assert(signal >= 0x5000000000ULL && signal < 0x5000100000ULL && !(signal & 3));
                if (scenario == Case::GrPixelMismatch)
                    *virtual_address(0x5000101fffULL, 1) ^= 1;
                write(virtual_address(signal, 4), 0, fence);
            }
            address = next;
        }
        ++gr_submitted;
    }

    static uint32_t read_register(void *context, uint32_t offset)
    {
        auto &m = *static_cast<Model *>(context);
        if (offset == sequence_register) return m.sequence_value;
        if (offset == 0x1704 && m.ver2()) return m.bar1_block;
        assert(!m.ver2() && offset == 0x1040d8);
        return m.gfx_mask;
    }

    static void write_register(void *context, uint32_t offset, uint32_t data)
    {
        auto &m = *static_cast<Model *>(context);
        if (offset == sequence_register)
        {
            m.sequence_value = data;
            ++m.sequence_writes;
            if (m.move_bar1_on_sequence)
            {
                m.move_bar1_on_sequence = false;
                ++m.pci_config[bar1_high_config];
            }
            if (m.move_bar0_on_sequence)
            {
                m.move_bar0_on_sequence = false;
                m.pci_config[bar0_config] += bar_bytes;
            }
            m.now += m.sequence_write_ns;
            if (m.release_commands_on_sequence)
            {
                m.release_commands_on_sequence = false;
                m.expose_command_read();
            }
            // GSP can publish a new record once the host advances the read cursor.
            if (m.refill_sequences)
            {
                --m.refill_sequences;
                m.sequence({0, sequence_register, data});
            }
        }
        else if (offset == 0x110c00)
        {
            assert(!data);
            m.mailbox();
        }
        else
        {
            assert(offset == 0xbb0090 && (data == m.copy_token() || data == m.gr_token()));
            if (data == m.gr_token())
            {
                ++m.gr_writes;
                if (!m.hold_gr) m.gr_launch();
                if (m.scenario == Case::GrFaultBehindNotification)
                {
                    m.reply(0x1003, {});
                    m.reply(0x1004, {});
                }
            }
            else
            {
                ++m.writes;
                if (m.scenario == Case::Success && m.writes == 1)
                    m.reply(76, {}, 0xbeef, 42); // Unrelated completed RPC.
                if (m.scenario == Case::ChannelFault || m.scenario == Case::FaultFreeTimeout ||
                    m.scenario == Case::BrokenStatusQueue)
                {
                    m.reply(0x1003, {});
                    m.reply(0x1004, {});
                    if (m.scenario == Case::BrokenStatusQueue)
                        write<uint32_t>(m.status.data() + ((m.reply_index - 1) % kGspQueueEntries + 1) * kPageBytes,
                                        52, 0);
                }
                if (m.scenario != Case::FenceTimeout && !m.hold_ce && m.writes != m.hold_ce_at_write)
                    m.ce_launch();
                if (m.move_bar1_on_ce)
                {
                    m.move_bar1_on_ce = false;
                    ++m.pci_config[bar1_high_config];
                }
                if (m.move_gop_bar_on_ce)
                {
                    m.move_gop_bar_on_ce = false;
                    ++m.gop_pci_config[0x1c / 4]; // High dword of the output GPU's BAR2.
                }
            }
        }
    }
};

Model *active;
std::mutex g2d_mutex;
thread_local bool worker_context = true;
bool paint_application;

void run(Case scenario, const char *stage, G2DStatus status, unsigned batches, bool retained,
         GspArchitecture architecture = GspArchitecture::Blackwell)
{
    Model m(scenario, architecture);
    active = &m;
    GspSession session{};
    m.initialize(session);
    const auto result = test_copy({&m, Model::read_register, Model::write_register}, session);
    if (strcmp(result.result.stage, stage) || result.result.status != status)
        fprintf(stderr, "Expected %s/%d, got %s/%d\n", stage, status, result.result.stage, result.result.status);
    assert(!strcmp(result.result.stage, stage) && result.result.status == status);
    assert(result.submissions == batches && result.result.published == retained);
    if (scenario == Case::Success || scenario == Case::FullSubmitToken)
    {
        assert(result.verified_words == 1024 && result.engine == m.copy_engine() && result.runlist == 3);
        const std::vector<uint32_t> expected{0x20801112, 0x20802a07, 0, 0x80, 0x90f1, 0x40, 0x20802a08, 54, m.fifo_class(),
                                             0xa06f0104, m.copy_class(), 0xc36f0108, 0xa06f0103, 10};
        assert(m.requests == expected && m.rm_freed && m.submitted == 2 && m.writes == 2);
    }
    if (scenario == Case::FifoPaged)
    {
        assert((m.fifo_bases == std::vector<uint32_t>{0, 32}));
        assert(result.verified_words == 1024 && result.engine == m.copy_engine() && result.runlist == 3);
        assert(m.rm_freed && m.writes == 2);
    }
    if (scenario == Case::FifoCopyCaps)
    {
        assert((m.copy_caps_engines == std::vector<uint32_t>{0x38, 0x39, 0x3a, 0x3b}));
        assert(result.verified_words == 1024 && result.engine == 0x3b && result.runlist == 4);
        assert(m.rm_freed && m.writes == 2 && !session.transport_failed);
    }
    if (scenario == Case::FifoCopyCapsUnknown)
        assert((m.copy_caps_engines == std::vector<uint32_t>{0x38}) && result.verified_words == 1024 && m.rm_freed);
    if (scenario == Case::FifoCopyCapsTimeout)
        assert((m.requests == std::vector<uint32_t>{0x20801112, 0x20802a07}) && session.transport_failed &&
               !m.pdb && !m.writes && !m.rm_freed);
    if (scenario == Case::FifoPagedShared || scenario == Case::FifoPagedBadCount || scenario == Case::FifoPagedOverLimit)
    {
        const size_t pages = scenario == Case::FifoPagedOverLimit ? 8 : 2;
        assert(m.fifo_bases.size() == pages && m.requests.size() == pages && !m.writes && !m.pdb);
        for (size_t page = 0; page < pages; ++page)
            assert(m.fifo_bases[page] == page * 32 && m.requests[page] == 0x20801112);
    }
    if (scenario == Case::PixelMismatch) assert(result.result.detail == 1023 && m.rm_freed);
    if (scenario == Case::BadVector) assert(!m.scheduled && !m.writes && m.rm_freed);
    if (scenario == Case::BadVideoRange || scenario == Case::RmAllocError) assert(m.rm_freed && !m.pdb);
    if (scenario == Case::PdbTimeout || scenario == Case::FenceTimeout)
        assert(!m.rm_freed && m.pdb);
    if (scenario == Case::PdbFaultWithReply || scenario == Case::ScheduleFaultWithReply)
        assert(m.pdb && !m.writes && m.rm_freed && m.requests.back() == 10 && !session.transport_failed &&
               session.fault_event == 0x1004 && result.result.detail == 0x1004);
    if (scenario == Case::PdbFaultWithoutReply)
        assert(m.pdb && !m.writes && !m.rm_freed && m.requests.back() == 54 && session.transport_failed &&
               session.fault_event == 0x1004);
    if (scenario == Case::ChannelFault)
        assert(m.writes == 1 && m.submitted == 1 && m.rm_freed && !session.transport_failed &&
               session.fault_event == 0x1004 && result.result.detail == 0x1004);
    if (scenario == Case::FaultFreeTimeout)
        assert(m.writes == 1 && m.submitted == 1 && m.requests.back() == 10 && !m.rm_freed &&
               m.freed.empty() && session.transport_failed && session.fault_event == 0x1004);
    if (scenario == Case::BrokenStatusQueue)
        assert(m.writes == 1 && m.submitted == 1 && m.requests.back() != 10 && !m.rm_freed &&
               m.freed.empty() && session.transport_failed && !session.fault_event);
    // The emulated device is powered off here. Production only frees after
    // confirmed RM teardown or before exposing these pages to firmware.
    assert(retained ? m.dma.size() == 4 : m.dma.empty());
    for (const auto &buffer : m.dma)
        free(buffer.data);
}

enum class IdleFault { Channel, Xid, TruncatedXid, DeferredChannel, DeferredTimeout, DeferredReplay };

void copy_notification_queue()
{
    Model model(Case::Success);
    active = &model;
    GspSession session{};
    model.initialize(session);
    const BootRegisters io{&model, Model::read_register, Model::write_register, Model::bar_bytes};
    CopyChannel copy;
    assert(copy.open(io, session, kPageBytes).status == G2D_OK);

    model.fill_notification_queue();
    const auto probe = verify_copy(copy);
    if (probe.result.status != G2D_OK)
        fprintf(stderr, "Expected copy self-test after notifications, got %s/%d\n",
                probe.result.stage, int(probe.result.status));
    assert(probe.result.status == G2D_OK && probe.submissions == 2 && probe.verified_words == 1024);
    assert(model.writes == 2 && model.sequence_writes == kGspQueueEntries && session.can_submit());

    model.fill_notification_queue(2 * kGspQueueEntries);
    // Model a scheduler wake after the deadline, while GSP still has queued notifications.
    model.delay_next_sleep = 3000000000ULL;
    const auto timeout = verify_copy(copy);
    assert(timeout.result.status == G2D_TIMED_OUT && !strcmp(timeout.result.stage, "copy-gsp-queue"));
    assert(!timeout.submissions && model.writes == 2 && !copy.pending() && session.can_submit());
    model.refill_sequences = 0;
    assert(gsp_drain_events(session, io, "test-drain").status == G2D_OK);

    // Each drain fits the sequencer budget. The final one clears the ring
    // after the shared transfer deadline and must leave USERD untouched.
    model.fill_notification_queue(kGspQueueEntries + 9);
    model.sequence_write_ns = 15000000ULL;
    const auto late_drain = verify_copy(copy);
    assert(late_drain.result.status == G2D_TIMED_OUT && !strcmp(late_drain.result.stage, "copy-gsp-queue"));
    assert(!late_drain.submissions && model.writes == 2 && !copy.pending() && session.can_submit());
    assert(gsp_drain_events(session, io, "test-drain").status == G2D_OK);
    assert(copy.close().status == G2D_OK && model.rm_freed && model.dma.empty());
}

void copy_delayed_status()
{
    Model model(Case::Success);
    active = &model;
    GspSession session{};
    model.initialize(session);
    const BootRegisters io{&model, Model::read_register, Model::write_register, Model::bar_bytes};
    model.sequence({0, Model::sequence_register, 0xbeef});
    assert(gsp_drain_events(session, io, "before-repeat").status == G2D_OK && model.sequence_writes == 1);

    model.repeat_last_status();
    model.expose_status_at = model.now + Model::status_delay;
    CopyChannel copy;
    const auto opened = copy.open(io, session, kPageBytes);
    if (opened.status != G2D_OK)
        fprintf(stderr, "Expected copy engine admission after delayed reply, got %s/%d\n",
                opened.stage, int(opened.status));
    assert(opened.status == G2D_OK && model.sequence_writes == 1 && session.can_submit());

    model.delayed_notification();
    const auto probe = verify_copy(copy);
    assert(probe.result.status == G2D_OK && probe.submissions == 2 && probe.verified_words == 1024);
    assert(model.writes == 2 && model.sequence_writes == 2 && session.can_submit());

    // A lone old record may be a partially replaced slot. A deadline
    // cannot make it safe to advance the cursor or to ring the doorbell.
    const uint32_t cursor = read<uint32_t>(model.commands.data(), 32);
    model.repeat_last_status();
    model.delay_next_sleep = 3000000000ULL;
    const auto timeout = verify_copy(copy);
    assert(timeout.result.status == G2D_TIMED_OUT && !strcmp(timeout.result.stage, "copy-gsp-queue"));
    assert(model.writes == 2 && model.sequence_writes == 2 && !copy.pending() && session.can_submit());
    assert(read<uint32_t>(model.commands.data(), 32) == cursor);
    assert(copy.close().status == G2D_OK && model.rm_freed && model.dma.empty());
}

void rm_command_backpressure()
{
    constexpr uint64_t timeout = 10000000000ULL;
    {
        Model model(Case::Success);
        active = &model;
        GspSession session{};
        model.initialize(session);
        const BootRegisters io{&model, Model::read_register, Model::write_register, Model::bar_bytes};
        model.hold_command_ring();
        model.release_commands_on_sequence = true;
        model.sequence({0, Model::sequence_register, 0x11223344});

        CopyChannel copy;
        const auto result = copy.open(io, session, kPageBytes);
        assert(result.status == G2D_OK && session.can_submit());
        assert(model.sequence_writes == 1 && model.sequence_value == 0x11223344);
        assert(verify_copy(copy).result.status == G2D_OK && model.writes == 2);

        const uint32_t published = model.request_index;
        model.hold_command_ring();
        model.delay_next_sleep = timeout;
        const auto busy = copy.close();
        assert(busy.status == G2D_BUSY && !busy.rpc_acknowledged && busy.published && session.can_submit());
        assert(!strcmp(busy.stage, "gsp-command-queue-full"));
        assert(model.request_index == published && !model.rm_freed && model.dma.size() == 4);

        model.reply(0x1004, {});
        model.expose_command_read_at = model.now + Model::status_delay;
        const auto closed = copy.close();
        assert(closed.status == G2D_OK && model.request_index == published + 1);
        assert(session.fault_event == 0x1004 && !session.transport_failed);
        assert(model.freed.size() == 1 && model.rm_freed && model.dma.empty());
    }
    {
        Model model(Case::Success);
        active = &model;
        GspSession session{};
        model.initialize(session);
        const BootRegisters io{&model, Model::read_register, Model::write_register, Model::bar_bytes};
        model.hold_command_ring();
        model.reply(0x1004, {});

        CopyChannel copy;
        const auto result = copy.open(io, session, kPageBytes);
        assert(result.status == G2D_DEVICE_LOST && !strcmp(result.stage, "gsp-fault"));
        assert(session.fault_event == 0x1004 && !session.transport_failed);
        assert(!model.request_index && !model.writes && model.dma.empty());
    }
    {
        Model model(Case::Success);
        active = &model;
        GspSession session{};
        model.initialize(session);
        const BootRegisters io{&model, Model::read_register, Model::write_register, Model::bar_bytes};
        model.hold_command_ring();
        model.delay_next_sleep = timeout - Model::status_delay;
        model.expose_command_read_at = model.delay_next_sleep;
        model.expose_status_at = timeout + Model::status_delay;

        CopyChannel copy;
        const auto result = copy.open(io, session, kPageBytes);
        assert(result.status == G2D_TIMED_OUT && session.transport_failed);
        assert(model.now == timeout && model.request_index == 1 && !model.writes && model.dma.empty());
    }
}

void reject_fault_before_submission(bool graphics, GspArchitecture architecture, IdleFault fault = IdleFault::Channel)
{
    Model model(graphics ? Case::GrDesktop : Case::Success, architecture);
    active = &model;
    GspSession session{};
    model.initialize(session);
    const BootRegisters io{&model, Model::read_register, Model::write_register, Model::bar_bytes};
    CopyChannel copy;
    GrChannel compute;
    GrContextLayout layout{};
    if (graphics)
    {
        constexpr uint32_t resident = G2D_DEVICE_CACHE_BYTES + G2D_DEVICE_CACHE_SURFACES * kPageBytes;
        assert(query_gr_context(io, session, resident, layout).status == G2D_OK);
    }
    assert(copy.open(io, session, graphics ? layout.arena_bytes : kPageBytes,
                     graphics ? kGrArenaAlignment : kPageBytes).status == G2D_OK);
    assert(verify_copy(copy).verified_words == 1024);
    if (graphics)
    {
        assert(prepare_gr_video(copy, layout, architecture).status == G2D_OK);
        assert(compute.open(io, session, layout, copy.video_pages()).status == G2D_OK);
    }

    const auto fill = [&](uint32_t color) {
        if (graphics)
        {
            const PixelDispatch job{0, kGrVideoVa, 0, 64, 16, 1, G2D_OP_FILL, 0, 0, 0, color, 0};
            return compute.submit(&job, 1);
        }
        auto batch = copy.begin_batch();
        assert(batch.fill({kCopyVideoVa, kPageBytes, 64}, 16, 1, color) == G2D_OK);
        return copy.submit(batch);
    };
    constexpr uint32_t first = 0x554311af;
    model.xid(92);
    model.sequence({0, Model::sequence_register, 0x12345678});
    assert(fill(first).status == G2D_PENDING);
    assert(model.sequence_writes == 1 && model.sequence_value == 0x12345678);
    model.xid(154);
    model.sequence({1, Model::sequence_register, 0xff, 0xcd});
    assert((graphics ? compute.wait() : copy.wait()).status == G2D_OK);
    assert(model.sequence_writes == 2 && model.sequence_value == 0x123456cd);
    const auto *pixels = model.virtual_address(graphics ? kGrVideoVa : kCopyVideoVa, 4);
    assert(read<uint32_t>(pixels, 0) == first);
    const auto *userd = model.physical(graphics ? model.gr_userd : model.userd, 0x200);
    const uint32_t put = read<uint32_t>(userd, kUserdPutOffset);
    const uint32_t submissions = model.submissions();

    constexpr uint32_t replacement = 0xe3041ab4;
    const bool timeout = fault == IdleFault::DeferredTimeout;
    const bool replay = fault == IdleFault::DeferredReplay;
    const bool deferred = timeout || fault == IdleFault::DeferredChannel || replay;
    if (deferred)
    {
        assert(graphics);
        if (replay)
            model.repeat_last_status();
        else
            model.fill_notification_queue();
        assert(fill(replacement).status == G2D_PENDING);
        assert(fill(replacement).status == G2D_BUSY);
        assert(model.submissions() == submissions && read<uint32_t>(userd, kUserdPutOffset) == put);
    }

    uint32_t event = 0;
    if (timeout)
        model.now += G2D_DEVICE_TIMEOUT_NS;
    else
    {
        if (replay) model.expose_status_at = model.now + Model::status_delay;
        model.reply(76, {}, 0xbeef, 42); // A stale RPC reply is unrelated to the channel fault.
        model.reply(0x1003, {});
        const bool channel = fault == IdleFault::Channel || fault == IdleFault::DeferredChannel || replay;
        event = channel ? 0x1004 : 0x1006;
        if (channel)
            model.reply(event, {});
        else if (fault == IdleFault::Xid)
            model.xid(79);
        else
            model.xid(154, true);
    }
    if (replay)
    {
        assert(compute.poll().status == G2D_PENDING && model.sequence_writes == 2);
        assert(model.submissions() == submissions && read<uint32_t>(userd, kUserdPutOffset) == put);
        gpu_sleep_ns(Model::status_delay);
    }
    const auto failure = deferred ? compute.poll() : fill(replacement);
    assert(failure.status == (timeout ? G2D_TIMED_OUT : G2D_DEVICE_LOST));
    assert(!strcmp(failure.stage, timeout ? "gr-gsp-queue" : "gsp-fault") && failure.published);
    assert(timeout || failure.detail == event);
    assert(model.submissions() == submissions && read<uint32_t>(userd, kUserdPutOffset) == put);
    assert(read<uint32_t>(pixels, 0) == first && session.fault_event == event && !session.transport_failed);
    assert((graphics ? compute.poll() : copy.poll()).detail == failure.detail);
    if (graphics)
    {
        assert(compute.close().status == G2D_OK && model.dma.size() == 4);
        assert((model.freed == std::vector<uint32_t>{0xc1230000, 0xc1e00004}));
    }
    assert(copy.close().status == G2D_OK && model.rm_freed && model.dma.empty());
    assert(model.freed.back() == 0xc1220000 && model.submissions() == submissions);
}

void reject_invalid_runtime_sequences()
{
    for (const bool long_delay : {false, true})
    {
        Model model(Case::Success);
        active = &model;
        GspSession session{};
        model.initialize(session);
        const BootRegisters io{&model, Model::read_register, Model::write_register, Model::bar_bytes};
        if (long_delay)
            model.sequence({0, Model::sequence_register, 1, 3, uint32_t(G2D_DEVICE_TIMEOUT_NS / 1000 + 1)});
        else
            model.sequence({0, Model::sequence_register, 1, 0, Model::bar_bytes, 2});
        const auto result = gsp_drain_events(session, io, "runtime-sequence");
        assert(!strcmp(result.stage, long_delay ? "gsp-sequence-delay" : "gsp-sequence-register"));
        assert(result.status == (long_delay ? G2D_TIMED_OUT : G2D_INVALID));
        assert(!model.sequence_writes && !model.submissions() && !session.can_submit() && session.transport_failed);
    }
}

void bounds()
{
    constexpr CopyPixels a{kCopySystemVa, 4096, 256}, b{kCopyVideoVa, 4096, 256};
    uint32_t words[256];
    CopyBatch buffer(words, 256);
    assert(!buffer.length() && buffer.finish(kCopySystemVa + 8192, 1) == G2D_INVALID);
    assert(buffer.blit(a, a, 32, 4) == G2D_UNSUPPORTED);
    assert(buffer.blit(a, b, 65, 1) == G2D_INVALID);
    assert(buffer.blit(a, b, 32, 17) == G2D_INVALID);
    assert(buffer.blit(a, b, 32, 0) == G2D_INVALID);
    assert(buffer.blit({(1ULL << 40) - 256, 4096, 256}, b, 32, 2) == G2D_INVALID);
    uint32_t count = 0;
    while (buffer.blit(a, b, 32, 4) == G2D_OK)
        ++count;
    assert(count == 22);
    assert(buffer.finish(kCopyVideoVa, 1) == G2D_INVALID);
    assert(buffer.finish(kCopySystemVa + 8192, 1) == G2D_OK);
    assert(buffer.length() == 250 && buffer.blit(a, b, 32, 4) == G2D_INVALID);
    assert(buffer.fill(b, 64, 16, 0) == G2D_INVALID);
    CopyBatch filled(words, 19);
    assert(filled.fill(b, 0, 16, 0) == G2D_INVALID);
    assert(filled.fill(b, 64, 17, 0) == G2D_INVALID);
    assert(filled.fill({kCopyVideoVa, 65536, 256}, 32, 36, 0) == G2D_BUSY);
    assert(filled.finish(kCopySystemVa + 8192, 1) == G2D_INVALID);
    assert(filled.fill(b, 64, 16, 0) == G2D_OK);
    assert(filled.finish(kCopySystemVa + 8192, 1) == G2D_OK);
    assert(filled.length() == 19);
    uint64_t entry = 0;
    assert(!encode_copy_fifo_entry(kCopyVideoVa - 4, 2, entry));
    assert(!encode_copy_fifo_entry(kCopySystemVa + 1, 2, entry));
    assert(encode_copy_fifo_entry(kCopySystemVa + 256, 250, entry));
    assert(entry == (kCopySystemVa + 256) + (250ULL << 42));
    std::array<uint64_t, 7 * 512> tables{};
    constexpr uint32_t small = 6 * 4096;
    assert(!build_copy_page_tables(tables.data(), 0x100000, small, {0x102000, 4096}, {0, 4096}));
    assert(!build_copy_page_tables(tables.data(), 0x100000, small, {1ULL << 32, 4096}, {0, 4096}));
    assert(!build_copy_page_tables(tables.data(), 0x100000, small, {0x200000, 4096}, {0, 0x101000}));
    assert(build_copy_page_tables(tables.data(), 0x100000, small, {0x200000, 4096}, {0, 4096}));
    assert(tables[5 * 512] == 0x20060d && tables[5 * 512 + 256] == 0x601);
    assert(copy_page_table_bytes(0x101000) == sizeof(tables));
    assert(build_copy_page_tables(tables.data(), 0x100000, sizeof(tables), {0x200000, 4096}, {0, 0x101000}));
    assert(!tables[4 * 512] && tables[4 * 512 + 1] == 0x105014);
    assert(!tables[4 * 512 + 2] && tables[4 * 512 + 3] == 0x106014);
    assert(tables[6 * 512] == 0x100601 && !tables[6 * 512 + 1]);

    std::array<uint64_t, 8 * 512> scanout{};
    assert(copy_page_table_bytes(4096, 0x201000) == sizeof(scanout));
    assert(!build_copy_page_tables(scanout.data(), 0x100000, sizeof(scanout), {0x200000, 4096},
                                   {0x800000, 4096}, kGrSystemVa, {0x10000, 0x201000}));
    assert(!build_copy_page_tables(scanout.data(), 0x100000, sizeof(scanout), {0x200000, 4096},
                                   {0x800000, 4096}, kCopySystemVa, {0x800000, 0x201000}));
    assert(build_copy_page_tables(scanout.data(), 0x100000, sizeof(scanout), {0x200000, 4096},
                                  {0x800000, 4096}, kCopySystemVa, {0x10000, 0x201000}));
    assert(scanout[4 * 512 + 257] == 0 && scanout[4 * 512 + 259] == 0x106014 &&
           scanout[4 * 512 + 261] == 0x107014 && scanout[4 * 512 + 263] == 0);
    assert(scanout[6 * 512] == 0x10601 && scanout[7 * 512] == 0x210601 && scanout[7 * 512 + 1] == 0);

    constexpr CopyPages command{0x200000, 4096}, vram{0x800000, 4096};
    constexpr CopyPages console{0x10000, 0x201000}, transfer{0x800000, 0x201000};
    constexpr auto format = CopyPageFormat::Ver3;
    std::array<uint64_t, 10 * 512> direct{};
    assert(copy_page_table_bytes(vram.bytes, console.bytes, format, transfer.bytes) == sizeof(direct));
    assert(!copy_page_table_bytes(vram.bytes, 0, format, kMaxCopyTransferBytes + 4096));
    constexpr CopyPages overlaps_commands{command.physical, transfer.bytes};
    constexpr CopyPages overlaps_tables{0x100000, transfer.bytes};
    constexpr CopyPages outside_dma32{(1ULL << 32) - 4096, transfer.bytes};
    assert(!build_copy_page_tables(direct.data(), 0x100000, sizeof(direct), command, vram,
                                   kCopySystemVa, console, format, &overlaps_commands, 1));
    assert(!build_copy_page_tables(direct.data(), 0x100000, sizeof(direct), command, vram,
                                   kCopySystemVa, console, format, &overlaps_tables, 1));
    assert(!build_copy_page_tables(direct.data(), 0x100000, sizeof(direct), command, vram,
                                   kCopySystemVa, console, format, &outside_dma32, 1));
    assert(build_copy_page_tables(direct.data(), 0x100000, sizeof(direct), command, vram,
                                  kGrSystemVa, {}, format, &transfer, 1));
    // Physical VRAM offsets and host physical addresses are separate spaces.
    assert(build_copy_page_tables(direct.data(), 0x100000, sizeof(direct), command, vram,
                                  kCopySystemVa, console, format, &transfer, 1));
    assert(direct[4 * 512 + 259] == 0x106014 && direct[4 * 512 + 261] == 0x107014);
    assert(direct[4 * 512 + 321] == 0 && direct[4 * 512 + 323] == 0x108014 &&
           direct[4 * 512 + 325] == 0x109014 && direct[4 * 512 + 327] == 0);
    assert(direct[6 * 512] == 0x10601 && direct[7 * 512] == 0x210601 && direct[7 * 512 + 1] == 0);
    assert(direct[8 * 512] == 0x80060d && direct[9 * 512] == 0xa0060d && direct[9 * 512 + 1] == 0);

    constexpr CopyPages split[]{{0x800000, 0x1ff000}, {0xb00000, 0x2000}};
    constexpr CopyPages duplicate[]{split[0], {0x9fe000, 0x2000}};
    constexpr CopyPages too_large[]{{0x800000, kMaxCopyTransferBytes}, {0x4000000, kPageBytes}};
    const auto map_transfer = [&](const CopyPages *pages, uint32_t count) {
        return build_copy_page_tables(direct.data(), 0x100000, sizeof(direct), command, vram,
                                      kCopySystemVa, console, format, pages, count);
    };
    assert(map_transfer(split, 2));
    assert(direct[8 * 512 + 510] == 0x9fe60d && direct[8 * 512 + 511] == 0xb0060d &&
           direct[9 * 512] == 0xb0160d && direct[9 * 512 + 1] == 0);
    const auto mapped = direct;
    assert(!map_transfer(duplicate, 2) && !map_transfer(too_large, 2) && !map_transfer(nullptr, 1));
    assert(direct == mapped);
}

void ada_mapping_bounds()
{
    constexpr auto ver2 = CopyPageFormat::Ver2;
    constexpr uint64_t video_limit = 1ULL << 37;
    constexpr CopyPages system{0x200000, 4096};
    std::array<uint64_t, 5 * 512> tables{};
    assert(copy_page_table_bytes(4096, 0, ver2) == sizeof(tables));
    assert(!build_copy_page_tables(tables.data(), 0x100000, sizeof(tables), system, {video_limit, 4096},
                                   kCopySystemVa, {}, ver2));
    assert(!build_copy_page_tables(tables.data(), 0x100000, sizeof(tables), system, {video_limit - 4096, 8192},
                                   kCopySystemVa, {}, ver2));
    assert(build_copy_page_tables(tables.data(), 0x100000, sizeof(tables), system, {video_limit - 4096, 4096},
                                  kCopySystemVa, {}, ver2));
    assert(tables[0] == 0x1010c && tables[1] == 0);
    assert(tables[2 * 512 + 128] == 0x1030c);
    assert(tables[3 * 512] == 0 && tables[3 * 512 + 1] == 0x1040c);
    assert(tables[4 * 512] == 0x060000000002008dULL && tables[4 * 512 + 255] == 0);
    assert(tables[4 * 512 + 256] == 0x06000001ffffff81ULL && tables[4 * 512 + 257] == 0);
}

void pixel_conformance()
{
    constexpr uint32_t side = 256, count = side * side;
    std::vector<uint32_t> source(count), background(count), reference(count);
    const auto packed = [](uint32_t r, uint32_t g, uint32_t b, uint32_t a, uint32_t format) {
        return (a << 24) | (g << 8) | (format == G2D_RGBA8888 ? (b << 16) | r : (r << 16) | b);
    };
    for (uint32_t format : {G2D_RGBA8888, G2D_BGRA8888})
    {
        uint32_t pixels[6]{};
        G2DSurfaceView view{};
        assert(g2d_view_init_packed(&view, pixels, 3, 2, format, G2D_ACCESS_WRITE) == G2D_OK);
        const G2DColor color{0x12, 0x34, 0x56, 0x78};
        const G2DOperation cpu{G2D_OP_FILL, 0, &view, nullptr, {1, 0, 2, 1}, 0, 0, color, 0};
        const PixelDispatch args{0, 0, 0, 12, 2, 1, G2D_OP_FILL, 0, 0, 0,
                                 packed(color.r, color.g, color.b, color.a, format), 0};
        assert(g2d_execute(&cpu) == G2D_OK);
        const uint32_t fill = device_pixel(0, 0, args);
        assert(fill == pixels[1] && fill == pixels[2] && !pixels[0] && !pixels[3] && !pixels[4] && !pixels[5]);
    }
    for (uint32_t from : {G2D_RGBA8888, G2D_BGRA8888})
    {
        for (uint32_t to : {G2D_RGBA8888, G2D_BGRA8888})
        {
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t s = i & 255, d = i >> 8;
                source[i] = packed((s * 3 + d * 29) & 255, (s * 13 + d * 7) & 255,
                                   (s + d * 23) & 255, s, from);
                background[i] = packed((s * 27 + d) & 255, (s * 11 + d * 31) & 255,
                                       (s * 5 + d * 19) & 255, d, to);
            }
            G2DSurfaceView src{}, dst{};
            assert(g2d_view_init_packed(&src, source.data(), side, side, from, G2D_ACCESS_READ) == G2D_OK);
            for (uint32_t operation : {G2D_OP_COMPOSITE, G2D_OP_BLIT})
            {
                const uint32_t modes = operation == G2D_OP_COMPOSITE ? 6 : 4;
                for (uint32_t mode = 0; mode < modes; ++mode)
                {
                    reference = background;
                    assert(g2d_view_init_packed(&dst, reference.data(), side, side, to, G2D_ACCESS_WRITE |
                                                G2D_ACCESS_READ) == G2D_OK);
                    const G2DOperation cpu{operation, mode, &dst, &src, {0, 0, side, side}, 0, 0, {}, 127};
                    const PixelDispatch args{0, 0, side * 4, side * 4, side, side, operation, mode, 127, from != to,
                                             0, 0};
                    assert(g2d_execute(&cpu) == G2D_OK);
                    for (uint32_t i = 0; i < count; ++i)
                        assert(device_pixel(source[i], background[i], args) == reference[i]);
                }
            }
        }
    }
}

void compute_packets()
{
    std::vector<PixelSlot> slots(G2D_MAX_COMMANDS);
    Bytes image(kPixelProgramBytes, 0x7a);
    initialize_pixel_program(image.data());
    assert(read<uint32_t>(image.data(), 0) != 0 && read<uint32_t>(image.data(), kPixelBank2Offset) != 0);
    assert(std::all_of(image.begin() + 16384, image.begin() + kPixelBank2Offset, [](uint8_t b) { return !b; }));
    assert(std::all_of(image.end() - 2048, image.end(), [](uint8_t b) { return !b; }));

    constexpr uint64_t descriptors = 0x5000001000ULL, program = 0x5001200000ULL, fence = 0x50000f0000ULL;
    constexpr uint64_t src = 0x5000100000ULL, tmp = 0x5000500000ULL, target = 0x5000900000ULL;
    PixelDispatch commands[G2D_MAX_COMMANDS]{};
    for (uint32_t i = 0; i < G2D_MAX_COMMANDS; ++i)
        commands[i] = {i ? tmp : src, i ? target : tmp, 128, 132, 19, 13,
                       G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_SHEET_MASK, 0, i % 2, 0, 0};
    commands[0] = {0, tmp, 0, 128, 19, 13, G2D_OP_FILL, 0, 0, 0, 0x80112233, 0};
    commands[1] = {src, tmp, 128, 128, 19, 13, G2D_OP_BLIT, G2D_COPY_ALPHA_TEST, 127, 0, 0, 0};

    uint32_t push[kComputePushWords]{};
    {
        commands[4].target = commands[4].source;
        slots[0].qmd[0] = 0xa5a5a5a5U;
        assert(encode_pixel_batch(slots.data(), descriptors, program, commands, G2D_MAX_COMMANDS, {fence, 42}, push) ==
               G2D_UNSUPPORTED);
        assert(!push[0] && slots[0].qmd[0] == 0xa5a5a5a5U);
        commands[4].target = target;
    }
    PixelDispatch alias{src, src + 4, 128, 128, 19, 13, G2D_OP_BLIT, G2D_COPY_RGBA, 0, 0, 0, 0};
    assert(encode_pixel_batch(slots.data(), descriptors, program, &alias, 1, {fence, 42}, push) == G2D_UNSUPPORTED);
    alias.copy_shift = pack_copy_shift(2, 0);
    assert(encode_pixel_batch(slots.data(), descriptors, program, &alias, 1, {fence, 42}, push) == G2D_UNSUPPORTED);
    alias.copy_shift = pack_copy_shift(1, 0);
    assert(encode_pixel_batch(slots.data(), descriptors, program, &alias, 1, {fence, 42}, push) == G2D_OK);
    assert(encode_pixel_batch(slots.data(), descriptors + 64, program, commands, 1, {fence, 42}, push) == G2D_INVALID);
    assert(encode_pixel_batch(slots.data(), descriptors, descriptors, commands, 1, {fence, 42}, push) == G2D_INVALID);
    assert(encode_pixel_batch(slots.data(), descriptors, program, commands, 1, {program, 42}, push) == G2D_INVALID);
    assert(encode_pixel_batch(slots.data(), descriptors, program, commands, 1, {descriptors, 42}, push) == G2D_INVALID);
    const uint64_t clear_target = commands[0].target;
    commands[0].target = program;
    assert(encode_pixel_batch(slots.data(), descriptors, program, commands, 1, {fence, 42}, push) == G2D_UNSUPPORTED);
    commands[0].target = clear_target;
    assert(encode_pixel_batch(slots.data(), descriptors, program, commands, G2D_MAX_COMMANDS, {fence, 42}, push) ==
           G2D_OK);
    assert(push[0] == 0x20012000 && push[1] == 0xcec0 && push[8] == 0x200120ad &&
           push[9] == (descriptors >> 8) && push[10] == 0x200120b0 && push[11] == 9);

    uint64_t qmd_address = uint64_t(push[9]) << 8;
    for (uint32_t i = 0; i < G2D_MAX_COMMANDS; ++i)
    {
        assert(qmd_address == descriptors + i * sizeof(PixelSlot));
        const auto &slot = slots[i];
        const auto *qmd = slot.qmd;
        assert(!(qmd[9] & 4) && (qmd[14] >> 20 & 15) == 5 && (qmd[14] & 255) == 0xa4);
        assert(qmd[34] == (16 | 8 << 16) && (qmd[35] & 255) == 1 && qmd[39] == 2 && qmd[40] == 2 && qmd[41] == 1);
        assert(qmd[19] & (1U << 16));
        assert(((uint64_t(qmd[33] & 0x1fffff) << 32 | qmd[32]) << 4) == program);
        assert((uint64_t(qmd[59]) << 8) == program);
        const uint64_t cb0 = ((uint64_t(qmd[43] & 0x7ffff) << 32) | qmd[42]) << 6;
        const uint64_t cb2 = ((uint64_t(qmd[47] & 0x7ffff) << 32) | qmd[46]) << 6;
        assert(cb0 == qmd_address + 512 && cb2 == program + kPixelBank2Offset && qmd[58] == 0x909);
        assert((qmd[43] >> 19) * 16 >= kPixelBank0Bytes && (qmd[47] >> 19) * 16 >= sizeof(kPixelBank2));
        const uint64_t args = read<uint64_t>(reinterpret_cast<const uint8_t *>(slot.bank0), 0x380);
        assert(args == qmd_address + 1536 && !memcmp(&slot.arguments, &commands[i], sizeof(PixelDispatch)));

        const bool final = i == G2D_MAX_COMMANDS - 1;
        assert((qmd[9] & 15) == (final ? 11U : 0));
        assert((qmd[10] >> 16 & 31) == (final ? 0 : 0x13));
        if (final) assert((uint64_t(qmd[16]) << 32 | qmd[15]) == fence && qmd[17] == 42);
        qmd_address = uint64_t(qmd[12]) << 8;
        assert(!final || !qmd_address);
    }
}

G2DFence *device_frame(const G2DCommand *commands, uint32_t count)
{
    G2DFence *fence = nullptr;
    assert(g2d_submit_device_frame(commands, count, nullptr, 0, &fence) == G2D_OK && fence);
    return fence;
}

void drain(G2DFence *fence, G2DStatus expected, uint32_t device_commands, uint32_t cpu_commands = 0)
{
    for (unsigned i = 0; i < 20 && g2d_fence_poll(fence) == G2D_PENDING; ++i)
        g2d_service();
    const auto result = g2d_fence_poll(fence);
    if (result != expected)
        fprintf(stderr, "NVIDIA fence expected %d, got %d\n", int(expected), int(result));
    assert(result == expected);
    G2DFenceInfo info{};
    assert(g2d_fence_info(fence, &info) == G2D_OK &&
           info.device_commands == device_commands && info.cpu_commands == cpu_commands);
    g2d_fence_release(fence);
}

G2DStatus read_on_worker(G2DSurface *surface)
{
    std::atomic<bool> done{false};
    G2DStatus status = G2D_PENDING;
    std::thread caller([&] {
        worker_context = false;
        status = g2d_readback_image(surface);
        done.store(true, std::memory_order_release);
    });
    while (!done.load(std::memory_order_acquire))
    {
        g2d_service();
        std::this_thread::yield();
    }
    caller.join();
    return status;
}

void desktop(uint32_t format, bool graphics = false, GspArchitecture architecture = GspArchitecture::Blackwell,
             bool missing_contexts = false)
{
    Model m(graphics ? Case::GrDesktop : Case::Desktop, architecture);
    active = &m;
    m.missing_optional_gr_contexts = missing_contexts;
    GspSession session{};
    m.initialize(session);
    NvidiaCopyBackend backend;
    BootResult gr{};
    const auto probe = backend.initialize({&m, Model::read_register, Model::write_register}, session,
                                          graphics ? &gr : nullptr);
    assert(probe.result.status == G2D_OK && probe.result.published && probe.verified_words == 1024);
    if (graphics)
    {
        if (gr.status != G2D_OK) fprintf(stderr, "GR admission failed at %s/%d detail=%u\n", gr.stage, gr.status, gr.detail);
        assert(gr.status == G2D_OK && !strcmp(gr.stage, "gr-readback") && gr.detail == 2048);
        assert((m.fifo_bases == std::vector<uint32_t>{0, 32, 0, 32}));
        assert(m.gr_writes == 2 && m.gr_submitted == 2 && m.gr_jobs == 11);
    }
    const uint64_t capabilities = G2D_CAP_FILL | G2D_CAP_BLIT |
                                  (graphics ? G2D_CAP_COMPOSITE | G2D_CAP_PEEK_MASK : 0);
    assert(backend.install() == G2D_OK && g2d_driver_capabilities() == capabilities);
    G2DDeviceStats before{};
    assert(g2d_device_stats(&before) == G2D_OK && !before.resident_surfaces);

    constexpr uint32_t width = 1024, height = 544;
    constexpr G2DRect full{0, 0, width, height};
    const G2DSurfaceDesc packed{width, height, width * 4, format, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc padded{width, height, width * 4 + 12, format, G2D_ALPHA_STRAIGHT};
    G2DSurface *source = nullptr, *target = nullptr;
    assert(g2d_surface_create(&padded, &source) == G2D_OK);
    assert(g2d_surface_create_device_target(&packed, &target) == G2D_OK);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(source, G2D_ACCESS_WRITE, &map) == G2D_OK);
    memset(map.view.pixels, 0xa5, map.view.bytes);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
            write(static_cast<uint8_t *>(map.view.pixels), y * padded.stride_bytes + x * 4,
                  0xa8003012U ^ ((y * width + x) * 0x10293U));
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);

    std::vector<uint32_t> pixels(width * height);
    G2DSurfaceView reference{};
    assert(g2d_surface_wrap(&reference, &packed, pixels.data(), pixels.size() * 4, G2D_ACCESS_READ_WRITE) == G2D_OK);
    const auto record_fill = [&](G2DRect rect, G2DColor color) {
        return G2DCommand{sizeof(G2DCommand), G2D_OP_FILL, 0, target, nullptr, rect, 0, 0, color, 0};
    };
    const auto record_copy = [&](G2DRect rect, int32_t x, int32_t y, uint32_t mode = G2D_COPY_RGBA) {
        return G2DCommand{sizeof(G2DCommand), G2D_OP_BLIT, mode, target, source, rect, x, y, {}, 0};
    };
    const auto record_blend = [&](G2DRect rect, int32_t x, int32_t y) {
        return G2DCommand{sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, target, source, rect, x, y, {}, 0};
    };
    const auto apply_reference = [&](const G2DCommand *commands, uint32_t count) {
        assert(g2d_cpu_begin(source, G2D_ACCESS_READ, &map) == G2D_OK);
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto &cmd = commands[i];
            const G2DOperation op{cmd.type, cmd.mode, &reference, cmd.src ? &map.view : nullptr,
                                  cmd.rect, cmd.dst_x, cmd.dst_y, cmd.color, cmd.alpha_threshold};
            assert(g2d_execute(&op) == G2D_OK);
        }
        assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    };

    const G2DCommand seed[]{record_fill(full, {21, 116, 79, 133}),
                            record_copy({-4, 125, 703, 340}, 175, -9),
                            graphics ? record_blend({149, 20, 340, 290}, 211, 230)
                                     : record_fill({295, 13, 17, 525}, {198, 38, 90, 187})};
    apply_reference(seed, 3);
    const uint32_t before_seed = m.submissions();
    drain(device_frame(seed, 3), G2D_OK, 3);
    assert(m.submissions() - before_seed == 4); // Three staging chunks and one native frame.
    if (graphics) assert(m.gr_jobs == 3);
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) != G2D_OK);

    const G2DRect regions[]{{15, 35, 9, 4}, {750, 440, 11, 5}};
    assert(g2d_cpu_begin(source, G2D_ACCESS_WRITE, &map) == G2D_OK);
    for (const auto &rect : regions)
        assert(g2d_fill_rect(&map.view, &rect, {34, 67, 155, 199}) == G2D_OK);
    assert(g2d_cpu_end_regions(&map, regions, 2) == G2D_OK);
    G2DCommand patch[G2D_MAX_COMMANDS]{record_copy(regions[0], 22, 83), record_copy(regions[1], 803, 327)};
    for (uint32_t i = 2; i < G2D_MAX_COMMANDS; ++i)
        patch[i] = record_fill({int32_t(i * 3), 16, 2, 405}, {uint8_t(i), 73, 186, 162});
    if (graphics) patch[2] = record_blend({750, 440, 37, 44}, 638, 123);
    apply_reference(patch, G2D_MAX_COMMANDS);
    const uint32_t before_patch = m.submissions();
    drain(device_frame(patch, G2D_MAX_COMMANDS), G2D_OK, G2D_MAX_COMMANDS);
    assert(m.submissions() - before_patch == 2); // Both dirty regions share one upload fence.
    if (graphics) assert(m.gr_jobs == G2D_MAX_COMMANDS);
    G2DDeviceStats resident{};
    assert(g2d_device_stats(&resident) == G2D_OK && resident.native_batches == before.native_batches + 2);
    assert(resident.native_commands == before.native_commands + 3 + G2D_MAX_COMMANDS);
    assert(resident.downloads == before.downloads && resident.uploads == before.uploads + 2);
    assert(resident.upload_bytes == before.upload_bytes + width * height * 4 + (9 * 4 + 11 * 5) * 4);
    assert(resident.cache_hits >= before.cache_hits + 2 && resident.resident_surfaces == 2);

    const uint32_t before_reject = m.submissions();
    G2DCommand reject[]{record_fill(full, {0, 0, 0, 0}), record_copy(full, 0, 0, G2D_COPY_ALPHA_TEST)};
    G2DSurface *wide = nullptr;
    if (graphics)
    {
        // G2D accepts this descriptor, but NVIDIA GR cannot address this width.
        constexpr uint32_t wide_width = 8193;
        const G2DSurfaceDesc wide_desc{wide_width, 1, wide_width * 4, format, G2D_ALPHA_STRAIGHT};
        assert(g2d_surface_create(&wide_desc, &wide) == G2D_OK);
        reject[1] = record_fill({0, 0, 1, 1}, {0, 0, 0, 0});
        reject[1].dst = wide;
    }
    drain(device_frame(reject, 2), G2D_UNSUPPORTED, 0);
    if (wide) g2d_surface_release(wide);
    assert(m.submissions() == before_reject); // The supported prefix was never submitted.

    for (int32_t i = 0; i < 33; ++i)
    {
        const G2DCommand tiny = record_fill({i, 0, 1, 3}, {10, 20, uint8_t(i), 40});
        apply_reference(&tiny, 1);
        drain(device_frame(&tiny, 1), G2D_OK, 1);
    }
    assert(m.submissions() == before_reject + 33);

    assert(read_on_worker(target) == G2D_OK); // Expose the completed resident pixels to the CPU once.
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_OK);
    assert(map.view.bytes == pixels.size() * 4 && !memcmp(map.view.pixels, pixels.data(), map.view.bytes));
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);

    // GOP desktop frames keep CPU checkpoints, including padded rows. The
    // same driver must handle this ordinary queue and its individual calls.
    G2DSurface *canvas = nullptr;
    assert(g2d_surface_create(&padded, &canvas) == G2D_OK);
    std::vector<uint8_t> canvas_pixels(height * padded.stride_bytes, 0x6f);
    assert(g2d_cpu_begin(canvas, G2D_ACCESS_WRITE, &map) == G2D_OK);
    memcpy(map.view.pixels, canvas_pixels.data(), canvas_pixels.size());
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    assert(g2d_surface_wrap(&reference, &padded, canvas_pixels.data(), canvas_pixels.size(),
                            G2D_ACCESS_READ_WRITE) == G2D_OK);
    G2DCommand scene[]{record_fill({-9, 4, 31, 358}, {70, 147, 33, 216}),
                       record_copy({982, -3, 89, 13}, -4, 11, graphics ? G2D_COPY_ALPHA_TEST : G2D_COPY_RGBA)};
    if (graphics) scene[1].alpha_threshold = 127;
    for (auto &cmd : scene)
        cmd.dst = canvas;
    apply_reference(scene, 2);
    G2DFence *composed = nullptr;
    assert(g2d_submit_frame(scene, 2, nullptr, 0, &composed) == G2D_OK);
    drain(composed, G2D_OK, 2);

    G2DCommand single = record_copy({-7, 518, 148, 80}, 948, -3);
    single.dst = canvas;
    apply_reference(&single, 1);
    assert(g2d_submit(&single, 1, nullptr, 0, &composed) == G2D_OK);
    drain(composed, G2D_OK, 1);

    G2DCommand blend{sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER,
                     canvas, source, {15, 25, 50, 36}, 48, 49, {}, 0};
    apply_reference(&blend, 1);
    assert(g2d_submit_frame(&blend, 1, nullptr, 0, &composed) == G2D_OK);
    drain(composed, G2D_OK, graphics ? 1 : 0, graphics ? 0 : 1);
    assert(g2d_cpu_begin(canvas, G2D_ACCESS_READ, &map) == G2D_OK);
    assert(map.view.bytes == canvas_pixels.size() && !memcmp(map.view.pixels, canvas_pixels.data(), map.view.bytes));
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);

    const bool replay = format == G2D_BGRA8888;
    G2DCommand delayed = record_fill({15, 7, 4, 401}, {180, 130, 80, 30});
    if (replay)
    {
        delayed.dst = canvas;
        apply_reference(&delayed, 1);
        // Refresh the resident version changed by the preceding CPU blend.
        // The synthetic stall below must be the native draw, not an upload.
        G2DCommand sync = record_fill({0, 0, 1, 1}, {201, 77, 65, 31});
        sync.dst = canvas;
        apply_reference(&sync, 1);
        assert(g2d_submit_frame(&sync, 1, nullptr, 0, &composed) == G2D_OK);
        drain(composed, G2D_OK, 1);
    }
    (graphics ? m.hold_gr : m.hold_ce) = true;
    G2DFence *late = nullptr;
    if (replay)
        assert(g2d_submit_frame(&delayed, 1, nullptr, 0, &late) == G2D_OK);
    else
        late = device_frame(&delayed, 1);
    g2d_service();
    assert(m.submissions() == m.submitted + m.gr_submitted + 1);
    m.now.fetch_add(G2D_DEVICE_TIMEOUT_NS + 1);
    g2d_service();
    g2d_service();
    const size_t gr_allocations = missing_contexts ? 2 : 3;
    assert(!g2d_driver_capabilities() && g2d_fence_poll(late) == G2D_PENDING &&
           m.dma.size() == 4 + (graphics ? gr_allocations : 0) && !m.rm_freed && m.freed.empty());
    // Only the late GPU completion and RM acknowledgements unlock reclamation.
    if (graphics) m.gr_launch();
    else m.ce_launch();
    m.now.fetch_add(20000000);
    drain(late, replay ? G2D_OK : G2D_TIMED_OUT, 0, replay ? 1 : 0);
    assert(m.rm_freed && m.dma.empty());
    if (graphics) assert((m.freed == std::vector<uint32_t>{0xc1230000, 0xc1e00004, 0xc1220000}));
    if (replay)
    {
        assert(g2d_cpu_begin(canvas, G2D_ACCESS_READ, &map) == G2D_OK);
        assert(!memcmp(map.view.pixels, canvas_pixels.data(), map.view.bytes));
        assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    }

    assert(g2d_unregister_driver(&backend) == G2D_OK);
    g2d_surface_release(source);
    g2d_surface_release(target);
    g2d_surface_release(canvas);
}

void desktop_gsp_fault_recovery(bool busy_release = false)
{
    Model model(Case::GrDesktop);
    model.busy_before_free = busy_release;
    active = &model;
    GspSession session{};
    model.initialize(session);
    NvidiaCopyBackend backend;
    BootResult compute{};
    const BootRegisters io{&model, Model::read_register, Model::write_register};
    assert(backend.initialize(io, session, &compute).result.status == G2D_OK);
    assert(compute.status == G2D_OK && backend.install() == G2D_OK);

    const G2DSurfaceDesc desc{83, 37, 360, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    Bytes expected(desc.height * desc.stride_bytes, 0xae);
    G2DSurface *surface = nullptr;
    G2DSurfaceMap map{};
    assert(g2d_surface_create(&desc, &surface) == G2D_OK);
    assert(g2d_cpu_begin(surface, G2D_ACCESS_WRITE, &map) == G2D_OK);
    memcpy(map.view.pixels, expected.data(), expected.size());
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    G2DSurfaceView reference{};
    assert(g2d_surface_wrap(&reference, &desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE) == G2D_OK);
    const G2DCommand fill{sizeof(G2DCommand), G2D_OP_FILL, 0, surface, nullptr, {5, 7, 29, 11}, 0, 0,
                          {36, 96, 155, 207}, 0};
    assert(g2d_fill_rect(&reference, &fill.rect, fill.color) == G2D_OK);

    model.hold_gr = true;
    G2DFence *fence = nullptr;
    assert(g2d_submit_frame(&fill, 1, nullptr, 0, &fence) == G2D_OK);
    g2d_service();
    assert(model.gr_writes == model.gr_submitted + 1);
    model.reply(0x1004, {});
    g2d_service();
    g2d_service();
    assert(!g2d_driver_capabilities() && g2d_fence_poll(fence) == G2D_PENDING &&
           model.dma.size() == 7 && model.freed.empty());

    model.reply(0x1005, {}); // A second asynchronous fault precedes the matching release reply.
    model.reply(10, {}, 0xbeef, 1);
    model.gr_launch();
    const uint32_t submissions = model.submissions();
    model.now.fetch_add(20000000);
    g2d_service();
    if (busy_release)
    {
        assert((model.busy_frees == std::vector<uint32_t>{0xc1230000}));
        assert(g2d_fence_poll(fence) == G2D_PENDING && model.freed.empty() && model.dma.size() == 7);
        model.now.fetch_add(20000000);
        g2d_service();
        assert((model.busy_frees == std::vector<uint32_t>{0xc1230000, 0xc1e00004}));
        assert(g2d_fence_poll(fence) == G2D_PENDING && model.freed.size() == 1 && model.dma.size() == 7);
        model.now.fetch_add(20000000);
        g2d_service();
        assert((model.busy_frees == std::vector<uint32_t>{0xc1230000, 0xc1e00004, 0xc1220000}));
        assert(g2d_fence_poll(fence) == G2D_PENDING && model.freed.size() == 2 && model.dma.size() == 4);
        assert(!session.transport_failed);
        model.now.fetch_add(20000000);
        g2d_service();
    }
    if (g2d_fence_poll(fence) != G2D_OK)
        fputs("GSP fault still blocked CPU replay after the GPU fence retired\n", stderr);
    drain(fence, G2D_OK, 0, 1);
    assert((model.freed == std::vector<uint32_t>{0xc1230000, 0xc1e00004, 0xc1220000}));
    assert(model.dma.empty() && model.rm_freed && model.submissions() == submissions);
    assert(g2d_cpu_begin(surface, G2D_ACCESS_READ, &map) == G2D_OK);
    assert(map.view.bytes == expected.size() && !memcmp(map.view.pixels, expected.data(), expected.size()));
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK && g2d_unregister_driver(&backend) == G2D_OK);
    g2d_surface_release(surface);
}

void console_reservation_test()
{
    constexpr uint64_t bar = 0xd0000000;
    constexpr uint64_t bytes = 0x12f04;
    constexpr uint64_t offset = 0x39000;
    GpuPciDevice pci{};
    pci.bars[0] = {0xa0000000, 16U << 20, 1};
    pci.bars[1] = {bar, kMaxScanoutBytes, 1};
    ConsoleScanout console{};
    uint64_t reserved{};
    assert(plan_console(pci, bar, bytes, true, console, reserved).status == G2D_OK);
    assert(!console.pages.physical && console.pages.bytes == 0x13000 && reserved == 0x20000);
    assert(plan_console(pci, bar + offset, bytes, true, console, reserved).status == G2D_OK);
    assert(console.pages.physical == offset && console.pages.bytes == 0x13000 && reserved == 0x50000);
    const auto unaligned = plan_console(pci, bar + offset + 0x200, bytes, true, console, reserved);
    assert(unaligned.status == G2D_OK && unaligned.detail == offset + 0x200);
    assert(console.pages.physical == offset && console.pages.bytes == 0x14000 && reserved == 0x50000);
    assert(console.first_pixel_offset == 0x200);

    const auto rejected = [&](uint64_t physical, uint64_t extent, bool render = true) {
        assert(plan_console(pci, physical, extent, render, console, reserved).status == G2D_UNSUPPORTED);
        assert(!console.pages.physical && !console.pages.bytes && !console.first_pixel_offset && !reserved);
    };
    rejected(bar + offset + 1, bytes);         // A partial pixel cannot be mapped.
    rejected(bar - kPageBytes, bytes);         // Starts outside BAR1 and overlaps it.
    rejected(bar + kMaxScanoutBytes - kPageBytes, kPageBytes + 4);
    rejected(pci.bars[0].address, bytes);      // A different aperture is never a console alias.
    rejected(bar + offset, bytes, false);      // The input-only probe keeps the console.
    rejected(UINT64_MAX - 16, bytes);
    const uint64_t last_page = bar + kMaxScanoutBytes - kPageBytes;
    assert(plan_console(pci, last_page, kPageBytes, true, console, reserved).status == G2D_OK);
    assert(reserved == kMaxScanoutBytes && console.pages.bytes == kPageBytes && !console.first_pixel_offset);
    const uint64_t near_end = bar + kMaxScanoutBytes - 12;
    assert(plan_console(pci, near_end, 12, true, console, reserved).status == G2D_OK);
    assert(reserved == kMaxScanoutBytes && console.pages.bytes == kPageBytes);
    assert(console.first_pixel_offset == kPageBytes - 12);
    rejected(near_end, 16);
    // An aperture owned by another GPU keeps the hybrid path.
    assert(plan_console(pci, 0xe0000000, bytes, true, console, reserved).status == G2D_OK);
    assert(!console.pages.physical && !console.pages.bytes && !console.first_pixel_offset && !reserved);
    pci.bars[1].bytes = kPageBytes;
    rejected(bar, kPageBytes);
}

enum class QueueTraffic { Normal, Burst, DelayedReplay };
enum class DisplayRecovery { None, Restart, GspFault, LateGspFault, BindingChanged };

void display_output(bool native, bool corrupt = false, GspArchitecture architecture = GspArchitecture::Blackwell,
                    ReadbackFailure failure = ReadbackFailure::None, QueueTraffic traffic = QueueTraffic::Normal,
                    DisplayRecovery recovery = DisplayRecovery::None)
{
    Model model(Case::GrDesktop, architecture);
    active = &model;
    constexpr uint32_t width = 1024, height = 544;
    constexpr uint32_t packed_pitch = width * 4, scanout_pitch = packed_pitch + 16;
    constexpr uint32_t packed_bytes = height * packed_pitch;
    constexpr uint32_t visible_bytes = height * scanout_pitch;
    constexpr uint32_t mapped_bytes = (visible_bytes + 4095) & ~4095U;
    constexpr G2DRect full{0, 0, width, height};
    const uint32_t format = native ? G2D_BGRA8888 : G2D_RGBA8888;
    const G2DSurfaceDesc layout{width, height, packed_pitch, format, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc monitor{width, height, scanout_pitch, format, G2D_ALPHA_STRAIGHT};
    model.console.assign(mapped_bytes, 0x31);
    model.console_base = architecture == GspArchitecture::Blackwell ? 0x10000 : 0x39000;
    const bool fragmented = failure == ReadbackFailure::ReadbackFragmented;
    const bool staging_only = failure != ReadbackFailure::None && !fragmented;
    if (fragmented || failure == ReadbackFailure::ReadbackAllocation) model.reject_dma_size = packed_bytes;
    if (failure == ReadbackFailure::ReadbackAllocation)
        model.reject_dma_tail_size = packed_bytes % kCopyTransferChunkBytes;
    model.reject_gr_free = failure == ReadbackFailure::GrPageDirectoryFreeError;
    model.busy_before_free = failure == ReadbackFailure::GrPageDirectoryFreeBusy;
    model.hold_live_free = failure == ReadbackFailure::GrPageDirectoryFreeStaysBusy;
    model.readback_failure = model.reject_gr_free || model.busy_before_free || model.hold_live_free
                                 ? ReadbackFailure::GrPageDirectory : failure;
    model.readback_pressure = packed_bytes;
    const auto readback_allocated = [&] {
        const uint64_t first = fragmented ? kCopyTransferChunkBytes : packed_bytes;
        return std::any_of(model.dma.begin(), model.dma.end(),
                           [first](const auto &buffer) { return buffer.bytes == first; });
    };

    GspSession session{};
    model.initialize(session);
    const BootRegisters io{&model, Model::read_register, Model::write_register, Model::bar_bytes};
    ConsoleScanout alias{};
    uint64_t reserved = 0;
    GpuPciDevice pci{};
    pci.bars[1] = {0xd0000000, kMaxScanoutBytes, 1};
    const uint64_t gop = native ? pci.bars[1].address + model.console_base : 0xe0000000;
    assert(plan_console(pci, gop, visible_bytes, true, alias, reserved).status == G2D_OK);
    if (native)
    {
        assert(alias.pages.physical == model.console_base && alias.pages.bytes == mapped_bytes);
        session.console_base = model.ver2() ? 0 : alias.pages.physical;
        session.console_bytes = reserved - session.console_base;
        CopyChannel outside;
        assert(outside.open(io, session, 4096, 4096, {reserved - kPageBytes, 2 * kPageBytes}).status == G2D_UNSUPPORTED);
        assert(model.requests.empty());
    }
    else assert(!alias.pages.bytes && !reserved);
    const Scanout output{{monitor, model.console.data(), visible_bytes, G2D_ACCESS_READ_WRITE}, alias};
    NvidiaCopyBackend backend;
    BootResult gr{};
    const uint64_t began = gpu_now_ns();
    const auto probe = backend.initialize(io, session, &gr, output);
    if (model.hold_live_free)
    {
        assert(probe.result.status == G2D_OK && gr.status == G2D_NO_MEMORY && gr.published);
        assert(model.busy_frees.size() > 1);
        const uint64_t elapsed = gpu_now_ns() - began;
        assert(elapsed >= G2D_DEVICE_TIMEOUT_NS && elapsed < 2 * G2D_DEVICE_TIMEOUT_NS);
        assert(model.allocation_rejections == 1 && model.freed.empty() && readback_allocated());
        assert(!session.transport_failed && backend.install() == G2D_DEVICE_LOST);
        model.hold_live_free = false;
        assert(backend.stop().status == G2D_OK && model.rm_freed && model.dma.empty());
        assert((model.freed == std::vector<uint32_t>{0xc1230000, 0xc1e00004, 0xc1220000}));
        return;
    }
    if (model.reject_gr_free)
    {
        assert(probe.result.status == G2D_OK && gr.status == G2D_NO_MEMORY &&
               !strcmp(gr.stage, "gr-set-pdb") && gr.detail == 0x51 && gr.published);
        assert(model.allocation_rejections == 1 && model.freed.empty() && readback_allocated());
        assert(backend.install() == G2D_DEVICE_LOST);
        model.reject_gr_free = false;
        assert(backend.stop().status == G2D_OK && model.rm_freed && model.dma.empty());
        assert((model.freed == std::vector<uint32_t>{0xc1230000, 0xc1e00004, 0xc1220000}));
        return;
    }
    assert(probe.result.status == G2D_OK && gr.status == G2D_OK);
    if (failure == ReadbackFailure::CopyPageDirectory)
    {
        assert(model.allocation_rejections == 1 && session.can_submit());
        assert((model.freed == std::vector<uint32_t>{0xc1220000}));
        assert(model.busy_frees == model.freed);
    }
    if (failure == ReadbackFailure::ReadbackAllocation)
        assert(std::none_of(model.dma.begin(), model.dma.end(),
                            [](const auto &buffer) { return buffer.bytes == kCopyTransferChunkBytes; }));
    if (failure == ReadbackFailure::GrDmaAllocation)
    {
        assert(model.allocation_rejections == 1 && !model.rm_freed);
        assert((model.freed == std::vector<uint32_t>{0xc1220000}));
    }
    if (failure == ReadbackFailure::GrRmAllocation || failure == ReadbackFailure::GrPageDirectory ||
        model.busy_before_free)
    {
        assert(model.allocation_rejections == 1 && !model.rm_freed && session.can_submit());
        assert((model.freed == std::vector<uint32_t>{0xc1230000, 0xc1e00004, 0xc1220000}));
    }
    if (model.busy_before_free)
        assert(model.busy_frees == model.freed);
    assert(readback_allocated() == !staging_only);
    if (native)
    {
        const uint32_t before_probe = model.writes;
        const auto deferred = backend.configure_display(output);
        assert(deferred.status == G2D_OK && !strcmp(deferred.stage, "scanout-console-deferred"));
        assert(model.writes == before_probe && !backend.native_display());
        // A small centered element can leave all eight diagonal spans flat.
        const size_t center = size_t((height - 1) / 2) * scanout_pitch + 4 * (width / 2);
        model.console[center] ^= 0x10;
        auto unrelated = model.console;
        unrelated[center] ^= 0x40;
        auto invalid_output = output;
        invalid_output.framebuffer.pixels = unrelated.data();
        const auto gop = backend.configure_display(invalid_output);
        assert(gop.status == G2D_OK && !strcmp(gop.stage, "scanout-console-gop"));
        assert(!backend.native_display() && model.console[center] != unrelated[center]);

        auto reserved_bytes = model.console;
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
                reserved_bytes[y * scanout_pitch + x * 4 + 3] ^= 0x80;
        auto color_only = output;
        color_only.framebuffer.pixels = reserved_bytes.data();
        const auto accepted = backend.configure_display(color_only);
        assert(accepted.status == G2D_OK && !strcmp(accepted.stage, "scanout-console"));
        assert(accepted.detail == 128 && backend.native_display());
    }
    const Bytes initial = model.console;
    const auto confirmed = backend.configure_display(output);
    assert(confirmed.status == G2D_OK &&
           confirmed.detail == (native ? 128U : staging_only ? kCopyStagingBytes : packed_bytes));
    assert(model.console == initial && backend.native_display() == native);
    assert(backend.install() == G2D_OK);
    assert(g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS);

    G2DSurface *target = nullptr, *source = nullptr;
    const G2DSurfaceDesc small{32, 32, 32 * 4, format, G2D_ALPHA_STRAIGHT};
    assert(g2d_surface_create_device_target(&layout, &target) == G2D_OK);
    assert(g2d_surface_create(&small, &source) == G2D_OK);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(source, G2D_ACCESS_WRITE, &map) == G2D_OK);
    const G2DRect image{0, 0, 32, 32};
    assert(g2d_fill_rect(&map.view, &image, {43, 193, 81, 121}) == G2D_OK);
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);

    std::vector<uint32_t> pixels(width * height);
    G2DSurfaceView reference{};
    assert(g2d_surface_wrap(&reference, &layout, pixels.data(), pixels.size() * 4, G2D_ACCESS_READ_WRITE) == G2D_OK);
    const auto fill = [&](G2DRect region, G2DColor color) {
        return G2DCommand{sizeof(G2DCommand), G2D_OP_FILL, 0, target, nullptr, region, 0, 0, color, 0};
    };
    const auto compose = [&](const G2DCommand *commands, uint32_t count) {
        assert(g2d_cpu_begin(source, G2D_ACCESS_READ, &map) == G2D_OK);
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto &cmd = commands[i];
            const G2DOperation op{cmd.type, cmd.mode, &reference, cmd.src ? &map.view : nullptr,
                                  cmd.rect, cmd.dst_x, cmd.dst_y, cmd.color, 0};
            assert(g2d_execute(&op) == G2D_OK);
        }
        assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
        G2DFence *fence = device_frame(commands, count);
        if (model.expose_status_at)
        {
            const uint32_t submissions = model.gr_writes;
            g2d_service();
            assert(g2d_fence_poll(fence) == G2D_PENDING && model.gr_writes == submissions);
            gpu_sleep_ns(Model::status_delay);
        }
        drain(fence, G2D_OK, count);
    };
    const auto compare_output = [&] {
        for (uint32_t y = 0; y < height; ++y)
        {
            assert(!memcmp(model.console.data() + y * scanout_pitch, pixels.data() + y * width, packed_pitch));
            assert(!memcmp(model.console.data() + y * scanout_pitch + packed_pitch,
                           initial.data() + y * scanout_pitch + packed_pitch, scanout_pitch - packed_pitch));
        }
        assert(!memcmp(model.console.data() + visible_bytes, initial.data() + visible_bytes,
                       mapped_bytes - visible_bytes));
    };
    const auto queue_present = [&]() {
        G2DFence *fence = nullptr;
        assert(g2d_submit_present(target, nullptr, 0, &fence) == G2D_OK && fence);
        return fence;
    };
    const auto inject_traffic = [&] {
        if (traffic == QueueTraffic::Burst) model.fill_notification_queue();
        if (traffic == QueueTraffic::DelayedReplay) model.delayed_notification();
    };

    const G2DCommand scene[]{fill(full, {25, 87, 229, 255}),
                             {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, target, source, image, 2, 7, {}, 0},
                             {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER,
                              target, source, image, 880, 510, {}, 0}};
    compose(scene, 3);
    assert(model.console == initial && g2d_cpu_begin(target, G2D_ACCESS_READ, &map) != G2D_OK);
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    uint32_t submits = model.writes;
    uint64_t copied = model.copied_bytes;
    model.corrupt_next_copy = corrupt;
    inject_traffic();
    const auto first = g2d_present_surface(target);
    if (traffic != QueueTraffic::Normal && first != G2D_OK)
        fprintf(stderr, "Expected first present after notifications, got %d\n", int(first));
    assert(first == (corrupt ? G2D_DEVICE_LOST : G2D_OK));
    assert(!model.corrupt_next_copy && model.display_messages == 1);
    assert(strstr(model.display_log, native ? "mode=console" : "mode=hybrid"));
    const uint32_t frame_submits = !native && staging_only ? 3 : 1;
    const uint32_t sample_submits = 1 + (native && corrupt);
    assert(model.writes - submits == frame_submits + sample_submits &&
           model.copied_bytes - copied == packed_bytes + sample_submits * 512);
    if (corrupt)
    {
        assert(strstr(model.display_log, "stage=scanout-frame-pixels status=-5 detail=0x0"));
        assert(model.transfer_log.empty());
        assert(!g2d_driver_capabilities());
        assert(g2d_unregister_driver(&backend) == G2D_OK && model.rm_freed && model.dma.empty());
        g2d_surface_release(source);
        g2d_surface_release(target);
        return;
    }
    assert(strstr(model.display_log, "stage=scanout-frame status=0 detail=0x80"));
    const auto check_transfer = [&](const char *scope, uint32_t regions, uint32_t batches, uint32_t bytes) {
        char expected[180];
        snprintf(expected, sizeof(expected), "mode=%s scope=%s regions=%u ce_batches=%u ce_bytes=%u staging_bytes=%u",
                 native ? "console" : "hybrid", scope, regions, batches, bytes,
                 native ? 0U : staging_only ? kCopyStagingBytes : packed_bytes);
        assert(model.transfer_log.find(expected) != std::string::npos);
    };
    check_transfer("frame", 1, frame_submits, packed_bytes);
    compare_output();

    submits = model.writes;
    copied = model.copied_bytes;
    assert(g2d_present_surface(target) == G2D_OK && model.display_messages == 1);
    assert(model.writes - submits == frame_submits && model.copied_bytes - copied == packed_bytes);
    compare_output();

    const G2DCommand damage[]{fill({3, 9, 17, 23}, {11, 18, 19, 137}),
                              fill({999, 518, 11, 25}, {29, 37, 41, 131})};
    inject_traffic();
    const uint32_t draw_submits = model.gr_writes;
    compose(damage, 2);
    assert(model.gr_writes == draw_submits + 1);
    submits = model.writes;
    copied = model.copied_bytes;
    inject_traffic();
    drain(queue_present(), G2D_OK, 0);
    assert(model.writes - submits == 1 && model.copied_bytes - copied == (17 * 23 + 11 * 25) * 4);
    check_transfer("damage", 2, 1, (17 * 23 + 11 * 25) * 4);
    assert(model.display_messages == 1);
    assert(g2d_device_stats(&after) == G2D_OK && after.downloads == before.downloads);
    const uint32_t notifications = traffic == QueueTraffic::Burst ? kGspQueueEntries :
                                   traffic == QueueTraffic::DelayedReplay ? 1 : 0;
    assert(model.sequence_writes == 3 * notifications && session.can_submit() && !model.rm_freed);
    compare_output();

    // Compact DMA requires two CE batches even though only narrow strips
    // have changed. The model budgets heap for the changed pixels alone.
    const bool split_hybrid = !native && failure == ReadbackFailure::ReadbackAllocation;
    constexpr G2DRect large_first{3, 9, 180, 520}, large_second{818, 3, 197, 534};
    constexpr uint32_t large_bytes = (large_first.width * large_first.height +
                                      large_second.width * large_second.height) * 4;
    constexpr uint32_t sparse_bounds = (large_second.x + large_second.width - large_first.x) *
                                       large_second.height * 4;
    static_assert(large_bytes > kCopyStagingBytes && large_bytes < 2 * kCopyStagingBytes);
    static_assert(sparse_bounds > large_bytes * 2);
    if (split_hybrid)
    {
        const auto limited_present = [&](size_t budget, G2DStatus expected) {
            G2DFence *present = queue_present();
            scanout_heap_requested = 0;
            scanout_heap_limit = budget;
            drain(present, expected, 0);
            scanout_heap_limit = size_t(-1);
            return scanout_heap_requested;
        };
        const G2DCommand disjoint[]{fill(large_first, {5, 96, 144, 202}), fill(large_second, {18, 91, 157, 241})};
        compose(disjoint, 2);
        submits = model.writes;
        copied = model.copied_bytes;
        assert(limited_present(large_bytes, G2D_OK) == large_bytes);
        assert(model.writes - submits == 2 && model.copied_bytes - copied == large_bytes);
        compare_output();

        // Two overlapping rectangles can share a smaller bounding layout.
        // Failing before submission must keep both the visible image and the
        // exact damage history for a retry with the original resident scene.
        constexpr G2DRect one{19, 23, 545, 294}, two{43, 86, 560, 311};
        constexpr uint32_t overlapping_bytes = (one.width * one.height + two.width * two.height) * 4;
        constexpr uint32_t overlapping_bounds = (two.x + two.width - one.x) * (two.y + two.height - one.y) * 4;
        static_assert(overlapping_bounds > kCopyStagingBytes && overlapping_bounds < overlapping_bytes);
        const G2DCommand overlapping[]{fill(one, {115, 36, 74, 255}), fill(two, {213, 191, 86, 255})};
        compose(overlapping, 2);
        const Bytes before_busy = model.console;
        submits = model.writes;
        copied = model.copied_bytes;
        assert(limited_present(overlapping_bounds - 1, G2D_BUSY) == overlapping_bounds);
        assert(model.writes == submits && model.console == before_busy && g2d_driver_capabilities());
        assert(limited_present(overlapping_bounds, G2D_OK) == overlapping_bounds);
        assert(model.writes - submits == 2 && model.copied_bytes - copied == overlapping_bytes);
        compare_output();
        printf("PASS NVIDIA hybrid heap architecture=%u sparse=%u previous_bounds=%u overlapping=%u "
               "retry_without_full_copy=1\n", unsigned(architecture), large_bytes, sparse_bounds, overlapping_bounds);
    }

    const Bytes last_visible = model.console;
    if (split_hybrid)
    {
        const G2DCommand disjoint[]{fill(large_first, {255, 254, 253, 252}), fill(large_second, {14, 82, 212, 155})};
        compose(disjoint, 2);
        model.hold_ce_at_write = model.writes + 2;
    }
    else
    {
        const auto changed = fill({23, 19, 7, 8}, {255, 254, 253, 252});
        compose(&changed, 1);
        model.hold_ce = true;
    }
    submits = model.writes;
    G2DFence *late = queue_present();
    g2d_service();
    assert(g2d_fence_poll(late) == G2D_PENDING && !g2d_driver_capabilities() && !model.dma.empty());
    assert(readback_allocated() == !staging_only);
    if (fragmented)
        assert(std::any_of(model.dma.begin(), model.dma.end(), [](const auto &buffer) {
            return buffer.bytes == packed_bytes % kCopyTransferChunkBytes;
        }));
    assert(model.writes - submits == (split_hybrid ? 2U : 1U));
    assert(!model.rm_freed && model.writes == model.submitted + 1);
    assert(model.console == last_visible); // A completed prefix may not reach GOP.
    if (recovery != DisplayRecovery::None)
    {
        const auto before_restart = model.requests.size();
        assert(!backend.can_restart() && backend.restart().status == G2D_UNSUPPORTED);
        assert(model.requests.size() == before_restart && !model.dma.empty());
        if (recovery == DisplayRecovery::GspFault) model.reply(0x1004, {});
    }
    model.ce_launch();
    model.now.fetch_add(20000000);
    drain(late, G2D_TIMED_OUT, 0);
    if (native) compare_output();
    else assert(model.console == last_visible); // Even late completion must leave GOP untouched.
    if (split_hybrid)
        printf("PASS NVIDIA compact hybrid architecture=%u: two transfers, %u exact damage bytes, "
               "GOP unchanged after the second fence times out and retires late\n", unsigned(architecture), large_bytes);
    assert(model.rm_freed && model.dma.empty() && g2d_unregister_driver(&backend) == G2D_OK);
    if (recovery == DisplayRecovery::GspFault)
    {
        const auto before_restart = model.requests.size();
        assert(backend.retired() && !session.can_submit() && !backend.can_restart());
        assert(backend.restart().status == G2D_UNSUPPORTED && model.requests.size() == before_restart);
    }
    else if (recovery == DisplayRecovery::LateGspFault)
    {
        const auto before_restart = model.requests.size();
        assert(backend.can_restart());
        model.reply(0x1004, {}); // Posted after successful RM release.
        const auto rejected = backend.restart();
        assert(rejected.status == G2D_DEVICE_LOST && !strcmp(rejected.stage, "gsp-fault"));
        assert(!backend.can_restart() && model.requests.size() == before_restart && model.dma.empty());
    }
    else if (recovery == DisplayRecovery::Restart || recovery == DisplayRecovery::BindingChanged)
    {
        // Finish a CPU frame while the new channels run their self-tests in
        // private memory. No restore path may modify the live framebuffer
        // before the first accepted GPU frame is presented.
        auto framebuffer = output.framebuffer;
        assert(g2d_fill_rect(&framebuffer, &full, {38, 92, 51, 255}) == G2D_OK);
        const G2DRect witness{0, 0, 64, 32};
        assert(g2d_fill_rect(&framebuffer, &witness, {30, 91, 88, 255}) == G2D_OK);
        const Bytes recovery_frame = model.console;
        const auto before_restart = model.requests.size();
        model.hold_ce = false;
        assert(backend.retired() && backend.can_restart());
        if (recovery == DisplayRecovery::BindingChanged)
        {
            const auto config = model.pci_config;
            const auto sequence_writes = model.sequence_writes;
            const auto submits = model.submissions();
            // A sequencer notification can invalidate a binding that passed
            // the first check. Keep the frame and delay opening any RM client.
            model.move_bar0_on_sequence = !native;
            model.move_bar1_on_sequence = native;
            model.sequence({0, Model::sequence_register, 7});
            const auto after_events = backend.restart();
            assert(model.sequence_writes == sequence_writes + 1 && model.requests.size() == before_restart &&
                   model.submissions() == submits && model.console == recovery_frame &&
                   backend.retired() && model.dma.empty());
            assert(after_events.status == G2D_UNSUPPORTED && !strcmp(after_events.stage, "restart-pci-bar"));
            assert(backend.firmware_output_status() == (native ? G2D_DEVICE_LOST : G2D_OK));

            model.pci_config = config;
            model.pci_config[Model::bar0_config] += Model::bar_bytes;
            model.sequence({0, Model::sequence_register, 9});
            const auto before_events = backend.restart();
            assert(before_events.status == G2D_UNSUPPORTED && !strcmp(before_events.stage, "restart-pci-bar"));
            assert(model.sequence_writes == sequence_writes + 1 && model.requests.size() == before_restart);
            model.pci_config = config;
            assert(backend.firmware_output_status() == G2D_OK && backend.can_restart());
            std::printf("PASS NVIDIA warm restart validates %s around GSP notifications before RM allocation\n",
                        native ? "BAR1" : "BAR0");
        }
        const auto restarted = backend.restart();
        assert(restarted.status == G2D_OK && !backend.retired() && !backend.can_restart());
        assert(model.requests.size() > before_restart && model.console == recovery_frame);
        assert(backend.native_display() == native);
        assert(backend.install() == G2D_OK && (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS));

        g2d_surface_release(target);
        assert(g2d_surface_create_device_target(&layout, &target) == G2D_OK);
        const G2DCommand resumed[]{
            fill(full, {103, 51, 200, 255}),
            {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, target, source, image, 75, 17, {}, 0},
            {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, target, source, image, 720, 302, {}, 0},
        };
        const auto batch_before = model.gr_writes;
        compose(resumed, 3);
        assert(model.gr_writes == batch_before + 1 && model.console == recovery_frame);
        assert(g2d_present_surface(target) == G2D_OK && strstr(model.display_log, "stage=scanout-frame status=0"));
        compare_output();
        if (recovery == DisplayRecovery::BindingChanged && !native)
        {
            const auto before_stop = model.requests.size();
            model.pci_config[Model::bar0_config] += Model::bar_bytes;
            assert(g2d_unregister_driver(&backend) == G2D_DEVICE_LOST);
            assert(model.requests.size() == before_stop && !backend.retired() && !model.dma.empty());
            model.pci_config[Model::bar0_config] -= Model::bar_bytes;
        }
        assert(g2d_unregister_driver(&backend) == G2D_OK && model.rm_freed && model.dma.empty());
        printf("PASS NVIDIA display restart architecture=%u native=%u pixels=%u cpu_draws=0\n",
               unsigned(architecture), unsigned(native), width * height);
    }
    g2d_surface_release(source);
    g2d_surface_release(target);
}

void resident_compaction(GspArchitecture architecture, bool native, bool late = false)
{
    Model model(Case::GrDesktop, architecture);
    active = &model;
    constexpr uint32_t width = 53, height = 29, pitch = width * 4 + 16;
    constexpr uint32_t surface_width = 4096, surface_pitch = surface_width * 4;
    constexpr uint32_t mib = 1U << 20;
    const bool narrow_gap = architecture == GspArchitecture::Blackwell || architecture == GspArchitecture::Turing;
    const uint32_t rows[]{1024, narrow_gap ? 32U : 1536U, 3072, narrow_gap ? 2528U : 1024U, 1024};
    const uint32_t format = native ? G2D_BGRA8888 : G2D_RGBA8888;
    const G2DSurfaceDesc display{width, height, pitch, format, G2D_ALPHA_STRAIGHT};
    model.console.assign((pitch * height + kPageBytes - 1) & ~(kPageBytes - 1), 0x31);
    model.console.front() = 0x82; // Give the native alias probe an identifiable pixel.
    const Bytes initial = model.console;
    model.console_base = 0x39000;
    GspSession session{};
    model.initialize(session);
    const BootRegisters io{&model, Model::read_register, Model::write_register, Model::bar_bytes};
    ConsoleScanout alias{};
    if (native)
    {
        alias.pages = {model.console_base, model.console.size()};
        session.console_base = model.ver2() ? 0 : model.console_base;
        session.console_bytes = model.console_base + model.console.size() - session.console_base;
    }
    const Scanout output{{display, model.console.data(), pitch * height, G2D_ACCESS_READ_WRITE}, alias};
    NvidiaCopyBackend backend;
    BootResult gr{};
    assert(backend.initialize(io, session, &gr, output).result.status == G2D_OK && gr.status == G2D_OK);
    assert(backend.configure_display(output).status == G2D_OK && backend.native_display() == native);
    assert(backend.install() == G2D_OK);

    const auto fill = [](G2DSurface *target, G2DRect region, G2DColor color) {
        return G2DCommand{sizeof(G2DCommand), G2D_OP_FILL, 0, target, nullptr, region, 0, 0, color, 0};
    };
    const auto surface = [&](uint32_t row_count) {
        const G2DSurfaceDesc desc{surface_width, row_count, surface_pitch, format, G2D_ALPHA_STRAIGHT};
        G2DSurface *target = nullptr;
        assert(g2d_surface_create_device_target(&desc, &target) == G2D_OK);
        return target;
    };
    const G2DColor colors[]{{21, 132, 201, 255}, {83, 43, 201, 255}, {2, 41, 112, 255},
                            {91, 76, 187, 255}, {172, 213, 15, 145}};
    const G2DColor stripe{78, 200, 55, 255};
    G2DSurface *live[5]{};
    for (unsigned i = 0; i < 5; ++i)
    {
        live[i] = surface(rows[i]);
        const auto command = fill(live[i], {0, 0, surface_width, rows[i]}, colors[i]);
        drain(device_frame(&command, 1), G2D_OK, 1);
    }
    const auto patch = fill(live[2], {0, 768, surface_width, 1024}, stripe);
    drain(device_frame(&patch, 1), G2D_OK, 1);
    g2d_surface_release(live[1]);
    g2d_surface_release(live[3]);
    assert(g2d_service() == G2D_OK);
    G2DDeviceStats before{};
    assert(g2d_device_stats(&before) == G2D_OK && before.resident_surfaces == 3 && before.resident_bytes == 80 * mib);
    assert(!before.uploads && !before.downloads);

    const auto ce = model.writes, compute = model.gr_writes;
    const auto copied = model.copied_bytes;
    auto *oversized = surface(3328);
    const auto no_space = fill(oversized, {0, 0, surface_width, 3328}, colors[0]);
    drain(device_frame(&no_space, 1), G2D_NO_MEMORY, 0);
    assert(model.writes == ce && model.gr_writes == compute);
    g2d_surface_release(oversized);

    // The largest hole is 39.5 MiB or 24 MiB. A 40 MiB allocation requires
    // packing the overlapping 48 MiB surface and the disjoint 16 MiB surface.
    auto *added = surface(2560);
    const auto large = fill(added, {0, 0, surface_width, 2560}, colors[1]);
    model.hold_ce = late;
    G2DFence *space = device_frame(&large, 1);
    if (late)
    {
        const auto dma = model.dma.size();
        g2d_service();
        assert(g2d_fence_poll(space) == G2D_PENDING && !g2d_driver_capabilities());
        g2d_service(); // Quiesce must keep the new CE batch's storage pinned.
        assert(model.dma.size() <= dma && !model.dma.empty() && !model.rm_freed);
        assert(model.writes == ce + 1 && model.submitted == ce && model.gr_writes == compute);
        assert(!backend.retired() && model.console == initial);
        model.ce_launch();
        model.now.fetch_add(20000000);
        drain(space, G2D_TIMED_OUT, 0);
        assert(backend.retired() && model.rm_freed && model.dma.empty() && model.console == initial);
    }
    else
    {
        drain(space, G2D_OK, 1);
        assert(model.writes == ce + 1 && model.gr_writes == compute + 1);
        const uint64_t relocation_bytes = (narrow_gap ? 2 * 48 + 16 : 48 + 16) * mib;
        assert(model.copied_bytes - copied == relocation_bytes && model.console == initial);

        const uint64_t offsets[]{0, 0, 16 * mib, 0, 64 * mib};
        for (unsigned i : {0U, 2U, 4U})
        {
            for (uint32_t y = 0; y < rows[i]; ++y)
            {
                const auto color = i == 2 && y >= 768 && y < 1792 ? stripe : colors[i];
                std::array<uint32_t, kPageBytes / 4> page;
                const uint32_t r = native ? color.b : color.r, b = native ? color.r : color.b;
                page.fill(r | (uint32_t(color.g) << 8) | (b << 16) | (uint32_t(color.a) << 24));
                for (uint32_t x = 0; x < surface_pitch; x += kPageBytes)
                    assert(model.virtual_matches(kCopyVideoVa + offsets[i] + uint64_t(y) * surface_pitch + x,
                                                 page.data(), kPageBytes));
            }
        }

        const G2DSurfaceDesc packed{width, height, width * 4, format, G2D_ALPHA_STRAIGHT};
        G2DSurface *target = nullptr;
        assert(g2d_surface_create_device_target(&packed, &target) == G2D_OK);
        const G2DCommand scene[]{fill(target, {0, 0, width, height}, colors[0]),
                                 {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, target, live[2],
                                  {2, 1650, 13, 9}, 9, 8, {}, 0},
                                 {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, target, live[4],
                                  {3, 100, 13, 9}, 16, 11, {}, 0}};
        drain(device_frame(scene, 3), G2D_OK, 3);
        assert(model.gr_writes == compute + 2 && model.console == initial);

        auto expected = initial;
        G2DSurfaceView reference{};
        assert(g2d_surface_wrap(&reference, &display, expected.data(), pitch * height,
                                G2D_ACCESS_READ_WRITE) == G2D_OK);
        std::array<uint32_t, 13 * 9> pixels{};
        const G2DSurfaceDesc layer{13, 9, 13 * 4, format, G2D_ALPHA_STRAIGHT};
        G2DSurfaceView source{};
        assert(g2d_surface_wrap(&source, &layer, pixels.data(), sizeof(pixels), G2D_ACCESS_READ_WRITE) == G2D_OK);
        const G2DRect layer_rect{0, 0, 13, 9};
        assert(g2d_fill_rect(&reference, &scene[0].rect, colors[0]) == G2D_OK);
        assert(g2d_fill_rect(&source, &layer_rect, stripe) == G2D_OK);
        const G2DOperation blit{G2D_OP_BLIT, G2D_COPY_RGBA, &reference, &source, layer_rect, 9, 8, {}, 0};
        assert(g2d_execute(&blit) == G2D_OK);
        assert(g2d_fill_rect(&source, &layer_rect, colors[4]) == G2D_OK);
        const G2DOperation blend{G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER,
                                 &reference, &source, layer_rect, 16, 11, {}, 0};
        assert(g2d_execute(&blend) == G2D_OK);
        assert(g2d_present_surface(target) == G2D_OK && model.console == expected);
        G2DDeviceStats after{};
        assert(g2d_device_stats(&after) == G2D_OK && !after.uploads && !after.downloads && after.resident_surfaces == 5);
        g2d_surface_release(target);
    }
    assert(g2d_unregister_driver(&backend) == G2D_OK && model.dma.empty());
    g2d_surface_release(added);
    for (unsigned i : {0U, 2U, 4U}) g2d_surface_release(live[i]);
    printf("PASS NVIDIA resident compaction architecture=%u native=%u late=%u\n",
           unsigned(architecture), native, late);
}

enum class TransferMemory { Contiguous, Fragmented, Compact };

void full_surface_transfers(bool native, TransferMemory memory, GspArchitecture architecture)
{
    Model model(Case::GrDesktop, architecture);
    active = &model;
    constexpr uint32_t width = 1920, height = 1080, pitch = width * 4, host_pitch = pitch + 16;
    constexpr uint32_t frame_bytes = pitch * height, visible_bytes = host_pitch * height;
    constexpr uint32_t mapped_bytes = (visible_bytes + kPageBytes - 1) & ~(kPageBytes - 1);
    constexpr uint32_t rows_per_buffer = kCopyStagingBytes / pitch;
    constexpr uint32_t chunks = (height + rows_per_buffer - 1) / rows_per_buffer;
    const bool staging_only = memory == TransferMemory::Compact;
    const uint32_t transfers = staging_only ? chunks : 1;
    const G2DSurfaceDesc device_layout{width, height, pitch, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc host_layout{width, height, host_pitch, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    model.console.assign(mapped_bytes, 0x31);
    model.console.front() ^= 0x10;
    // Keep the retained console outside the model's shared CE/GR allocation.
    model.console_base = model.ver2() ? 0 : (160ULL << 20);
    if (memory != TransferMemory::Contiguous) model.reject_dma_size = frame_bytes;
    if (staging_only) model.reject_dma_tail_size = frame_bytes % kCopyTransferChunkBytes;
    const Bytes initial = model.console;
    const ConsoleScanout alias = native ? ConsoleScanout{{model.console_base, mapped_bytes}} : ConsoleScanout{};
    const Scanout output{{host_layout, model.console.data(), visible_bytes, G2D_ACCESS_READ_WRITE}, alias};
    GspSession session{};
    model.initialize(session);
    session.console_base = alias.pages.physical;
    session.console_bytes = alias.pages.bytes;
    NvidiaCopyBackend backend;
    BootResult gr{};
    const BootRegisters io{&model, Model::read_register, Model::write_register};
    assert(backend.initialize(io, session, &gr, output).result.status == G2D_OK && gr.status == G2D_OK);
    const auto full_chunks = std::count_if(model.dma.begin(), model.dma.end(),
                                           [](const auto &buffer) { return buffer.bytes == kCopyTransferChunkBytes; });
    assert(full_chunks == (memory == TransferMemory::Fragmented ? frame_bytes / kCopyTransferChunkBytes : 0));
    assert(backend.configure_display(output).status == G2D_OK && backend.native_display() == native);
    assert(backend.install() == G2D_OK && (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS));

    G2DSurface *source = nullptr, *target = nullptr;
    assert(g2d_surface_create(&host_layout, &source) == G2D_OK);
    assert(g2d_surface_create_device_target(&device_layout, &target) == G2D_OK);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(source, G2D_ACCESS_WRITE, &map) == G2D_OK);
    auto *data = static_cast<uint8_t *>(map.view.pixels);
    memset(data, 0xa5, map.view.bytes);
    std::vector<uint32_t> pixels(width * height);
    for (uint32_t y = 0; y < height; ++y)
    {
        for (uint32_t x = 0; x < width; ++x)
            pixels[y * width + x] = 0x97183a5bU ^ ((y * width + x) * 0x13579U);
        memcpy(data + y * host_pitch, pixels.data() + y * width, pitch);
    }
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);

    const G2DCommand blit{sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, target, source,
                          {0, 0, width, height}, 0, 0, {}, 0};
    uint32_t before = model.writes;
    uint64_t copied = model.copied_bytes;
    drain(device_frame(&blit, 1), G2D_OK, 1);
    if (model.writes - before != transfers)
        fprintf(stderr, "1080p NVIDIA upload used %u CE submissions, expected %u\n",
                model.writes - before, transfers);
    assert(model.writes - before == transfers && model.copied_bytes - copied == frame_bytes);
    assert(model.console == initial);

    before = model.writes;
    copied = model.copied_bytes;
    assert(g2d_present_surface(target) == G2D_OK);
    const uint32_t present = native ? 1 : transfers;
    assert(model.writes - before == present + 1 && model.copied_bytes - copied == frame_bytes + 512);
    for (uint32_t y = 0; y < height; ++y)
    {
        assert(!memcmp(model.console.data() + y * host_pitch, pixels.data() + y * width, pitch));
        assert(!memcmp(model.console.data() + y * host_pitch + pitch, initial.data() + y * host_pitch + pitch,
                       host_pitch - pitch));
    }
    assert(!memcmp(model.console.data() + visible_bytes, initial.data() + visible_bytes, mapped_bytes - visible_bytes));

    before = model.writes;
    copied = model.copied_bytes;
    assert(read_on_worker(target) == G2D_OK);
    assert(model.writes - before == transfers && model.copied_bytes - copied == frame_bytes);
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_OK);
    assert(map.view.bytes == frame_bytes && !memcmp(map.view.pixels, pixels.data(), frame_bytes));
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    assert(g2d_unregister_driver(&backend) == G2D_OK && model.rm_freed && model.dma.empty());
    g2d_surface_release(target);
    g2d_surface_release(source);
    printf("PASS NVIDIA 1080p %s %s with upload=%u display=%u checkpoint=%u CE submissions\n",
           native ? "direct scanout" : "hybrid scanout",
           staging_only ? "small staging" : memory == TransferMemory::Fragmented ? "fragmented staging" : "wide staging",
           transfers, present, transfers);
}

struct PaintOutput
{
    const Model &model;

    const Bytes &visible_scanout() const { return model.console; }
};

void first_paint_patch(const G2DSurfaceDesc &display, const PaintOutput &output, const char *name, bool combine_uploads)
{
    const G2DRect full{0, 0, display.width, display.height};
    const G2DRect patch{29, 19, 73, 44}, crop{0, 0, patch.width, patch.height};
    const G2DRect draw{0, 23, display.width, display.height - 23}, excluded{0, 0, 24, display.height};
    const G2DRect stripe{100, 19, 2, 44};
    const G2DColor original{4, 45, 84, 255}, desktop{11, 29, 71, 255}, fill{34, 99, 201, 128};
    const G2DColor edge{191, 79, 37, 110};
    const G2DSurfaceDesc layout{display.width, display.height, uint64_t(display.width) * 4 + 12,
                                G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    Bytes host(layout.stride_bytes * layout.height);
    G2DSurfaceView target{layout, host.data(), host.size(), G2D_ACCESS_READ_WRITE};
    assert(g2d_fill_rect(&target, &full, original) == G2D_OK);
    const G2DSurfaceDesc bitmap_desc{12, 8, 56, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    Bytes bitmap_bytes(bitmap_desc.stride_bytes * bitmap_desc.height, 0xc4);
    G2DSurfaceView bitmap{bitmap_desc, bitmap_bytes.data(), bitmap_bytes.size(), G2D_ACCESS_READ_WRITE};
    const G2DRect area{2, 1, 9, 6}, sample{3, 2, 4, 4};
    assert(g2d_fill_rect(&bitmap, &sample, {17, 208, 66, 0x59}) == G2D_OK);

    PaintBatch *batch{};
    constexpr unsigned fills = 2 * G2D_MAX_COMMANDS + 13;
    G2DDeviceStats before{}, recorded{}, painted{}, shown{};
    assert(g2d_device_stats(&before) == G2D_OK);
    for (unsigned i = 0; i < G2D_MAX_COMMANDS; ++i)
        assert(paint_batch_fill(&batch, target, draw, fill, true));
    for (unsigned i = G2D_MAX_COMMANDS; i < fills; ++i)
        assert(paint_batch_fill(&batch, target, stripe, edge, true));
    assert(paint_batch_fill(&batch, target, excluded, {108, 31, 19, 201}, true));

    Bytes raw(crop.width * crop.height * 4);
    G2DSurfaceView painted_reference{};
    assert(g2d_view_init_packed(&painted_reference, raw.data(), crop.width, crop.height, G2D_RGBA8888,
                                G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_fill_rect(&painted_reference, &crop, original) == G2D_OK);
    const G2DRect visible_fill{0, 4, crop.width, crop.height - 4};
    assert(g2d_fill_rect(&painted_reference, &visible_fill, fill) == G2D_OK);
    const G2DRect visible_stripe{stripe.x - patch.x, stripe.y - patch.y, stripe.width, stripe.height};
    assert(g2d_fill_rect(&painted_reference, &visible_stripe, edge) == G2D_OK);
    uint32_t bitmap_commands = 0, bitmap_pixels = 0;
    const auto record_bitmap = [&](int32_t x, int32_t y, const G2DRect &rect, uint32_t type, uint32_t mode) {
        const G2DOperation op{type, mode, &painted_reference, &bitmap, rect, x, y, {}, 0};
        assert(g2d_execute(&op) == G2D_OK);
        assert(paint_batch_image(&batch, target, patch.x + x, patch.y + y, bitmap, rect, type, mode, true));
        ++bitmap_commands;
        bitmap_pixels += rect.width * rect.height;
    };
    record_bitmap(-3, -1, area, G2D_OP_BLIT, G2D_COPY_RGBA);
    record_bitmap(30, 13, area, G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER);
    // Equal heights allow a tight row despite different widths. The first
    // small image crosses the publication edge and must still share the row.
    constexpr uint32_t widths[]{3, 4, 5, 7};
    for (uint32_t index = 0; index < 8; ++index)
    {
        const G2DRect icon{1, 1, widths[index % 4], 6};
        assert(g2d_fill_rect(&bitmap, &icon, {uint8_t(7 + index * 19), 83, uint8_t(29 + index), 0x77}) == G2D_OK);
        record_bitmap(index ? int32_t(index * 6) : -2, 24, icon, G2D_OP_BLIT, G2D_COPY_RGBA);
    }
    // Equal widths form a second strip. The opaque source has the same
    // dimensions and byte order as one member but stays a separate upload.
    bitmap.desc.format = G2D_RGBA8888;
    bitmap.desc.alpha_mode = G2D_ALPHA_OPAQUE;
    record_bitmap(44, 9, {0, 1, 5, 3}, G2D_OP_BLIT, G2D_COPY_RGBA);
    bitmap.desc.alpha_mode = G2D_ALPHA_STRAIGHT;
    for (uint32_t index = 0; index < 4; ++index)
    {
        const G2DRect mask{1, 0, 5, 3 + index};
        assert(g2d_fill_rect(&bitmap, &mask, {29, uint8_t(27 + index * 23), 109, uint8_t(51 + index * 29)}) == G2D_OK);
        record_bitmap(10 + int32_t(index) * 5, 17, mask, G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER);
    }
    memset(bitmap_bytes.data(), 0xf5, bitmap_bytes.size());

    assert(g2d_device_stats(&recorded) == G2D_OK && recorded.native_batches == before.native_batches &&
           recorded.downloads == before.downloads && recorded.uploads == before.uploads);
    G2DSurface *image = nullptr;
    G2DRect actual{};
    const uint32_t before_copy = output.model.writes;
    assert(paint_batch_complete_device(batch, target, &image, &patch, nullptr, &actual, combine_uploads) == G2D_OK);
    const uint32_t uploads = combine_uploads ? 5 : bitmap_commands + 1;
    const uint32_t copy_submissions = output.model.writes - before_copy;
    assert(copy_submissions == uploads);
    assert(actual.x == 0 && actual.y == 0 && actual.width == patch.width && actual.height == patch.height);
    assert(g2d_device_stats(&painted) == G2D_OK);
    assert(painted.native_batches == before.native_batches + 3 &&
           painted.native_commands == before.native_commands + fills + bitmap_commands &&
           painted.uploads == before.uploads + uploads);
    const uint32_t uploaded_pixels = bitmap_pixels + crop.width * crop.height - (combine_uploads ? 2 * 6 : 0);
    assert(painted.upload_bytes == before.upload_bytes + 4 * uploaded_pixels);
    paint_batch_destroy(batch);

    // The CPU sheet supplies original pixels outside the retained image. Inside
    // the patch the immutable GPU pixels are blended over the desktop once.
    gpu::ManagedCompositor compositor;
    assert(compositor.begin_gpu_async(display.width, display.height, display.format) == G2D_OK);
    assert(compositor.fill(full, original) == G2D_OK && compositor.fill(patch, desktop) == G2D_OK);
    assert(compositor.composite_surface(patch.x, patch.y, image, crop, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    G2DSurface *scene{};
    for (unsigned attempt = 0;; ++attempt)
    {
        assert(attempt < 1000);
        const auto status = compositor.finish_gpu(&scene);
        if (status == G2D_OK) break;
        assert(status == G2D_PENDING && !scene);
        g2d_platform_sleep(1000000);
    }
    Bytes expected = output.visible_scanout();
    G2DSurfaceView reference{display, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    assert(g2d_fill_rect(&reference, &full, original) == G2D_OK && g2d_fill_rect(&reference, &patch, desktop) == G2D_OK);
    assert(g2d_composite(&reference, patch.x, patch.y, &painted_reference, &crop, G2D_BLEND_SOURCE_OVER) == G2D_OK);
    G2DFence *present{};
    assert(g2d_submit_present(scene, nullptr, 0, &present) == G2D_OK);
    assert(g2d_fence_wait(present, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
    assert(output.visible_scanout() == expected);
    assert(g2d_device_stats(&shown) == G2D_OK && shown.native_commands == painted.native_commands + 3 &&
           shown.uploads == painted.uploads && shown.downloads == before.downloads);
    g2d_fence_release(present);
    g2d_surface_release(scene);
    g2d_surface_release(image);
    assert(compositor.close() == G2D_OK);
    std::printf("PASS %s first partial Paint: merged=%u batches=3 paint_commands=%u scene_commands=3 "
                "copy_submissions=%u upload_bytes=%u compared_pixels=%u mismatches=0 downloads=0\n",
                name, unsigned(combine_uploads), fills + bitmap_commands, copy_submissions, 4 * uploaded_pixels,
                display.width * display.height);
}

void product_paint(GspArchitecture architecture, uint32_t format, bool native, const char *name)
{
    Model model(Case::GrDesktop, architecture);
    active = &model;
    constexpr uint32_t width = 193, height = 97, pitch = 832, bytes = pitch * height;
    constexpr uint32_t mapped = (bytes + kPageBytes - 1) & ~(kPageBytes - 1);
    model.console.assign(mapped, 0x31);
    model.console.front() ^= 0x10;
    model.console_base = model.ver2() ? 0 : 0x10000;
    const G2DSurfaceDesc display{width, height, pitch, format, G2D_ALPHA_STRAIGHT};
    const ConsoleScanout alias = native ? ConsoleScanout{{model.console_base, mapped}} : ConsoleScanout{};
    const Scanout output{{display, model.console.data(), bytes, G2D_ACCESS_READ_WRITE}, alias};
    GspSession session{};
    model.initialize(session);
    session.console_base = alias.pages.physical;
    session.console_bytes = alias.pages.bytes;
    NvidiaCopyBackend backend;
    BootResult compute{};
    const BootRegisters io{&model, Model::read_register, Model::write_register};
    // This event must not consume the buffer for the synchronous GR query reply.
    model.xid(154);
    assert(backend.initialize(io, session, &compute, output).result.status == G2D_OK && compute.status == G2D_OK);
    assert(backend.configure_display(output).status == G2D_OK && backend.native_display() == native);
    assert(backend.install() == G2D_OK && (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS));

    model.xid(92);
    PaintOutput pixels{model};
    worker_context = false;
    paint_application = true;
    first_paint_patch(display, pixels, name, false);
    first_paint_patch(display, pixels, name, true);
    verify_gpu_paint_batch_frames(pixels, display, name, [] { g2d_platform_sleep(1000000); });
    verify_gpu_live_draws(name);
    verify_gpu_disjoint_composites(name);
    verify_gpu_aliased_copies(name);
    paint_application = false;
    worker_context = true;
    assert(session.can_submit());
    assert(g2d_unregister_driver(&backend) == G2D_OK && model.rm_freed && model.dma.empty());
}

void deferred_console_output(GspArchitecture architecture, ConsoleRoute route, uint32_t first_pixel_offset = 0)
{
    const bool matching = route != ConsoleRoute::Different;
    const bool corrupt = route == ConsoleRoute::Corrupted;
    const bool remapped = route == ConsoleRoute::Remapped;
    Model model(Case::GrDesktop, architecture);
    active = &model;
    constexpr uint32_t width = 96, height = 48, pitch = width * 4 + 16;
    constexpr uint32_t bytes = pitch * height;
    const uint32_t mapped = (first_pixel_offset + bytes + kPageBytes - 1) & ~(kPageBytes - 1);
    constexpr G2DRect full{0, 0, width, height};
    const G2DSurfaceDesc layout{width, height, width * 4, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc monitor{width, height, pitch, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    const Bytes initial(mapped, 0x31);
    model.console = initial;
    model.console_base = model.ver2() ? 0 : 0x10000;
    auto unrelated = initial;
    auto &visible = matching ? model.console : unrelated;
    auto expected = initial;
    G2DSurfaceView reference{};
    assert(g2d_surface_wrap(&reference, &monitor, expected.data() + first_pixel_offset, bytes,
                            G2D_ACCESS_READ_WRITE) == G2D_OK);

    GspSession session{};
    model.initialize(session);
    GpuPciDevice pci{};
    pci.bars[1] = {0xd0000000, kMaxScanoutBytes, 1};
    const uint64_t gop = pci.bars[1].address + model.console_base + first_pixel_offset;
    ConsoleScanout console{};
    uint64_t reserved = 0;
    assert(plan_console(pci, gop, bytes, true, console, reserved).status == G2D_OK);
    assert(console.pages.physical == model.console_base && console.pages.bytes == mapped);
    assert(console.first_pixel_offset == first_pixel_offset);
    session.console_base = model.console_base;
    session.console_bytes = reserved - model.console_base;
    const Scanout output{{monitor, visible.data() + first_pixel_offset, bytes, G2D_ACCESS_READ_WRITE}, console};
    NvidiaCopyBackend backend;
    BootResult gr{};
    const auto probe = backend.initialize({&model, Model::read_register, Model::write_register}, session, &gr, output);
    assert(probe.result.status == G2D_OK && gr.status == G2D_OK);
    const auto configured = backend.configure_display(output);
    assert(configured.status == G2D_OK && !strcmp(configured.stage, "scanout-console-deferred"));
    assert(!backend.native_display() && visible == initial);
    assert(backend.install() == G2D_OK && (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS));

    G2DSurface *surface = nullptr;
    assert(g2d_surface_create_device_target(&layout, &surface) == G2D_OK);
    const auto make_fill = [&](G2DRect rect, G2DColor color) {
        return G2DCommand{sizeof(G2DCommand), G2D_OP_FILL, 0, surface, nullptr, rect, 0, 0, color, 0};
    };
    const auto present_device_frame = [&](G2DStatus status) {
        const uint32_t submits = model.writes;
        G2DFence *fence = nullptr;
        assert(g2d_submit_present(surface, nullptr, 0, &fence) == G2D_OK && fence);
        drain(fence, status, 0);
        if (status == G2D_OK) assert(visible == expected);
        if (!matching) assert(model.console == initial);
        return model.writes - submits;
    };
    const auto present_frame = [&](const G2DCommand *fills, uint32_t count, G2DStatus status) {
        for (uint32_t i = 0; i < count; ++i)
            assert(g2d_fill_rect(&reference, &fills[i].rect, fills[i].color) == G2D_OK);
        drain(device_frame(fills, count), G2D_OK, count);
        return present_device_frame(status);
    };
    const auto present = [&](G2DRect rect, G2DColor color) {
        const auto fill = make_fill(rect, color);
        return present_frame(&fill, 1, G2D_OK);
    };

    // A flat but complete GPU frame reaches the firmware mapping. The next
    // frame paints a central witness before the retry deadline has elapsed.
    assert(present(full, {15, 32, 66, 255}) == 2);
    assert(!backend.native_display() && model.display_messages == 1 && !model.console_probe_messages);
    assert(strstr(model.display_log, "first-present mode=hybrid"));
    assert(present({45, 23, 5, 2}, {7, 110, 200, 255}) == 1);
    assert(!backend.native_display() && !model.console_probe_messages);

    model.now.fetch_add(250000000);
    assert(present({6, 9, 2, 3}, {80, 25, 16, 255}) == 2);
    assert(backend.native_display() == matching && model.console_probe_messages == 1);
    assert(strstr(model.console_probe_log, matching ? "stage=scanout-console status=0" :
                                                     "stage=scanout-probe-pixels status=-2"));
    assert(model.display_messages == 1);

    // The first direct update consists of disjoint damage. Corrupt only the
    // second rectangle, so comparing the first would falsely publish success.
    model.now.fetch_add(250000000);
    constexpr G2DRect second{62, 40, 5, 4};
    const G2DCommand damage[]{make_fill({17, 35, 3, 2}, {200, 9, 50, 255}),
                              make_fill(second, {13, 180, 41, 255}),
                              make_fill({7, 29, 1, 1}, {30, 160, 70, 255}),
                              make_fill({4, 8, 1, 1}, {150, 5, 22, 255}),
                              make_fill({12, 24, 1, 1}, {160, 5, 22, 255}),
                              make_fill({47, 15, 1, 1}, {170, 5, 22, 255}),
                              make_fill({77, 21, 1, 1}, {180, 5, 22, 255}),
                              make_fill({86, 37, 1, 1}, {190, 5, 22, 255})};
    static_assert(std::size(damage) == G2D_DISPLAY_MAX_REGIONS);
    const uint32_t count = corrupt ? 2 : G2D_DISPLAY_MAX_REGIONS;
    if (corrupt)
        model.corrupt_copy_address = kCopyScanoutVa + first_pixel_offset +
                                     uint64_t(second.y) * pitch + uint64_t(second.x) * 4;
    if (remapped) model.console_alias = model.console;
    const auto status = corrupt ? G2D_DEVICE_LOST : G2D_OK;
    const uint32_t submits = remapped ? 5 : corrupt ? 3 : matching ? 2 : 1;
    assert(present_frame(damage, count, status) == submits);
    assert(model.corrupt_copy_address == UINT64_MAX);
    assert(model.display_messages == (remapped ? 3U : matching ? 2U : 1U) && model.console_probe_messages == 1);
    if (remapped)
    {
        assert(!backend.native_display() && model.console_alias == expected);
        assert(strstr(model.previous_display_log, "mode=console") &&
               strstr(model.previous_display_log, "stage=scanout-frame-alias status=-2"));
        assert(strstr(model.display_log, "mode=hybrid") && strstr(model.display_log, "stage=scanout-frame status=0"));
        const uint64_t required = G2D_CAP_COMPOSITE | G2D_CAP_PRESENT_REGIONS;
        assert((g2d_driver_capabilities() & required) == required && !model.rm_freed);

        // Blend a translucent layer over the already resident target. Only
        // the layer itself needs a CPU upload after the output route changed.
        const auto last_alias = model.console_alias;
        const G2DSurfaceDesc layer_layout{9, 8, 36, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
        const G2DRect layer_rect{0, 0, 9, 8};
        G2DSurface *layer = nullptr;
        G2DSurfaceMap map{};
        assert(g2d_surface_create(&layer_layout, &layer) == G2D_OK);
        assert(g2d_cpu_begin(layer, G2D_ACCESS_READ_WRITE, &map) == G2D_OK);
        assert(g2d_fill_rect(&map.view, &layer_rect, {20, 130, 24, 103}) == G2D_OK);
        const G2DOperation reference_blend{G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, &reference, &map.view,
                                           layer_rect, 22, 5, {}, 0};
        assert(g2d_execute(&reference_blend) == G2D_OK);
        assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
        const G2DCommand blend{sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER,
                               surface, layer, layer_rect, 22, 5, {}, 0};
        G2DDeviceStats before{}, after{};
        assert(g2d_device_stats(&before) == G2D_OK);
        drain(device_frame(&blend, 1), G2D_OK, 1);
        assert(present_device_frame(G2D_OK) == 1 && model.console_alias == last_alias);
        assert(g2d_device_stats(&after) == G2D_OK && after.downloads == before.downloads &&
               after.upload_bytes - before.upload_bytes == 9 * 8 * 4);
        g2d_surface_release(layer);
    }
    else if (matching)
    {
        assert(strstr(model.display_log, "first-present mode=console") &&
               strstr(model.display_log, "region=17,35,3,2"));
        assert(strstr(model.display_log, corrupt ? "stage=scanout-frame-pixels status=-5 detail=0x28003e" :
                                                  "stage=scanout-frame status=0 detail=0x70"));
        assert(strstr(model.display_log, corrupt ? "regions=2" : "regions=8"));
    }
    if (!corrupt && !remapped) assert(present({22, 5, 9, 8}, {20, 130, 24, 255}) == 1);
    assert(g2d_unregister_driver(&backend) == G2D_OK && model.rm_freed && model.dma.empty());
    g2d_surface_release(surface);
}

void rejected_graphics(Case scenario, const char *stage, G2DStatus status,
                        GspArchitecture architecture = GspArchitecture::Blackwell)
{
    Model m(scenario, architecture);
    active = &m;
    GspSession session{};
    m.initialize(session);
    m.hold_gr = scenario == Case::GrLateFence;
    NvidiaCopyBackend backend;
    BootResult gr{};
    const auto copy = backend.initialize({&m, Model::read_register, Model::write_register}, session, &gr);
    assert(copy.result.status == G2D_OK && copy.verified_words == 1024);
    if (strcmp(gr.stage, stage) || gr.status != status)
        fprintf(stderr, "Expected GR %s/%d, got %s/%d\n", stage, status, gr.stage, gr.status);
    assert(!strcmp(gr.stage, stage) && gr.status == status);
    if (scenario == Case::GrFaultBehindNotification)
    {
        // GR completed physically, but no readback should use pixels from the faulted worker.
        assert(gr.detail == 0x1004 && m.gr_writes == 1 && m.gr_submitted == 1 && m.writes == 4);
        assert(!session.transport_failed && session.fault_event == gr.detail && !gr.published && m.dma.size() == 4);
        assert((m.freed == std::vector<uint32_t>{0xc1230000, 0xc1e00004}));
        assert(backend.install() == G2D_DEVICE_LOST && backend.stop().status == G2D_OK);
        assert(m.rm_freed && m.dma.empty());
        return;
    }
    if (scenario == Case::GrRootFaultWithReply || scenario == Case::GrScheduleFaultWithReply)
    {
        assert(gr.detail == 0x1004 && !m.gr_writes && m.writes == 3);
        assert(!session.transport_failed && session.fault_event == gr.detail && !gr.published && m.dma.size() == 4);
        assert((m.freed == std::vector<uint32_t>{0xc1230000, 0xc1e00004}));
        assert(backend.install() == G2D_DEVICE_LOST && backend.stop().status == G2D_OK);
        assert(m.rm_freed && m.dma.empty());
        return;
    }
    if (scenario == Case::GrPromoteTimeout)
    {
        assert(session.transport_failed && gr.published && m.freed.empty() && m.dma.size() == 7);
        assert(backend.install() == G2D_DEVICE_LOST && backend.stop().status == G2D_DEVICE_LOST);
        assert(m.freed.empty() && m.dma.size() == 7);
        for (const auto &buffer : m.dma)
            free(buffer.data); // The emulated device is powered off.
        return;
    }
    if (scenario == Case::GrLateFence)
    {
        assert(gr.published && m.freed.empty() && m.dma.size() == 7);
        assert(backend.install() == G2D_DEVICE_LOST && backend.stop().status == G2D_TIMED_OUT);
        assert(m.freed.empty() && m.dma.size() == 7);
        m.gr_launch();
        assert(backend.stop().status == G2D_OK && m.dma.empty());
        return;
    }
    assert(!gr.published && !session.transport_failed && m.dma.size() == 4);
    assert(backend.install() == G2D_OK && g2d_driver_capabilities() == (G2D_CAP_FILL | G2D_CAP_BLIT));
    assert(g2d_unregister_driver(&backend) == G2D_OK && m.rm_freed && m.dma.empty());
}
enum class OutputBindingChange
{
    Before, Sequencer, AfterDirect, AfterReadback, LegacyBlock, Transport,
    HybridBar, HybridDecode, HybridPower, HybridIdentity
};

void output_binding_loss(OutputBindingChange change)
{
    const bool hybrid = change >= OutputBindingChange::HybridBar;
    const bool readback = change == OutputBindingChange::AfterReadback || hybrid;
    const auto arch = change == OutputBindingChange::LegacyBlock ? GspArchitecture::Ada : GspArchitecture::Blackwell;
    Model model(Case::GrDesktop, arch);
    active = &model;
    constexpr uint32_t width = 53, height = 29, pitch = 256;
    constexpr uint32_t visible_bytes = pitch * height;
    constexpr uint32_t mapped_bytes = (visible_bytes + kPageBytes - 1) & ~(kPageBytes - 1);
    constexpr G2DRect full{0, 0, width, height};
    const G2DSurfaceDesc layout{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc monitor{width, height, pitch, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    model.console.assign(mapped_bytes, 0x29);
    model.console[0] ^= 0x80; // Read-only proof has more than one color.
    if (readback && !hybrid) model.console_alias.assign(mapped_bytes, 0x84);
    model.console_base = 0x39000;
    GspSession session{};
    model.initialize(session);
    ConsoleScanout alias{};
    if (hybrid)
    {
        auto owner = display_pci(0x8086, 0x7d67, 2, 0);
        owner.cookie = &model.gop_pci_config;
        owner.bars[2] = {0x280000000ULL, 128U << 20, 1};
        session.hybrid_gop = {owner, 2};
        model.gop_pci_config[0] = 0x7d678086;
        model.gop_pci_config[1] = (1U << 20) | 2U; // Memory decode and PM capability.
        model.gop_pci_config[0x18 / 4] = 0x80000004;
        model.gop_pci_config[0x1c / 4] = 2;
        model.gop_pci_config[0x34 / 4] = 0x40;
        model.gop_pci_config[0x40 / 4] = 1;
    }
    else
    {
        session.console_bytes = 0x40000;
        alias.pages = {model.console_base, mapped_bytes};
    }
    const Scanout output{{monitor, model.console.data(), visible_bytes, G2D_ACCESS_READ_WRITE}, alias};
    const BootRegisters io{&model, Model::read_register, Model::write_register, Model::bar_bytes};
    NvidiaCopyBackend backend;
    BootResult graphics{};
    assert(backend.initialize(io, session, &graphics, output).result.status == G2D_OK && graphics.status == G2D_OK);
    assert(backend.configure_display(output).status == G2D_OK && backend.native_display() == !readback);
    assert(backend.install() == G2D_OK);

    G2DSurface *scene = nullptr;
    assert(g2d_surface_create_device_target(&layout, &scene) == G2D_OK);
    const auto draw = [&](G2DColor color) {
        const G2DCommand cmd{sizeof(G2DCommand), G2D_OP_FILL, 0, scene, nullptr, full, 0, 0, color, 0};
        G2DFence *fence{};
        assert(g2d_submit_device_frame(&cmd, 1, nullptr, 0, &fence) == G2D_OK);
        assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS) == G2D_OK);
        G2DFenceInfo info{};
        assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == 1 && !info.cpu_commands);
        g2d_fence_release(fence);
    };
    draw({39, 137, 55, 255});
    assert(g2d_present_surface(scene) == G2D_OK);
    const auto visible = model.console;
    const auto original_config = model.pci_config;
    const auto original_gop_config = model.gop_pci_config;
    const auto doorbells = model.writes;
    const auto previous_rm_replies = model.freed.size();
    draw({200, 81, 73, 255});
    const bool submitted = change == OutputBindingChange::AfterDirect || change == OutputBindingChange::AfterReadback ||
                           change == OutputBindingChange::HybridBar;
    if (submitted && !hybrid) model.move_bar1_on_ce = true;
    if (change == OutputBindingChange::HybridBar) model.move_gop_bar_on_ce = true;
    if (change == OutputBindingChange::HybridDecode) model.gop_pci_config[1] &= ~2U;
    if (change == OutputBindingChange::HybridPower) model.gop_pci_config[0x44 / 4] = 3;
    if (change == OutputBindingChange::HybridIdentity) model.gop_pci_config[0] = __UINT32_MAX__;
    if (change == OutputBindingChange::Before) ++model.pci_config[Model::bar1_high_config];
    if (change == OutputBindingChange::Sequencer)
    {
        model.move_bar1_on_sequence = true;
        model.sequence({0, Model::sequence_register, 7});
    }
    if (change == OutputBindingChange::LegacyBlock) model.bar1_block = 1U << 31;
    if (change == OutputBindingChange::Transport) model.pci_config[Model::bar0_config] += Model::bar_bytes;
    assert(g2d_present_surface(scene) == G2D_DEVICE_LOST);
    assert(model.writes == doorbells + unsigned(submitted));
    assert(backend.firmware_output_status() == G2D_DEVICE_LOST);
    if (change != OutputBindingChange::AfterDirect) assert(model.console == visible);
    if (change == OutputBindingChange::Transport)
        assert(model.freed.size() == previous_rm_replies && !model.dma.empty());
    if (hybrid)
    {
        const char *stage = change == OutputBindingChange::HybridBar ? "scanout-gop-pci-bar" :
                            change == OutputBindingChange::HybridDecode ? "scanout-gop-pci-decode" :
                            change == OutputBindingChange::HybridPower ? "scanout-gop-pci-power" :
                            "scanout-gop-pci-identity";
        assert(model.binding_log.find(stage) != std::string::npos);
        assert(model.binding_log.find("dma=retained") != std::string::npos);
    }
    model.pci_config = original_config;
    model.gop_pci_config = original_gop_config;
    model.bar1_block = 0;
    assert(backend.firmware_output_status() == G2D_OK);
    assert(g2d_unregister_driver(&backend) == G2D_OK && model.rm_freed && model.dma.empty());
    g2d_surface_release(scene);
    printf("PASS NVIDIA stale console binding case=%d CE submissions=%u\n", int(change), model.writes - doorbells);
}
} // namespace

extern "C" void *__real_malloc(size_t bytes);

extern "C" void *__wrap_malloc(size_t bytes)
{
    if (scanout_heap_limit != size_t(-1))
    {
        scanout_heap_requested = std::max(scanout_heap_requested, bytes);
        if (bytes > scanout_heap_limit) return nullptr;
    }
    return __real_malloc(bytes);
}

void write_serial_fmt(const char *, ...) {}
void write_serial_string(const char *text)
{
    assert(inventory);
    inventory->reports += text;
}

extern "C" G2DStatus gpu_pci_device(uint32_t index, GpuPciDevice *device)
{
    assert(inventory && device);
    if (index >= inventory->devices.size()) return G2D_INVALID;
    *device = inventory->devices[index];
    return G2D_OK;
}
extern "C" G2DStatus gpu_mmio_map(const GpuPciDevice *, uint32_t, uint64_t, uint64_t, void **) { abort(); }
vfs_node_t vfs_open(const char *) { abort(); }
int vfs_close(vfs_node_t) { abort(); }
size_t vfs_read(vfs_node_t, void *, size_t, size_t) { abort(); }
size_t create_kernel_worker(void *entry, void *argument, const char *name)
{
    assert(inventory && !inventory->workers && entry && !argument && !strcmp(name, "nvidia-gsp"));
    ++inventory->workers;
    return 0;
}

extern "C" uint64_t gpu_now_ns() { return active->now; }
extern "C" void gpu_sleep_ns(uint64_t ns)
{
    active->now += active->delay_next_sleep ? active->delay_next_sleep : ns;
    active->delay_next_sleep = 0;
    if (active->expose_status_at) active->expose_status();
    if (active->expose_command_read_at && active->now >= active->expose_command_read_at)
        active->expose_command_read();
}
void graphics_diagnostics_printf(const char *format, ...)
{
    char record[512];
    va_list arguments;
    va_start(arguments, format);
    const int count = vsnprintf(record, sizeof(record), format, arguments);
    va_end(arguments);
    assert(count > 0 && size_t(count) < sizeof(record));
    if (inventory)
    {
        inventory->reports += record;
        return;
    }
    if (strstr(record, "gpu nvidia: scanout-transfer ") == record)
    {
        active->transfer_log = record;
        return;
    }
    if (strstr(record, "gpu nvidia: output-binding ") == record)
    {
        active->binding_log = record;
        return;
    }
    constexpr char prefix[] = "gpu nvidia: deferred-console ";
    const bool probe = !strncmp(format, prefix, sizeof(prefix) - 1);
    char *output = probe ? active->console_probe_log : active->display_log;
    const size_t size = probe ? sizeof(active->console_probe_log) : sizeof(active->display_log);
    if (!probe) memcpy(active->previous_display_log, output, size);
    assert(size_t(count) < size);
    memcpy(output, record, count + 1);
    ++(probe ? active->console_probe_messages : active->display_messages);
}
extern "C" uint32_t gpu_pci_read32(const GpuPciDevice *device, uint32_t offset)
{
    assert(device && !(offset & 3) && offset < 256);
    if (inventory)
    {
        if (!offset) return (uint32_t(device->device) << 16) | device->vendor;
        assert(offset == 4);
        return 6;
    }
    if (device->cookie == &active->gop_pci_config) return active->gop_pci_config[offset / 4];
    assert(active == device->cookie);
    return active->pci_config[offset / 4];
}
extern "C" void gpu_pci_write32(const GpuPciDevice *, uint32_t, uint32_t) { abort(); }

bool g2d_platform_can_run() { return true; }
bool g2d_platform_is_worker() { return worker_context; }
void g2d_state_lock() { g2d_mutex.lock(); }
void g2d_state_unlock() { g2d_mutex.unlock(); }
uint64_t g2d_platform_now() { return gpu_now_ns(); }
void g2d_platform_sleep(uint64_t ns)
{
    if (paint_application && !worker_context)
    {
        // Paint waits as an application. Let the executor service that wait
        // with the worker's context and return control to the application.
        worker_context = true;
        gpu_sleep_ns(ns);
        const auto service = g2d_service();
        assert(service >= G2D_OK);
        worker_context = false;
    }
    std::this_thread::yield();
}

bool g2d_platform_wait_completion(uint32_t *, uint32_t, uint64_t)
{
    return false;
}

void g2d_platform_notify_completion(uint32_t *event)
{
    __atomic_fetch_add(event, 1U, __ATOMIC_RELEASE);
}

G2DStatus g2d_platform_start_worker() { return G2D_OK; }
void g2d_platform_notify_worker() {}

extern "C" G2DStatus gpu_dma_allocate(uint64_t bytes, GpuDmaBuffer *buffer)
{
    if (bytes == active->reject_dma_size || bytes == active->reject_dma_tail_size)
    {
        *buffer = {};
        return G2D_NO_MEMORY;
    }
    if (active->scheduled && active->reject_under_readback_pressure(ReadbackFailure::GrDmaAllocation))
    {
        *buffer = {};
        return G2D_NO_MEMORY;
    }
    const size_t length = (bytes + 4095) & ~size_t(4095);
    auto *data = aligned_alloc(4096, length);
    assert(data);
    memset(data, 0, length);
    *buffer = {active->next_physical, length, data};
    active->next_physical += length + 8192;
    active->dma.push_back(*buffer);
    return G2D_OK;
}

extern "C" void gpu_dma_release(GpuDmaBuffer *buffer)
{
    if (!buffer->data) return;
    auto &dma = active->dma;
    const auto it = std::find_if(dma.begin(), dma.end(), [&](const auto &b) { return b.data == buffer->data; });
    assert(it != dma.end());
    if (it - dma.begin() >= 4)
        assert(!active->graphics && !active->golden);
    else
        assert(!active->pdb || active->rm_freed);
    free(it->data);
    dma.erase(it);
    *buffer = {};
}

int main(int argc, const char **argv)
{
    const char *mode = argc == 2 ? argv[1] : "";
    if (!strcmp(mode, "desktop-selection"))
    {
        desktop_probe_selection();
        return 0;
    }
    if (!strcmp(mode, "scanout-binding"))
    {
        for (auto change : {OutputBindingChange::Before, OutputBindingChange::Sequencer,
                            OutputBindingChange::AfterDirect, OutputBindingChange::AfterReadback,
                            OutputBindingChange::LegacyBlock, OutputBindingChange::Transport})
            output_binding_loss(change);
        return 0;
    }
    if (!strcmp(mode, "hybrid-output-binding"))
    {
        for (auto change : {OutputBindingChange::HybridBar, OutputBindingChange::HybridDecode,
                            OutputBindingChange::HybridPower, OutputBindingChange::HybridIdentity})
            output_binding_loss(change);
        return 0;
    }
    if (!strcmp(mode, "display-restart"))
    {
        for (const auto arch : {GspArchitecture::Blackwell, GspArchitecture::Ada, GspArchitecture::Ampere,
                                GspArchitecture::Turing})
            for (const bool native : {false, true})
                display_output(native, false, arch, ReadbackFailure::None, QueueTraffic::Normal,
                               DisplayRecovery::Restart);
        display_output(false, false, GspArchitecture::Blackwell, ReadbackFailure::None, QueueTraffic::Normal,
                       DisplayRecovery::GspFault);
        display_output(false, false, GspArchitecture::Blackwell, ReadbackFailure::None, QueueTraffic::Normal,
                       DisplayRecovery::LateGspFault);
        puts("PASS NVIDIA refuses display restart after a latched GSP hardware fault");
        return 0;
    }
    if (!strcmp(mode, "display-restart-binding"))
    {
        display_output(false, false, GspArchitecture::Ada, ReadbackFailure::None, QueueTraffic::Normal,
                       DisplayRecovery::BindingChanged);
        display_output(true, false, GspArchitecture::Blackwell, ReadbackFailure::None, QueueTraffic::Normal,
                       DisplayRecovery::BindingChanged);
        return 0;
    }
    if (!strcmp(mode, "product-paint"))
    {
        product_paint(GspArchitecture::Blackwell, G2D_BGRA8888, true, "nvidia-blackwell-console");
        product_paint(GspArchitecture::Blackwell, G2D_RGBA8888, false, "nvidia-blackwell-hybrid");
        product_paint(GspArchitecture::Ada, G2D_RGBA8888, true, "nvidia-ada-console");
        product_paint(GspArchitecture::Ampere, G2D_BGRA8888, false, "nvidia-ampere-hybrid");
        product_paint(GspArchitecture::Turing, G2D_BGRA8888, true, "nvidia-turing-console");
        puts("PASS NVIDIA production Paint, resident managed composition and scanout");
        return 0;
    }
    if (!strcmp(mode, "surface-transfer"))
    {
        full_surface_transfers(false, TransferMemory::Fragmented, GspArchitecture::Blackwell);
        full_surface_transfers(false, TransferMemory::Fragmented, GspArchitecture::Ada);
        full_surface_transfers(false, TransferMemory::Contiguous, GspArchitecture::Blackwell);
        full_surface_transfers(true, TransferMemory::Contiguous, GspArchitecture::Blackwell);
        full_surface_transfers(false, TransferMemory::Compact, GspArchitecture::Blackwell);
        full_surface_transfers(true, TransferMemory::Compact, GspArchitecture::Ada);
        full_surface_transfers(true, TransferMemory::Contiguous, GspArchitecture::Ada);
        return 0;
    }
    if (!strcmp(mode, "fault-replay"))
    {
        desktop_gsp_fault_recovery();
        puts("PASS NVIDIA GSP fault, late fence, acknowledged RM releases and full CPU pixel replay");
        return 0;
    }
    if (!strcmp(mode, "busy-free"))
    {
        desktop_gsp_fault_recovery(true);
        puts("PASS NVIDIA retries acknowledged busy frees, retains DMA and completes CPU replay");
        return 0;
    }
    if (!strcmp(mode, "startup-busy-free"))
    {
        display_output(false, false, GspArchitecture::Blackwell, ReadbackFailure::GrPageDirectoryFreeBusy);
        display_output(true, false, GspArchitecture::Ada, ReadbackFailure::GrPageDirectoryFreeBusy);
        display_output(false, false, GspArchitecture::Blackwell, ReadbackFailure::GrPageDirectoryFreeStaysBusy);
        puts("PASS NVIDIA startup retries busy RM release before rebuilding GR and presenting resident frames");
        return 0;
    }
    if (!strcmp(mode, "copy-admission-pressure"))
    {
        display_output(false, false, GspArchitecture::Blackwell, ReadbackFailure::CopyPageDirectory);
        display_output(true, false, GspArchitecture::Ada, ReadbackFailure::CopyPageDirectory);
        puts("PASS NVIDIA retries full graphics with compact staging after copy PDB memory pressure");
        return 0;
    }
    if (!strcmp(mode, "command-backpressure"))
    {
        rm_command_backpressure();
        puts("PASS NVIDIA GSP command backpressure, shared deadline and acknowledged RM release");
        return 0;
    }
    if (!strcmp(mode, "gr-context-pm"))
    {
        desktop(G2D_BGRA8888, true, GspArchitecture::Blackwell);
        puts("PASS NVIDIA GR uses the advertised PM size and alignment across initialization and binding");
        return 0;
    }
    if (!strcmp(mode, "gr-context-optional"))
    {
        desktop(G2D_RGBA8888, true, GspArchitecture::Turing, true);
        puts("PASS NVIDIA GR mixed drawing and readback with unsupported optional contexts");
        return 0;
    }
    if (!strcmp(mode, "gr-context-fecs"))
    {
        desktop(G2D_BGRA8888, true, GspArchitecture::Blackwell);
        desktop(G2D_RGBA8888, true, GspArchitecture::Turing);
        puts("PASS NVIDIA FECS context promotion and coherent mappings for VER2 and VER3");
        return 0;
    }
    if (!strcmp(mode, "admission-fault"))
    {
        for (const auto architecture : {GspArchitecture::Blackwell, GspArchitecture::Ada,
                                        GspArchitecture::Ampere, GspArchitecture::Turing})
        {
            run(Case::PdbFaultWithReply, "gsp-fault", G2D_DEVICE_LOST, 0, false, architecture);
            run(Case::PdbFaultWithoutReply, "copy-set-pdb", G2D_TIMED_OUT, 0, true, architecture);
            run(Case::ScheduleFaultWithReply, "gsp-fault", G2D_DEVICE_LOST, 0, false, architecture);
            rejected_graphics(Case::GrRootFaultWithReply, "gsp-fault", G2D_DEVICE_LOST, architecture);
            rejected_graphics(Case::GrScheduleFaultWithReply, "gsp-fault", G2D_DEVICE_LOST, architecture);
        }
        puts("PASS NVIDIA CE and GR admission faults stop new work and preserve RM acknowledgement and DMA ownership");
        return 0;
    }
    if (!strcmp(mode, "idle-copy") || !strcmp(mode, "idle-gr"))
    {
        const bool graphics = !strcmp(mode, "idle-gr");
        for (const auto architecture : {GspArchitecture::Blackwell, GspArchitecture::Ada,
                                        GspArchitecture::Ampere, GspArchitecture::Turing})
            reject_fault_before_submission(graphics, architecture);
        reject_fault_before_submission(graphics, GspArchitecture::Blackwell, IdleFault::Xid);
        reject_fault_before_submission(graphics, GspArchitecture::Blackwell, IdleFault::TruncatedXid);
        printf("PASS NVIDIA %s retires draws across advisory Xids and blocks submissions on faults\n",
               graphics ? "GR" : "CE");
        printf("PASS NVIDIA %s services GSP register sequences before submission and fence retirement\n",
               graphics ? "GR" : "CE");
        if (!graphics)
        {
            reject_invalid_runtime_sequences();
            puts("PASS NVIDIA rejects over-budget or out-of-aperture sequences before any register write");
        }
        return 0;
    }
    const bool ampere = !strncmp(mode, "ampere", 6);
    const bool turing = !strncmp(mode, "turing", 6);
    const auto falcon_architecture = turing ? GspArchitecture::Turing :
                                     ampere ? GspArchitecture::Ampere : GspArchitecture::Ada;
    const char *const family = turing ? "Turing" : ampere ? "Ampere" : "Ada";
    if (!strcmp(mode, "ada-gr") || !strcmp(mode, "ampere-gr") || !strcmp(mode, "turing-gr"))
    {
        const auto architecture = falcon_architecture;
        rejected_graphics(Case::GrPromoteReject, "gr-golden-promote", G2D_DEVICE_LOST, architecture);
        rejected_graphics(Case::GrPromoteTimeout, "gr-golden-promote", G2D_TIMED_OUT, architecture);
        rejected_graphics(Case::GrPdeConflict, "gr-reserved-pde-conflict", G2D_DEVICE_LOST, architecture);
        rejected_graphics(Case::GrPixelMismatch, "gr-pixel-mismatch", G2D_DEVICE_LOST, architecture);
        rejected_graphics(Case::GrLateFence, "gr-fence", G2D_TIMED_OUT, architecture);
        rejected_graphics(Case::GrFaultBehindNotification, "gsp-fault", G2D_DEVICE_LOST, architecture);
        desktop(G2D_RGBA8888, true, architecture);
        desktop(G2D_BGRA8888, true, architecture);
        printf("PASS %s GR, SM%u QMD v%s native batches, local surface reuse and late DMA fences\n",
               family, turing ? 75U : ampere ? 86U : 89U, turing ? "2.2" : "3");
        return 0;
    }
    if (!strcmp(mode, "ada-scanout") || !strcmp(mode, "ampere-scanout") || !strcmp(mode, "turing-scanout"))
    {
        display_output(true, false, falcon_architecture);
        display_output(true, true, falcon_architecture);
        display_output(false, false, falcon_architecture);
        display_output(false, true, falcon_architecture);
        display_output(false, false, falcon_architecture, ReadbackFailure::ReadbackAllocation);
        deferred_console_output(falcon_architecture, ConsoleRoute::Same);
        printf("PASS %s console and hybrid one-submit frames, staging fallback, damage and pixel verification\n",
               family);
        return 0;
    }
    if (!strcmp(mode, "ada") || !strcmp(mode, "ampere") || !strcmp(mode, "turing"))
    {
        const auto architecture = falcon_architecture;
        ada_mapping_bounds();
        run(Case::Success, "copy-readback", G2D_OK, 2, false, architecture);
        run(Case::FullSubmitToken, "copy-readback", G2D_OK, 2, false, architecture);
        run(Case::NoDedicatedEngine, "copy-engine-select", G2D_UNSUPPORTED, 0, false, architecture);
        run(Case::PdbTimeout, "copy-set-pdb", G2D_TIMED_OUT, 0, true, architecture);
        run(Case::BadVector, "copy-submit-vector", G2D_DEVICE_LOST, 0, false, architecture);
        run(Case::FenceTimeout, "copy-fence", G2D_TIMED_OUT, 0, true, architecture);
        run(Case::PixelMismatch, "copy-pixel-mismatch", G2D_DEVICE_LOST, 2, false, architecture);
        desktop(G2D_RGBA8888, false, architecture);
        desktop(G2D_BGRA8888, false, architecture);
        printf("PASS %s VER2, CE/GPFIFO selection, resident batches, readback and late DMA fences\n",
               family);
        return 0;
    }
    if (!strcmp(mode, "resident-compaction"))
    {
        resident_compaction(GspArchitecture::Blackwell, true);
        resident_compaction(GspArchitecture::Ada, false);
        resident_compaction(GspArchitecture::Ampere, true);
        resident_compaction(GspArchitecture::Turing, false);
        return 0;
    }
    if (!strcmp(mode, "resident-compaction-late"))
    {
        resident_compaction(GspArchitecture::Blackwell, true, true);
        return 0;
    }
    if (!strcmp(mode, "console-alias"))
    {
        for (auto arch : {GspArchitecture::Blackwell, GspArchitecture::Ada, GspArchitecture::Ampere,
                          GspArchitecture::Turing})
            deferred_console_output(arch, ConsoleRoute::Remapped, 0x200);
        puts("PASS NVIDIA scanout alias recovery preserves the resident renderer on four architectures");
        return 0;
    }
    if (!strcmp(mode, "copy-notifications"))
    {
        copy_notification_queue();
        puts("PASS NVIDIA CE pixel self-test across GSP notifications and timeout before the doorbell");
        return 0;
    }
    if (!strcmp(mode, "present-notifications"))
    {
        display_output(true, false, GspArchitecture::Blackwell, ReadbackFailure::None, QueueTraffic::Burst);
        display_output(false, false, GspArchitecture::Ada, ReadbackFailure::None, QueueTraffic::Burst);
        reject_fault_before_submission(true, GspArchitecture::Blackwell, IdleFault::DeferredChannel);
        reject_fault_before_submission(true, GspArchitecture::Blackwell, IdleFault::DeferredTimeout);
        puts("PASS NVIDIA resident console and hybrid display across GSP notifications, exact pixels and damage");
        return 0;
    }
    if (!strcmp(mode, "delayed-status"))
    {
        copy_delayed_status();
        display_output(true, false, GspArchitecture::Blackwell, ReadbackFailure::None, QueueTraffic::DelayedReplay);
        display_output(false, false, GspArchitecture::Ada, ReadbackFailure::None, QueueTraffic::DelayedReplay);
        reject_fault_before_submission(true, GspArchitecture::Blackwell, IdleFault::DeferredReplay);
        puts("PASS NVIDIA delayed GSP reply, CE/GR work and exact scanout, with no launch after deferred fault");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "scanout"))
    {
        console_reservation_test();
        deferred_console_output(GspArchitecture::Blackwell, ConsoleRoute::Corrupted, 0x200);
        deferred_console_output(GspArchitecture::Blackwell, ConsoleRoute::Same, 0x200);
        display_output(true);
        display_output(false);
        display_output(true, true);
        display_output(false, true);
        display_output(false, false, GspArchitecture::Blackwell, ReadbackFailure::ReadbackFragmented);
        display_output(false, false, GspArchitecture::Blackwell, ReadbackFailure::ReadbackAllocation);
        display_output(false, false, GspArchitecture::Blackwell, ReadbackFailure::GrDmaAllocation);
        display_output(false, false, GspArchitecture::Blackwell, ReadbackFailure::GrRmAllocation);
        display_output(false, false, GspArchitecture::Blackwell, ReadbackFailure::GrPageDirectory);
        display_output(false, false, GspArchitecture::Blackwell, ReadbackFailure::GrPageDirectoryFreeError);
        deferred_console_output(GspArchitecture::Blackwell, ConsoleRoute::Same);
        deferred_console_output(GspArchitecture::Blackwell, ConsoleRoute::Different);
        puts("PASS NVIDIA first display validates every submitted damage rectangle after console takeover");
        puts("PASS NVIDIA GOP BAR1 placement, reservation boundaries, and direct and hybrid display");
        puts("PASS Blackwell console and hybrid one-submit frames, staging fallback, damage and late CE fences");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "gr"))
    {
        rejected_graphics(Case::GrInvalidLayout, "gr-context-buffer-bounds", G2D_UNSUPPORTED);
        rejected_graphics(Case::GrPromoteReject, "gr-golden-promote", G2D_DEVICE_LOST);
        rejected_graphics(Case::GrPromoteTimeout, "gr-golden-promote", G2D_TIMED_OUT);
        rejected_graphics(Case::GrPdeConflict, "gr-reserved-pde-conflict", G2D_DEVICE_LOST);
        rejected_graphics(Case::GrPixelMismatch, "gr-pixel-mismatch", G2D_DEVICE_LOST);
        rejected_graphics(Case::GrLateFence, "gr-fence", G2D_TIMED_OUT);
        rejected_graphics(Case::GrFaultBehindNotification, "gsp-fault", G2D_DEVICE_LOST);
        desktop(G2D_BGRA8888, true);
        puts("PASS Blackwell GSP GR context, mixed native G2D frames, CE handoff and shared DMA quarantine");
        return 0;
    }
    bounds();
    pixel_conformance();
    compute_packets();
    puts("PASS Blackwell integer pixel rules and SM120 QMD batches");
    run(Case::FifoCopyCaps, "copy-readback", G2D_OK, 2, false);
    run(Case::FifoCopyCapsUnknown, "copy-readback", G2D_OK, 2, false);
    run(Case::FifoCopyCapsTimeout, "copy-engine-caps", G2D_TIMED_OUT, 0, false);
    run(Case::Success, "copy-readback", G2D_OK, 2, false);
    run(Case::FullSubmitToken, "copy-readback", G2D_OK, 2, false);
    run(Case::NoDedicatedEngine, "copy-engine-select", G2D_UNSUPPORTED, 0, false);
    run(Case::FifoPaged, "copy-readback", G2D_OK, 2, false);
    run(Case::FifoPagedShared, "copy-engine-select", G2D_UNSUPPORTED, 0, false);
    run(Case::FifoPagedBadCount, "copy-fifo-table", G2D_DEVICE_LOST, 0, false);
    run(Case::FifoPagedOverLimit, "copy-fifo-table", G2D_UNSUPPORTED, 0, false);
    run(Case::RmAllocError, "copy-device", G2D_DEVICE_LOST, 0, false);
    run(Case::BadVideoRange, "copy-video-range", G2D_DEVICE_LOST, 0, false);
    run(Case::PdbTimeout, "copy-set-pdb", G2D_TIMED_OUT, 0, true);
    run(Case::BadVector, "copy-submit-vector", G2D_DEVICE_LOST, 0, false);
    run(Case::FenceTimeout, "copy-fence", G2D_TIMED_OUT, 0, true);
    run(Case::ChannelFault, "gsp-fault", G2D_DEVICE_LOST, 0, false);
    run(Case::FaultFreeTimeout, "gsp-fault", G2D_DEVICE_LOST, 0, true);
    run(Case::BrokenStatusQueue, "copy-gsp-queue", G2D_DEVICE_LOST, 0, true);
    run(Case::PixelMismatch, "copy-pixel-mismatch", G2D_DEVICE_LOST, 2, false);
    run(Case::FreeError, "copy-rm-free", G2D_DEVICE_LOST, 2, true);
    puts("PASS GSP stale replies and ordered hardware-fault delivery before batch completion");
    puts("PASS NVIDIA keeps DMA pinned across missing release replies and corrupt GSP messages");
    puts("PASS Blackwell GSP RM, VER3, GPFIFO, batched fill and blit, readback and DMA ownership");
    desktop(G2D_RGBA8888);
    desktop(G2D_BGRA8888);
    puts("PASS Blackwell ABI 3 resident frames, sparse upload, desktop checkpoints and late-fence recovery");
}
