#include "probe.h"
#include "vega10_backend.h"
#include "vega10_copy_test.h"
#include "vega10_memory.h"
#include "vega10_pixel_code.h"
#include "vega10_regs.h"
#include "vega10_sdma.h"
#include "gpu_region_read_cases.h"
#include "gpu_live_paint_cases.h"

#include <graphics/accel2d_device_frame.h>
#include <graphics/accel2d_display.h>
#include <fs/vfs/vfs.h>

#include <array>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
using namespace gpu::amd;
bool read_app_context;
unsigned display_proofs, display_samples;
int display_proof_status;
constexpr uint64_t kMiB     = 1ULL << 20;
constexpr uint64_t kAddress = 0x164000000ULL, kPhysical = 0x84000000ULL;
constexpr uint64_t kVramBase = 0x100000000ULL, kConsoleOffset = 64 * kMiB;
constexpr uint32_t kDcePlane = 0x3a1a, kDceStride = 0x200;
constexpr uint32_t kPspCtl = 0x16080, kPspWptr = 0x16083, kPspRingSizeReg = 0x16087;
constexpr uint32_t kSdma = 0x1260, kSdmaRb = 0x12e0, kSdmaWptrHigh = 0x12e6;
constexpr uint32_t kSelector = 0x2022, kMecControl = 0x208d, kRlcControl = 0xec00;
constexpr uint32_t kHqdActive = 0x3247, kHqdReadPointer = 0x324f, kHqdDequeue = 0x325d;
constexpr uint32_t kMecQueueBank = 4;

struct ProbeFixture
{
    std::vector<GpuPciDevice> pci;
    std::string reports;
    unsigned workers{};
};
ProbeFixture *probe_fixture{};

GpuPciDevice desktop_pci(uint16_t device, uint8_t slot)
{
    GpuPciDevice pci{};
    pci.vendor = 0x1002;
    pci.device = device;
    pci.bus = 3;
    pci.slot = slot;
    pci.class_code = 0x030000;
    pci.bars[0] = {0x80000000ULL + uint64_t(slot) * 256 * kMiB, 256 * kMiB, 1};
    pci.bars[2] = {0x30000000ULL + uint64_t(slot) * 32 * kMiB, 2 * kMiB, 1};
    pci.bars[5] = {0x70000000ULL + uint64_t(slot) * 4 * kMiB, 1 * kMiB, 1};
    return pci;
}

void check_probe(std::initializer_list<GpuPciDevice> devices, const GpuPciDevice *expected, VegaMode mode,
                 const char *reject = nullptr)
{
    ProbeFixture fixture{devices, {}, 0};
    for (auto &device : fixture.pci) device.cookie = &device;
    std::array<uint32_t, 80 * 32> pixels{};
    const FrameBufferConfig fb{reinterpret_cast<uint8_t *>(pixels.data()), 80, 64, 32, kBGRR};
    const auto physical = expected ? expected->bars[0].address + kConsoleOffset : 0xa0000000ULL;
    probe_fixture = &fixture;
    const bool scheduled = start_vega_probe(fb, physical, mode);
    probe_fixture = nullptr;
    assert(scheduled == (expected != nullptr) && fixture.workers == unsigned(expected != nullptr));
    if (expected)
    {
        char marker[112];
        snprintf(marker, sizeof(marker), "pci=0000:%02x:%02x.0 id=1002:%04x stage=probe-scheduled",
                 expected->bus, expected->slot, expected->device);
        assert(fixture.reports.find(marker) != std::string::npos);
    }
    if (reject) assert(fixture.reports.find(reject) != std::string::npos);
}

void test_pci_admission()
{
    const auto wx9100 = desktop_pci(0x6861, 1);
    const auto frontier = desktop_pci(0x6863, 2);
    const auto wx8200 = desktop_pci(0x6868, 3);
    const auto rx = desktop_pci(0x687f, 4);
    for (const auto &pci : {wx9100, frontier, wx8200, rx})
        for (auto mode : {VegaMode::Desktop, VegaMode::Compute, VegaMode::Copy})
            check_probe({pci}, &pci, mode);
    check_probe({wx9100, rx}, &rx, VegaMode::Desktop);
    check_probe({rx, frontier, wx8200}, &rx, VegaMode::Desktop);
    check_probe({wx9100, wx8200}, nullptr, VegaMode::Desktop, "reason=multiple-vega10-devices");
    const auto rx2 = desktop_pci(0x687f, 5);
    check_probe({rx, frontier, rx2}, nullptr, VegaMode::Desktop, "reason=multiple-vega10-devices");
    for (uint16_t id : {0x686c, 0x66af, 0x15dd})
        check_probe({desktop_pci(id, 1)}, nullptr, VegaMode::Desktop, "reason=no-vega10-device");
    auto no_doorbell = wx9100;
    no_doorbell.bars[2].memory = 0;
    check_probe({no_doorbell}, nullptr, VegaMode::Desktop, "stage=pci-bars");
    auto other_vendor = frontier;
    other_vendor.vendor = 0x10de;
    auto other_class = wx8200;
    other_class.class_code = 0x120000;
    check_probe({other_vendor, other_class}, nullptr, VegaMode::Desktop, "reason=no-vega10-device");
    puts("PASS Vega10 production admits workstation PCI functions and preserves RX Vega selection");
}

struct Model
{
    static Model                                          *active;
    std::vector<uint32_t>                                  vram;
    std::vector<uint32_t>                                  scanout;
    std::vector<uint32_t>                                  rom, rom_shadow;
    size_t                                                rom_position{};
    uint32_t                                              rom_shadow_maps{};
    std::unordered_map<uint32_t, uint32_t>                 regs;
    std::unordered_map<uint32_t, std::array<uint32_t, 56>> queues;
    VegaFirmwareLayout                                     firmware{};
    VegaFirmwareLayout                                     sdma[2]{};
    VegaFirmwareLayout                                     mec{}, rlc{};
    uint64_t                                               workspace_gpu{kAddress}, workspace_physical{kPhysical};
    uint64_t                                               time{}, sdma_rptr{};
    uint32_t command_writes{}, sdma_kicks{}, boot_writes{}, flushes{}, invalidate_count{};
    uint32_t packets{}, fills{}, copies{}, fences{};
    uint32_t last_flush{}, bad_psp{}, fail_sdma_submission{};
    bool     broken_pixel{}, ring_stopped{}, hdp_dirty{}, tmr{}, kernel_ring{};
    uint32_t mec_uploads{}, rlc_uploads{}, mec_kicks{}, mec_dispatches{}, mec_fences{}, last_mec_flush{};
    uint32_t mec_sequence{};
    uint64_t mec_rptr{}, mec_doorbell{};
    bool     stall_mec_rptr{}, stall_mec_drain{}, mec_drained{};

    explicit Model(uint64_t bytes = kVegaWorkspaceBytes) : vram(bytes / 4)
    {
        assert(!active);
        active        = this;
        regs[0x16063] = 0x80000000;
        regs[0x1285] = regs[0x1485] = 7;
    }
    ~Model()
    {
        active = nullptr;
    }

    VegaVram span()
    {
        return {vram.data(), workspace_gpu, vram.size() * 4};
    }
    VegaIo io()
    {
        return {this, [](void *p, uint32_t r) { return static_cast<Model *>(p)->read(r); },
                [](void *p, uint32_t r, uint32_t v) { static_cast<Model *>(p)->set(r, v); },
                [] { return active->time; }, [](uint64_t ns) { active->time += ns; }};
    }

    VegaMecDoorbell doorbell()
    {
        return {this, [](void *p, uint64_t pointer) { static_cast<Model *>(p)->run_mec(pointer); }};
    }

    uint32_t &hqd(uint32_t reg, uint32_t bank = kMecQueueBank)
    {
        return queues[bank].at(reg - 0x3245);
    }

    uint32_t &reg(uint32_t index)
    {
        return index >= 0x3245 && index <= 0x327c ? hqd(index, regs[kSelector]) : regs[index];
    }

    uint32_t read(uint32_t index)
    {
        if (index == vega10::kRomData)
            return rom_position < rom.size() ? rom[rom_position++] : UINT32_MAX;
        return reg(index);
    }

    uint32_t *memory(uint64_t address, uint32_t bytes)
    {
        assert((address & 3) == 0 && bytes && !(bytes & 3));
        if (address < workspace_gpu)
        {
            constexpr uint64_t start = kVramBase + kConsoleOffset;
            assert(address >= start && address - start <= scanout.size() * 4);
            assert(bytes <= scanout.size() * 4 - (address - start));
            return scanout.data() + (address - start) / 4;
        }
        assert(address - workspace_gpu <= vram.size() * 4 && bytes <= vram.size() * 4 - (address - workspace_gpu));
        return vram.data() + (address - workspace_gpu) / 4;
    }

    static uint64_t address(uint32_t lo, uint32_t hi)
    {
        return lo | (uint64_t(hi) << 32);
    }

    void publish_psp(uint32_t previous, uint32_t value)
    {
        assert(kernel_ring && flushes > last_flush);
        last_flush = flushes;
        assert(value == ((previous + 16) & 1023U));
        assert((previous & 15U) == 0);
        const uint64_t  ring  = address(regs[0x16085], regs[0x16086]);
        const uint32_t *frame = memory(ring + previous * 4, 64);
        assert(frame[2] == 0 && frame[5] == command_writes + 1);
        for (unsigned i = 6; i < 16; ++i)
            assert(frame[i] == 0);
        uint32_t *command = memory(address(frame[0], frame[1]), 4096);
        for (unsigned i : {0, 1, 3, 4, 5, 6, 13, 215, 216, 255})
            assert(command[i] == 0);
        ++command_writes;
        if (command[2] == 5)
        {
            assert(command_writes == 1 && address(command[7], command[8]) == workspace_gpu);
            assert(command[9] == 4 * kMiB && command[10] == 2 && address(command[11], command[12]) == workspace_physical);
            tmr = true;
        }
        else
        {
            assert(tmr && command[2] == 6);
            VegaPayload payload{};
            switch (command[10])
            {
            case 4:
                assert((regs[kMecControl] & 0x50000000U) == 0x50000000U && mec_uploads++ == 0);
                payload = mec.image;
                break;
            case 5:
                assert((regs[kMecControl] & 0x50000000U) == 0x50000000U && mec_uploads++ == 1);
                payload = mec.jump_table;
                break;
            case 8:
                assert(!(regs[kRlcControl] & 1) && rlc_uploads++ == 0);
                payload = rlc.image;
                break;
            case 9:
            case 10:
                assert(command_writes == command[10] - 7);
                payload = sdma[command[10] - 9].image;
                break;
            default: assert(false);
            }
            assert(payload.data && command[9] == payload.bytes);
            assert(!memcmp(payload.data, memory(address(command[7], command[8]), payload.bytes), payload.bytes));
            const uint64_t loaded = workspace_gpu + 0x40000U * (command_writes - 2);
            command[218]          = uint32_t(loaded);
            command[219]          = uint32_t(loaded >> 32);
        }
        if (bad_psp == 1) return;
        if (bad_psp == 2) command[216] = 0xbad0;
        if (bad_psp == 3 && command[2] == 6) command[219] = 0xff;
        *memory(address(frame[3], frame[4]), 4) = frame[5];
        hdp_dirty                               = true;
    }

    void run_sdma(uint64_t target)
    {
        assert(tmr && flushes > 0);
        const uint64_t ring = (uint64_t(regs[kSdma + 0x81]) << 8) | (uint64_t(regs[kSdma + 0x82]) << 40);
        assert(regs[kSdmaRb] == 29 && target > sdma_rptr && (target & 31) == 0);
        auto next = [&]() {
            assert(sdma_rptr < target);
            const uint32_t word  = *memory(ring + (sdma_rptr & 65535), 4);
            sdma_rptr           += 4;
            return word;
        };
        auto next_addr = [&]() {
            const uint32_t low = next(), high = next();
            return address(low, high);
        };
        while (sdma_rptr < target)
        {
            const uint32_t op = next();
            if (!op) continue;
            ++packets;
            if (op == 11)
            {
                const uint64_t dst   = next_addr();
                const uint32_t color = next(), bytes = next() + 1;
                auto          *out = memory(dst, bytes);
                for (uint32_t i = 0; i < bytes / 4; ++i)
                    out[i] = color;
                ++fills;
            }
            else if (op == 1)
            {
                const uint32_t bytes = next() + 1;
                assert(next() == 0);
                const uint64_t in = next_addr(), out = next_addr();
                memcpy(memory(out, bytes), memory(in, bytes), bytes);
                if (broken_pixel) *memory(out, 4) ^= 1;
                ++copies;
            }
            else
            {
                assert(op == 5);
                const uint64_t addr = next_addr();
                *memory(addr, 4)    = next();
                ++fences;
            }
        }
        regs[kSdma + 0x83] = uint32_t(sdma_rptr);
        regs[kSdma + 0x84] = uint32_t(sdma_rptr >> 32);
        regs[kSdma + 0x25] = 7;
        hdp_dirty          = true;
    }

    void run_mec(uint64_t target)
    {
        assert(tmr && mec_uploads == 2 && regs[kRlcControl] & 1);
        assert((regs[kMecControl] & 0x50000000U) == 0x10000000U && hqd(kHqdActive) == 1);
        assert((regs[0xde0] & 1) && regs[0x305c] == 24 && regs[0x305d] == 28 && (regs[0x30b8] & 2));
        assert(hqd(0x3254) == 0x40000018 && hqd(0x3256) == 0xc000090d && hqd(0x326d) == 0x80000000);
        assert(flushes > last_mec_flush && target > mec_rptr && !(target & 255));
        last_mec_flush = flushes;
        mec_doorbell   = target;
        ++mec_kicks;

        const uint64_t  mqd        = address(hqd(0x3245), hqd(0x3246));
        const uint32_t *descriptor = memory(mqd, 4096);
        assert(descriptor[0] == 0xc0310800 && descriptor[11] == 1 && descriptor[32] == 3);
        for (unsigned word : {23, 24, 26, 27, 39, 40, 41, 42})
            assert(descriptor[word] == 0xffffffff);
        assert(address(descriptor[126], descriptor[127]) == mqd + 4 * 514 && descriptor[514] == 0xffffffff);
        assert(address(descriptor[128], descriptor[129]) == mqd);
        const uint64_t ring = address(hqd(0x324d), hqd(0x324e)) << 8;
        assert(ring + 65536 == mqd && hqd(0x3248) == 0);
        assert((address(hqd(0x326a), hqd(0x326b)) << 8) == mqd + 4096 && hqd(0x326c) == 9);
        const uint64_t  report = address(hqd(0x3250), hqd(0x3251));
        const uint64_t  fence  = report - 4;
        const uint32_t *wptr   = memory(address(hqd(0x3252), hqd(0x3253)), 8);
        assert(address(wptr[0], wptr[1]) == target);

        uint32_t shader[0x50]{};
        struct Write
        {
            uint32_t *target, value;
        };
        std::vector<Write> writes;
        bool               acquired = false, releasing = false, waiting = false, padding = false;
        auto               next = [&]() {
            assert(mec_rptr < target);
            return *memory(ring + (mec_rptr++ & 0x3fff) * 4, 4);
        };
        auto next_addr = [&]() {
            const uint32_t lo = next(), hi = next();
            return address(lo, hi);
        };
        while (mec_rptr < target)
        {
            const uint32_t opcode = next();
            if (opcode == 0xffff1000)
            {
                assert(waiting && !releasing);
                padding = true;
                continue;
            }
            assert(!padding);
            switch (opcode)
            {
            case 0xc0055800:
                assert(!acquired && !releasing && !waiting);
                assert(next() == 0x28c40000 && next() == 0xffffffff && next() == 0xffffff);
                assert(next_addr() == 0 && next() == 10);
                acquired = true;
                break;
            case 0xc0027602:
            case 0xc0067602: {
                assert(acquired && !releasing && !waiting);
                const uint32_t reg   = next() - 0x200;
                const uint32_t count = (opcode >> 16) & 0x3fff;
                assert(reg < 0x50 && count <= 0x50 - reg);
                for (uint32_t i = 0; i < count; ++i)
                    shader[reg + i] = next();
                break;
            }
            case 0xc0031502: {
                assert(acquired && !releasing && !waiting && writes.empty());
                assert(!shader[4] && !shader[5] && !shader[6] && shader[7] == 16 && shader[8] == 8 && shader[9] == 1);
                assert(shader[0x12] == kVegaPixelRsrc1 && shader[0x13] == kVegaPixelRsrc2);
                for (unsigned lane_mask : {0x16, 0x17, 0x19, 0x1a})
                    assert(shader[lane_mask] == 0xffffffff);
                for (unsigned scratch_arg : {0x40, 0x41, 0x42, 0x43})
                    assert(shader[scratch_arg] == 0);
                const uint64_t code = address(shader[0x0c], shader[0x0d]) << 8;
                assert(!memcmp(memory(code, sizeof(kVegaPixelCode)), kVegaPixelCode, sizeof(kVegaPixelCode)));
                const uint64_t  block   = address(shader[0x44], shader[0x45]);
                const uint32_t *pointer = memory(block, 8);
                assert(address(pointer[0], pointer[1]) == block + 8);
                VegaPixels job;
                memcpy(&job, memory(block + 8, sizeof(job)), sizeof(job));
                assert(next() == (job.width + 15) / 16 && next() == (job.height + 7) / 8 && next() == 1 && next() == 5);
                if (job.copy_shift)
                {
                    assert(!broken_pixel && gpu::nvidia::valid_aliased_copy(job));
                    const uint64_t height = job.height - 1, row = uint64_t(job.width) * 4;
                    job.source = reinterpret_cast<uintptr_t>(memory(job.source, height * job.source_pitch + row));
                    job.target = reinterpret_cast<uintptr_t>(memory(job.target, height * job.target_pitch + row));
                    // Apply each thread immediately so a traversal that overwrites
                    // a later source pixel cannot hide behind staged model writes.
                    for (uint32_t y = 0; y < job.height; ++y)
                        for (uint32_t x = job.width; x-- > 0;)
                            gpu::nvidia::draw_device_pixel(job, x, y);
                }
                else
                    for (uint32_t y = 0; y < job.height; ++y)
                        for (uint32_t x = 0; x < job.width; ++x)
                        {
                            uint32_t *dst = memory(job.target + y * job.target_pitch + x * 4, 4);
                            const uint32_t src =
                                job.operation == G2D_OP_FILL ? 0 : *memory(job.source + y * job.source_pitch + x * 4, 4);
                            writes.push_back({dst, gpu::nvidia::device_pixel(src, *dst, job)});
                        }
                releasing = true;
                ++mec_dispatches;
                break;
            }
            case 0xc0064900: {
                assert(releasing && !waiting && next() == 0x238514 && next() == 0x20000000 && next_addr() == fence);
                const uint32_t value = next();
                assert(value == ++mec_sequence && next() == 0 && next() == 0);
                ++mec_fences;
                for (const auto &pixel : writes)
                    *pixel.target = pixel.value;
                if (broken_pixel) *writes.front().target ^= 1;
                writes.clear();
                *memory(fence, 4) = value;
                releasing         = false;
                waiting           = true;
                break;
            }
            case 0xc0053c00:
                assert(waiting && !releasing && next() == 0x13 && next_addr() == fence);
                assert(next() == *memory(fence, 4) && next() == 0xffffffff && next() == 4);
                waiting = false;
                break;
            default: assert(false);
            }
        }
        assert(acquired && waiting && !releasing);
        if (!stall_mec_rptr)
        {
            hqd(kHqdReadPointer) = uint32_t(target);
            *memory(report, 4)   = uint32_t(target) & ~1023U;
        }
        hdp_dirty = true;
    }

    void set(uint32_t reg, uint32_t val)
    {
        if (reg == vega10::kRomIndex) rom_position = val / sizeof(uint32_t);
        const uint32_t previous = this->reg(reg);
        this->reg(reg)          = val;
        if (reg == 0xe17)
            ++flushes;
        else if (reg == 0xff1)
        {
            assert(val == 1);
            hdp_dirty = false;
            ++invalidate_count;
        }
        else if (reg == 0x16063)
        {
            assert(val == 0x10000 || val == 0x20000);
            ++boot_writes;
            const auto part     = val == 0x10000 ? firmware.image : firmware.secure_os;
            auto      *uploaded = memory(uint64_t(regs[0x16064]) << 20, 1U << 20);
            assert(part.data && !memcmp(uploaded, part.data, part.bytes));
            assert(uploaded[part.bytes / 4] == 0);
            regs[0x16063] = 0x80000000;
            if (val == 0x20000) regs[0x16091] = 1;
        }
        else if (reg == kPspCtl)
        {
            if (val == 0x20000)
            {
                assert(!kernel_ring && regs[0x16091] && regs[kPspRingSizeReg] == 4096);
                kernel_ring    = true;
                regs[kPspWptr] = 0;
            }
            else
            {
                assert(val == 0x30000 && kernel_ring && !hdp_dirty);
                kernel_ring           = false;
                regs[kPspRingSizeReg] = 0;
            }
            regs[kPspCtl] = 0x80000000;
        }
        else if (reg == kPspWptr)
            publish_psp(previous, val);
        else if (reg == kSdmaWptrHigh && (regs[kSdmaRb] & 1))
        {
            ++sdma_kicks;
            regs[kSdma + 0x25] = 0;
            if (fail_sdma_submission != sdma_kicks) run_sdma(address(regs[kSdma + 0x85], val));
        }
        else if (reg == kSdmaRb && (previous & 1) && !(val & 1))
        {
            assert(!hdp_dirty && regs[kSdma + 0x25] == 7);
            ring_stopped = true;
        }
        else if (reg == kHqdReadPointer)
        {
            assert(regs[kSelector] == kMecQueueBank && !hqd(kHqdActive) && !val);
            mec_rptr = mec_doorbell = 0;
            mec_sequence = 0;
            mec_drained = false;
        }
        else if (reg == kHqdDequeue && val)
        {
            assert(regs[kSelector] == kMecQueueBank && val == 1 && hqd(kHqdActive) == 1);
            assert(!hdp_dirty && hqd(kHqdReadPointer) == uint32_t(mec_rptr));
            if (!stall_mec_drain)
            {
                hqd(kHqdActive) = 0;
                mec_drained     = true;
            }
        }
    }
};
Model *Model::active;

void pause_and_wrap()
{
    Model gpu;
    gpu.tmr         = true;
    const auto span = gpu.span();
    VegaSdma   ring;
    const auto fence  = span.slice(65536, 4096);
    const auto pixels = span.slice(69632, 4096);
    assert(ring.start(gpu.io(), 0, span.slice(0, 65536), fence, pixels).status == G2D_OK);
    const VegaSdmaTransfer        fill{VegaSdmaTransfer::Kind::Fill, pixels.address, 0, 32, 0x20260319};
    std::vector<VegaSdmaTransfer> batch(1000, fill);
    batch[999].target = fence.address;
    assert(ring.submit(batch.data(), uint32_t(batch.size())) == G2D_INVALID);
    assert(!gpu.sdma_kicks && !gpu.packets);
    batch[999] = fill;
    for (unsigned i = 0; i < 4; ++i)
    {
        assert(ring.submit(batch.data(), uint32_t(batch.size())) == G2D_PENDING);
        assert(ring.submit(&fill, 1) == G2D_BUSY);
        assert(ring.wait() == G2D_OK);
    }
    assert(gpu.sdma_rptr > 65536 && gpu.fences == 4 && gpu.fills == 4000);
    gpu.fail_sdma_submission = 5;
    assert(ring.submit(&fill, 1) == G2D_PENDING);
    assert(ring.wait() == G2D_TIMED_OUT && ring.park().status == G2D_TIMED_OUT);
    assert(!gpu.ring_stopped && ring.submit(&fill, 1) == G2D_BUSY);
    gpu.run_sdma(gpu.regs[kSdma + 0x85]);
    assert(ring.park().status == G2D_OK && gpu.ring_stopped && gpu.fences == 5);
}

void put16(std::vector<uint8_t> &data, unsigned at, uint32_t value)
{
    data.at(at)     = uint8_t(value);
    data.at(at + 1) = uint8_t(value >> 8);
}
void put32(std::vector<uint8_t> &data, unsigned at, uint32_t value)
{
    put16(data, at, value);
    put16(data, at + 2, value >> 16);
}

void seed_vram_mapping(Model &gpu, uint32_t size_mib = 8192)
{
    gpu.regs[0xde3]      = size_mib;
    gpu.regs[0x1a82c] = gpu.regs[0x2980] = 0x100;
    gpu.regs[0x1a82d]                    = 0x100 + size_mib / 16 - 1;
    gpu.regs[0x296b]                     = 0x20;
    gpu.regs[0xf60]                      = 0x01000000;
    gpu.regs[0xe1f]                      = 3;
}

void seed_dce_plane(Model &gpu, unsigned head, const G2DSurfaceDesc &desc)
{
    const uint32_t plane = kDcePlane + head * kDceStride;
    gpu.regs[plane]                      = 1;
    gpu.regs[plane + 1]                  = 2;
    gpu.regs[plane + 3]                  = desc.format == G2D_BGRA8888 ? 0 : 0x220;
    gpu.regs[plane + 4] = gpu.regs[plane + 0x12] = kConsoleOffset;
    gpu.regs[plane + 7] = gpu.regs[plane + 0x17] = 1;
    gpu.regs[plane + 6]                          = uint32_t(desc.stride_bytes / 4);
    gpu.regs[plane + 13]                         = desc.width;
    gpu.regs[plane + 14]                         = desc.height;
    gpu.regs[plane + 0x195]                      = 0x10001;
}

void test_scanout_binding()
{
    Model                gpu;
    const G2DSurfaceDesc desc{1920, 1080, 2048 * 4, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    const VegaVramRange  console{kConsoleOffset, desc.stride_bytes * desc.height};
    const VegaWorkspace  workspace{kAddress - kVramBase, kAddress, kPhysical, 8192 * kMiB, kVegaDesktopBytes};
    seed_vram_mapping(gpu);
    seed_dce_plane(gpu, 0, desc);
    VegaScanout output{};
    auto        inspect = [&] { return find_vega_scanout(gpu.io(), workspace, console, desc, output).status; };
    assert(inspect() == G2D_OK && output.heads == 1 && output.address == kVramBase + kConsoleOffset &&
           output.bytes == console.bytes);
    // The range check must distinguish the measured MC window from stale GOP
    // geometry and must fail before the old address is used by the GPU.
    auto changed         = workspace;
    changed.gpu_address += 4 * kMiB;
    assert(find_vega_scanout(gpu.io(), changed, console, desc, output).status == G2D_UNSUPPORTED);
    assert(find_vega_scanout(gpu.io(), workspace, {}, desc, output).status == G2D_UNSUPPORTED);

    seed_dce_plane(gpu, 2, desc);
    assert(inspect() == G2D_OK && output.heads == 5);
    const uint32_t second   = kDcePlane + 2 * kDceStride;
    gpu.regs[second + 0x10] = 4;
    assert(inspect() == G2D_BUSY && !output.heads);
    gpu.regs[second + 0x10]  = 0;
    gpu.regs[second + 0x12] += 4 * kMiB;
    assert(inspect() == G2D_UNSUPPORTED && !output.heads);
    gpu.regs[second] = 0;
    for (uint32_t reg : {1, 3, 6, 9, 10, 11, 12, 13, 14, 0x84, 0x195, 0x1a7})
    {
        const uint32_t mask        = reg == 1 ? 0x10000 : reg == 0x1a7 ? 0x1000000 : 1;
        gpu.regs[kDcePlane + reg] ^= mask;
        assert(inspect() == G2D_UNSUPPORTED && !output.heads);
        gpu.regs[kDcePlane + reg] ^= mask;
    }
    // A second plane's hardware cursor may privately scan from the same
    // range even though that plane's graphics surface is disabled.
    gpu.regs[second + 0x4f] = 1;
    gpu.regs[second + 0x50] = kConsoleOffset;
    gpu.regs[second + 0x52] = 1;
    assert(inspect() == G2D_DEVICE_LOST && !output.heads);
    gpu.regs[second + 0x4f] = 0;
    assert(inspect() == G2D_OK && output.heads == 1);

    // Native initialization reserves both the newly programmed surface and
    // the old latched address while the CRTC is changing buffers.
    const VegaVbios bios{};
    VegaWorkspace   plan{};
    gpu.regs[kDcePlane + 0x12] = 232 * kMiB;
    assert(plan_vega_workspace(gpu.io(), 256 * kMiB, console, bios, plan).status == G2D_OK);
    assert(plan.offset == 248 * kMiB);
    gpu.regs[kDcePlane + 0x12] = 248 * kMiB;
    assert(plan_vega_workspace(gpu.io(), 256 * kMiB, console, bios, plan).status == G2D_OK);
    assert(plan.offset == 240 * kMiB);
    gpu.regs[kDcePlane + 0x12] = kConsoleOffset;

    VegaOutputBuffer fallback{};
    gpu.regs[kDcePlane + 0x10] = 4;
    assert(find_vega_firmware_copy(gpu.io(), workspace, console, desc, fallback).status == G2D_BUSY &&
           !fallback.bytes);
    gpu.regs[kDcePlane + 0x10] = 0;
    assert(find_vega_firmware_copy(gpu.io(), workspace, console, desc, fallback).status == G2D_OK);

    // DCE can move another head (or just its cursor) into the live MEC
    // workspace after the original free-space search has completed.
    seed_dce_plane(gpu, 2, desc);
    gpu.regs[second + 4] = gpu.regs[second + 0x12] = uint32_t(workspace.gpu_address);
    gpu.regs[second + 7] = gpu.regs[second + 0x17] = uint32_t(workspace.gpu_address >> 32);
    assert(inspect() == G2D_DEVICE_LOST && !output.heads);
    assert(find_vega_firmware_copy(gpu.io(), workspace, console, desc, fallback).status == G2D_DEVICE_LOST &&
           !fallback.bytes);
    gpu.regs[second] = 0;
    gpu.regs[second + 0x4f] = 1;
    gpu.regs[second + 0x50] = uint32_t(workspace.gpu_address);
    gpu.regs[second + 0x52] = uint32_t(workspace.gpu_address >> 32);
    assert(inspect() == G2D_DEVICE_LOST && !output.heads);
    assert(find_vega_firmware_copy(gpu.io(), workspace, console, desc, fallback).status == G2D_DEVICE_LOST &&
           !fallback.bytes);
    gpu.regs[second + 0x4f] = 0;
    assert(inspect() == G2D_OK && output.heads == 1);
    std::puts("PASS Vega10 both output routes reject a scanout or cursor entering the live MEC workspace");
}

std::vector<uint8_t> board_rom(uint32_t reservation_kib, uint16_t device = 0x687f)
{
    std::vector<uint8_t> rom(512);
    put16(rom, 0, 0xaa55);
    rom[2] = 1;
    put16(rom, 0x18, 0x80);
    put32(rom, 0x80, 0x52494350);
    put32(rom, 0x84, uint32_t(device) << 16 | 0x1002);
    put16(rom, 0x48, 0xa0);
    put16(rom, 0xa0, 40);
    rom[0xa2] = 2;
    put32(rom, 0xa4, 0x4d4f5441);
    put16(rom, 0xc0, 0xd0);
    put16(rom, 0xd0, 60);
    put16(rom, 0xd2, 0x0102);
    put16(rom, 0xea, 0x120);
    put16(rom, 0x120, 12);
    put16(rom, 0x122, 0x0102);
    put32(rom, 0x124, reservation_kib);
    put16(rom, 0x128, 2 << 10);
    put16(rom, 0x12a, 6 << 10);
    return rom;
}

void test_memory()
{
    const auto rom = board_rom(248 << 10);
    VegaVbios bios{};
    assert(!parse_vega_vbios(rom.data(), 512, 0x6863, bios));
    assert(parse_vega_vbios(rom.data(), 512, 0x687f, bios));
    assert(bios.firmware.offset == 248 * kMiB && bios.firmware.bytes == 2 * kMiB);
    assert(bios.driver.offset == 250 * kMiB && bios.driver.bytes == 6 * kMiB);
    assert(!parse_vega_vbios(rom.data(), 511, 0x687f, bios));
    assert(parse_vega_vbios(rom.data(), 512, 0x687f, bios));

    Model              gpu;
    constexpr uint32_t plane = 0x3a1a;
    gpu.regs[0xde3]          = 8192;
    gpu.regs[0x1a82c] = gpu.regs[0x2980] = 0x100;
    gpu.regs[0x1a82d]                    = 0x2ff;
    gpu.regs[0x296b]                     = 0x80;
    gpu.regs[0xf60]                      = 0x01000000;
    gpu.regs[0xe1f]                      = 3;
    gpu.regs[plane]                      = 1;
    gpu.regs[plane + 1]                  = 2;
    gpu.regs[plane + 6]                  = 2048;
    gpu.regs[plane + 13]                 = 1920;
    gpu.regs[plane + 14]                 = 1080;
    gpu.regs[plane + 4]                  = uint32_t(240 * kMiB);
    gpu.regs[plane + 7]                  = 1;
    GpuPciDevice pci{};
    pci.vendor = 0x1002;
    pci.device = 0x687f;
    pci.bars[0] = {0xf0000000, 256 * kMiB, 1};
    gpu.rom.resize(rom.size() / 4);
    memcpy(gpu.rom.data(), rom.data(), rom.size());
    gpu.rom_shadow.resize(128 * 1024 / 4);
    memcpy(gpu.rom_shadow.data(), rom.data(), rom.size());
    gpu.set(vega10::kRomIndex, 0x28);
    const auto primary = read_vega_vbios(gpu.io(), pci, {}, bios);
    assert(primary.status == G2D_OK && !strcmp(primary.stage, "vbios-layout"));
    assert(!gpu.rom_shadow_maps && gpu.regs[vega10::kRomIndex] == 0x28);

    gpu.rom[0] = UINT32_MAX;
    const auto shadow = read_vega_vbios(gpu.io(), pci, {}, bios);
    if (shadow.status != G2D_OK)
        std::fprintf(stderr, "Vega10 valid VRAM shadow rejected at %s status=%d\n", shadow.stage, int(shadow.status));
    assert(shadow.status == G2D_OK && !strcmp(shadow.stage, "vbios-vram-shadow"));
    assert(gpu.rom_shadow_maps == 1 && gpu.regs[vega10::kRomIndex] == 0x28);
    assert(bios.firmware.offset == 248 * kMiB && bios.firmware.bytes == 2 * kMiB);
    assert(bios.driver.offset == 250 * kMiB && bios.driver.bytes == 6 * kMiB);
    VegaWorkspace       plan{};
    const VegaVramRange gop{0, 8 * kMiB};
    const G2DSurfaceDesc desktop{1920, 1080, 2048 * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    assert(plan_vega_workspace(gpu.io(), 256 * kMiB, gop, bios, plan).status == G2D_OK);
    assert(plan.bytes == kVegaWorkspaceBytes && plan.offset == 232 * kMiB &&
           plan.gpu_address == 0x100000000ULL + plan.offset &&
           plan.physical_address == 0x80000000ULL + plan.offset);
    assert(plan_vega_workspace(gpu.io(), 256 * kMiB, gop, bios, plan, &desktop).status == G2D_OK);
    assert(plan.offset == 104 * kMiB && plan.bytes == kVegaDesktopBytes);
    assert(plan_vega_workspace(gpu.io(), 128 * kMiB, gop, bios, plan, &desktop).status == G2D_OK);
    assert(plan.offset == 16 * kMiB && plan.bytes == 112 * kMiB);
    const G2DSurfaceDesc uhd{3840, 2160, 16384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    assert(plan_vega_workspace(gpu.io(), 128 * kMiB, gop, bios, plan, &uhd).status == G2D_OK);
    assert(plan.offset == 16 * kMiB && plan.bytes == 112 * kMiB);
    const auto shortfall = plan_vega_workspace(gpu.io(), 64 * kMiB, gop, bios, plan, &uhd);
    assert(shortfall.status == G2D_NO_MEMORY && shortfall.detail == 48 && !plan.bytes);

    // A 4-byte firmware reservation inside a block excludes that entire
    // block. Keep the larger lower gap, even if a new upper span later opens.
    auto split = bios;
    split.firmware = {76 * kMiB + 4, 4};
    assert(plan_vega_workspace(gpu.io(), 128 * kMiB, gop, split, plan, &desktop).status == G2D_OK);
    assert(plan.offset == 16 * kMiB && plan.bytes == 60 * kMiB);
    assert(recheck_vega_workspace(gpu.io(), 128 * kMiB, gop, bios, plan).status == G2D_OK);
    assert(recheck_vega_workspace(gpu.io(), 72 * kMiB, gop, bios, plan).status == G2D_UNSUPPORTED);
    gpu.regs[plane + 0x12] = 64 * kMiB;
    gpu.regs[plane + 0x17] = 1;
    assert(recheck_vega_workspace(gpu.io(), 128 * kMiB, gop, bios, plan).status == G2D_UNSUPPORTED);
    gpu.regs[plane + 0x12] = gpu.regs[plane + 0x17] = 0;
    gpu.regs[plane + 1] |= 1U << 20;
    assert(plan_vega_workspace(gpu.io(), 256 * kMiB, gop, bios, plan).status == G2D_UNSUPPORTED);
    gpu.regs[plane + 1] = 2;
    gpu.regs[0x2880]    = 1;
    gpu.regs[0x290b]    = (0x100000000ULL + 224 * kMiB) >> 12;
    gpu.regs[0x292b]    = (0x100000000ULL + 256 * kMiB) >> 12;
    assert(plan_vega_workspace(gpu.io(), 256 * kMiB, gop, bios, plan).status == G2D_UNSUPPORTED);
    gpu.regs[0x2880] = 0;
    assert(plan_vega_workspace(gpu.io(), 20 * kMiB, gop, bios, plan).status == G2D_NO_MEMORY);

    gpu.rom_shadow[0x84 / 4] = 0x68631002;
    assert(read_vega_vbios(gpu.io(), pci, {}, bios).status == G2D_UNSUPPORTED && !bios.firmware.bytes &&
           !bios.driver.bytes && gpu.rom_shadow_maps == 2);
    gpu.rom_shadow[0x84 / 4] = 0x687f1002;
    const auto gop_owned = read_vega_vbios(gpu.io(), pci, {0, 8 * kMiB}, bios);
    assert(gop_owned.status == G2D_UNSUPPORTED && !strcmp(gop_owned.stage, "vbios-vram-scanout") &&
           gpu.rom_shadow_maps == 2 && !bios.firmware.bytes);
    gpu.regs[plane + 4] = 0;
    const auto dce_owned = read_vega_vbios(gpu.io(), pci, {}, bios);
    assert(dce_owned.status == G2D_UNSUPPORTED && !strcmp(dce_owned.stage, "vbios-vram-scanout") &&
           gpu.rom_shadow_maps == 2 && !bios.firmware.bytes);
    gpu.regs[plane + 4] = uint32_t(240 * kMiB);
    gpu.regs[vega10::kFramebufferAccess] = 0;
    assert(read_vega_vbios(gpu.io(), pci, {}, bios).status == G2D_UNSUPPORTED && !bios.firmware.bytes &&
           gpu.rom_shadow_maps == 2);
    gpu.regs[vega10::kFramebufferAccess] = 3;
    gpu.regs[vega10::kRomIndex] = UINT32_MAX;
    assert(read_vega_vbios(gpu.io(), pci, {}, bios).status == G2D_OK && gpu.rom_shadow_maps == 3 &&
           gpu.regs[vega10::kRomIndex] == UINT32_MAX);
    std::puts("PASS Vega10 board ROM precedence, verified VRAM shadow fallback and reserved VRAM placement");
}

void copy_probe(const std::string &dir)
{
    std::array<std::vector<uint8_t>, 3> files;
    std::array<VegaFirmwareLayout, 3>   layouts;
    for (unsigned i = 0; i < files.size(); ++i)
    {
        const auto              type = VegaFirmware(i);
        const VegaFirmwareFile *desc = vega_firmware_file(type);
        const char             *file = strrchr(desc->path, '/') + 1;
        std::ifstream           stream(dir + "/" + file, std::ios::binary);
        assert(stream.good());
        auto &data = files[i];
        data.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
        assert(parse_vega_firmware(type, data.data(), uint32_t(data.size()), layouts[i]));
        auto               malformed = data;
        VegaFirmwareLayout rejected{};
        put32(malformed, 24, 0xfffffffcU);
        assert(!parse_vega_firmware(type, malformed.data(), uint32_t(malformed.size()), rejected));
        malformed = data;
        put32(malformed, i ? 44 : 40, 0x80000000U);
        assert(!parse_vega_firmware(type, malformed.data(), uint32_t(malformed.size()), rejected));
        assert(!parse_vega_firmware(type, data.data(), uint32_t(data.size()) - 1, rejected));
    }
    for (unsigned scenario = 0; scenario < 8; ++scenario)
    {
        Model gpu;
        gpu.firmware = layouts[0];
        gpu.sdma[0]  = layouts[1];
        gpu.sdma[1]  = layouts[2];
        if (scenario == 1) gpu.regs[0x16091] = 1;
        if (scenario == 2) gpu.regs[0x14e0] = 1;
        if (scenario == 3) gpu.bad_psp = 1;
        if (scenario == 4) gpu.bad_psp = 2;
        if (scenario == 5) gpu.fail_sdma_submission = 1;
        if (scenario == 6) gpu.bad_psp = 3;
        if (scenario == 7) gpu.broken_pixel = true;
        const VegaCopyTest result = test_vega_copy(gpu.io(), gpu.span(), kPhysical, gpu.firmware, gpu.sdma);
        assert(gpu.boot_writes == ((scenario == 1 || scenario == 2) ? 0 : 2));
        if (scenario < 2)
        {
            assert(result.result.status == G2D_OK && result.completed_batches == 2 && result.verified_words == 1024);
            assert(gpu.sdma_kicks == 2 && gpu.fences == 2 && gpu.fills == 11 && gpu.copies == 7);
            assert(result.sdma_park.status == G2D_OK && result.psp_park.status == G2D_OK && !gpu.kernel_ring);
        }
        else if (scenario == 2)
            assert(result.result.status == G2D_BUSY && !result.reserved && !gpu.flushes);
        else if (scenario == 3 || scenario == 5)
            assert(result.result.status == G2D_TIMED_OUT && result.reserved && gpu.kernel_ring && !gpu.ring_stopped);
        else
            assert(result.result.status == G2D_DEVICE_LOST && result.reserved && !gpu.kernel_ring);
        assert(scenario < 2 || !result.verified_words);
    }
}

std::vector<uint8_t> firmware_bytes(const std::string &dir, VegaFirmware type)
{
    const VegaFirmwareFile *spec = vega_firmware_file(type);
    std::ifstream           stream(dir + "/" + (strrchr(spec->path, '/') + 1), std::ios::binary);
    assert(stream.good());
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void compute_probe(const std::string &dir)
{
    const auto         boot = firmware_bytes(dir, VegaFirmware::Psp);
    auto               mec  = firmware_bytes(dir, VegaFirmware::Mec);
    auto               rlc  = firmware_bytes(dir, VegaFirmware::Rlc);
    VegaFirmwareLayout layout{};
    assert(parse_vega_firmware(VegaFirmware::Mec, mec.data(), uint32_t(mec.size()), layout));
    assert(layout.image.bytes == 266912 && layout.jump_table.bytes == 896 &&
           layout.image.data + layout.image.bytes == layout.jump_table.data);
    put32(mec, 40, 223);
    assert(!parse_vega_firmware(VegaFirmware::Mec, mec.data(), uint32_t(mec.size()), layout));
    put32(mec, 40, 224);
    put16(rlc, 8, 1);
    assert(!parse_vega_firmware(VegaFirmware::Rlc, rlc.data(), uint32_t(rlc.size()), layout));
    put16(rlc, 8, 2);

    auto configure = [&](Model &gpu) {
        assert(parse_vega_firmware(VegaFirmware::Psp, boot.data(), uint32_t(boot.size()), gpu.firmware));
        assert(parse_vega_firmware(VegaFirmware::Mec, mec.data(), uint32_t(mec.size()), gpu.mec));
        assert(parse_vega_firmware(VegaFirmware::Rlc, rlc.data(), uint32_t(rlc.size()), gpu.rlc));
        gpu.regs[kSelector]   = 0x30000000;
        gpu.regs[kMecControl] = 0x50000000;
        gpu.regs[0xec49]      = 0x102;
        gpu.regs[0x305c]      = 12;
        gpu.regs[0x305d]      = 64;
    };
    for (unsigned scenario = 0; scenario < 6; ++scenario)
    {
        Model gpu;
        configure(gpu);
        if (scenario == 1) gpu.regs[kRlcControl] = 1;
        if (scenario == 2) gpu.hqd(kHqdActive, (7 << 8) | (2 << 2) | 1) = 1;
        if (scenario == 3) gpu.broken_pixel = true;
        gpu.stall_mec_rptr  = scenario == 4;
        gpu.stall_mec_drain = scenario == 5;
        const auto result =
            test_vega_compute(gpu.io(), gpu.doorbell(), gpu.span(), kPhysical, gpu.firmware, gpu.mec, gpu.rlc.image);
        assert(gpu.regs[kSelector] == 0x30000000);
        if (scenario == 2)
        {
            assert(result.result.status == G2D_BUSY && !result.reserved && !gpu.boot_writes && !gpu.flushes);
            continue;
        }
        assert(result.reserved && gpu.mec_uploads == 2 && gpu.rlc_uploads == unsigned(scenario != 1));
        if (scenario < 2 || scenario == 5)
        {
            assert(result.result.status == G2D_OK && result.completed_batches == 2 && result.verified_words == 2048);
            assert(gpu.mec_kicks == 2 && gpu.mec_dispatches == 22 && gpu.mec_fences == 22);
        }
        else
        {
            assert(result.result.status == (scenario == 3 ? G2D_DEVICE_LOST : G2D_TIMED_OUT));
            assert(!result.completed_batches && !result.verified_words && gpu.mec_kicks == 1);
        }
        if (scenario >= 4)
        {
            assert(result.mec_park.status == G2D_TIMED_OUT && gpu.kernel_ring && gpu.hqd(kHqdActive) == 1);
            assert(!result.psp_park.stage && !gpu.mec_drained && gpu.regs[0x305c] == 24);
        }
        else
        {
            assert(result.mec_park.status == G2D_OK && result.psp_park.status == G2D_OK);
            assert(!gpu.kernel_ring && gpu.mec_drained && gpu.regs[0x305c] == 12 && gpu.regs[0x305d] == 64);
            assert(gpu.regs[kMecControl] == 0x50000000 && gpu.regs[kRlcControl] == unsigned(scenario == 1));
            assert(gpu.regs[0xec49] == 0x102 && !gpu.regs[0xde0] && !gpu.regs[0x30b8]);
        }
    }

    Model gpu;
    configure(gpu);
    VegaPsp psp;
    assert(psp.start(gpu.io(), gpu.span().slice(0, kVegaPspBytes), kPhysical, gpu.firmware).status == G2D_OK);
    VegaMec    queue;
    const auto storage = gpu.span().slice(6 * kMiB, kVegaMecStorageBytes);
    const auto pixels  = gpu.span().slice(7 * kMiB, 4096);
    assert(queue.start(gpu.io(), gpu.doorbell(), storage, pixels, psp, gpu.mec, gpu.rlc.image).status == G2D_OK);
    const VegaPixels        fill{0, pixels.address, 0, 32, 5, 1, G2D_OP_FILL, 0, 0, 0, 0xaa5588ff, 0};
    const VegaPixels alias{pixels.address, pixels.address + 4, 32, 32, 5, 3, G2D_OP_BLIT, G2D_COPY_RGBA,
                           0, 0, 0, gpu::nvidia::pack_copy_shift(2, 0)};
    assert(queue.submit(&alias, 1) == G2D_INVALID && !gpu.mec_kicks);
    std::vector<VegaPixels> batch(kVegaMecBatch, fill);
    batch.back().target = storage.address;
    assert(queue.submit(batch.data(), uint32_t(batch.size())) == G2D_INVALID && !gpu.mec_kicks);
    assert(storage.words[0] == 0);
    batch.back() = fill;
    for (unsigned count : {128, 128, 128, 128, 128, 54})
    {
        assert(queue.submit(batch.data(), count) == G2D_PENDING);
        assert(queue.submit(&fill, 1) == G2D_BUSY);
        assert(queue.wait() == G2D_OK && pixels.words[4] == fill.fill_color && !pixels.words[5]);
    }
    assert(gpu.mec_rptr > 16384 && gpu.mec_dispatches == 5 * 128 + 54);
    gpu.stall_mec_rptr = true;
    assert(queue.submit(&fill, 1) == G2D_PENDING);
    assert(queue.wait() == G2D_TIMED_OUT && queue.park().status == G2D_TIMED_OUT);
    assert(!gpu.mec_drained && gpu.kernel_ring && queue.submit(&fill, 1) == G2D_BUSY);
    gpu.hqd(kHqdReadPointer) = uint32_t(gpu.mec_doorbell);
    assert(queue.wait() == G2D_OK && queue.park().status == G2D_OK && gpu.mec_drained);
    assert(psp.park().status == G2D_OK && !gpu.kernel_ring);
}

enum class DesktopOutput { CpuGop, Dce, GpuGop };

void desktop_probe(const std::string &dir, DesktopOutput mode, bool corrupt_output, bool limited_bar,
                   bool pending_at_start, uint16_t device = 0x687f)
{
    const auto boot = firmware_bytes(dir, VegaFirmware::Psp);
    const auto mec  = firmware_bytes(dir, VegaFirmware::Mec);
    const auto rlc  = firmware_bytes(dir, VegaFirmware::Rlc);

    const bool direct = mode == DesktopOutput::Dce;
    const bool device_output = mode != DesktopOutput::CpuGop;
    assert(!corrupt_output || device_output);
    const char *label = direct ? "vega10-dce" : device_output ? "vega10-gop-mec" : "vega10-gop-cpu";
    constexpr uint32_t   width = 37, height = 17, input_pitch = width * 4 + 7;
    const uint32_t       output_pitch = width * 4 + (device_output ? 16 : 13);
    const G2DSurfaceDesc input{width, height, input_pitch, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc target{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc output{width, height, output_pitch, target.format, target.alpha_mode};
    const VegaVramRange console{kConsoleOffset, output_pitch * height};
    Model              gpu(0);
    const uint32_t vram_mib = device == 0x6861 || device == 0x6863 ? 16384 : 8192;
    seed_vram_mapping(gpu, vram_mib);
    if (direct)
        seed_dce_plane(gpu, 0, output);
    const bool workstation = device != 0x687f;
    const uint64_t aperture = limited_bar ? 128 * kMiB : workstation ? 256 * kMiB
                                                                    : kAddress - kVramBase + kVegaDesktopBytes;
    VegaVbios bios{};
    if (direct && limited_bar)
    {
        GpuPciDevice pci{};
        pci.vendor = 0x1002;
        pci.device = 0x687f;
        pci.bars[0] = {0xf0000000, aperture, 1};
        const auto rom = board_rom(120 << 10);
        gpu.rom_shadow.resize(128 * 1024 / 4);
        memcpy(gpu.rom_shadow.data(), rom.data(), rom.size());
        const auto result = read_vega_vbios(gpu.io(), pci, console, bios);
        assert(result.status == G2D_OK && !strcmp(result.stage, "vbios-vram-shadow"));
    }
    if (workstation)
    {
        auto pci = desktop_pci(device, 1);
        assert(direct && pci.bars[0].bytes == aperture);
        const auto rom = board_rom((vram_mib - 8) << 10, device);
        assert(!parse_vega_vbios(rom.data(), uint32_t(rom.size()), 0x687f, bios));
        gpu.rom.resize(rom.size() / 4);
        memcpy(gpu.rom.data(), rom.data(), rom.size());
        const auto result = read_vega_vbios(gpu.io(), pci, console, bios);
        assert(result.status == G2D_OK && !strcmp(result.stage, "vbios-layout"));
        assert(bios.firmware.offset == uint64_t(vram_mib - 8) * kMiB);
        assert(bios.driver.offset + bios.driver.bytes == uint64_t(vram_mib) * kMiB);
    }
    VegaWorkspace  workspace{};
    assert(plan_vega_workspace(gpu.io(), aperture, device_output ? console : VegaVramRange{}, bios, workspace,
                               &output).status == G2D_OK);
    assert(workspace.bytes == (limited_bar ? (direct ? 52 : 60) * kMiB : kVegaDesktopBytes));
    if (direct && limited_bar)
    {
        assert(workspace.offset + workspace.bytes == bios.firmware.offset);
        std::puts("PASS Vega10 DCE workspace excludes the VRAM shadow's firmware and driver reservations");
    }
    gpu.vram.resize(workspace.bytes / 4);
    gpu.workspace_gpu      = workspace.gpu_address;
    gpu.workspace_physical = workspace.physical_address;
    gpu.regs[kMecControl]  = 0x50000000;
    assert(parse_vega_firmware(VegaFirmware::Psp, boot.data(), uint32_t(boot.size()), gpu.firmware));
    assert(parse_vega_firmware(VegaFirmware::Mec, mec.data(), uint32_t(mec.size()), gpu.mec));
    assert(parse_vega_firmware(VegaFirmware::Rlc, rlc.data(), uint32_t(rlc.size()), gpu.rlc));
    VegaBackend backend;
    const auto  checked = backend.initialize(gpu.io(), gpu.doorbell(), gpu.span(), workspace.physical_address,
                                             gpu.firmware, gpu.mec, gpu.rlc.image);
    assert(checked.result.status == G2D_OK && checked.completed_batches == 2 && checked.verified_words == 2048);
    assert(!gpu.kernel_ring && gpu.mec_kicks == 2 && gpu.hqd(kHqdActive) == 1);
    std::vector<uint8_t> input_pixels(input_pitch * height), screen(output_pitch * height, 0xd1);
    std::vector<uint8_t> reference = screen;
    for (unsigned i = 0; i < input_pixels.size(); ++i)
        input_pixels[i] = uint8_t(i * 31 + (i / 7) * 197);
    G2DSurfaceView src_view{}, dst_view{}, expected{};
    assert(g2d_surface_wrap(&src_view, &input, input_pixels.data(), input_pixels.size(), G2D_ACCESS_READ) == G2D_OK);
    uint8_t *visible = screen.data();
    if (device_output)
    {
        // The firmware CPU mapping aliases the array reached by MEC writes.
        gpu.scanout.assign(screen.size() / 4, 0xd1d1d1d1);
        visible = reinterpret_cast<uint8_t *>(gpu.scanout.data());
    }
    assert(g2d_surface_wrap(&dst_view, &output, visible, screen.size(), G2D_ACCESS_WRITE) == G2D_OK);
    assert(g2d_surface_wrap(&expected, &output, reference.data(), reference.size(), G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(backend.configure_display(dst_view) == G2D_OK);
    auto shortened = workspace;
    shortened.bytes -= 4 * kMiB;
    assert(backend.configure_output(shortened, console).status == G2D_INVALID);
    if (pending_at_start)
    {
        gpu.regs[kDcePlane + 0x10] = 4;
        assert(backend.configure_output(workspace, console).status == G2D_BUSY && !backend.device_display_copy());
        assert(backend.install() == G2D_BUSY && !g2d_driver_capabilities() && gpu.mec_kicks == 2);
        assert(backend.configure_display(dst_view) == G2D_BUSY);
        gpu.regs[kDcePlane + 0x10] = 0;
        assert(backend.install() == G2D_OK && backend.direct_scanout() && gpu.mec_kicks == 2);
        std::puts("PASS Vega10 pending startup selects DCE on latch before drawing is published");
    }
    else if (direct)
    {
        assert(backend.configure_output(workspace, console).status == G2D_OK && backend.direct_scanout());
        gpu.regs[kDcePlane + 0x10] = 4;
        assert(backend.install() == G2D_BUSY && !g2d_driver_capabilities() && gpu.mec_kicks == 2);
        gpu.regs[kDcePlane + 0x10] = 0;
    }
    else if (!device_output)
    {
        assert(backend.configure_output(workspace, {}).status == G2D_UNSUPPORTED);
        assert(!backend.device_display_copy());
    }
    if (mode == DesktopOutput::GpuGop)
    {
        assert(backend.configure_output(workspace, {workspace.offset, console.bytes}).status == G2D_UNSUPPORTED);
        assert(backend.configure_output(workspace, {console.offset, console.bytes - 4}).status == G2D_UNSUPPORTED);
        const VegaVramRange outside{workspace.vram_bytes - 4, console.bytes};
        assert(backend.configure_output(workspace, outside).status == G2D_UNSUPPORTED);
        auto changed = workspace;
        changed.physical_address += 4 * kMiB;
        assert(backend.configure_output(changed, console).status == G2D_UNSUPPORTED);
        assert(!backend.device_display_copy() && gpu.mec_kicks == 2);
        assert(backend.configure_output(workspace, console).status == G2D_OK);
        assert(!backend.direct_scanout());
        gpu.regs[vega10::kHdpBase] ^= 1;
        assert(backend.install() == G2D_DEVICE_LOST && !g2d_driver_capabilities() && gpu.mec_kicks == 2);
        gpu.regs[vega10::kHdpBase] ^= 1;
    }
    assert(backend.device_display_copy() == device_output);
    if (!pending_at_start) assert(backend.install() == G2D_OK);
    auto visible_matches = [&] { return !memcmp(visible, reference.data(), reference.size()); };
    assert(g2d_driver_capabilities() ==
           (G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE | G2D_CAP_PEEK_MASK | G2D_CAP_PRESENT_REGIONS));
    G2DSurface *source = nullptr, *canvas = nullptr;
    assert(g2d_surface_create(&input, &source) == G2D_OK &&
           g2d_surface_create_device_target(&target, &canvas) == G2D_OK);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(source, G2D_ACCESS_WRITE, &map) == G2D_OK);
    memcpy(map.view.pixels, input_pixels.data(), input_pixels.size());
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    const G2DCommand clipped{sizeof(G2DCommand), G2D_OP_FILL, 0, canvas, nullptr,
                             {-20, -20, 2, 2}, 0, 0, {}, 0};
    G2DCommand commands[]{
        {sizeof(G2DCommand), G2D_OP_FILL,      0,                     canvas, nullptr, {0, 0, width, height}, 0,  0, {110, 42, 93, 255}, 0  },
        {sizeof(G2DCommand), G2D_OP_BLIT,      G2D_COPY_ALPHA_TEST,   canvas, source,  {-3, 2, 20, 8},        -4, 1, {},                 127},
        {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, canvas, source,  {2, -1, 25, 16},       7,  0, {},                 0  },
        {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_SHEET_MASK, canvas, source, {0, 0, 15, 8}, 9, 7, {}, 0},
        {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_PEEK_RESOLVE, canvas, source, {0, 0, 15, 8}, 9, 7, {}, 0},
        clipped,
    };
    auto apply_reference = [&](const G2DCommand &cmd) {
        const G2DOperation op{cmd.type,           cmd.mode,  &expected, cmd.src ? &src_view : nullptr,
                              cmd.rect,           cmd.dst_x, cmd.dst_y, cmd.color,
                              cmd.alpha_threshold};
        assert(g2d_execute(&op) == G2D_OK);
    };
    auto draw = [&](const G2DCommand *ops, uint32_t count) {
        G2DFence *fence = nullptr;
        assert(g2d_submit_device_frame(ops, count, nullptr, 0, &fence) == G2D_OK && fence);
        return fence;
    };
    auto retire = [](G2DFence *fence, G2DStatus status, uint32_t device_commands) {
        for (unsigned i = 0; i < 12 && g2d_fence_poll(fence) == G2D_PENDING; ++i)
            g2d_service();
        G2DFenceInfo info{};
        assert(g2d_fence_info(fence, &info) == G2D_OK);
        if (info.status != status)
            std::cerr << "Vega G2D fence " << info.sequence << " state " << info.state << " status " << info.status
                      << " device status " << info.device_status << " expected " << status << "\n";
        assert(g2d_fence_poll(fence) == status);
        assert(info.device_commands == device_commands && !info.cpu_commands);
        if (status == G2D_OK) assert(info.completed_commands == info.command_count);
        g2d_fence_release(fence);
    };
    for (const auto &cmd : commands)
        apply_reference(cmd);
    retire(draw(commands, std::size(commands)), G2D_OK, std::size(commands) - 1);
    if (corrupt_output)
    {
        const auto completed = gpu.mec_fences;
        gpu.broken_pixel = true;
        const auto presented = g2d_present_surface(canvas);
        assert(gpu.mec_fences == completed + 1 && !visible_matches());
        assert(presented == G2D_DEVICE_LOST && !g2d_driver_capabilities());
        assert(display_proofs == 1 && display_proof_status == G2D_DEVICE_LOST && !display_samples);
        assert(g2d_unregister_driver(&backend) == G2D_OK);
        const auto restarted = backend.restart();
        assert(restarted.result.status == G2D_DEVICE_LOST && !restarted.completed_batches);
        assert(restarted.mec_park.status == G2D_OK && backend.retired() && !g2d_driver_capabilities());
        assert(backend.install() == G2D_DEVICE_LOST && !gpu.kernel_ring);
        g2d_surface_release(source);
        g2d_surface_release(canvas);
        printf("PASS %s rejected a corrupt first output despite an acknowledged MEC fence\n", label);
        return;
    }
    assert(gpu.mec_kicks == 3 && g2d_present_surface(canvas) == G2D_OK && visible_matches());
    if (device_output) assert(display_proofs == 1 && display_proof_status == G2D_OK && display_samples == 128);
    printf("PASS %s Peek presentation: pixels=%u, padding retained\n", label, width * height);
    assert(gpu.mec_kicks == 3 + unsigned(device_output));
    G2DDeviceStats before{};
    assert(g2d_device_stats(&before) == G2D_OK && before.resident_surfaces == 2 && !before.download_bytes);

    const G2DRect patches[] = {
        {3,         1,          1, 1},
        {width - 2, height - 2, 1, 1}
    };
    assert(g2d_cpu_begin(source, G2D_ACCESS_WRITE, &map) == G2D_OK);
    for (const auto &rect : patches)
    {
        const uint32_t offset = rect.y * input_pitch + rect.x * 4;
        memset(input_pixels.data() + offset, 0xee, 4);
        memset(static_cast<uint8_t *>(map.view.pixels) + offset, 0xee, 4);
    }
    assert(g2d_cpu_end_regions(&map, patches, 2) == G2D_OK);
    G2DCommand sparse[2]{};
    for (unsigned i = 0; i < 2; ++i)
    {
        const auto rect = patches[i];
        sparse[i]       = {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, canvas, source, rect, rect.x, rect.y, {}, 0};
        apply_reference(sparse[i]);
    }
    const auto middle  = output_pitch * 8 + 19 * 4;
    reference[middle] ^= 0x7f;
    visible[middle]    = reference[middle];
    retire(draw(sparse, 2), G2D_OK, 2);
    assert(gpu.mec_kicks == 4 + unsigned(device_output) && g2d_present_surface(canvas) == G2D_OK && visible_matches());
    const uint32_t completed = device_output ? 6 : 4;
    assert(gpu.mec_kicks == completed);
    assert(display_proofs == unsigned(device_output));
    G2DDeviceStats after{};
    assert(g2d_device_stats(&after) == G2D_OK && after.native_batches == before.native_batches + 1 &&
           after.cache_hits > before.cache_hits && after.upload_bytes == before.upload_bytes + 8 &&
           after.resident_surfaces == 2 && !after.download_bytes);

    if (limited_bar)
    {
        // 64 MiB is smaller than the ABI cache limit and larger than this
        // card's arena. An impossible request must not evict warm surfaces.
        constexpr uint32_t size = 4096;
        const G2DSurfaceDesc too_large{size, size, size * 4, target.format, target.alpha_mode};
        G2DSurface *oversized = nullptr;
        assert(g2d_surface_create_device_target(&too_large, &oversized) == G2D_OK);
        const G2DCommand impossible{sizeof(G2DCommand), G2D_OP_FILL, 0, oversized, nullptr, {0, 0, size, size},
                                    0, 0, {}, 0};
        retire(draw(&impossible, 1), G2D_NO_MEMORY, 0);
        G2DDeviceStats rejected{};
        assert(g2d_device_stats(&rejected) == G2D_OK && rejected.resident_surfaces == after.resident_surfaces &&
               rejected.cache_evictions == after.cache_evictions && gpu.mec_kicks == completed);
        g2d_surface_release(oversized);
        printf("PASS %s 128 MiB BAR: 52 MiB resident, oversized draw rejected without eviction\n", label);
    }

    read_app_context = true;
    verify_gpu_region_read(canvas, expected, {2, 3, 11, 5}, label);
    read_app_context = false;

    const auto version = g2d_surface_content_version(canvas);
    retire(draw(&clipped, 1), G2D_OK, 0);
    assert(gpu.mec_kicks == completed && g2d_surface_content_version(canvas) == version && visible_matches());

    const uint32_t active_plane = direct ? kDcePlane + 2 * kDceStride : kDcePlane;
    if (device_output)
    {
        // Move the same checked GOP buffer to a different DCE head. While
        // that head is latching, keep the old pixels and the pending damage.
        seed_dce_plane(gpu, direct ? 2 : 0, output);
        if (direct) gpu.regs[kDcePlane] = 0;
        const auto caps = g2d_driver_capabilities();
        const G2DCommand deferred[]{
            {sizeof(G2DCommand), G2D_OP_FILL, 0, canvas, nullptr, patches[0], 0, 0, {41, 8, 187, 255}, 0},
            {sizeof(G2DCommand), G2D_OP_FILL, 0, canvas, nullptr, patches[1], 0, 0, {14, 199, 63, 255}, 0},
        };
        gpu.regs[active_plane + 0x10] = 4;
        retire(draw(&deferred[0], 1), G2D_OK, 1);
        assert(g2d_present_surface(canvas) == G2D_BUSY && gpu.mec_kicks == completed + 1 && visible_matches());
        retire(draw(&deferred[1], 1), G2D_OK, 1);
        G2DFence *pending = nullptr;
        assert(g2d_submit_present(canvas, nullptr, 0, &pending) == G2D_OK);
        retire(pending, G2D_BUSY, 0);
        assert(gpu.mec_kicks == completed + 2 && visible_matches() && g2d_driver_capabilities() == caps);
        gpu.regs[active_plane + 0x10] = 0;
        assert(backend.firmware_output_status() == G2D_OK);
        // Both updates must reach scanout. The unrelated pixel changed via
        // the GOP alias must survive because neither attempt wrote any output.
        for (const auto &op : deferred) apply_reference(op);
        assert(g2d_submit_present(canvas, nullptr, 0, &pending) == G2D_OK);
        retire(pending, G2D_OK, 0);
        assert(gpu.mec_kicks == completed + 3 && g2d_driver_capabilities() == caps);
        assert(visible_matches() && "output retry must preserve pixels outside both deferred regions");
        if (direct) std::puts("PASS Vega10 DCE head change kept the renderer and published both deferred regions");
        if (!direct) gpu.regs[kDcePlane] = 0;
        std::printf("PASS %s synchronous and queued BUSY preserve both regions for one sparse copy after latch\n",
                    label);
    }

    read_app_context = true;
    verify_gpu_live_draws(label);
    verify_gpu_disjoint_composites(label);
    verify_gpu_aliased_copies(label);
    read_app_context = false;
    const auto after_live = gpu.mec_kicks;

    gpu.stall_mec_rptr = true;
    G2DFence *late     = nullptr;
    if (device_output)
        assert(g2d_submit_present(canvas, nullptr, 0, &late) == G2D_OK && late);
    else
        late = draw(commands, std::size(commands));
    g2d_service();
    assert(gpu.mec_kicks == after_live + 1 && g2d_fence_poll(late) == G2D_PENDING);
    gpu.time += G2D_DEVICE_TIMEOUT_NS + 1;
    g2d_service();
    g2d_service();
    assert(!g2d_driver_capabilities() && g2d_fence_poll(late) == G2D_PENDING && !gpu.mec_drained);
    assert(!backend.can_restart() && backend.restart().result.status == G2D_BUSY && gpu.mec_kicks == after_live + 1);
    if (!device_output) assert(visible_matches());
    gpu.hqd(kHqdReadPointer)  = uint32_t(gpu.mec_doorbell);
    gpu.time                 += 20000000;
    retire(late, G2D_TIMED_OUT, 0);
    assert(gpu.mec_drained && g2d_unregister_driver(&backend) == G2D_OK);
    if (device_output)
    {
        assert(backend.firmware_output_status() == G2D_OK);
        if (direct)
            gpu.regs[active_plane + 0x12] += 2 * kMiB;
        else
            gpu.regs[vega10::kHdpBase] ^= 1;
        assert(backend.firmware_output_status() == G2D_DEVICE_LOST);
        assert(backend.restart().result.status == G2D_DEVICE_LOST && gpu.mec_kicks == after_live + 1);
        if (direct)
            gpu.regs[active_plane + 0x12] -= 2 * kMiB;
        else
            gpu.regs[vega10::kHdpBase] ^= 1;
        for (auto pixel : screen)
            assert(pixel == 0xd1);
    }
    const auto last_gpu_submission = gpu.mec_kicks;
    const auto psp_commands = gpu.command_writes;
    const auto psp_boots = gpu.boot_writes;
    const auto saved_screen = std::vector<uint8_t>(visible, visible + screen.size());
    if (direct)
    {
        gpu.regs[active_plane + 0x10] = 4;
        assert(backend.firmware_output_status() == G2D_BUSY);
        assert(backend.restart().result.status == G2D_BUSY && gpu.mec_kicks == last_gpu_submission);
        gpu.regs[active_plane + 0x10] = 0;
    }
    auto &foreign_queue = gpu.hqd(kHqdActive, (3 << 8) | (2 << 2));
    foreign_queue = 1;
    assert(backend.restart().result.status == G2D_BUSY && foreign_queue == 1 && backend.retired());
    foreign_queue = 0;
    gpu.stall_mec_rptr = false;
    assert(backend.can_restart() && !g2d_driver_capabilities());
    const auto restarted = backend.restart();
    assert(restarted.result.status == G2D_OK && restarted.completed_batches == 2 && restarted.verified_words == 2048);
    assert(!gpu.kernel_ring && gpu.command_writes == psp_commands && gpu.boot_writes == psp_boots);
    assert(gpu.mec_uploads == 2 && gpu.rlc_uploads == 1 && gpu.mec_kicks == last_gpu_submission + 2);
    assert(!memcmp(visible, saved_screen.data(), screen.size()) && !g2d_driver_capabilities());
    if (direct)
    {
        gpu.regs[active_plane + 0x10] = 4;
        assert(backend.install() == G2D_BUSY && !g2d_driver_capabilities() &&
               gpu.mec_kicks == last_gpu_submission + 2);
        gpu.regs[active_plane + 0x10] = 0;
    }
    assert(backend.install() == G2D_OK && (g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS));
    g2d_surface_release(canvas);
    canvas = nullptr;
    assert(g2d_surface_create_device_target(&target, &canvas) == G2D_OK);
    G2DDeviceStats restart_before{}, restart_after{};
    assert(g2d_device_stats(&restart_before) == G2D_OK);
    for (unsigned i = 0; i < 3; ++i)
    {
        commands[i].dst = canvas;
        apply_reference(commands[i]);
    }
    retire(draw(commands, 3), G2D_OK, 3);
    assert(gpu.mec_kicks == last_gpu_submission + 3 && g2d_present_surface(canvas) == G2D_OK && visible_matches());
    assert(gpu.mec_kicks == last_gpu_submission + 3 + unsigned(device_output));
    assert(g2d_device_stats(&restart_after) == G2D_OK &&
           restart_after.download_bytes == restart_before.download_bytes &&
           restart_after.native_batches == restart_before.native_batches + 1);
    if (device_output) assert(display_proofs == 2 && display_proof_status == G2D_OK && display_samples == 128);
    assert(g2d_unregister_driver(&backend) == G2D_OK && backend.can_restart());
    gpu.regs[vega10::kPspAlive] = 0;
    assert(backend.restart().result.status == G2D_UNSUPPORTED && !backend.can_restart() && !gpu.kernel_ring);
    std::printf("PASS %s warm restart: psp_reloads=0 verified_words=2048 native_commands=3 downloads=0 exact_output=1\n",
                label);
    g2d_surface_release(canvas);
    g2d_surface_release(source);
}
} // namespace

bool g2d_platform_can_run()
{
    return true;
}
bool g2d_platform_is_worker()
{
    return !read_app_context;
}
void     g2d_state_lock() {}
void     g2d_state_unlock() {}
uint64_t g2d_platform_now()
{
    return Model::active->time;
}
void g2d_platform_sleep(uint64_t ns)
{
    Model::active->time += ns;
    if (read_app_context)
    {
        read_app_context = false;
        g2d_service();
        read_app_context = true;
    }
}

bool g2d_platform_wait_completion(uint32_t *, uint32_t, uint64_t)
{
    return false;
}

void g2d_platform_notify_completion(uint32_t *event)
{
    __atomic_fetch_add(event, 1U, __ATOMIC_RELEASE);
}

G2DStatus g2d_platform_start_worker()
{
    return G2D_OK;
}
void g2d_platform_notify_worker() {}
extern "C" uint64_t gpu_now_ns() { return g2d_platform_now(); }
extern "C" void gpu_sleep_ns(uint64_t ns) { g2d_platform_sleep(ns); }
extern "C" G2DStatus gpu_pci_device(uint32_t index, GpuPciDevice *pci)
{
    assert(probe_fixture && pci);
    if (index >= probe_fixture->pci.size()) return G2D_INVALID;
    *pci = probe_fixture->pci[index];
    return G2D_OK;
}
extern "C" uint32_t gpu_pci_read32(const GpuPciDevice *, uint32_t) { abort(); }
vfs_node_t vfs_open(const char *) { abort(); }
int vfs_close(vfs_node_t) { abort(); }
size_t vfs_read(vfs_node_t, void *, size_t, size_t) { abort(); }
extern "C" int mbedtls_sha256(const unsigned char *, size_t, unsigned char *, int) { abort(); }
size_t create_kernel_worker(void *entry, void *argument, const char *name)
{
    assert(probe_fixture && !probe_fixture->workers && entry && !argument && !strcmp(name, "amd-gfx9"));
    ++probe_fixture->workers;
    return 0;
}
extern "C" G2DStatus gpu_mmio_map(const GpuPciDevice *pci, uint32_t bar, uint64_t offset, uint64_t bytes, void **mapped)
{
    assert(!probe_fixture && Model::active);
    auto &gpu = *Model::active;
    assert(pci && pci->vendor == 0x1002 && pci->device == 0x687f && bar == 0 && !offset);
    assert(bytes == 128 * 1024 && gpu.rom_shadow.size() * sizeof(uint32_t) == bytes);
    ++gpu.rom_shadow_maps;
    *mapped = gpu.rom_shadow.data();
    return G2D_OK;
}
void write_serial_fmt(const char *, ...) {}
void write_serial_string(const char *text)
{
    assert(probe_fixture);
    probe_fixture->reports += text;
}
void graphics_diagnostics_printf(const char *format, ...)
{
    if (probe_fixture)
    {
        char message[512];
        va_list arguments;
        va_start(arguments, format);
        const int bytes = vsnprintf(message, sizeof(message), format, arguments);
        va_end(arguments);
        assert(bytes > 0 && size_t(bytes) < sizeof(message));
        probe_fixture->reports += message;
        return;
    }
    assert(!strcmp(format, "gpu amd: first-present mode=%s transfer=mec status=%d "
                           "width=%u height=%u regions=%u samples=%u\n"));
    va_list arguments;
    va_start(arguments, format);
    const char *mode = va_arg(arguments, const char *);
    assert(!strcmp(mode, "dce") || !strcmp(mode, "gop"));
    display_proof_status = va_arg(arguments, int);
    const auto width = va_arg(arguments, unsigned), height = va_arg(arguments, unsigned);
    const auto regions = va_arg(arguments, unsigned);
    assert(width && height && regions);
    display_samples = va_arg(arguments, unsigned);
    va_end(arguments);
    ++display_proofs;
}

int main(int argc, char **argv)
{
    assert(argc <= 4);
    if (argc == 4)
    {
        assert(!strcmp(argv[1], "workstation-dce"));
        const auto device = strtoul(argv[3], nullptr, 16);
        assert(device == 0x6861 || device == 0x6863 || device == 0x6868);
        desktop_probe(argv[2], DesktopOutput::Dce, false, false, false, uint16_t(device));
        std::printf("PASS Vega10 workstation pci=1002:%04x board ROM, MEC batches, VRAM residency and DCE pixels\n",
                    unsigned(device));
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "pci-admission"))
    {
        test_pci_admission();
        return 0;
    }
    test_memory();
    test_scanout_binding();
    pause_and_wrap();
    if (argc == 2) copy_probe(argv[1]);
    if (argc == 3)
    {
        const std::string scenario = argv[1];
        if (scenario == "desktop" || scenario == "dce" || scenario == "gop-copy" || scenario == "dce-startup-latch" ||
            scenario == "dce-corrupt" || scenario == "gop-copy-corrupt" ||
            scenario == "dce-small-bar" || scenario == "gop-copy-small-bar")
        {
            const bool dce = scenario == "dce" || scenario == "dce-corrupt" || scenario == "dce-small-bar" ||
                             scenario == "dce-startup-latch";
            const auto mode = scenario == "desktop" ? DesktopOutput::CpuGop
                              : dce ? DesktopOutput::Dce : DesktopOutput::GpuGop;
            desktop_probe(argv[2], mode, scenario == "dce-corrupt" || scenario == "gop-copy-corrupt",
                          scenario == "dce-small-bar" || scenario == "gop-copy-small-bar",
                          scenario == "dce-startup-latch");
            std::cout << "PASS Vega10 device frames, retained VRAM, sparse uploads, " << scenario
                      << " regions and late recovery\n";
        }
        else
        {
            assert(std::string(argv[1]) == "mec");
            compute_probe(argv[2]);
            std::cout << "PASS Vega10 PSP MEC/RLC images, PM4 ordering, shader arguments, exact pixel reference and "
                         "queue ownership\n";
        }
    }
    std::cout << "PASS Vega10 VRAM exclusion, PSP and SDMA packets, ownership, and exact copy readback model\n";
}
