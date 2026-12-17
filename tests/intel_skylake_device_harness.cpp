// Independent PCI/MMIO/GGTT/BCS/Execlists model for the production Skylake owner.
// This exercises the real Gen9 owner and command stream, not Intel silicon.
#include "../kmod/gpu/intel/intel_pixel_programs.h"
#include "../kmod/gpu/intel/intel_skylake_backend.h"
#include "intel_resident_frame_cases.h"
#include "intel_resident_recovery_cases.h"
#include "gpu_region_read_cases.h"
#include <array>
#include <algorithm>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <graphics/managed_compositor.h>
#include <graphics/command_order.h>
#include <map>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

G2DStatus g2d_service_step(bool *progress);
uint64_t graphics_perf_test_intel_sync_bytes();

namespace {
constexpr uint32_t kTail = 0x22030, kHead = 0x22034, kStart = 0x22038, kControl = 0x2203c;
constexpr uint32_t kMode = 0x2209c, kPower = 0xa188, kAck = 0x130044, kFlush = 0x101008;
constexpr uint32_t kRenderWake = 0xa278, kRenderAck = 0xd84;
constexpr uint32_t kGfxMode = 0x2229c, kFirst = 128U * 1024 * 1024 / 4096;
constexpr uint32_t kPages = 256U * 1024 * 1024 / 4096;

struct Device;

struct Gen95Board
{
    uint16_t device;
    uint8_t revision;
    uint32_t fuse;
    uint32_t disable[3];
    uint32_t threads, rpcs;
    uint32_t eco_set, clock_set, credit_set;
};
Device       *active;
G2DDriverOps3 registered_ops{};
void         *registered_context{};
G2DDisplayOps registered_display{};
bool          locked{};

struct Device
{
    // Optional independent completion clock for the polling regression. The
    // production parser still consumes actual BCS/RCS wire commands/pixels.
    uint64_t                             autonomous_latency{}, bcs_ready{}, render_ready{};
    uint64_t                             posting_work{}, group_posts{};
    uint64_t                             mmio_reads{}, module_clock_reads{};
    bool                                 freeze_module_clock{}, regress_module_clock{};
    uint64_t                             frozen_module_clock{};
    bool                                 fail_mixed_preparation{};
    bool                                 vblank_stalled{};
    std::array<uint32_t, 64>             pci{};
    std::vector<uint32_t>                mmio;
    std::map<uint32_t, uint32_t>         registers;
    std::map<uint64_t, GpuDmaBuffer>     memory;
    std::vector<uint64_t>                table, original;
    std::vector<uint8_t>                 firmware;
    std::vector<std::array<uint32_t, 2>> writes;
    std::vector<G2DRect>                 copy_rects;
    uint64_t                             clock{}, physical{0x18000000}, last_fence{};
    uint32_t                             flushes{}, fills{}, copies{}, barriers{}, fences{};
    unsigned                             gop_device_copy_announcements{};
    unsigned                             scanout_proofs{}, scanout_samples{};
    int                                  scanout_proof_status{};
    uint64_t                             render_pixels{};
    uint32_t render_draws{}, render_copies{}, render_fences{}, render_submissions{}, render_setups{};
    uint32_t allocations{}, releases{}, resets{}, elsp_count{}, elsp[4]{};
    uint64_t render_context{};
    bool     boot_ready{true}, refuse_tail{}, consume{true}, refuse_wake_release{};
    bool     render_active{}, corrupt_render_pixels{}, lose_render_mode{};
    bool     skip_render_stores{};
    uint32_t corrupt_render_from{};
    bool     refuse_render_stop{}, fail_bcs_recheck{};
    uint32_t fail_allocation{};
    uint64_t scanout_dma_bytes{};
    unsigned scanout_dma_rejections{};
    bool     refuse_flip{}, corrupt_blt_output{};
    bool     drop_display_power_on_flip{};
    uint32_t display_pipe{};
    uint32_t flip_delay_polls{}, flip_polls_remaining{}, flip_target{};
    uint32_t live_reserved{};
    uint32_t complete_after_head_reads{}, sleep_calls{};
    const Gen95Board *gen95{};

    Device() : mmio(2U * 1024 * 1024 / 4), table(2 * 1024 * 1024 / 8)
    {
        assert(!active);
        active              = this;
        pci[0]              = 0x19168086;
        pci[1]              = 0x00100002; // Capabilities + memory, bus mastering initially disabled.
        pci[0x10 / 4]       = 0xe0000004; // BAR0 is the 64-bit register and GGTT BAR.
        pci[0x18 / 4]       = 0xd000000c; // BAR2 is the firmware's prefetchable 64-bit GGTT aperture.
        pci[0x34 / 4]       = 0xd0;
        pci[0xd0 / 4]       = 1;                     // PCI power management capability.
        pci[0x50 / 4]       = (5U << 8) | (1U << 6); // GMS=160 MiB, GGMS=2 MiB. These are separate fields.
        registers[kMode]    = 1U << 9;
        registers[kGfxMode] = 0;       // Reset-style direct ring-buffer mode using GGTT.
        registers[0x229c]   = 1U << 9; // Original BLT-only fixture: firmware PPGTT cannot be reset/stolen.
        registers[0x2234]   = 1;
        registers[0x23a0]   = 7;
        registers[0x45400]  = (1U << 28) | (1U << 30); // PG1 and PG2 are enabled.
        for (uint32_t i = kFirst; i < kFirst + kPages; ++i)
            table[i] = 2; // Preserve invalid firmware values with ignored bits set.
        original = table;
    }

    ~Device()
    {
        assert(memory.empty());
        active = nullptr;
    }

    GpuPciDevice descriptor(uint16_t device = 0x1916)
    {
        GpuPciDevice result{};
        result.vendor     = 0x8086;
        result.device     = device;
        result.class_code = 0x030000;
        result.bars[0]    = {0xe0000000, 16U * 1024 * 1024, 1};
        result.bars[2]    = {0xd0000000, 256U * 1024 * 1024, 1};
        result.cookie     = this;
        return result;
    }

    GpuPciDevice set_gen95(const Gen95Board &board)
    {
        gen95 = &board;
        auto result = descriptor(board.device);
        result.revision = board.revision;
        pci[0] = (uint32_t(board.device) << 16) | 0x8086;
        pci[2] = 0x03000000 | board.revision;
        registers[0x9120] = board.fuse;
        for (unsigned i = 0; i < 3; ++i) registers[0x9134 + i * 4] = board.disable[i];
        registers[0x4090] = 0x05;
        registers[0x940c] = 0x4010; // Firmware already applied this bit. Keep it on stop.
        registers[0x4ab8] = 0x40;
        return result;
    }

    uint64_t firmware_display(uint32_t width = 23, uint32_t height = 17, uint32_t pitch = 128,
                              uint32_t format = G2D_RGBA8888, uint32_t page_offset = 0,
                              uint32_t ggtt_offset = 8U * 1024 * 1024, uint32_t pipe = 0)
    {
        display_pipe = pipe;
        const uint32_t offset = pipe * 0x1000;
        firmware.assign(page_offset + uint64_t(pitch) * height, 0xa7);
        registers[0x70180 + offset] = (1U << 31) | (4U << 24) | (format == G2D_RGBA8888 ? 1U << 20 : 0U);
        registers[0x70188 + offset] = pitch / 64;
        registers[0x70190 + offset] = (height - 1) << 16 | (width - 1);
        registers[0x7019c + offset] = ggtt_offset;
        registers[0x701a4 + offset] = 0;
        registers[0x701ac + offset] = ggtt_offset;
        registers[0x6001c + offset] = (width - 1) << 16 | (height - 1);
        registers[0x43208] = registers[0x6f800] = registers[0x6f840] = registers[0x203c] = 0;
        registers[0x70080 + offset] = registers[0x70280 + offset] = registers[0x70380 + offset] = 0;
        for (uint32_t i = 0; i < (firmware.size() + 4095) / 4096; ++i)
            table[ggtt_offset / 4096 + i] = (0x30000000ULL + uint64_t(i) * 4096) | 1;
        original = table;
        return descriptor().bars[2].address + ggtt_offset + page_offset;
    }

    static uint32_t read(void *context, uint32_t offset)
    {
        auto &device = *static_cast<Device *>(context);
        if (offset == 0x9120 || (offset >= 0x9134 && offset <= 0x913c) || offset == 0x6f900 || offset == 0x6f940)
            assert(device.gen95);
        ++device.mmio_reads;
        if (device.autonomous_latency)
        {
            device.clock += 1000; // One model microsecond of MMIO observation work.
            device.complete_ready();
        }
        if (offset == kFlush) return 0;
        if (offset == kHead && device.complete_after_head_reads && device.registers[kHead] != device.registers[kTail] &&
            !--device.complete_after_head_reads)
            device.drain();
        // The aperture's tiling fences are uncore registers, outside the
        // Gen9 GT forcewake ranges. A D0 device exposes them after queue stop.
        const bool tiling_fence = offset >= 0x100000 && offset < 0x100100;
        if (!tiling_fence && offset != kPower && offset != kAck && offset != kRenderWake && offset != kRenderAck)
            assert(device.registers[kAck] & 1);
        if (offset == 0x203c) assert(device.registers[kRenderAck] & 1);
        if ((offset >= 0x70000 && offset < 0x71000) || offset == 0x43208 || offset == 0x6f800 || offset == 0x6f840)
            assert(device.registers[0x45400] & (1U << 28));
        if ((offset >= 0x71000 && offset < 0x73000) || offset == 0x60800 || offset == 0x60840 || offset == 0x61800 ||
            offset == 0x61840 || offset == 0x62800 || offset == 0x62840 || offset == 0x6101c || offset == 0x6201c ||
            offset == 0x68980 || offset == 0x68a80 || offset == 0x69180)
            assert(device.registers[0x45400] & (1U << 30));
        assert(offset != 0x69280); // Pipe C only has one scaler.
        return device.registers[offset] | (offset == 0x701ac + device.display_pipe * 0x1000 ? device.live_reserved : 0);
    }

    static void write(void *context, uint32_t offset, uint32_t value)
    {
        auto &device = *static_cast<Device *>(context);
        if (offset == 0x4090 || offset == 0x940c || offset == 0x4ab8) assert(device.gen95);
        device.writes.push_back({offset, value});
        if (offset == kPower || offset == kRenderWake)
        {
            assert((value >> 16) == 1 && !(value & 0xfffe));
            device.registers[offset]                               = value & 1;
            if ((value & 1) || !device.refuse_wake_release)
                device.registers[offset == kPower ? kAck : kRenderAck] = value & 1;
            return;
        }
        assert(device.registers[kAck] & 1);
        if (offset == 0x7019c || offset == 0x7119c || offset == 0x7219c)
        {
            assert(offset == 0x7019c + device.display_pipe * 0x1000);
            assert(!device.display_pipe || (device.registers[0x45400] & (1U << 30)));
            assert(!(value & ((256U * 1024) - 1)));
            device.registers[offset] = value;
            if (device.drop_display_power_on_flip)
            {
                device.registers[0x45400] &= ~(1U << 30);
                return;
            }
            if (device.refuse_flip)
            {
                device.flip_polls_remaining = 0;
                return;
            }
            if (device.flip_delay_polls)
            {
                device.flip_target          = value;
                device.flip_polls_remaining = device.flip_delay_polls;
                return;
            }
            device.registers[offset + 0x10] = value;
            return;
        }
        if (offset == kFlush)
        {
            assert(value == 1);
            ++device.flushes;
            return;
        }
        if (offset == kMode)
        {
            assert(!(value & (1U << 25)));
            const uint32_t mask      = value >> 16;
            device.registers[offset] = (device.registers[offset] & ~mask) | (value & mask);
            if (value & (1U << 8)) device.registers[offset] |= 1U << 9;
            return;
        }
        if (offset == 0x20d0)
        {
            assert(value == 0x00010001);
            if (device.refuse_render_stop && device.render_draws) return;
            device.registers[offset] = 3;
            return;
        }
        if (offset == 0x941c)
        {
            assert(value == 2 && device.registers[0x20d0] == 3 && !device.render_active);
            ++device.resets;
            device.registers[0x20d0] = device.registers[0x203c] = device.registers[0x229c] = 0;
            device.registers[0x2234]                                                       = 1;
            device.registers[0x23a0]                                                       = 7;
            return;
        }
        if (offset == 0x229c)
        {
            assert(value == 0x80008000 && device.resets);
            device.registers[offset] = value & 0xffff;
            return;
        }
        if (offset == 0x23a0)
        {
            assert((value >> 24) == 7 && ((value >> 8) & 7) <= 5);
            device.registers[offset] = (device.registers[offset] & 7) | (value & 0x700);
            return;
        }
        if (offset == 0x2230)
        {
            device.elsp[device.elsp_count++] = value;
            if (device.elsp_count == 4)
            {
                device.restore_render();
                device.elsp_count = 0;
                if (device.lose_render_mode) device.registers[0x229c] = 0;
            }
            return;
        }
        if (offset == kHead || offset == kStart) assert(!(device.registers[kControl] & 1));
        if (offset == kControl && (value & 1))
            assert((device.registers[kMode] & (1U << 8)) && (device.pci[1] & 4) && device.memory.size() >= 2);
        if (offset == kTail && (device.registers[kControl] & 1) && device.refuse_tail) return;
        device.registers[offset] = value;
        if (offset == kTail && (device.registers[kControl] & 1))
        {
            device.clock += device.posting_work;
            ++device.group_posts;
            device.registers[kMode] &= ~(1U << 9);
            device.bcs_ready         = device.clock + device.autonomous_latency;
        }
    }

    static uint64_t now(void *context)
    {
        return static_cast<Device *>(context)->clock;
    }

    static void sleep(void *context, uint64_t ns)
    {
        auto &device = *static_cast<Device *>(context);
        ++device.sleep_calls;
        const auto old_clock  = device.clock;
        device.clock         += ns;
        if (!device.vblank_stalled && old_clock / 16666666 != device.clock / 16666666)
        {
            const uint32_t offset = device.display_pipe * 0x1000;
            ++device.registers[0x70040 + offset];
            device.registers[0x700ac + offset] = device.registers[0x70084 + offset];
        }
        if (device.flip_polls_remaining && !device.refuse_flip && !--device.flip_polls_remaining)
            device.registers[0x701ac + device.display_pipe * 0x1000] = device.flip_target;
        if (device.autonomous_latency)
            device.complete_ready();
        else
        {
            if (device.consume && device.render_active) device.drain_render();
            if (device.consume && (device.registers[kControl] & 1)) device.drain();
        }
    }

    void complete_ready()
    {
        if (!consume) return;
        if (render_active && clock >= render_ready) drain_render();
        if ((registers[kControl] & 1) && registers[kHead] != registers[kTail] && clock >= bcs_ready) drain();
    }

    gpu::IntelRegisterIo io()
    {
        return {this, read, write, now, sleep};
    }

    uint8_t *translate(uint64_t address, uint32_t bytes)
    {
        assert(bytes <= 4096 - address % 4096 && address / 4096 < table.size());
        const uint64_t pte = table[address / 4096];
        assert(pte & 1);
        const uint64_t page = pte & 0x0000007ffffff000ULL;
        if (page >= 0x30000000 && page - 0x30000000 < firmware.size())
            return firmware.data() + page - 0x30000000 + address % 4096;
        for (auto &[base, allocation] : memory)
            if (page >= base && page - base < allocation.bytes)
                return static_cast<uint8_t *>(allocation.data) + page - base + address % 4096;
        assert(false && "GGTT references unknown or retired DMA");
        return nullptr;
    }

    std::vector<uint8_t> visible_scanout()
    {
        std::vector<uint8_t> result(firmware.size());
        const uint64_t       address = registers[0x701ac + display_pipe * 0x1000];
        for (uint64_t offset = 0; offset < result.size();)
        {
            uint32_t bytes = uint32_t(4096 - (address + offset) % 4096);
            if (bytes > result.size() - offset) bytes = uint32_t(result.size() - offset);
            std::memcpy(result.data() + offset, translate(address + offset, bytes), bytes);
            offset += bytes;
        }
        return result;
    }

    uint32_t get32(uint64_t address)
    {
        uint32_t value;
        std::memcpy(&value, translate(address, 4), 4);
        return value;
    }

    void put32(uint64_t address, uint32_t value)
    {
        std::memcpy(translate(address, 4), &value, 4);
    }

    uint64_t get64(uint64_t address)
    {
        uint64_t value;
        std::memcpy(&value, translate(address, 8), 8);
        return value;
    }

    void put64(uint64_t address, uint64_t value)
    {
        std::memcpy(translate(address, 8), &value, 8);
    }

    static uint32_t pixel(uint32_t mode, uint32_t src, uint32_t dst, bool swap, uint32_t threshold)
    {
        if (mode == 7) return threshold;
        if (swap) src = (src & 0xff00ff00U) | ((src & 255) << 16) | ((src >> 16) & 255);
        uint32_t a = src >> 24, da = dst >> 24;
        if (mode == 4) return src;
        if (mode == 5) return a > threshold ? src : dst;
        if (mode == 6) return src & 0xffffff;
        if (mode == 10) return src | 0xff000000U;
        if (mode == 2) a = (a * a + 127) / 255;
        const bool resolve = mode == 9;
        if (resolve && da != 1 && da != 254) return dst;
        if (mode != 3 && !resolve && !a) return dst;
        if (mode != 3 && !resolve && a == 255) return src;
        const bool sheet = mode == 1 || mode == 3 || mode == 8 || resolve;
        const uint32_t out_alpha = resolve ? da ^ 1U : mode == 8 ? (da >= 128 ? 254U : 1U)
                                 : sheet ? da : a + (da * (255 - a) + 127) / 255;
        uint32_t       value     = out_alpha << 24;
        for (uint32_t shift : {0U, 8U, 16U})
        {
            const uint32_t sc = (src >> shift) & 255, dc = (dst >> shift) & 255;
            const uint32_t channel  = sheet ? (sc * a + dc * (255 - a)) >> 8
                                                             : (sc * a + dc * da * (255 - a) / 255 + out_alpha / 2) /
                                                                  (out_alpha ? out_alpha : 1);
            value                  |= (channel & 255) << shift;
        }
        return value;
    }

    uint32_t program_mode(uint64_t address)
    {
        // The separate native-byte suite decodes and executes each real EU
        // instruction. This model checks that RCS binds those exact bytes and
        // consumes their public buffer/dispatch contract through GGTT.
        const std::pair<const uint32_t *, uint32_t> programs[]{
            {gpu::kIntelPixel_skylake_source_over,    sizeof(gpu::kIntelPixel_skylake_source_over)   },
            {gpu::kIntelPixel_skylake_sheet,          sizeof(gpu::kIntelPixel_skylake_sheet)         },
            {gpu::kIntelPixel_skylake_coverage,       sizeof(gpu::kIntelPixel_skylake_coverage)      },
            {gpu::kIntelPixel_skylake_peek,           sizeof(gpu::kIntelPixel_skylake_peek)          },
            {gpu::kIntelPixel_skylake_copy,           sizeof(gpu::kIntelPixel_skylake_copy)          },
            {gpu::kIntelPixel_skylake_alpha_test,     sizeof(gpu::kIntelPixel_skylake_alpha_test)    },
            {gpu::kIntelPixel_skylake_rgb_zero_alpha, sizeof(gpu::kIntelPixel_skylake_rgb_zero_alpha)},
            {gpu::kIntelPixel_skylake_fill,           sizeof(gpu::kIntelPixel_skylake_fill)          },
            {gpu::kIntelPixel_skylake_sheet_mask,     sizeof(gpu::kIntelPixel_skylake_sheet_mask)    },
            {gpu::kIntelPixel_skylake_peek_resolve,   sizeof(gpu::kIntelPixel_skylake_peek_resolve)  },
            {gpu::kIntelPixel_skylake_copy_opaque,    sizeof(gpu::kIntelPixel_skylake_copy_opaque)   }
        };
        for (uint32_t mode = 0; mode < sizeof(programs) / sizeof(programs[0]); ++mode)
        {
            bool match = true;
            for (uint32_t word = 0; word < programs[mode].second / 4; ++word)
                if (get32(address + word * 4) != programs[mode].first[word])
                {
                    match = false;
                    break;
                }
            if (match) return mode;
        }
        assert(false && "RCS invoked an unknown/unvalidated native EU program");
        return 99;
    }

    void dispatch_render(uint64_t heap, uint64_t curbe, uint64_t descriptor, uint32_t groups, uint32_t rows)
    {
        const uint32_t binding = get32(descriptor + 16);
        assert(get32(descriptor + 8) == (1U << 18) && (binding & 0xffff007fU) == 3);
        assert(get32(descriptor + 20) == (1U << 16) && get32(descriptor + 24) == 1);
        const uint32_t          mode = program_mode(heap + get32(descriptor));
        std::array<uint32_t, 8> params{};
        for (uint32_t i = 0; i < 8; ++i)
            params[i] = get32(curbe + i * 4);
        assert(params[4] && groups == (params[4] + 7) / 8 && rows == params[5]);
        render_pixels          += uint64_t(params[4]) * rows;
        const auto raw_surface  = [&](uint32_t binding) {
            const uint64_t state = heap + get32(heap + (get32(descriptor + 16) & 0xffe0U) + binding * 4);
            assert(get32(state) == ((4U << 29) | (0x1ffU << 18)));
            assert(get32(state + 4) == (2U << 24) && get32(state + 36) == 0);
            return uint64_t(get32(state + 32));
        };
        const uint64_t src = raw_surface(0), dst = raw_surface(1), out = raw_surface(2);
        assert(dst == out && (mode == 7 || src != dst));
        if (mode == 4) ++render_copies;
        for (uint32_t y = 0; y < rows; ++y)
            for (uint32_t x = 0; x < params[4]; ++x)
            {
                const uint64_t source = src + params[1] + uint64_t(y) * params[0] + x * 4;
                const uint64_t target = dst + params[3] + uint64_t(y) * params[2] + x * 4;
                if (!skip_render_stores)
                    put32(target, pixel(mode, mode == 7 ? 0 : get32(source), mode == 7 ? 0 : get32(target), params[6],
                                        params[7]));
            }
        ++render_draws;
        if (corrupt_render_pixels || (corrupt_render_from && render_submissions >= corrupt_render_from))
            put32(out + params[3], get32(out + params[3]) ^ 1);
        if (fail_bcs_recheck) fail_allocation = allocations + 1;
    }

    void render_event(uint32_t flags, uint32_t id)
    {
        uint32_t cursor                = registers[0x23a0] & 7;
        cursor                         = cursor == 7 ? 0 : (cursor + 1) % 6;
        registers[0x2370 + cursor * 8] = flags;
        registers[0x2374 + cursor * 8] = id;
        registers[0x23a0]              = (registers[0x23a0] & ~7U) | cursor;
    }

    void restore_render()
    {
        clock += posting_work;
        ++group_posts;
        assert(elsp[0] == 0 && elsp[1] == 0 && elsp[2] == 1 && (elsp[3] & 4095) == 0x0d);
        assert(!render_active && !(registers[0x2234] & 0xc01c) && registers[0x229c] == 0x8000);
        render_context       = elsp[3] & ~4095U;
        const uint64_t state = render_context + 4096;
        assert(get32(state) == 0 && get32(state + 4) == 0x1100101b && get32(state + 12) == 0xffff0001);
        for (uint32_t i = 2; i < 30; i += 2)
            registers[get32(state + i * 4)] = get32(state + (i + 1) * 4);
        assert(registers[0x2034] == 0 && registers[0x2030] && !(registers[0x2030] & 7));
        assert(get32(state + 0x84) == 0x11001011 && get32(state + 0x104) == 0x11000001);
        assert(get32(state + 0x108) == 0x20c8);
        assert(get32(state + 0x10c) == (gen95 ? gen95->rpcs : 0x80048088U));
        if (gen95)
        {
            assert(registers[0x4090] == gen95->eco_set && registers[0x940c] == gen95->clock_set);
            assert(registers[0x4ab8] == gen95->credit_set);
        }
        get32(render_context + 20 * 4096 - 4); // Entire documented context image remains pinned.
        render_active     = true;
        render_ready      = clock + autonomous_latency;
        registers[0x2234] = 0x4010;
        render_event(1, 0);
        ++render_submissions;
    }

    void drain_render()
    {
        const uint64_t ring  = registers[0x2038];
        const uint32_t bytes = (registers[0x203c] & 0x1ff000) + 4096, tail = registers[0x2030];
        uint32_t       position = registers[0x2034] & 0x1ffffc;
        uint64_t       heap{}, curbe{}, descriptor{};
        for (uint32_t budget = 0; position != tail; ++budget)
        {
            assert(budget < bytes / 4 && position < bytes);
            const uint32_t header   = get32(ring + position);
            const bool     pipeline = (header & 0xffff0000) == 0x69040000;
            const uint32_t length   = !header || pipeline ? 1 : (header & 255) + 2;
            assert(position + length * 4 <= bytes);
            const auto word = [&](uint32_t i) {
                assert(i < length);
                return get32(ring + position + i * 4);
            };
            if (!header || pipeline) {}
            else if ((header & 0xff800000) == 0x11000000)
            {
                assert(length & 1);
                for (uint32_t i = 1; i < length; i += 2)
                {
                    if (word(i) == 0xe4f0 || word(i) == 0x7300) assert(gen95);
                    registers[word(i)] = word(i + 1);
                }
            }
            else if (header == 0x7a000004)
            {
                if (word(1) & (1U << 14))
                {
                    assert((word(1) & ((1U << 24) | (1U << 20) | (1U << 18) | (1U << 5))) ==
                           ((1U << 24) | (1U << 20) | (1U << 18) | (1U << 5)));
                    put64(uint64_t(word(2)) | (uint64_t(word(3)) << 32), word(4) | (uint64_t(word(5)) << 32));
                    ++render_fences;
                }
            }
            else if (header == 0x61010011)
            {
                heap = word(4) & ~4095U;
                for (uint32_t base : {1, 4, 6, 8, 10, 16})
                    assert(word(base) == (heap | 0x21) && !word(base + 1));
                assert((word(12) & 0xfffU) == 1 && word(12) >= 0x1001 && word(12) <= 0x10001);
                for (unsigned i = 13; i < 16; ++i)
                    assert(word(i) == word(12));
                ++render_setups;
            }
            else if (header == 0x780e0000)
                assert(word(1) == 0);
            else if (header == 0x79190002)
                assert(word(1) == 2 && !word(2) && !word(3));
            else if (header == 0x70000007)
            {
                const uint32_t threads = gen95 ? gen95->threads : 168;
                assert(!word(1) && !word(2) && word(3) == (((threads - 1) << 16) | 256U) && word(5) == 2);
                if (gen95) assert(registers[0xe4f0] == 0x81008100 && registers[0x7300] == 0x80308030);
            }
            else if (header == 0x70040000)
                assert(word(1) == 0);
            else if (header == 0x70010002)
            {
                assert(!word(1) && word(2) == 64);
                curbe = heap + word(3);
            }
            else if (header == 0x70020002)
            {
                assert(!word(1) && word(2) == 32);
                descriptor = heap + word(3);
            }
            else
            {
                assert(header == 0x7105000d && heap && curbe && descriptor);
                assert(!word(1) && !word(2) && !word(3) && !word(4) && !word(5) && !word(6));
                assert(!word(8) && !word(9) && !word(11) && word(12) == 1 && word(13) == 255 && word(14) == 255);
                assert(registers[0xc804] == 1 && (registers[0xb020] >> 16) == 0x10);
                assert(registers[0x7034] == 0x80000140 && (registers[0xb118] & (1U << 21)));
                dispatch_render(heap, curbe, descriptor, word(7), word(10));
            }
            position += length * 4;
        }
        registers[0x2034] = tail;
        put32(render_context + 4096 + 5 * 4, tail);
        render_active     = false;
        registers[0x2234] = 1;
        render_event(0x18, 1);
    }

    void drain()
    {
        const uint64_t ring     = registers[kStart];
        const uint32_t bytes    = (registers[kControl] & 0x1ff000) + 4096;
        uint32_t       position = registers[kHead] & 0x1ffffc;
        const uint32_t tail     = registers[kTail];
        uint64_t corrupt_address = UINT64_MAX;
        for (uint32_t budget = 0; position != tail; ++budget)
        {
            assert(budget < bytes / 4 && position < bytes);
            uint32_t packet[10]{};
            packet[0]      = get32(ring + position);
            uint32_t count = 1;
            if (!packet[0]) {}
            else if ((packet[0] >> 29) == 2)
            {
                assert(registers[kAck] & 1);
                const uint32_t opcode = (packet[0] >> 22) & 127;
                count                 = (packet[0] & 255) + 2;
                assert((opcode == 0x50 && count == 7) || (opcode == 0x53 && count == 10));
                assert(position + count * 4 <= bytes);
                for (uint32_t i = 1; i < count; ++i)
                    packet[i] = get32(ring + position + i * 4);
                const uint32_t dst_pitch = packet[1] & 0xffff;
                const uint32_t left = packet[2] & 0xffff, top = packet[2] >> 16;
                const uint32_t right = packet[3] & 0xffff, bottom = packet[3] >> 16;
                const uint64_t dst = packet[4] | (uint64_t(packet[5]) << 32);
                assert(dst_pitch >= right * 4 && bottom > top && right > left);
                if (opcode == 0x50)
                {
                    const uint32_t color = packet[6];
                    for (uint32_t y = top; y < bottom; ++y)
                        for (uint32_t x = left; x < right; ++x)
                            put32(dst + uint64_t(y) * dst_pitch + uint64_t(x) * 4, color);
                    ++fills;
                }
                else
                {
                    const uint32_t src_x = packet[6] & 0xffff, src_y = packet[6] >> 16;
                    const uint32_t src_pitch = packet[7] & 0xffff;
                    const uint64_t src       = packet[8] | (uint64_t(packet[9]) << 32);
                    assert(src_pitch >= (src_x + right - left) * 4);
                    for (uint32_t y = 0; y < bottom - top; ++y)
                        for (uint32_t x = 0; x < right - left; ++x)
                        {
                            const uint32_t pixel =
                                get32(src + uint64_t(src_y + y) * src_pitch + uint64_t(src_x + x) * 4);
                            put32(dst + uint64_t(top + y) * dst_pitch + uint64_t(left + x) * 4, pixel);
                        }
                    ++copies;
                    copy_rects.push_back({int32_t(left), int32_t(top), right - left, bottom - top});
                    if (corrupt_blt_output) corrupt_address = dst + uint64_t(top) * dst_pitch + left * 4;
                }
            }
            else
            {
                assert((registers[kAck] & 1) && ((packet[0] >> 23) & 0x3f) == 0x26);
                count = (packet[0] & 0x3f) + 2;
                assert(count == 5 && position + count * 4 <= bytes);
                for (uint32_t i = 1; i < count; ++i)
                    packet[i] = get32(ring + position + i * 4);
                if (packet[0] & (1U << 14))
                {
                    assert(packet[0] & (1U << 18));
                    assert((packet[1] & 63) == 4);
                    const uint64_t address = (packet[1] & ~63U) | (uint64_t(packet[2]) << 32);
                    last_fence             = uint64_t(packet[3]) | (uint64_t(packet[4]) << 32);
                    put64(address, last_fence);
                    ++fences;
                }
                else
                {
                    assert(!(packet[0] & ((1U << 14) | (1U << 18))));
                    for (uint32_t i = 1; i < count; ++i)
                        assert(packet[i] == 0);
                    ++barriers;
                }
            }
            position += count * 4;
            if (position == bytes) position = 0;
        }
        if (corrupt_address != UINT64_MAX)
        {
            put32(corrupt_address, get32(corrupt_address) ^ 1U);
            corrupt_blt_output = false;
        }
        registers[kHead]  = tail;
        registers[kMode] |= 1U << 9;
    }
};
} // namespace

extern "C" uint32_t gpu_pci_read32(const GpuPciDevice *pci, uint32_t offset)
{
    assert(active && pci->cookie == active && offset <= 252 && !(offset & 3));
    return active->pci[offset / 4];
}

extern "C" void gpu_pci_write32(const GpuPciDevice *pci, uint32_t offset, uint32_t value)
{
    assert(active && pci->cookie == active && offset == 4 && !(value >> 16));
    active->pci[1] = (active->pci[1] & 0xffff0000) | value;
}

extern "C" G2DStatus gpu_mmio_map(const GpuPciDevice *pci, uint32_t bar, uint64_t offset, uint64_t bytes, void **mapped)
{
    assert(active && pci->cookie == active && bar == 0);
    if (!offset)
    {
        assert(bytes == 2U * 1024 * 1024);
        *mapped = active->mmio.data();
    }
    else
    {
        assert(offset == 8U * 1024 * 1024 && bytes == active->table.size() * 8);
        *mapped = active->table.data();
    }
    return G2D_OK;
}

extern "C" G2DStatus gpu_dma_allocate(uint64_t bytes, GpuDmaBuffer *buffer)
{
    *buffer = {};
    if (++active->allocations == active->fail_allocation) return G2D_NO_MEMORY;
    if (active->fail_mixed_preparation && active->render_submissions >= 85)
    {
        active->fail_mixed_preparation = false;
        return G2D_NO_MEMORY;
    }
    bytes      = (bytes + 4095) & ~4095ULL;
    if (bytes == active->scanout_dma_bytes &&
        std::any_of(active->memory.begin(), active->memory.end(),
                    [bytes](const auto &entry) { return entry.second.bytes == bytes; }))
    {
        ++active->scanout_dma_rejections;
        return G2D_NO_MEMORY;
    }
    void *data = std::aligned_alloc(4096, bytes);
    assert(data);
    std::memset(data, 0, bytes);
    *buffer = {active->physical, bytes, data};
    assert(active->memory.emplace(buffer->physical, *buffer).second);
    active->physical += bytes + 0x9000;
    return G2D_OK;
}

extern "C" void gpu_dma_release(GpuDmaBuffer *buffer)
{
    if (!buffer->data) return;
    assert(active->memory.erase(buffer->physical) == 1);
    ++active->releases;
    std::free(buffer->data);
    *buffer = {};
}

extern "C" uint32_t gpu_boot_display_ready()
{
    return active->boot_ready;
}
extern "C" uint64_t gpu_now_ns()
{
    ++active->module_clock_reads;
    if (active->freeze_module_clock) return active->frozen_module_clock;
    if (active->regress_module_clock) return active->frozen_module_clock - active->module_clock_reads;
    return active->clock;
}
extern "C" void gpu_sleep_ns(uint64_t ns)
{
    active->clock += ns;
}

void write_serial_fmt(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    if (!strcmp(format, "gpu intel gen9.5: first-present mode=%s transfer=bcs status=%d "
                        "width=%u height=%u regions=%u samples=%u\n"))
    {
        va_list probe;
        va_copy(probe, args);
        const char *mode = va_arg(probe, const char *);
        assert(!strcmp(mode, "gop") || !strcmp(mode, "scanout"));
        active->gop_device_copy_announcements += !strcmp(mode, "gop");
        ++active->scanout_proofs;
        active->scanout_proof_status = va_arg(probe, int);
        const auto width = va_arg(probe, unsigned), height = va_arg(probe, unsigned);
        const auto regions = va_arg(probe, unsigned);
        assert(width && height && regions);
        active->scanout_samples = va_arg(probe, unsigned);
        va_end(probe);
    }
    std::vfprintf(stderr, format, args);
    va_end(args);
}

void graphics_diagnostics_printf(const char *, ...) {}

bool g2d_platform_can_run()
{
    return !locked;
}
static bool read_app_context;

bool g2d_platform_is_worker()
{
    return !read_app_context;
}
void g2d_state_lock()
{
    assert(!locked);
    locked = true;
}
void g2d_state_unlock()
{
    assert(locked);
    locked = false;
}
uint64_t g2d_platform_now()
{
    assert(!locked);
    return active->clock;
}
void g2d_platform_sleep(uint64_t ns)
{
    assert(!locked);
    Device::sleep(active, ns);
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

void g2d_platform_notify_worker()
{
    assert(!locked);
}

G2DStatus g2d_platform_start_worker()
{
    return G2D_OK;
}

extern "C" G2DStatus __real_g2d_register_driver3(const G2DDriverDesc *, const G2DDriverOps3 *, void *);
extern "C" G2DStatus __wrap_g2d_register_driver3(const G2DDriverDesc *desc, const G2DDriverOps3 *ops, void *context)
{
    const auto result = __real_g2d_register_driver3(desc, ops, context);
    if (result == G2D_OK)
    {
        registered_ops     = *ops;
        registered_context = context;
    }
    return result;
}

extern "C" G2DStatus __real_g2d_register_display(void *, const G2DDisplayOps *);
extern "C" G2DStatus __wrap_g2d_register_display(void *context, const G2DDisplayOps *ops)
{
    const auto result = __real_g2d_register_display(context, ops);
    if (result == G2D_OK) registered_display = *ops;
    return result;
}

void backend_frame_and_native_presentation()
{
    Device               d;
    gpu::SkylakeBackend  backend;
    auto                 pci = d.descriptor();
    auto                 io  = d.io();
    const G2DSurfaceDesc output_desc{23, 17, 128, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const uint64_t       aperture = d.firmware_display(output_desc.width, output_desc.height,
                                                       uint32_t(output_desc.stride_bytes), output_desc.format);
    assert(backend.initialize(pci, &io) == G2D_OK);
    assert(d.fills == 2 && d.copies == 6 && d.barriers == 8 && d.fences == 2);
    assert(backend.install() == G2D_OK && registered_context == &backend);

    const G2DSurfaceDesc desc{23, 17, 23 * 4 + 12, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> input(desc.stride_bytes * desc.height, 0x27);
    std::vector<uint8_t> expected(input.size(), 0x27);
    std::vector<uint8_t> output(output_desc.stride_bytes * output_desc.height, 0xa7);
    G2DSurfaceView       in{desc, input.data(), input.size(), G2D_ACCESS_READ};
    G2DSurfaceView       reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    assert(backend.configure_display(output_desc, aperture) == G2D_OK && backend.install_display() == G2D_OK);
    assert(registered_ops.upload_region && registered_display.present_damage);

    void *native{};
    assert(registered_ops.single.create_surface(&backend, &desc, &native) == G2D_OK);
    assert(registered_ops.upload_region(&backend, native, &in, nullptr) == G2D_INVALID);
    assert(registered_ops.single.upload(&backend, native, &in) == G2D_OK);
    G2DDriverOperation operation{
        sizeof(G2DDriverOperation), G2D_OP_FILL, 0, native, nullptr, {2,  3,  17,  11 },
             0, 0, {91, 37, 203, 127},
             0
    };
    assert(g2d_fill_rect(&reference, &operation.rect, operation.color) == G2D_OK);
    assert(registered_ops.submit_batch(&backend, &operation, 1, {101, 1}) == G2D_PENDING);
    d.drain();
    assert(registered_ops.single.poll_fence(&backend, {101, 1}) == G2D_OK);
    const uint32_t copies = d.copies;
    assert(registered_display.present(&backend, native, &desc) == G2D_OK);
    assert(d.copies == copies + 2); // Preserve pitch padding, then publish the frame with Gen9 BLTs.
    assert(d.visible_scanout().size() == output.size());
    for (uint32_t y = 0; y < desc.height; ++y)
        assert(std::memcmp(d.visible_scanout().data() + uint64_t(y) * output_desc.stride_bytes,
                           expected.data() + uint64_t(y) * desc.stride_bytes, desc.width * 4) == 0);
    for (uint32_t y = 0; y < output_desc.height; ++y)
        for (uint32_t x = desc.width * 4; x < output_desc.stride_bytes; ++x)
            assert(d.visible_scanout()[uint64_t(y) * output_desc.stride_bytes + x] == 0xa7);
    const auto visible = d.visible_scanout();
    registered_ops.single.release_surface(&backend, native);
    assert(d.visible_scanout() == visible); // Render allocation retirement cannot retire firmware scanout.
    const G2DStatus stopped = g2d_unregister_driver(&backend);
    assert(stopped == G2D_OK && backend.firmware_output_preserved() && d.memory.empty() && d.table == d.original &&
           d.visible_scanout() == visible && d.firmware == visible);
    registered_ops     = {};
    registered_context = nullptr;
    registered_display = {};
}

void partial_transfer_and_scanout_history()
{
    Device               d;
    const auto           aperture = d.firmware_display(83, 37, 384);
    gpu::SkylakeGpu      gpu;
    auto                 io = d.io();
    const G2DSurfaceDesc desc{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.configure_display(desc, aperture) == G2D_OK);
    gpu::IntelSurface *surface{};
    assert(gpu.create(desc, &surface) == G2D_OK);
    auto pixels = d.firmware, expected = d.firmware;
    for (uint32_t y = 0; y < desc.height; ++y)
        std::memset(pixels.data() + uint64_t(y) * desc.stride_bytes, 0x39, desc.width * 4);
    expected = pixels;
    G2DSurfaceView input{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
    assert(gpu.upload(surface, input) == G2D_OK);
    const G2DRect updates[]{
        {1,  2,  3, 4},
        {73, 27, 7, 5},
        {20, 11, 6, 8},
        {23, 14, 2, 3},
        {0,  0,  1, 1}
    };
    for (uint32_t frame = 0; frame < 5; ++frame)
    {
        const auto area = updates[frame];
        std::memset(pixels.data(), 0xee, pixels.size()); // Undeclared pixels must not be uploaded.
        for (uint32_t y = uint32_t(area.y); y < uint32_t(area.y) + area.height; ++y)
            for (uint32_t x = uint32_t(area.x); x < uint32_t(area.x) + area.width; ++x)
                for (uint32_t channel = 0; channel < 4; ++channel)
                    expected[y * desc.stride_bytes + x * 4 + channel] =
                        pixels[y * desc.stride_bytes + x * 4 + channel] = uint8_t(17 + frame * 41 + channel * 13);
        assert(gpu.upload_region(surface, input, area) == G2D_OK);
        const auto copies = d.copy_rects.size();
        assert(gpu.present(surface, &area) == G2D_OK);
        assert(d.visible_scanout() == expected); // Includes BOTH slots' older, disjoint damage and pitch padding.
        const auto copied = d.copy_rects.back();
        if (frame < 2)
        {
            assert(d.copy_rects.size() == copies + 2);
            assert(copied.x == 0 && copied.y == 0 && copied.width == desc.width && copied.height == desc.height);
        }
        else
        {
            // Frame 3 is wholly inside its predecessor. The other pairs
            // require two discrete BLTs in the one display operation.
            const auto previous = updates[frame - 1];
            assert(d.copy_rects.size() == copies + (frame == 3 ? 1 : 2));
            auto copied_exactly = [&](const G2DRect &wanted) {
                return std::any_of(d.copy_rects.begin() + copies, d.copy_rects.end(), [&](const G2DRect &part) {
                    return part.x == wanted.x && part.y == wanted.y && part.width == wanted.width &&
                           part.height == wanted.height;
                });
            };
            assert(copied_exactly(previous));
            if (frame != 3) assert(copied_exactly(area));
        }
    }
    const G2DRect        read_area{22, 13, 7, 9};
    const G2DSurfaceDesc read_desc{7, 9, 40, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> readback(read_desc.stride_bytes * read_desc.height, 0x5d);
    G2DSurfaceView       output{read_desc, readback.data(), readback.size(), G2D_ACCESS_WRITE};
    assert(gpu.download(surface, read_area, output) == G2D_OK);
    for (uint32_t y = 0; y < read_area.height; ++y)
    {
        assert(!std::memcmp(readback.data() + y * read_desc.stride_bytes,
                            expected.data() + (y + read_area.y) * desc.stride_bytes + read_area.x * 4,
                            read_area.width * 4));
        for (uint32_t byte = read_area.width * 4; byte < read_desc.stride_bytes; ++byte)
            assert(readback[y * read_desc.stride_bytes + byte] == 0x5d);
    }
    for (const G2DRect invalid : {
             G2DRect{},
             {-1, 0, 3, 4},
             {80, 0, 4, 1},
             {0, 37, 1, 1}
    })
    {
        assert(gpu.upload_region(surface, input, invalid) == G2D_INVALID);
        assert(gpu.present(surface, &invalid) == G2D_OK); // Unknown damage conservatively copies the full frame.
        const auto copied = d.copy_rects.back();
        assert(copied.x == 0 && copied.y == 0 && copied.width == desc.width && copied.height == desc.height);
        assert(d.visible_scanout() == expected);
    }
    assert(gpu.release(surface) == G2D_OK && gpu.stop() == G2D_OK);
    assert(d.firmware == expected && d.memory.empty() && d.table == d.original);
}

void small_copy_observation_budget()
{
    Device               d;
    const auto           aperture = d.firmware_display(83, 37, 384);
    gpu::SkylakeGpu      gpu;
    auto                 io = d.io();
    const G2DSurfaceDesc desc{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.configure_display(desc, aperture) == G2D_OK);
    gpu::IntelSurface *surface{};
    assert(gpu.create(desc, &surface) == G2D_OK);
    auto pixels = d.firmware;
    for (uint32_t y = 0; y < desc.height; ++y)
        std::memset(pixels.data() + y * desc.stride_bytes, 0x67, desc.width * 4);
    G2DSurfaceView input{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
    assert(gpu.upload(surface, input) == G2D_OK);
    const auto slept            = d.sleep_calls;
    d.complete_after_head_reads = 2;
    assert(gpu.present(surface) == G2D_OK && d.visible_scanout() == pixels);
    assert(d.sleep_calls == slept);     // Completion was observed before a scheduling round trip.
    d.complete_after_head_reads = 1000; // Budget expires; retain the ordinary timed-sleep path.
    assert(gpu.present(surface) == G2D_OK && d.visible_scanout() == pixels);
    assert(d.sleep_calls > slept && d.complete_after_head_reads > 900);
    d.complete_after_head_reads = 0;
    assert(gpu.release(surface) == G2D_OK && gpu.stop() == G2D_OK && d.memory.empty());
}

void display_flip_delay_and_recovery()
{
    for (uint32_t reserved : {0U, 0x20U, 0xff0U})
    {
        Device d;
        d.live_reserved               = reserved;
        const auto           aperture = d.firmware_display(83, 37, 384);
        gpu::SkylakeGpu      gpu;
        auto                 io = d.io();
        const G2DSurfaceDesc desc{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.configure_display(desc, aperture) == G2D_OK);
        gpu::IntelSurface *surface{};
        assert(gpu.create(desc, &surface) == G2D_OK);
        std::vector<uint8_t> pixels = d.firmware;
        for (uint32_t y = 0; y < desc.height; ++y)
            std::memset(pixels.data() + uint64_t(y) * desc.stride_bytes, 0x39, desc.width * 4);
        G2DSurfaceView input{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
        assert(gpu.upload(surface, input) == G2D_OK);
        d.flip_delay_polls = 3;
        assert(gpu.present(surface) == G2D_OK && !d.flip_polls_remaining);
        assert(d.visible_scanout() == pixels);
        d.live_reserved ^= 0x40; // Unspecified low bits can change after the address latch.
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
        assert(d.visible_scanout() == pixels && gpu.firmware_output_preserved());
    }
    {
        Device d;
        d.live_reserved               = 0x20;
        const auto           aperture = d.firmware_display(83, 37, 384);
        const auto           original = d.visible_scanout();
        gpu::SkylakeGpu      gpu;
        auto                 io = d.io();
        const G2DSurfaceDesc desc{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.configure_display(desc, aperture) == G2D_OK);
        gpu::IntelSurface *surface{};
        assert(gpu.create(desc, &surface) == G2D_OK);
        std::vector<uint8_t> pixels(desc.stride_bytes * desc.height, 0x93);
        G2DSurfaceView       input{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
        assert(gpu.upload(surface, input) == G2D_OK);
        d.refuse_flip = true;
        assert(gpu.present(surface) == G2D_TIMED_OUT && d.visible_scanout() == original);
        const auto pinned = d.memory.size();
        assert(pinned && gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
        assert(d.visible_scanout() == original && gpu.firmware_output_preserved());
    }
    {
        Device               d;
        const auto           aperture = d.firmware_display(83, 37, 384);
        gpu::SkylakeGpu      gpu;
        auto                 io = d.io();
        const G2DSurfaceDesc desc{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.configure_display(desc, aperture) == G2D_OK);
        gpu::IntelSurface *surface{};
        assert(gpu.create(desc, &surface) == G2D_OK);
        std::vector<uint8_t> pixels = d.firmware;
        for (uint32_t y = 0; y < desc.height; ++y)
            std::memset(pixels.data() + uint64_t(y) * desc.stride_bytes, 0x6b, desc.width * 4);
        G2DSurfaceView input{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
        assert(gpu.upload(surface, input) == G2D_OK && gpu.present(surface) == G2D_OK);
        d.refuse_flip     = true;
        const auto pinned = d.memory.size();
        assert(gpu.stop() == G2D_TIMED_OUT && d.memory.size() == pinned);
        d.refuse_flip = false;
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
        assert(d.visible_scanout() == pixels && gpu.firmware_output_preserved());
    }
}

void resident_device_frames(uint32_t format)
{
    Device               d;
    d.registers[0x229c] = 0;
    const auto           aperture = d.firmware_display(83, 37, 384, format);
    auto                 io       = d.io();
    gpu::SkylakeBackend  backend;
    const G2DSurfaceDesc display{83, 37, 384, format, G2D_ALPHA_STRAIGHT};
    assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
    assert(backend.configure_display(display, aperture) == G2D_OK && backend.install_display() == G2D_OK);
    intel_resident_device_frames(d, display, "skylake");
    intel_resident_presentation_loss(d, backend, io, aperture, display, "skylake");
    const auto visible = d.visible_scanout();
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.firmware == visible);
    assert(d.memory.empty() && d.table == d.original && backend.firmware_output_preserved());
}

void managed_backend(bool render, bool firmware_output = false, const Gen95Board *gen95 = nullptr, uint32_t pipe = 0)
{
    extern bool graphics_perf_test_enabled;
    Device      d;
    if (render) d.registers[0x229c] = 0;
    const auto aperture = d.firmware_display(83, 37, 384, G2D_RGBA8888, 0, 8U * 1024 * 1024, pipe);
    if (pipe) d.flip_delay_polls = 3;
    if (firmware_output) d.registers[0x70180] &= ~(1U << 31);
    gpu::SkylakeBackend backend;
    auto                io = d.io();
    const auto pci = gen95 ? d.set_gen95(*gen95) : d.descriptor();
    assert(backend.initialize(pci, &io, gen95 != nullptr) == G2D_OK);
    assert(d.fills + d.copies == (render ? 18U : 8U) && d.barriers == (render ? 18U : 8U) &&
           d.fences == (render ? 10U : 2U)); // Both exact pixel and ordered transition self-tests ran.
    assert(d.render_draws == (render ? 149U : 0U) && d.render_fences == (render ? 91U : 0U));
    gpu::IntelBatchTime sample{};
    assert(!backend.take_trace(sample)); // The runtime sampler excludes admission probes.
    assert(backend.install() == G2D_OK && registered_context == &backend);
    const G2DSurfaceDesc display{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    if (gen95)
    {
        const auto writes = d.writes;
        d.registers[0x6f900] = 1U << 31;
        assert(backend.configure_display(display, aperture) == G2D_UNSUPPORTED);
        d.registers[0x6f900] = 0;
        d.registers[0x6f940] = 8U << 28;
        assert(backend.configure_display(display, aperture) == G2D_UNSUPPORTED);
        d.registers[0x6f940] = 0;
        assert(d.writes == writes);
    }
    if (firmware_output)
    {
        const auto writes = d.writes;
        assert(backend.configure_display(display, aperture) == G2D_UNSUPPORTED);
        assert(backend.install_display() == G2D_UNSUPPORTED && d.writes == writes);
        assert(!registered_display.present);
    }
    else
        assert(backend.configure_display(display, aperture) == G2D_OK && backend.install_display() == G2D_OK);
    assert(backend.initialize(pci, &io, gen95 != nullptr) == G2D_BUSY);
    // Late rejection must not publish an earlier valid operation in the batch.
    const G2DSurfaceDesc desc{83, 37, 83 * 4 + 28, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> zero(desc.stride_bytes * desc.height, 0x51), actual(zero.size(), 0x51);
    G2DSurfaceView       host{desc, zero.data(), zero.size(), G2D_ACCESS_READ_WRITE};
    void                *native{};
    assert(registered_ops.single.create_surface(&backend, &desc, &native) == G2D_OK);
    assert(registered_ops.single.upload(&backend, native, &host) == G2D_OK);
    G2DDriverOperation rejected[2]{
        {sizeof(G2DDriverOperation), G2D_OP_FILL,      0,  native, nullptr, {0, 0, 83, 37}, 0, 0, {1, 2, 3, 4}, 0},
        {sizeof(G2DDriverOperation), G2D_OP_COMPOSITE, 99, native, native,  {0, 0, 1, 1},   0, 0, {},           0}
    };
    const auto writes = d.writes.size();
    assert(registered_ops.submit_batch(&backend, rejected, 2, {7, 1}) == G2D_UNSUPPORTED);
    assert(d.writes.size() == writes);
    const G2DRect  full{0, 0, desc.width, desc.height};
    G2DSurfaceView out{desc, actual.data(), actual.size(), G2D_ACCESS_READ_WRITE};
    assert(registered_ops.single.download(&backend, native, &full, &out) == G2D_OK && actual == zero);
    registered_ops.single.release_surface(&backend, native);

    G2DSurface *src{}, *dst{}, *reference{};
    assert(g2d_surface_create(&desc, &src) == G2D_OK && g2d_surface_create(&desc, &dst) == G2D_OK &&
           g2d_surface_create(&desc, &reference) == G2D_OK);
    G2DSurfaceMap source{}, expected{}, observed{};
    assert(g2d_cpu_begin(src, G2D_ACCESS_WRITE, &source) == G2D_OK);
    for (uint32_t i = 0; i < source.view.bytes; ++i)
        static_cast<uint8_t *>(source.view.pixels)[i] = uint8_t(i * 37 + i / 41);
    assert(g2d_cpu_end(&source, nullptr) == G2D_OK);
    uint64_t upload_count{};
    for (uint32_t frame = 0; frame < 16; ++frame)
    {
        const auto                               submissions = d.render_submissions, allocations = d.allocations;
        const auto                               setups = d.render_setups, draws = d.render_draws;
        std::array<G2DCommand, G2D_MAX_COMMANDS> commands{};
        assert(g2d_cpu_begin(src, G2D_ACCESS_READ, &source) == G2D_OK);
        assert(g2d_cpu_begin(reference, G2D_ACCESS_READ_WRITE, &expected) == G2D_OK);
        for (uint32_t i = 0; i < commands.size(); ++i)
        {
            auto &op       = commands[i];
            op.struct_size = sizeof(op);
            op.type        = i % 3 ? G2D_OP_BLIT : G2D_OP_FILL;
            op.dst         = dst;
            op.src         = op.type == G2D_OP_FILL ? nullptr : i % 3 == 2 ? dst : src;
            if (render)
            {
                const uint32_t kind = i % 8;
                op.type             = kind >= 3 && kind <= 6 ? G2D_OP_COMPOSITE : kind ? G2D_OP_BLIT : G2D_OP_FILL;
                op.mode             = op.type == G2D_OP_COMPOSITE ? kind - 3 : kind == 7 ? 1 + frame % 2 : 0;
                op.src              = op.type == G2D_OP_FILL ? nullptr : kind == 2 ? dst : src;
                op.alpha_threshold  = (i * 19 + frame) & 255;
            }
            op.rect  = {int32_t((i + frame) % 31) - 7, int32_t(i % 11) - 3, 37, 19};
            op.dst_x = int32_t(i % 41) - 5;
            op.dst_y = int32_t(i % 23) - 3;
            op.color = {uint8_t(i * 7), uint8_t(frame * 13), 171, uint8_t(i * 19 + frame)};
            const G2DOperation cpu{
                op.type,  op.mode,  &expected.view,    op.src == dst ? &expected.view : &source.view, op.rect, op.dst_x,
                op.dst_y, op.color, op.alpha_threshold};
            assert(g2d_execute(&cpu) == G2D_OK);
        }
        assert(g2d_cpu_end(&source, nullptr) == G2D_OK && g2d_cpu_end(&expected, nullptr) == G2D_OK);
        G2DFence *fence{};
        graphics_perf_test_enabled = false;
        assert(g2d_submit_frame(commands.data(), commands.size(), nullptr, 0, &fence) == G2D_OK);
        assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
        unsigned sampled = 0;
        while (backend.take_trace(sample))
        {
            assert(sample.sequence && sample.operations == 5 && sample.words > 24 && sample.polls);
            assert(sample.core_sequence && sample.groups == 32 && sample.group == 1 + 16 * sampled && sample.pixels);
            assert(sample.began_ns <= sample.accepted_ns && sample.accepted_ns <= sample.first_poll_ns &&
                   sample.first_poll_ns <= sample.done_ns && sample.status == G2D_OK);
            ++sampled;
        }
        assert(sampled == (render ? 2U : 0U) && !backend.dropped_traces());
        graphics_perf_test_enabled = false;
        G2DFenceInfo info{};
        assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == commands.size() && !info.cpu_commands);
        if (render)
        {
            // Each eight-command pattern has three direct operations followed
            // by five RCS operations. They still retire under one core fence.
            assert(d.render_submissions == submissions + 16);
            assert(d.render_draws - draws == 80 && d.render_setups - setups == 16);
            if (frame) assert(d.allocations == allocations); // Reuse immutable-page and source snapshot capacity.
        }
        g2d_fence_release(fence);
        assert(g2d_cpu_begin(dst, G2D_ACCESS_READ, &observed) == G2D_OK);
        assert(g2d_cpu_begin(reference, G2D_ACCESS_READ, &expected) == G2D_OK);
        assert(observed.view.bytes == expected.view.bytes &&
               !std::memcmp(observed.view.pixels, expected.view.pixels, observed.view.bytes));
        auto scanout = d.visible_scanout();
        for (uint32_t y = 0; y < desc.height; ++y)
            std::memcpy(scanout.data() + uint64_t(y) * display.stride_bytes,
                        static_cast<const uint8_t *>(expected.view.pixels) + uint64_t(y) * desc.stride_bytes,
                        desc.width * 4);
        assert(g2d_cpu_end(&observed, nullptr) == G2D_OK && g2d_cpu_end(&expected, nullptr) == G2D_OK);
        // Presentation uses the resident object, waits for its BLT and keeps no
        // source pin. Every firmware pixel AND untouched scanout padding is checked.
        if (!firmware_output)
        {
            assert(g2d_submit_present(dst, nullptr, 0, &fence) == G2D_OK);
            assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
            assert(g2d_fence_info(fence, &info) == G2D_OK && !info.device_commands && !info.cpu_commands);
            g2d_fence_release(fence);
            assert(d.visible_scanout() == scanout);
        }
        else
            assert(d.visible_scanout() == d.firmware);
        G2DDeviceStats stats{};
        assert(g2d_device_stats(&stats) == G2D_OK && stats.resident_surfaces == 2);
        if (!frame)
            upload_count = stats.uploads;
        else
            assert(stats.uploads == upload_count); // Unchanged inputs and GPU targets remain resident.
    }
    if (render)
    {
        // RCS-only submissions use a different encoder and share the sampler.
        const G2DCommand blend{sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, dst, src,
                               {0, 0, 7, 6}, 0, 0, {}, 0};
        assert(g2d_cpu_begin(src, G2D_ACCESS_READ, &source) == G2D_OK);
        assert(g2d_cpu_begin(reference, G2D_ACCESS_READ_WRITE, &expected) == G2D_OK);
        for (unsigned run = 0; run < 9; ++run)
            assert(g2d_composite(&expected.view, 0, 0, &source.view, &blend.rect, G2D_BLEND_SOURCE_OVER) == G2D_OK);
        assert(g2d_cpu_end(&source, nullptr) == G2D_OK && g2d_cpu_end(&expected, nullptr) == G2D_OK);
        for (unsigned run = 0; run < 9; ++run)
        {
            G2DFence *fence{};
            assert(g2d_submit_frame(&blend, 1, nullptr, 0, &fence) == G2D_OK);
            assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
            g2d_fence_release(fence);
            assert(backend.take_trace(sample) == (run % 8 == 0));
            if (run % 8 == 0)
                assert(sample.status == G2D_OK && sample.group == 0 && sample.groups == 1 && sample.operations == 1 &&
                       sample.pixels == 42 && sample.sequence == sample.core_sequence);
        }
        assert(!backend.take_trace(sample) && !backend.dropped_traces());
        assert(g2d_cpu_begin(dst, G2D_ACCESS_READ, &observed) == G2D_OK);
        assert(g2d_cpu_begin(reference, G2D_ACCESS_READ, &expected) == G2D_OK);
        assert(!std::memcmp(expected.view.pixels, observed.view.pixels, observed.view.bytes));
        assert(g2d_cpu_end(&observed, nullptr) == G2D_OK && g2d_cpu_end(&expected, nullptr) == G2D_OK);
    }
    const auto visible = d.visible_scanout();
    assert(g2d_trim_device_cache() == G2D_OK && d.visible_scanout() == visible);
    G2DCommand mixed[2]{};
    for (auto &op : mixed)
    {
        op.struct_size = sizeof(op);
        op.dst         = dst;
        op.rect        = {1, 2, 31, 19};
    }
    mixed[0].type  = G2D_OP_FILL;
    mixed[0].color = {247, 41, 79, 123};
    mixed[1].type  = G2D_OP_COMPOSITE;
    mixed[1].mode  = G2D_BLEND_LEGACY_SHEET;
    mixed[1].src   = src;
    mixed[1].dst_x = 5;
    mixed[1].dst_y = 3;
    assert(g2d_cpu_begin(src, G2D_ACCESS_READ, &source) == G2D_OK);
    assert(g2d_cpu_begin(reference, G2D_ACCESS_READ_WRITE, &expected) == G2D_OK);
    for (const auto &op : mixed)
    {
        G2DOperation cpu{op.type,  op.mode,  &expected.view, &source.view,      op.rect,
                         op.dst_x, op.dst_y, op.color,       op.alpha_threshold};
        assert(g2d_execute(&cpu) == G2D_OK);
    }
    assert(g2d_cpu_end(&source, nullptr) == G2D_OK && g2d_cpu_end(&expected, nullptr) == G2D_OK);
    G2DFence *fence{};
    assert(g2d_submit(mixed, 2, nullptr, 0, &fence) == G2D_OK);
    assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
    G2DFenceInfo info{};
    assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == (render ? 2U : 1U) &&
           info.cpu_commands == (render ? 0U : 1U));
    g2d_fence_release(fence);
    assert(g2d_cpu_begin(dst, G2D_ACCESS_READ, &observed) == G2D_OK);
    assert(g2d_cpu_begin(reference, G2D_ACCESS_READ, &expected) == G2D_OK);
    assert(!std::memcmp(observed.view.pixels, expected.view.pixels, observed.view.bytes));
    assert(g2d_cpu_end(&observed, nullptr) == G2D_OK && g2d_cpu_end(&expected, nullptr) == G2D_OK);
    // Exercise the actual desktop producer against both capability sets. An
    // owned RCS must keep alpha and all four operations in the device batch.
    gpu::ManagedCompositor compositor;
    std::vector<uint8_t>   opaque(zero.size(), 0xff), alpha(zero.size(), 0x80);
    G2DSurfaceView         opaque_view{desc, opaque.data(), opaque.size(), G2D_ACCESS_READ};
    G2DSurfaceView         alpha_view{desc, alpha.data(), alpha.size(), G2D_ACCESS_READ};
    G2DSurfaceView         canvas{desc, actual.data(), actual.size(), G2D_ACCESS_READ_WRITE};
    G2DSurfaceView         cpu_canvas{desc, zero.data(), zero.size(), G2D_ACCESS_READ_WRITE};
    for (uint32_t frame = 0; frame < 64; ++frame)
    {
        std::memset(actual.data(), 0x51, actual.size());
        std::memset(zero.data(), 0x51, zero.size());
        const G2DRect  area{0, 0, 83, 37}, inset{1, 2, 57, 29}, top{0, 0, 13, 11};
        const G2DColor color{uint8_t(frame), 71, 173, 19};
        assert(compositor.begin(83, 37) == G2D_OK && compositor.fill(area, color) == G2D_OK);
        assert(compositor.composite(2, 1, opaque_view, inset, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(compositor.composite(4, 3, alpha_view, inset, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(compositor.composite(17, 9, opaque_view, top, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(compositor.finish(canvas, area) == G2D_OK);
        assert(g2d_fill_rect(&cpu_canvas, &area, color) == G2D_OK);
        assert(g2d_composite(&cpu_canvas, 2, 1, &opaque_view, &inset, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(g2d_composite(&cpu_canvas, 4, 3, &alpha_view, &inset, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(g2d_composite(&cpu_canvas, 17, 9, &opaque_view, &top, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(actual == zero);
    }
    const auto composition = compositor.stats();
    assert(composition.frames == 64 && composition.batches == 64 * (render ? 1U : 3U) &&
           composition.gpu_commands == 64 * (render ? 4U : 3U) && composition.cpu_commands == (render ? 0U : 64U) &&
           composition.unchanged_sources >= 63 * 2);
    assert(compositor.close() == G2D_OK);
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original &&
           backend.firmware_output_preserved() && d.visible_scanout() == visible && d.firmware == visible);
    if (gen95)
    {
        assert(d.registers[0x4090] == 5 && d.registers[0x940c] == 0x4010 && d.registers[0x4ab8] == 0x40);
        std::printf("PASS Gen9.5 pci=%04x threads=%u rpcs=%08x resident batches and native display pipe=%c\n",
                    pci.device, gen95->threads, gen95->rpcs, int('A' + pipe));
    }
    g2d_surface_release(src);
    g2d_surface_release(dst);
    g2d_surface_release(reference);
    registered_ops     = {};
    registered_display = {};
    registered_context = nullptr;
}

void display_admission_and_changes()
{
    for (uint32_t variant = 0; variant < 31; ++variant)
    {
        Device               d;
        auto                 aperture = d.firmware_display();
        auto                 pci      = d.descriptor();
        auto                 io       = d.io();
        const G2DSurfaceDesc desc{23, 17, 128, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        switch (variant)
        {
        case 0: d.registers[0x45400] = 0; break; // Must reject before reading PG1.
        case 1: d.registers[0x45504] = 1; break; // Autonomous DC5 must not be accepted.
        case 2: d.registers[0x70180] &= ~(1U << 31); break;
        case 3: d.registers[0x70180] ^= 1U << 20; break;
        case 4: d.registers[0x70180] = (1U << 31) | (14U << 26); break; // HSW encoding is invalid on SKL.
        case 5: d.registers[0x70180] |= 1U << 10; break;
        case 6: d.registers[0x70180] |= 1U << 11; break;
        case 7: d.registers[0x70180] |= 1U << 12; break;
        case 8: d.registers[0x70180] |= 1U << 15; break;
        case 9: d.registers[0x70180] |= 1U << 9; break;
        case 10: d.registers[0x70180] |= 1U << 4; break;
        case 11: d.registers[0x70180] |= 1U << 21; break;
        case 12: d.registers[0x70180] |= 1U; break;
        case 13: d.registers[0x70188] = 128; break; // HSW byte-stride is invalid on SKL.
        case 14: d.registers[0x70190] ^= 1; break;
        case 15: d.registers[0x7018c] = 1; break;
        case 16: d.registers[0x701a4] = 1; break;
        case 17: d.registers[0x701ac] += 4096; break;
        case 18: d.registers[0x6f800] = 1U << 31; break;
        case 19: d.registers[0x6f840] = 1U << 29; break;
        case 20: d.registers[0x43208] = 1U << 31; break;
        case 21: d.registers[0x68180] = 1U << 31; break;
        case 22: d.registers[0x68280] = 1U << 31; break;
        case 23: d.registers[0x70380] = 1U << 31; break;
        case 24: d.registers[0x71380] = 1U << 31; break;
        case 25: d.registers[0x72380] = 1U << 31; break;
        case 26: d.registers[0x60800] = 1U << 31; break;
        case 27: d.registers[0x61840] = 1U << 29; break;
        case 28: d.registers[0x72080] = 0x27; break;
        case 29: aperture += 64; break;
        case 30: pci.bars[2].memory = 0; break;
        }
        gpu::SkylakeGpu gpu;
        assert(gpu.start(pci, &io) == G2D_OK);
        const auto writes   = d.writes;
        const auto firmware = d.firmware;
        assert(gpu.configure_display(desc, aperture) == G2D_UNSUPPORTED);
        assert(d.writes == writes && d.firmware == firmware);
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
    }
    for (uint32_t variant = 0; variant < 8; ++variant)
    {
        Device               d;
        const auto           aperture = d.firmware_display();
        auto                 io       = d.io();
        const G2DSurfaceDesc desc{23, 17, 128, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        gpu::SkylakeGpu      gpu;
        assert(gpu.start(d.descriptor(), &io) == G2D_OK);
        assert(gpu.configure_display(desc, aperture) == G2D_OK);
        gpu::IntelSurface *surface{};
        assert(gpu.create(desc, &surface) == G2D_OK);
        switch (variant)
        {
        case 0: d.registers[0x45400] &= ~(1U << 28); break; // Validate power before any gated reads.
        case 1: d.registers[0x45400] &= ~(1U << 30); break;
        case 2: d.registers[0x45504] = 2; break;
        case 3: d.registers[0x70188] += 1; break;
        case 4: d.registers[0x70180] ^= 1U << 20; break;
        case 5: d.registers[0x70380] = 1U << 31; break;
        case 6: d.registers[0x6f800] = 1U << 31; break;
        case 7:
            d.table[8U * 1024 * 1024 / 4096]    ^= 1ULL << 32;
            d.original[8U * 1024 * 1024 / 4096] ^= 1ULL << 32;
            break;
        }
        const auto writes  = d.writes;
        const auto visible = d.firmware;
        assert(gpu.present(surface) == G2D_DEVICE_LOST);
        assert(d.writes == writes && d.firmware == visible); // No tail was published to changed scanout.
        assert(gpu.stop() == G2D_OK && !gpu.firmware_output_preserved());
        assert(d.memory.empty() && d.table == d.original);
    }
    // A PG2-off eDP/pipe-A boot must not read any gated B/C/ABC-SRD state.
    Device     d;
    const auto aperture     = d.firmware_display(23, 17, 128, G2D_BGRA8888);
    d.registers[0x45400]    = 1U << 28;
    auto                 io = d.io();
    gpu::SkylakeGpu      gpu;
    const G2DSurfaceDesc desc{23, 17, 128, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.configure_display(desc, aperture) == G2D_OK);
    assert(gpu.stop() == G2D_OK && gpu.firmware_output_preserved());
}

void render_ownership_and_retry()
{
    for (uint32_t variant = 0; variant < 5; ++variant)
    {
        Device          d;
        gpu::SkylakeGpu gpu;
        auto            io  = d.io();
        d.registers[0x229c] = 0;
        switch (variant)
        {
        case 0: d.registers[0x203c] = 1; break;
        case 1: d.registers[0x229c] = 1U << 9; break;
        case 2: d.registers[0x2234] |= 4; break;
        case 3: d.registers[0x20d0] = 1; break;
        case 4: d.registers[0x941c] = 8; break;
        }
        assert(gpu.start(d.descriptor(), &io) == G2D_OK);
        const auto writes = d.writes;
        assert(gpu.enable_render() == G2D_UNSUPPORTED && d.writes == writes && d.memory.size() == 2);
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
    }
    for (uint32_t failure = 3; failure <= 6; ++failure)
    {
        Device          d;
        gpu::SkylakeGpu gpu;
        auto            io  = d.io();
        d.registers[0x229c] = 0;
        assert(gpu.start(d.descriptor(), &io) == G2D_OK);
        d.fail_allocation = failure;
        gpu::IntelComputeStorage heap{};
        if (failure < 6)
            assert(gpu.enable_render() == G2D_NO_MEMORY && !d.resets);
        else
        {
            assert(gpu.enable_render() == G2D_OK);
            assert(gpu.prepare_compute(2, &heap) == G2D_NO_MEMORY && !heap.data);
        }
        d.fail_allocation = 0;
        assert(gpu.enable_render() == G2D_OK && gpu.prepare_compute(2, &heap) == G2D_OK);
        assert(d.resets == 1 && heap.data && heap.bytes == 8192 && d.memory.size() == 6);
        gpu::IntelSurface   *target{};
        const G2DSurfaceDesc desc{16, 16, 64, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
        assert(gpu.create(desc, &target) == G2D_OK);
        const gpu::IntelPixelDispatch fill{
            G2D_OP_FILL, 0, target->linear, {},
               {0, 0, 16, 16},
               0, 0, 0, {207, 51, 99, 128}
        };
        uint32_t words[128]{}, count{};
        assert(gpu::intel_skylake_compute(heap, fill, words, 128, &count) == G2D_OK);
        const auto                allocations = d.allocations;
        const uint64_t            address     = heap.address;
        const auto               *data        = heap.data;
        std::array<uint8_t, 8192> immutable{};
        std::memcpy(immutable.data(), data, immutable.size());
        assert(gpu.submit_render(words, count, {91, 1}, address, 1) == G2D_PENDING);
        assert(gpu.prepare_compute(4, &heap) == G2D_BUSY && !heap.data);
        assert(!std::memcmp(immutable.data(), data, immutable.size()) && d.allocations == allocations);
        assert(gpu.submit(nullptr, 0, {91, 2}) == G2D_BUSY);
        assert(gpu.wait({91, 1}) == G2D_OK && d.render_draws == 1 && d.render_fences == 1);
        assert(gpu.prepare_compute(1, &heap) == G2D_OK && heap.address == address && d.allocations == allocations);
        std::array<uint32_t, 256> pixels{};
        G2DSurfaceView            output{desc, pixels.data(), sizeof(pixels), G2D_ACCESS_READ_WRITE};
        assert(gpu.download(target, {0, 0, 16, 16}, output) == G2D_OK);
        for (const uint32_t pixel : pixels)
            assert(pixel == 0x80cf3363U);
        // A failed capacity increase must preserve the previous usable heap.
        d.fail_allocation = d.allocations + 1;
        assert(gpu.prepare_compute(4, &heap) == G2D_NO_MEMORY && !heap.data);
        assert(gpu.prepare_compute(2, &heap) == G2D_OK && heap.address == address && heap.data == data);
        assert(!std::memcmp(immutable.data(), data, immutable.size()));
        assert(gpu.submit(nullptr, 0, {91, 2}) == G2D_PENDING);
        assert(gpu.submit_render(words, count, {91, 3}, address, 1) == G2D_BUSY);
        assert(gpu.prepare_compute(2, &heap) == G2D_BUSY && !heap.data);
        assert(gpu.wait({91, 2}) == G2D_OK);
        assert(gpu.stop() == G2D_OK && d.resets == 2 && d.memory.empty() && d.table == d.original);
    }
}

void render_pixel_rejection(const Gen95Board *board = nullptr)
{
    for (unsigned rejection = 0; rejection < 4; ++rejection)
    {
        Device              d;
        gpu::SkylakeBackend backend;
        auto                io  = d.io();
        d.registers[0x229c]     = 0;
        d.corrupt_render_pixels = rejection == 0;
        d.skip_render_stores    = rejection == 1;
        d.corrupt_render_from   = rejection >= 2 ? rejection : 0;
        d.firmware_display();
        const auto firmware = d.firmware;
        const auto pci = board ? d.set_gen95(*board) : d.descriptor();
        assert(backend.initialize(pci, &io, board != nullptr) == G2D_OK);
        if (board)
            assert(d.registers[0x4090] == 5 && d.registers[0x940c] == 0x4010 && d.registers[0x4ab8] == 0x40);
        assert(d.render_submissions == (rejection >= 2 ? rejection : 1)); // No retry of the rejected RCS.
        assert(d.fills + d.copies == 16); // The original BCS owner passed an independent second pixel test.
        unsigned bcs_starts = 0;
        for (const auto &write : d.writes)
        {
            if (write[0] == kControl && (write[1] & 1)) ++bcs_starts;
            assert(write[0] != kControl || write[1] != 0);
            assert((write[0] != kPower && write[0] != kRenderWake) || write[1] != 0x00010000);
        }
        // Ring/status plus the two bounded overlap-copy scratch surfaces.
        assert(bcs_starts == 1 && d.memory.size() == 4 && d.firmware == firmware);
        assert(backend.install() == G2D_OK);
        assert(g2d_driver_capabilities() == (G2D_CAP_FILL | G2D_CAP_BLIT));
        G2DSurface          *surface{};
        const G2DSurfaceDesc desc{13, 7, 64, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        assert(g2d_surface_create(&desc, &surface) == G2D_OK);
        const G2DColor   color{31, 97, 183, 255};
        const G2DCommand command{
            sizeof(G2DCommand), G2D_OP_FILL, 0, surface, nullptr, {0, 0, 13, 7},
                 0, 0, color, 0
        };
        G2DFence *fence{};
        assert(g2d_submit_frame(&command, 1, nullptr, 0, &fence) == G2D_OK);
        assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
        G2DFenceInfo info{};
        assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == 1 && !info.cpu_commands);
        g2d_fence_release(fence);
        G2DSurfaceMap pixels{};
        assert(g2d_cpu_begin(surface, G2D_ACCESS_READ, &pixels) == G2D_OK);
        for (uint32_t y = 0; y < desc.height; ++y)
            for (uint32_t x = 0; x < desc.width; ++x)
                assert(std::memcmp(static_cast<uint8_t *>(pixels.view.pixels) + y * desc.stride_bytes + x * 4, &color,
                                   4) == 0);
        assert(g2d_cpu_end(&pixels, nullptr) == G2D_OK);
        // Partial acceleration must remain usable across CPU alpha fallback,
        // then return to BCS without retiring the device or replaying pixels.
        G2DSurface *source{};
        assert(g2d_surface_create(&desc, &source) == G2D_OK);
        std::vector<uint8_t> input(desc.stride_bytes * desc.height, 0), expected(input.size(), 0);
        G2DSurfaceMap        source_map{};
        assert(g2d_cpu_begin(source, G2D_ACCESS_WRITE, &source_map) == G2D_OK);
        for (uint32_t y = 0; y < desc.height; ++y)
            for (uint32_t x = 0; x < desc.width; ++x)
            {
                const uint32_t offset = y * desc.stride_bytes + x * 4;
                const G2DColor foreground{uint8_t(x * 17), uint8_t(y * 31), 73, uint8_t(x * 19 + y * 7)};
                std::memcpy(input.data() + offset, &foreground, 4);
                std::memcpy(static_cast<uint8_t *>(source_map.view.pixels) + offset, &foreground, 4);
            }
        assert(g2d_cpu_end(&source_map, nullptr) == G2D_OK);
        G2DSurfaceView       reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
        const G2DSurfaceView source_view{desc, input.data(), input.size(), G2D_ACCESS_READ};
        const G2DRect        all{0, 0, desc.width, desc.height}, moved{0, 0, 10, 5};
        assert(g2d_fill_rect(&reference, &all, color) == G2D_OK);
        assert(g2d_composite(&reference, 0, 0, &source_view, &all, G2D_BLEND_SOURCE_OVER) == G2D_OK);
        assert(g2d_blit(&reference, 2, 1, &reference, &moved, G2D_COPY_RGBA, 0) == G2D_OK);
        const G2DCommand mixed[]{
            {sizeof(G2DCommand), G2D_OP_FILL,      0,                     surface, nullptr, all,   0, 0, color, 0},
            {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, surface, source,  all,   0, 0, {},    0},
            {sizeof(G2DCommand), G2D_OP_BLIT,      G2D_COPY_RGBA,         surface, surface, moved, 2, 1, {},    0},
        };
        unsigned device_commands = 0, cpu_commands = 0;
        // Match the compositor's ordered capability groups. An atomic frame
        // containing an unsupported operation may itself choose the CPU.
        for (const auto &operation : mixed)
        {
            assert(g2d_submit_frame(&operation, 1, nullptr, 0, &fence) == G2D_OK);
            assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
            assert(g2d_fence_info(fence, &info) == G2D_OK);
            device_commands += info.device_commands;
            cpu_commands    += info.cpu_commands;
            g2d_fence_release(fence);
        }
        assert(device_commands == 2 && cpu_commands == 1);
        assert(g2d_cpu_begin(surface, G2D_ACCESS_READ, &pixels) == G2D_OK);
        for (uint32_t y = 0; y < desc.height; ++y)
            assert(!std::memcmp(static_cast<uint8_t *>(pixels.view.pixels) + y * desc.stride_bytes,
                                expected.data() + y * desc.stride_bytes, desc.width * 4));
        assert(g2d_cpu_end(&pixels, nullptr) == G2D_OK);
        assert(g2d_driver_capabilities() == (G2D_CAP_FILL | G2D_CAP_BLIT));
        g2d_surface_release(source);
        g2d_surface_release(surface);
        assert(g2d_unregister_driver(&backend) == G2D_OK);
        registered_context = nullptr;
        registered_ops     = {};
        assert(d.memory.empty() && d.table == d.original && !(d.registers[kAck] & 1));
    }
}

void backend_pixel_rejection_failures()
{
    {
        Device              d;
        gpu::SkylakeBackend backend;
        auto                io  = d.io();
        d.registers[0x229c]     = 0;
        d.corrupt_render_pixels = d.fail_bcs_recheck = true;
        assert(backend.initialize(d.descriptor(), &io) == G2D_NO_MEMORY);
        assert(backend.install() == G2D_DEVICE_LOST);
        assert(d.render_submissions == 1 && d.fills + d.copies == 8);
        assert(d.memory.empty() && d.table == d.original && !(d.registers[kAck] & 1));
    }
    const pid_t child = fork();
    assert(child >= 0);
    if (!child)
    {
        Device              d;
        gpu::SkylakeBackend backend;
        auto                io  = d.io();
        d.registers[0x229c]     = 0;
        d.corrupt_render_pixels = d.refuse_render_stop = true;
        assert(backend.initialize(d.descriptor(), &io) == G2D_TIMED_OUT);
        assert(backend.install() == G2D_DEVICE_LOST && !g2d_driver_capabilities());
        assert(d.render_submissions == 1 && d.fills + d.copies == 8);
        assert(!d.memory.empty() && d.table != d.original && (d.registers[kAck] & 1));
        _Exit(0); // Unacknowledged engine state must retain all DMA through power-off.
    }
    int status{};
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

void dual_engine_quarantine()
{
    // _Exit models terminal power-off for deliberately retained DMA. Healthy
    // paths retain normal ASan leak checking; a fault must never free live pages.
    for (uint32_t failure = 0; failure < 6; ++failure)
    {
        const pid_t child = fork();
        assert(child >= 0);
        if (!child)
        {
            Device          d;
            gpu::SkylakeGpu gpu;
            auto            io  = d.io();
            d.registers[0x229c] = 0;
            assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.enable_render() == G2D_OK);
            gpu::IntelComputeStorage heap{};
            assert(gpu.prepare_compute(1, &heap) == G2D_OK);
            gpu::IntelSurface   *target{};
            const G2DSurfaceDesc desc{16, 16, 64, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
            assert(gpu.create(desc, &target) == G2D_OK);
            const gpu::IntelPixelDispatch fill{
                G2D_OP_FILL, 0, target->linear, {},
                   {0, 0, 16, 16},
                   0, 0, 0, {207, 51, 99, 128}
            };
            uint32_t words[128]{}, count{};
            assert(gpu::intel_skylake_compute(heap, fill, words, 128, &count) == G2D_OK);
            d.consume          = false;
            d.lose_render_mode = failure == 1;
            assert((failure == 5 ? gpu.submit(nullptr, 0, {92, 1})
                                 : gpu.submit_render(words, count, {92, 1}, heap.address, 1)) == G2D_PENDING);
            const auto table = d.table;
            if (!failure || failure == 5) d.clock += G2D_DEVICE_TIMEOUT_NS;
            if (failure == 2) d.registers[0x229c] |= 1U << 9;
            if (failure == 3) d.render_event(0x18, 2); // A foreign completion cannot retire our resources.
            if (failure == 4) d.registers[kRenderAck] = 0;
            assert(gpu.poll({92, 1}) == ((!failure || failure == 5) ? G2D_TIMED_OUT : G2D_DEVICE_LOST));
            assert(gpu.release(target) == G2D_DEVICE_LOST);
            assert(gpu.submit(nullptr, 0, {92, 2}) == G2D_DEVICE_LOST);
            assert(gpu.stop() == G2D_DEVICE_LOST && d.memory.size() == 7 && !d.releases && d.table == table);
            assert(d.registers[kAck] == 1 && (d.pci[1] & 4));
            assert(d.render_draws == 0 && d.fills == 0); // Accepted work is neither replayed nor retired.
            _Exit(0);
        }
        int status{};
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}

void ordered_native_frame(unsigned rejection)
{
    Device d;
    d.registers[0x229c] = 0;
    // RCS acceptance including the mask modes has 85 submissions. Reject
    // only the transition test so the checked rendering capabilities remain enabled.
    if (rejection == 1) d.corrupt_render_from = 86;
    d.fail_mixed_preparation = rejection == 2;
    gpu::SkylakeBackend backend;
    auto                io = d.io();
    assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
    assert(g2d_driver_capabilities() == (G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE | G2D_CAP_PEEK_MASK));
    d.corrupt_render_from      = 0;
    constexpr uint32_t   width = 37, height = 23, pitch = width * 4 + 12;
    const G2DSurfaceDesc desc{width, height, pitch, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    G2DSurface          *src{}, *dst{};
    assert(g2d_surface_create(&desc, &src) == G2D_OK && g2d_surface_create(&desc, &dst) == G2D_OK);
    std::vector<uint8_t> input(pitch * height), expected(pitch * height), snapshot;
    G2DSurfaceMap        map{};
    assert(g2d_cpu_begin(src, G2D_ACCESS_WRITE, &map) == G2D_OK);
    for (size_t i = 0; i < input.size(); ++i)
        input[i] = uint8_t(i * 37 + i / 17);
    std::memcpy(map.view.pixels, input.data(), input.size());
    const G2DRect full{0, 0, width, height};
    assert(g2d_cpu_end(&map, &full) == G2D_OK);
    const G2DSurfaceView    source{desc, input.data(), input.size(), G2D_ACCESS_READ};
    G2DSurfaceView          reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    std::vector<G2DCommand> operations;
    for (uint32_t i = 0; i < G2D_MAX_COMMANDS; ++i)
    {
        G2DCommand op{
            sizeof(G2DCommand),
            G2D_OP_FILL,
            0,
            dst,
            nullptr,
            {int32_t(i % 11), int32_t(i % 7), 19,  13 },
            0,
            0,
            {uint8_t(i),      73,             113, 251},
            0
        };
        if (i % 4 == 1 || i % 4 == 3)
        {
            op.type  = G2D_OP_COMPOSITE;
            op.mode  = i % 4 == 1 ? G2D_BLEND_LEGACY_SHEET : G2D_BLEND_SOURCE_OVER;
            op.src   = src;
            op.dst_x = 5;
            op.dst_y = 3;
        }
        else if (i % 4 == 2)
        {
            op.type  = G2D_OP_BLIT;
            op.src   = dst;
            op.dst_x = 2;
            op.dst_y = 1;
        }
        snapshot = expected;
        const G2DSurfaceView alias{desc, snapshot.data(), snapshot.size(), G2D_ACCESS_READ};
        const G2DOperation   cpu{op.type,           op.mode,  &reference, op.src == dst ? &alias : &source,
                               op.rect,           op.dst_x, op.dst_y,   op.color,
                               op.alpha_threshold};
        assert(g2d_execute(&cpu) == G2D_OK);
        operations.push_back(op);
    }
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);
    const auto old_render = d.render_submissions, old_bcs = d.fences;
    G2DFence  *fence{};
    d.consume = false;
    assert(g2d_submit_frame(operations.data(), operations.size(), nullptr, 0, &fence) == G2D_OK);
    operations.clear(); // Borrowed command records are not retained by accepted work.
    bool progress{};
    for (unsigned i = 0; i < 12; ++i)
        g2d_service_step(&progress);
    const auto allocations = d.allocations;
    for (unsigned step = 0; step < 10000 && g2d_fence_poll(fence) == G2D_PENDING; ++step)
    {
        assert(g2d_cpu_begin(dst, G2D_ACCESS_READ, &map) == G2D_BUSY);
        // Stalled, repeated observations cannot submit the following engine.
        const auto submitted = d.render_submissions + d.fences;
        g2d_service_step(&progress);
        assert(d.render_submissions + d.fences == submitted);
        d.consume = true;
        Device::sleep(&d, 100000);
        d.consume = false;
        g2d_service_step(&progress);
    }
    assert(g2d_fence_poll(fence) == G2D_OK && d.allocations == allocations);
    G2DFenceInfo info{};
    assert(g2d_fence_info(fence, &info) == G2D_OK && !info.cpu_commands && info.device_commands == G2D_MAX_COMMANDS);
    assert(g2d_device_stats(&after) == G2D_OK && after.downloads - before.downloads == 1 &&
           after.uploads - before.uploads == 2);
    if (rejection)
        assert(d.render_submissions == old_render + 1 && d.fences == old_bcs);
    else
        assert(d.render_submissions > old_render + 1 && d.fences > old_bcs + 1);
    assert(g2d_cpu_begin(dst, G2D_ACCESS_READ, &map) == G2D_OK);
    for (uint32_t y = 0; y < height; ++y)
        assert(
            !std::memcmp(static_cast<uint8_t *>(map.view.pixels) + y * pitch, expected.data() + y * pitch, width * 4));
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    g2d_fence_release(fence);
    g2d_surface_release(src);
    g2d_surface_release(dst);
    d.consume = true;
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
    std::printf("Ordered frame: 128 ops, one checkpoint, delayed engines, immutable plan; rejection=%u PASS\n",
                rejection);
}

void render_compute_sync_range()
{
    Device          d;
    gpu::SkylakeGpu gpu;
    auto            io = d.io();
    d.registers[0x229c] = 0;
    assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.enable_render() == G2D_OK);
    auto       synced      = graphics_perf_test_intel_sync_bytes();
    const auto allocations = d.allocations;
    assert(gpu.submit_render(nullptr, 0, {90, 1}, 0, 0) == G2D_PENDING);
    assert(gpu.wait({90, 1}) == G2D_OK && d.render_fences == 1 && d.render_draws == 0);
    assert(d.allocations == allocations && graphics_perf_test_intel_sync_bytes() == synced);

    const G2DSurfaceDesc desc{16, 16, 64, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    gpu::IntelSurface   *target{};
    assert(gpu.create(desc, &target) == G2D_OK);
    constexpr uint64_t       page_size = 4096;
    constexpr uint32_t       heap_pages = 64;
    gpu::IntelComputeStorage large{}, reused{};
    assert(gpu.prepare_compute(heap_pages, &large) == G2D_OK && large.bytes == heap_pages * page_size);
    const auto resident_allocations = d.allocations;
    assert(gpu.prepare_compute(1, &reused) == G2D_OK && reused.address == large.address && reused.data == large.data);
    assert(d.allocations == resident_allocations);
    const uint64_t offset = (heap_pages - 1) * page_size;
    const gpu::IntelComputeStorage last_page{reused.address + offset, page_size,
                                            static_cast<uint8_t *>(reused.data) + offset};
    const G2DColor color{207, 51, 99, 128};
    const gpu::IntelPixelDispatch fill{G2D_OP_FILL, 0, target->linear, {}, {0, 0, 16, 16}, 0, 0, 0, color};
    uint32_t words[128]{}, count{};
    assert(gpu::intel_skylake_compute(last_page, fill, words, 128, &count) == G2D_OK);
    synced            = graphics_perf_test_intel_sync_bytes();
    const auto writes = d.writes.size();
    const G2DDriverFence ticket{90, 2};
    assert(gpu.submit_render(words, count, ticket, last_page.address, 2) == G2D_INVALID);
    assert(gpu.submit_render(words, count, ticket, last_page.address + 1, 1) == G2D_INVALID);
    assert(gpu.submit_render(words, count, ticket, reused.address - page_size, 1) == G2D_INVALID);
    assert(gpu.submit_render(words, count, ticket, 0, 0) == G2D_INVALID);
    assert(gpu.submit_render(nullptr, 0, ticket, last_page.address, 1) == G2D_INVALID);
    assert(d.writes.size() == writes && graphics_perf_test_intel_sync_bytes() == synced);
    assert(gpu.submit_render(words, count, ticket, last_page.address, 1) == G2D_PENDING);
    assert(gpu.wait(ticket) == G2D_OK && d.render_fences == 2 && d.render_draws == 1);
    assert(graphics_perf_test_intel_sync_bytes() - synced == page_size);
    std::array<uint8_t, 1024> pixels{};
    G2DSurfaceView            output{desc, pixels.data(), pixels.size(), G2D_ACCESS_WRITE};
    assert(gpu.download(target, {0, 0, 16, 16}, output) == G2D_OK);
    for (size_t i = 0; i < pixels.size(); i += 4)
        assert(!std::memcmp(pixels.data() + i, &color, 4));
    assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
    std::puts("Skylake resident compute: 4096 of 262144 bytes synchronized; invalid ranges rejected");
}

void ordered_clipped_render_group()
{
    Device              d;
    gpu::SkylakeBackend backend;
    auto                io = d.io();
    d.registers[0x229c] = 0;
    assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
    const G2DSurfaceDesc desc{16, 16, 64, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    void                *surface{};
    assert(registered_ops.single.create_surface(&backend, &desc, &surface) == G2D_OK);
    const G2DColor first{17, 31, 89, 255}, last{91, 73, 61, 255};
    const G2DDriverOperation ops[]{
        {sizeof(G2DDriverOperation), G2D_OP_FILL, 0, surface, nullptr, {0, 0, 16, 16}, 0, 0, first, 0},
        {sizeof(G2DDriverOperation), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER,
         surface, surface, {0, 0, 16, 16}, 16, 0, {}, 0},
        {sizeof(G2DDriverOperation), G2D_OP_FILL, 0, surface, nullptr, {0, 0, 8, 16}, 0, 0, last, 0},
    };
    const auto bcs = d.fences, render = d.render_fences, draws = d.render_draws, allocations = d.allocations;
    const auto synced = graphics_perf_test_intel_sync_bytes();
    const G2DDriverFence ticket{97, 1};
    d.consume = false;
    assert(registered_ops.submit_batch(&backend, ops, 3, ticket) == G2D_PENDING && !d.render_active);
    d.drain();
    assert(d.fences == bcs + 1);
    assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_PENDING && d.render_active);
    assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_PENDING && d.fences == bcs + 1);
    d.drain_render();
    assert(d.render_fences == render + 1 && d.render_draws == draws);
    assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_PENDING);
    d.drain();
    assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_OK && d.fences == bcs + 2);
    assert(d.allocations == allocations && graphics_perf_test_intel_sync_bytes() == synced);
    std::array<uint8_t, 1024> pixels{};
    G2DSurfaceView            output{desc, pixels.data(), pixels.size(), G2D_ACCESS_WRITE};
    assert(registered_ops.single.download(&backend, surface, &ops[0].rect, &output) == G2D_OK);
    for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 16; ++x)
            assert(!std::memcmp(pixels.data() + y * 64 + x * 4, x < 8 ? &last : &first, 4));
    registered_ops.single.release_surface(&backend, surface);
    d.consume = true;
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
    std::puts("Skylake clipped render group: BCS/RCS/BCS fences ordered with no compute synchronization");
}

void ordered_native_quarantine()
{
    for (unsigned failure = 0; failure < 4; ++failure)
    {
        const auto child = fork();
        assert(child >= 0);
        if (!child)
        {
            Device d;
            d.registers[0x229c] = 0;
            gpu::SkylakeBackend backend;
            auto                io = d.io();
            assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
            const uint32_t       width = failure == 2 ? 512 : 83, height = failure == 2 ? 512 : 37;
            const G2DSurfaceDesc desc{width, height, width * 4 + 12, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
            void                *src{}, *dst{};
            assert(registered_ops.single.create_surface(&backend, &desc, &src) == G2D_OK);
            assert(registered_ops.single.create_surface(&backend, &desc, &dst) == G2D_OK);
            const G2DDriverOperation operations[]{
                {sizeof(G2DDriverOperation),
                 G2D_OP_FILL,                             0,
                 dst,                                                                  nullptr,
                 {0, 0, 83, 37},
                 0,                                                                                                0,
                 {73, 113, 179, 251},
                 0                                                                                                         },
                {sizeof(G2DDriverOperation),
                 G2D_OP_COMPOSITE,                        G2D_BLEND_LEGACY_SHEET,
                 dst,                                                                  dst,
                 {0, 0, failure == 2 ? 511U : 61U, failure == 2 ? 511U : 29U},
                 3,                                                                                                2,
                 {},
                 0                                                                                                         },
                {sizeof(G2DDriverOperation), G2D_OP_BLIT, 0,                      dst, src,     {0, 0, 83, 37}, 0, 0, {}, 0}
            };
            const G2DDriverFence ticket{97, 1};
            const auto           render_before = d.render_submissions, bcs_before = d.fences;
            if (failure == 2)
            {
                d.fail_allocation = d.allocations + 1; // Alias scratch must be reserved before the first BCS write.
                assert(registered_ops.submit_batch(&backend, operations, 3, ticket) == G2D_NO_MEMORY);
                assert(d.render_submissions == render_before && d.fences == bcs_before);
                d.fail_allocation = 0;
                assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
                _Exit(0);
            }
            d.consume = false;
            if (failure == 3) d.refuse_tail = true;
            assert(registered_ops.submit_batch(&backend, operations, 3, ticket) == G2D_PENDING);
            if (failure == 3)
            {
                const auto pinned   = d.memory.size();
                const auto released = d.releases;
                assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_DEVICE_LOST);
                assert(backend.stop() != G2D_OK && d.memory.size() == pinned && d.releases == released);
                assert(d.render_submissions == render_before && d.fences == bcs_before);
                _Exit(0); // Initial submit accepted a possibly posted tail: never report write-free rejection.
            }
            const auto writes = d.writes.size();
            assert(registered_ops.single.poll_fence(&backend, {97, 2}) == G2D_INVALID && d.writes.size() == writes);
            assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_PENDING && !d.render_active);
            d.drain();
            assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_PENDING && d.render_active);
            const auto pinned   = d.memory.size();
            const auto released = d.releases;
            if (failure == 1)
            {
                d.drain_render();
                d.refuse_tail = true;
                assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_DEVICE_LOST);
                assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_DEVICE_LOST);
            }
            else
            {
                d.clock += G2D_DEVICE_TIMEOUT_NS;
                assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_TIMED_OUT);
            }
            assert(backend.stop() != G2D_OK && d.memory.size() == pinned && d.releases == released);
            assert(d.fences == bcs_before + 1); // Never execute or replay the unpublished final copy.
            _Exit(0);                           // Unacknowledged private DMA remains pinned through power-off.
        }
        int status{};
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}

void native_window_copy_groups(bool render)
{
    Device d;
    if (render) d.registers[0x229c] = 0;
    gpu::SkylakeBackend backend;
    auto                io = d.io();
    assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
    constexpr uint32_t   width = 128, height = 112, sw = 96, sh = 80;
    std::vector<uint8_t> source(sw * sh * 4), actual(width * height * 4), expected = actual;
    for (uint32_t y = 0; y < sh; ++y)
        for (uint32_t x = 0; x < sw; ++x)
        {
            auto *p = source.data() + (y * sw + x) * 4;
            p[0]    = uint8_t(x * 13);
            p[1]    = uint8_t(y * 19);
            p[2]    = 173;
            p[3]    = !x || x + 1 == sw || !y || y + 1 == sh ? 0 : y < 12 ? 117 : 255;
        }
    G2DSurfaceView input{}, canvas{}, reference{};
    assert(g2d_view_init_packed(&input, source.data(), sw, sh, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
    assert(g2d_view_init_packed(&canvas, actual.data(), width, height, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
    assert(g2d_view_init_packed(&reference, expected.data(), width, height, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) ==
           G2D_OK);
    const G2DRect        full{0, 0, width, height}, layer{0, 0, sw, sh};
    std::vector<uint8_t> transparent(width * height * 4, 0x71);
    for (size_t i = 3; i < transparent.size(); i += 4)
        transparent[i] = 0;
    G2DSurfaceView empty_view{};
    assert(g2d_view_init_packed(&empty_view, transparent.data(), width, height, G2D_RGBA8888, G2D_ACCESS_READ) ==
           G2D_OK);
    uint64_t old_pixels = 0;
    for (bool split : {false, true})
    {
        gpu::ManagedCompositor compositor;
        const auto             before = d.render_pixels;
        G2DDeviceStats         transfer_before{}, transfer_after{};
        assert(g2d_device_stats(&transfer_before) == G2D_OK);
        assert(compositor.begin(width, height, split) == G2D_OK);
        assert(compositor.fill(full, {31, 77, 113, 255}) == G2D_OK);
        for (unsigned empty = 0; empty < 4; ++empty)
            assert(compositor.composite(0, 0, empty_view, full, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(compositor.composite(13, 19, input, layer, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(compositor.finish(canvas, full) == G2D_OK);
        assert(g2d_fill_rect(&reference, &full, {31, 77, 113, 255}) == G2D_OK);
        assert(g2d_composite(&reference, 13, 19, &input, &layer, G2D_BLEND_LEGACY_SHEET) == G2D_OK);
        assert(actual == expected);
        const auto stats = compositor.stats();
        assert(stats.transparent_rectangles == 4 && stats.transparent_pixels == uint64_t(width) * height * 4);
        assert(g2d_device_stats(&transfer_after) == G2D_OK);
        if (render)
        {
            // BCS/RCS groups share one core fence and CPU checkpoint. Engine
            // transitions must not upload/read back the intermediate target.
            assert(transfer_after.downloads - transfer_before.downloads == 1);
            assert(transfer_after.uploads - transfer_before.uploads == 2);
        }
        assert(stats.cpu_commands == (render ? 0U : split ? 4U : 1U));
        if (!split)
        {
            old_pixels = d.render_pixels - before;
            assert(old_pixels == (render ? uint64_t(sw) * sh : 0));
        }
        else
        {
            assert(stats.copy_groups == (render ? 1U : 2U) && stats.blend_groups == (render ? 1U : 0U) &&
                   stats.split_rectangles == 1);
            assert(d.render_pixels - before == (render ? stats.split_blend_pixels : 0));
            if (render) assert((d.render_pixels - before) * 5 < old_pixels);
            printf("Native window: RCS pixels %llu -> %llu, exact output (render=%u)\n", (unsigned long long)old_pixels,
                   (unsigned long long)(d.render_pixels - before), unsigned(render));
        }
        assert(compositor.close() == G2D_OK);
    }
    printf("Native transparent cull: 4 rectangles, %u skipped blend pixels, exact output (render=%u)\n",
           width * height * 4, unsigned(render));
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
}

void independent_cursor_and_primary(bool render)
{
    Device     d;
    const auto aperture  = d.firmware_display(128, 64, 512);
    d.registers[0x7027c] = 159U << 16;
    d.registers[0x70240] = 0x800080a0;
    d.registers[0x70080] = 1U << 31; // Reserved readback is not a cursor feature or mode.
    if (render) d.registers[0x229c] = 0;
    gpu::SkylakeGpu      gpu;
    auto                 io = d.io();
    const G2DSurfaceDesc desc{128, 64, 512, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    assert(gpu.start(d.descriptor(), &io) == G2D_OK);
    if (render) assert(gpu.enable_render() == G2D_OK);
    assert(gpu.configure_display(desc, aperture) == G2D_OK && gpu.cursor_available());
    const uint32_t image[4] = {0xffffffffU, 0, 0xff000000U, 0};
    assert(gpu.update_cursor(image, 2, 2, 10, 10, true) == G2D_OK);
    const auto began = d.writes.size(), memory = d.memory.size();
    for (int i = 0; i < 1000; ++i)
        assert(gpu.update_cursor(image, 2, 2, i % 128, i % 64, true) == G2D_OK);
    assert(d.memory.size() == memory);
    for (size_t i = began; i < d.writes.size(); ++i)
        assert(d.writes[i][0] == 0x70084 || d.writes[i][0] == 0x70088);
    gpu::IntelSurface *surface{};
    assert(gpu.create(desc, &surface) == G2D_OK);
    std::vector<uint8_t> pixels(desc.stride_bytes * desc.height, 0x34);
    G2DSurfaceView       input{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
    assert(gpu.upload(surface, input) == G2D_OK);
    // Cursor control/position updates must not trip primary static validation,
    // consume a render fence, or bake the pointer into either primary scanout.
    assert(gpu.present(surface) == G2D_OK && d.visible_scanout() == pixels);
    assert(gpu.update_cursor(image, 2, 2, 32, 16, true) == G2D_OK);
    assert(gpu.present(surface) == G2D_OK && d.visible_scanout() == pixels);
    const auto pinned = d.memory.size();
    d.vblank_stalled  = true;
    assert(gpu.stop() == G2D_TIMED_OUT && d.memory.size() == pinned);
    d.vblank_stalled = false;
    assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
    assert(d.visible_scanout() == pixels && gpu.firmware_output_preserved());
}

void disjoint_group_model(uint64_t latency, bool windows = false)
{
    uint64_t elapsed[2]{}, posted[2]{};
    for (unsigned optimized = 0; optimized < 2; ++optimized)
    {
        Device d;
        d.registers[0x229c] = 0;
        gpu::SkylakeBackend backend;
        auto io = d.io();
        assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
        const uint32_t width = windows ? 128 : 64, height = windows ? 96 : 12;
        const G2DSurfaceDesc desc{width, height, width * 4, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        std::vector<uint8_t> input(width * height * 4, 173), actual(width * height * 4), expected = actual;
        if (windows)
            for (unsigned y = 10; y < 45; ++y)
                for (unsigned x = 3; x < 61; ++x) input[(y * width + x) * 4 + 3] = 255;
        G2DSurfaceView source{}, output{}, reference{};
        assert(g2d_view_init_packed(&source, input.data(), width, height, G2D_RGBA8888, G2D_ACCESS_READ) == G2D_OK);
        assert(g2d_view_init_packed(&output, actual.data(), width, height, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
        assert(g2d_view_init_packed(&reference, expected.data(), width, height, G2D_RGBA8888, G2D_ACCESS_READ_WRITE) == G2D_OK);
        void *src{}, *dst{};
        assert(registered_ops.single.create_surface(&backend, &desc, &src) == G2D_OK);
        assert(registered_ops.single.create_surface(&backend, &desc, &dst) == G2D_OK);
        assert(registered_ops.single.upload(&backend, src, &source) == G2D_OK);
        assert(registered_ops.single.upload(&backend, dst, &output) == G2D_OK);
        std::vector<G2DCommand> commands(windows ? 17 : 34);
        commands[0] = {sizeof(G2DCommand), G2D_OP_FILL, 0, static_cast<G2DSurface *>(dst), nullptr,
                       {0, 0, width, height}, 0, 0, {31, 77, 113, 255}, 0};
        if (!windows) for (unsigned i = 0; i < 32; ++i)
            commands[i + 1] = {sizeof(G2DCommand), i % 2 ? G2D_OP_BLIT : G2D_OP_COMPOSITE,
                               i % 2 ? 0U : uint32_t(G2D_BLEND_LEGACY_SHEET),
                               static_cast<G2DSurface *>(dst), static_cast<G2DSurface *>(src),
                               {int32_t(i * 2), 0, 2, height}, int32_t(i * 2), 0, {}, 0};
        if (windows)
        {
            // Three overlapping windows: glass borders and an independent
            // opaque interior, followed by a destination-reading Peek layer.
            // Their overlap edges constrain regrouping unlike disjoint strips.
            const G2DRect pieces[]{{0, 0, 64, 10}, {0, 45, 64, 3}, {0, 10, 3, 35},
                                   {61, 10, 3, 35}, {3, 10, 58, 35}};
            const int positions[][2]{{4, 4}, {29, 12}, {16, 36}};
            for (unsigned window = 0; window < 3; ++window)
                for (unsigned part = 0; part < 5; ++part)
                {
                    const auto &area = pieces[part];
                    commands[1 + window * 5 + part] = {
                        sizeof(G2DCommand), part == 4 ? G2D_OP_BLIT : G2D_OP_COMPOSITE,
                        part == 4 ? 0U : uint32_t(G2D_BLEND_LEGACY_SHEET),
                        static_cast<G2DSurface *>(dst), static_cast<G2DSurface *>(src), area,
                        positions[window][0] + area.x, positions[window][1] + area.y, {}, 0};
                }
        }
        // The final alpha operation overlaps every strip and must remain last.
        commands.back() = {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_PEEK,
                           static_cast<G2DSurface *>(dst), static_cast<G2DSurface *>(src),
                           {0, 0, width, height}, 0, 0, {}, 0};
        for (const auto &c : commands)
        {
            const G2DOperation cpu{c.type, c.mode, &reference, &source, c.rect, c.dst_x, c.dst_y, c.color, 0};
            assert(g2d_execute(&cpu) == G2D_OK);
        }
        if (optimized) assert(gpu::group_independent_commands(commands.data(), commands.size()));
        std::vector<G2DDriverOperation> operations(commands.size());
        for (unsigned i = 0; i < commands.size(); ++i)
        {
            const auto &c = commands[i];
            operations[i] = {sizeof(G2DDriverOperation), c.type, c.mode, c.dst, c.src, c.rect,
                             c.dst_x, c.dst_y, c.color, c.alpha_threshold};
        }
        d.autonomous_latency = latency;
        d.posting_work = 230000;
        const auto start = d.clock, posts = d.group_posts;
        const G2DDriverFence ticket{101, 1};
        auto status = registered_ops.submit_batch(&backend, operations.data(), operations.size(), ticket);
        for (unsigned poll = 0; status == G2D_PENDING && poll < 10000; ++poll)
        {
            Device::sleep(&d, 4000000);
            status = registered_ops.single.poll_fence(&backend, ticket);
        }
        assert(status == G2D_OK);
        elapsed[optimized] = d.clock - start;
        posted[optimized] = d.group_posts - posts;
        const G2DRect full{0, 0, width, height};
        assert(registered_ops.single.download(&backend, dst, &full, &output) == G2D_OK && actual == expected);
        d.autonomous_latency = d.posting_work = 0;
        assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
    }
    if (windows) assert(posted[1] < posted[0] && elapsed[1] < elapsed[0]);
    else assert(posted[0] == 34 && posted[1] == 2 && elapsed[1] * 4 < elapsed[0]);
    printf("ORDER_MODEL windows=%u latency_ns=%llu groups=%llu->%llu elapsed_ns=%llu->%llu exact=1\n",
           unsigned(windows), (unsigned long long)latency, (unsigned long long)posted[0], (unsigned long long)posted[1],
           (unsigned long long)elapsed[0], (unsigned long long)elapsed[1]);
}

void poll_model(uint64_t latency, uint32_t count = 32, uint64_t posting = 0)
{
    Device d;
    d.registers[0x229c] = 0;
    gpu::SkylakeBackend backend;
    auto                io = d.io();
    assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
    const G2DSurfaceDesc desc{16, 12, 64, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    std::vector<uint8_t> input(desc.stride_bytes * desc.height), actual(input.size()), expected = actual;
    for (size_t i = 0; i < input.size(); ++i)
        input[i] = uint8_t(i * 37 + i / 13);
    const G2DSurfaceView source{desc, input.data(), input.size(), G2D_ACCESS_READ};
    G2DSurfaceView       reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    G2DSurfaceView       output{desc, actual.data(), actual.size(), G2D_ACCESS_READ_WRITE};
    void                *src{}, *dst{};
    assert(registered_ops.single.create_surface(&backend, &desc, &src) == G2D_OK);
    assert(registered_ops.single.create_surface(&backend, &desc, &dst) == G2D_OK);
    assert(registered_ops.single.upload(&backend, src, &source) == G2D_OK);
    assert(registered_ops.single.upload(&backend, dst, &output) == G2D_OK);
    std::array<G2DDriverOperation, 32> operations{};
    for (uint32_t i = 0; i < count; ++i)
    {
        auto &op = operations[i];
        op       = {
            sizeof(G2DDriverOperation),
            i % 2 ? G2D_OP_COMPOSITE : G2D_OP_FILL,
            i % 2 ? uint32_t(G2D_BLEND_LEGACY_SHEET) : 0U,
            dst,
            i % 2 ? src : nullptr,
            {0,          0,  16,  12 },
            0,
            0,
            {uint8_t(i), 73, 113, 251},
            0
        };
        const G2DOperation cpu{op.type, op.mode, &reference, &source, op.rect, 0, 0, op.color, 0};
        assert(g2d_execute(&cpu) == G2D_OK);
    }
    const G2DDriverFence ticket{98, 1};
    d.autonomous_latency    = latency;
    d.posting_work          = posting;
    const auto began        = d.clock;
    const auto posts_before = d.group_posts;
    auto       status       = registered_ops.submit_batch(&backend, operations.data(), count, ticket);
    assert(status == G2D_OK || status == G2D_PENDING);
    assert(d.group_posts - posts_before <= 5); // Initial publication plus four bounded transitions.
    const bool submit_done = status == G2D_OK;
    unsigned   waits = 0, polls = 0;
    uint64_t max_callback_ns = 0;
    for (; polls < 10000; ++polls)
    {
        const auto posts = d.group_posts;
        const auto callback_started = d.clock;
        status           = registered_ops.single.poll_fence(&backend, ticket);
        max_callback_ns = std::max(max_callback_ns, d.clock - callback_started);
        assert(d.group_posts - posts <= 4);
        if (status != G2D_PENDING) break;
        // Model the existing USB kernel's one-ms timed wait on its four-ms
        // hardware tick. Device completion progresses independently of polls.
        ++waits;
        Device::sleep(&d, 4000000);
    }
    assert(status == G2D_OK);
    const auto elapsed = d.clock - began;
    const auto writes  = d.writes.size();
    for (unsigned repeat = 0; repeat < 3; ++repeat)
        assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_OK && d.writes.size() == writes);
    assert(registered_ops.single.download(&backend, dst, &operations[0].rect, &output) == G2D_OK);
    assert(actual == expected);
    d.autonomous_latency = 0;
    d.posting_work       = 0;
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
    std::printf(
        "POLL_MODEL latency_ns=%llu posting_ns=%llu elapsed_ns=%llu waits=%u polls=%u ops=%u submit_done=%u max_callback_ns=%llu exact=1\n",
        (unsigned long long)latency, (unsigned long long)posting, (unsigned long long)elapsed, waits, polls, count,
        unsigned(submit_done), (unsigned long long)max_callback_ns);
}

void poll_clock_budget(bool backwards)
{
    Device d;
    d.registers[0x229c] = 0;
    gpu::SkylakeBackend backend;
    auto                io = d.io();
    assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
    const G2DSurfaceDesc desc{16, 12, 64, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    void                *src{}, *dst{};
    assert(registered_ops.single.create_surface(&backend, &desc, &src) == G2D_OK);
    assert(registered_ops.single.create_surface(&backend, &desc, &dst) == G2D_OK);
    const G2DDriverOperation operations[]{
        {sizeof(G2DDriverOperation), G2D_OP_FILL,      0,                      dst, nullptr, {0, 0, 16, 12}, 0, 0, {29, 73, 113, 251}, 0},
        {sizeof(G2DDriverOperation), G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_SHEET, dst, src,     {0, 0, 16, 12}, 0, 0, {},                 0}
    };
    d.consume                   = false;
    d.frozen_module_clock       = d.clock + 100000;
    d.freeze_module_clock       = !backwards;
    d.regress_module_clock      = backwards;
    const auto           before = d.mmio_reads;
    const auto           slept  = d.sleep_calls;
    const G2DDriverFence ticket{99, 1};
    assert(registered_ops.submit_batch(&backend, operations, 2, ticket) == G2D_PENDING);
    assert(d.mmio_reads - before < 4096 && d.sleep_calls == slept);
    const auto after = d.mmio_reads;
    for (unsigned i = 0; i < 16; ++i)
        assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_PENDING);
    assert(d.mmio_reads - after < 512 && d.sleep_calls == slept);
    d.freeze_module_clock = d.regress_module_clock = false;
    d.consume                                      = true;
    auto status                                    = G2D_PENDING;
    for (unsigned i = 0; i < 100 && status == G2D_PENDING; ++i)
    {
        Device::sleep(&d, 100000);
        status = registered_ops.single.poll_fence(&backend, ticket);
    }
    assert(status == G2D_OK && g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty());
    std::printf("POLL_CLOCK backwards=%u bounded=1 no_sleep=1 PASS\n", unsigned(backwards));
}

enum class Gen95Gop { Psr2, Foreign, Blitter, Tiled, PageOffset, DisjointFence };

void gen95_firmware_composition(const Gen95Board &board, Gen95Gop mode, void (*live_draws)(const char *))
{
    Device d;
    const bool external = mode == Gen95Gop::Foreign;
    const bool device_copy = mode == Gen95Gop::Blitter || mode == Gen95Gop::PageOffset ||
                             mode == Gen95Gop::DisjointFence;
    const uint32_t page_offset = mode == Gen95Gop::PageOffset ? 4096 - 64 : 0;
    d.registers[0x229c] = 0;
    constexpr uint32_t width = 83, height = 37, pitch = 384;
    const uint32_t format = external ? G2D_BGRA8888 : G2D_RGBA8888;
    const G2DSurfaceDesc layout{width, height, width * 4, format, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc output_layout{width, height, pitch, format, G2D_ALPHA_STRAIGHT};
    const uint64_t intel_aperture = d.firmware_display(width, height, pitch, format, page_offset);
    if (mode == Gen95Gop::Psr2) d.registers[0x6f900] = 1U << 31;
    constexpr uint32_t gop_page = 8U << 20;
    if (mode == Gen95Gop::Tiled)
    {
        // The inclusive end page covers the last rows of the GOP surface.
        d.registers[0x100000] = (gop_page - 4096) | 1U;
        d.registers[0x100004] = gop_page + 3 * 4096;
    }
    if (mode == Gen95Gop::DisjointFence)
    {
        // A valid fence ending just below GOP does not detile GOP accesses.
        d.registers[0x100000] = (gop_page - 8192) | 1U;
        d.registers[0x100004] = gop_page - 4096;
    }
    // A second firmware plane prevents taking over the primary but leaves
    // its linear framebuffer usable through the original GOP mapping.
    if (device_copy || mode == Gen95Gop::Tiled) d.registers[0x70280] = 1U << 31;
    std::vector<uint8_t> discrete(pitch * height, 0x4d);
    auto &visible = external ? discrete : d.firmware;
    const uint64_t aperture = external ? 0x500000000ULL : intel_aperture;
    const G2DSurfaceView gop{output_layout, visible.data() + page_offset, visible.size() - page_offset,
                             G2D_ACCESS_WRITE};

    gpu::SkylakeBackend backend;
    const auto pci = d.set_gen95(board);
    auto io = d.io();
    assert(backend.initialize(pci, &io, true) == G2D_OK);
    auto writes = d.writes;
    assert(backend.configure_display(output_layout, aperture) == G2D_UNSUPPORTED);
    assert(backend.install() == G2D_OK);
    auto invalid = gop;
    invalid.bytes = 1;
    assert(backend.install_firmware_display(invalid, aperture) != G2D_OK);
    assert(!(g2d_driver_capabilities() & G2D_CAP_PRESENT_REGIONS));
    assert(backend.install_firmware_display(gop, aperture) == G2D_OK);
    assert(backend.install_firmware_display(gop, aperture) == G2D_BUSY && d.writes == writes);
    assert(backend.firmware_device_copy() == device_copy && d.gop_device_copy_announcements == 0);
    constexpr uint64_t caps = G2D_CAP_COMPOSITE | G2D_CAP_PRESENT_REGIONS | G2D_CAP_PEEK_MASK;
    assert((g2d_driver_capabilities() & caps) == caps);
    assert(!backend.cursor_available());

    G2DSurface *scene{}, *image{};
    constexpr G2DRect full{0, 0, width, height}, tile{0, 0, 7, 4};
    constexpr G2DRect far_tile{int32_t(width - tile.width), int32_t(height - tile.height), tile.width, tile.height};
    const G2DSurfaceDesc image_layout{tile.width, tile.height, tile.width * 4, format, G2D_ALPHA_STRAIGHT};
    assert(g2d_surface_create_device_target(&layout, &scene) == G2D_OK);
    assert(g2d_surface_create(&image_layout, &image) == G2D_OK);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(image, G2D_ACCESS_WRITE, &map) == G2D_OK);
    assert(g2d_fill_rect(&map.view, &tile, {130, 220, 55, 97}) == G2D_OK);
    std::vector<uint8_t> image_pixels(static_cast<uint8_t *>(map.view.pixels),
                                      static_cast<uint8_t *>(map.view.pixels) + map.view.bytes);
    assert(g2d_cpu_end(&map, nullptr) == G2D_OK);
    const G2DSurfaceView input{image_layout, image_pixels.data(), image_pixels.size(), G2D_ACCESS_READ};
    std::vector<uint8_t> expected(width * height * 4), expected_gop = visible;
    G2DSurfaceView reference{layout, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
    const auto render = [&](const G2DCommand *commands, uint32_t count, uint32_t present_regions) {
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto &op = commands[i];
            const G2DOperation operation{op.type, op.mode, &reference, op.src ? &input : nullptr,
                                          op.rect, op.dst_x, op.dst_y, op.color, 0};
            assert(g2d_execute(&operation) == G2D_OK);
        }
        const auto prior = visible;
        G2DFence *fence{};
        assert(g2d_submit_device_frame(commands, count, nullptr, 0, &fence) == G2D_OK);
        assert(g2d_present_surface(scene) != G2D_OK && visible == prior);
        assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS) == G2D_OK);
        G2DFenceInfo info{};
        assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == count && !info.cpu_commands);
        g2d_fence_release(fence);
        assert(visible == prior);
        const size_t mmio_writes = d.writes.size();
        const auto copies = d.copies, fences = d.fences;
        assert(g2d_present_surface(scene) == G2D_OK);
        assert(d.writes.size() == mmio_writes + unsigned(device_copy));
        if (device_copy)
            assert(d.writes.back()[0] == kTail && d.copies == copies + present_regions && d.fences == fences + 1);
        else
            assert(d.copies == copies && d.fences == fences);
        assert(g2d_cpu_begin(scene, G2D_ACCESS_READ, &map) == G2D_BUSY);
    };
    const auto copy_expected = [&](const G2DRect &rect) {
        for (uint32_t y = uint32_t(rect.y); y < uint32_t(rect.y) + rect.height; ++y)
            std::memcpy(expected_gop.data() + page_offset + uint64_t(y) * pitch + uint32_t(rect.x) * 4,
                        expected.data() + (uint64_t(y) * width + uint32_t(rect.x)) * 4, rect.width * 4);
    };

    const G2DCommand first[]{
        {sizeof(G2DCommand), G2D_OP_FILL, 0, scene, nullptr, full, 0, 0, {53, 76, 201, 255}, 0},
        {sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, scene, image, tile, 4, 6, {}, 0},
        {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_SOURCE_OVER, scene, image, tile, 14, 5, {}, 0},
    };
    render(first, std::size(first), 1);
    copy_expected(full);
    assert(visible == expected_gop);
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK);

    // This byte lies between the two damaged rectangles. A full-screen copy
    // or a damage bounding box would erase it, even if the scene matched.
    const size_t untouched = page_offset + 18 * pitch + 35 * 4;
    visible[untouched] ^= 1;
    expected_gop[untouched] = visible[untouched];
    const G2DCommand damage[]{
        {sizeof(G2DCommand), G2D_OP_FILL, 0, scene, nullptr, {0, 0, 4, 5}, 0, 0, {19, 71, 37, 231}, 0},
        {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_SHEET_MASK, scene, image, tile,
         far_tile.x, far_tile.y, {}, 0},
        {sizeof(G2DCommand), G2D_OP_COMPOSITE, G2D_BLEND_LEGACY_PEEK_RESOLVE, scene, image, tile,
         far_tile.x, far_tile.y, {}, 0},
    };
    render(damage, std::size(damage), 2);
    copy_expected(damage[0].rect);
    copy_expected(far_tile);
    assert(visible == expected_gop && g2d_device_stats(&after) == G2D_OK);
    assert(after.uploads == before.uploads && after.downloads == before.downloads &&
           after.native_batches == before.native_batches + 1 && after.native_commands == before.native_commands + 3);
    if (mode == Gen95Gop::Psr2) assert(d.registers[0x6f900] == (1U << 31));
    assert(d.gop_device_copy_announcements == unsigned(device_copy));
    if (device_copy) assert(d.scanout_proof_status == G2D_OK && d.scanout_samples == 128);

    read_app_context = true;
    const char *name = device_copy ? "gen95-gop-bcs" : external ? "gen95-external-gop" :
                     mode == Gen95Gop::Psr2 ? "gen95-psr2" : "gen95-tiled-gop";
    if (mode == Gen95Gop::PageOffset) name = "gen95-gop-page-offset";
    if (mode == Gen95Gop::DisjointFence) name = "gen95-gop-disjoint-fence";
    verify_gpu_region_read(scene, reference, far_tile, name);
    if (live_draws) live_draws(name);
    read_app_context = false;

    if (device_copy)
    {
        if (mode == Gen95Gop::DisjointFence)
            d.registers[0x100004] += 4096;
        else
        {
            // A page-interior origin puts the last active pixel in a new page
            // even though bytes relative to that origin fall into four pages.
            const uint32_t offset = page_offset ? (height - 1) * pitch + width * 4 - 1 : 0;
            const uint32_t entry = uint32_t((intel_aperture - pci.bars[2].address + offset) / 4096);
            d.original[entry] = d.table[entry] ^= 1ULL << 32;
        }
        const auto fences = d.fences;
        d.refuse_wake_release = true;
        assert(g2d_present_surface(scene) == G2D_DEVICE_LOST && d.fences == fences);
        assert(!backend.firmware_output_restored() && backend.firmware_device_copy());
        d.refuse_wake_release = false;
        assert(g2d_unregister_driver(&backend) == G2D_OK && !backend.firmware_output_restored());
        assert(!backend.firmware_device_copy());
    }
    else
    {
        const size_t pinned = d.memory.size();
        d.registers[kAck] = 0;
        assert(g2d_present_surface(scene) == G2D_DEVICE_LOST && visible == expected_gop);
        assert(!g2d_driver_capabilities() && d.memory.size() == pinned);
        d.registers[kAck] = 1;
        assert(g2d_unregister_driver(&backend) == G2D_OK && backend.firmware_output_restored());
    }
    assert(d.memory.empty() && d.table == d.original && visible == expected_gop);
    g2d_surface_release(scene);
    g2d_surface_release(image);
    printf("PASS Gen9.5 resident GOP mode=%s, exact Peek and damage pixels=%u, retirement and loss recovery\n",
           name, width * height);
}

void gen95_corrupt_first_output(const Gen95Board &board, bool gop)
{
    Device d;
    d.registers[0x229c] = 0;
    constexpr uint32_t width = 83, height = 37, pitch = 384;
    const G2DSurfaceDesc layout{width, height, width * 4, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc output{width, height, pitch, layout.format, layout.alpha_mode};
    const uint64_t aperture = d.firmware_display(width, height, pitch, layout.format);
    if (gop) d.registers[0x70280] = 1U << 31;
    const auto pci = d.set_gen95(board);
    auto io = d.io();
    gpu::SkylakeBackend backend;
    assert(backend.initialize(pci, &io, true) == G2D_OK && backend.install() == G2D_OK);
    if (gop)
    {
        const G2DSurfaceView framebuffer{output, d.firmware.data(), d.firmware.size(), G2D_ACCESS_WRITE};
        assert(backend.install_firmware_display(framebuffer, aperture) == G2D_OK && backend.firmware_device_copy());
    }
    else
    {
        assert(backend.configure_display(output, aperture) == G2D_OK);
        assert(backend.install_display() == G2D_OK);
    }

    G2DSurface *scene = nullptr;
    assert(g2d_surface_create_device_target(&layout, &scene) == G2D_OK);
    const G2DCommand fill{sizeof(G2DCommand), G2D_OP_FILL, 0, scene, nullptr, {0, 0, width, height}, 0, 0,
                          {117, 27, 63, 255}, 0};
    G2DFence *frame = nullptr;
    assert(g2d_submit_device_frame(&fill, 1, nullptr, 0, &frame) == G2D_OK);
    assert(g2d_fence_wait(frame, G2D_DEVICE_TIMEOUT_NS) == G2D_OK);
    g2d_fence_release(frame);
    const auto front = d.visible_scanout();
    const auto fences = d.fences;
    d.corrupt_blt_output = true;
    assert(g2d_present_surface(scene) == G2D_DEVICE_LOST);
    assert(d.fences == fences + 1 && !d.corrupt_blt_output && !g2d_driver_capabilities());
    assert(d.scanout_proofs == 1 && !d.scanout_samples && d.scanout_proof_status == G2D_DEVICE_LOST);
    if (!gop) assert(d.visible_scanout() == front);
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
    g2d_surface_release(scene);
    printf("PASS Gen9.5 mode=%s rejected a corrupt first output despite an acknowledged BCS fence\n",
           gop ? "gop" : "scanout");
}

void gen95_ggtt_firmware_reservations(const Gen95Board &board)
{
    {
        Device d;
        const auto pci = d.set_gen95(board);
        auto io = d.io();
        gpu::SkylakeGpu gpu;
        // The last part of this unaligned GOP range covers the first page of
        // the old arena, even while the PTE reads as invalid.
        const uint64_t gop = pci.bars[2].address + uint64_t(kFirst) * 4096 - 128;
        assert(gpu.start(pci, &io, true, {gop, 4096}) == G2D_OK);
        const uint32_t ring_page = d.registers[kStart] / 4096;
        assert(ring_page == kFirst + 1 && d.table[kFirst] == d.original[kFirst]);
        const uint32_t guard = ring_page + 16;
        assert(!(d.table[guard] & 1));
        d.table[guard] = d.original[guard] = 0x33001001;
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
    }
    for (const bool gen95 : {false, true})
    {
        Device d;
        const auto pci = gen95 ? d.set_gen95(board) : d.descriptor();
        auto io = d.io();
        gpu::SkylakeGpu gpu;
        std::fill(d.table.begin() + (gen95 ? 1 : kFirst), d.table.end(), 0x33000001);
        d.original = d.table;
        assert(gpu.start(pci, &io, gen95) == (gen95 ? G2D_NO_MEMORY : G2D_BUSY));
        assert(!d.allocations && !d.flushes && !d.registers[kStart]);
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original && d.registers[kAck] == 0);
    }
    std::puts("PASS Gen9.5 excludes absent GOP pages, preserves foreign guards and rejects an exhausted GGTT");
}

void gen95_fragmented_ggtt()
{
    constexpr Gen95Board board{0x5916, 2, 0x22881104, {0x00800000, 0, 0},
                                161, 0x80000088, 0x02000105, 0x4010, 0x40};
    constexpr uint32_t firmware_pages = 469, upper_first = 0xb895;
    struct Layout
    {
        uint32_t upper_pages, lower_pages;
        bool fenced;
    };
    constexpr Layout layouts[]{{43, 0, false}, {96, 0, false}, {43, 2048, false}, {43, 2048, true}};
    for (const auto &layout : layouts)
    {
        Device d;
        const auto pci = d.set_gen95(board);
        const auto aperture = d.firmware_display(800, 600, 3200, G2D_RGBA8888, 0, 0);
        d.registers[0x229c] = 0;
        std::fill(d.table.begin() + firmware_pages, d.table.end(), 0x33000001);
        std::fill_n(d.table.begin() + upper_first, layout.upper_pages, 2);
        std::fill_n(d.table.begin() + firmware_pages, layout.lower_pages, 2);
        d.table[firmware_pages - 1] = 2; // Keep the trailing GOP page even while its PTE is absent.
        if (layout.fenced)
        {
            const uint32_t fence = firmware_pages * 4096;
            d.registers[0x100000] = fence | 1;
            d.registers[0x100004] = fence;
        }
        d.original = d.table;

        auto io = d.io();
        gpu::SkylakeBackend backend;
        const bool render = layout.lower_pages && !layout.fenced;
        assert(backend.initialize(pci, &io, true, {aperture, d.firmware.size()}) == G2D_OK);
        assert(d.registers[kStart] / 4096 == (render ? firmware_pages : upper_first));
        assert(d.table[firmware_pages - 1] == 2 && d.fills && d.copies);
        assert((d.render_submissions != 0) == render);
        if (!render)
            assert(d.memory.size() == 4 && !d.resets); // BCS ring, status and two overlap scratch surfaces.
        assert(backend.install() == G2D_OK);
        const auto caps = g2d_driver_capabilities();
        assert((caps & (G2D_CAP_FILL | G2D_CAP_BLIT)) == (G2D_CAP_FILL | G2D_CAP_BLIT));
        assert(((caps & G2D_CAP_COMPOSITE) != 0) == render);
        assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
    }
    puts("PASS Gen9.5 fragmented GGTT protects GOP and fences, uses a larger low hole or retains BCS");
}

void gen95_a480u_ring_aperture()
{
    constexpr Gen95Board board{0x5916, 2, 0x22881104, {0x00800000, 0, 0},
                                161, 0x80000088, 0x02000105, 0x4010, 0x40};
    constexpr uint32_t low = 0xe10f, high = 0x6a90e, firmware_pages = 1032;
    for (const bool low_available : {false, true})
    {
        Device d;
        d.pci[0x50 / 4] = (5U << 8) | (3U << 6);
        d.table.assign(8U * 1024 * 1024 / sizeof(uint64_t), 0xf97df62f84ab4149ULL);
        const auto pci = d.set_gen95(board);
        const auto aperture = d.firmware_display(1366, 768, 5504, G2D_RGBA8888, 0, 0);
        d.registers[0x229c] = 0;
        std::fill_n(d.table.begin() + high, 21, 0xf97df60a84ab0148ULL);
        if (low_available)
            std::fill_n(d.table.begin() + low, 20, 0xae0e5e7fc4a50146ULL);
        d.original = d.table;

        auto io = d.io();
        gpu::SkylakeBackend backend;
        const auto started = backend.initialize(pci, &io, true, {aperture, d.firmware.size()});
        if (!low_available)
        {
            assert(started == G2D_NO_MEMORY && !d.allocations && !d.registers[kStart]);
            assert(d.memory.empty() && d.table == d.original);
            continue;
        }

        assert(started == G2D_OK && d.fills && d.copies && !d.render_submissions);
        assert(d.registers[kStart] == low * 4096 && d.registers[kControl] == 0x7001);
        assert(std::equal(d.table.begin(), d.table.begin() + firmware_pages, d.original.begin()));
        assert(std::equal(d.table.begin() + high, d.table.begin() + high + 21, d.original.begin() + high));
        assert(backend.install() == G2D_OK);
        assert(g2d_driver_capabilities() == (G2D_CAP_FILL | G2D_CAP_BLIT));

        // Drive the maximum self-overlap batch through the production encoder
        // with the compact 32 KiB ring.
        const G2DSurfaceDesc desc{23, 17, 96, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        std::array<uint8_t, 96 * 17> expected{}, observed{};
        for (size_t i = 0; i < expected.size(); ++i)
            expected[i] = uint8_t(i * 13 + i / 96);
        observed = expected;
        G2DSurfaceView ref{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
        G2DSurfaceView out{desc, observed.data(), observed.size(), G2D_ACCESS_READ_WRITE};
        void *native = nullptr;
        assert(registered_ops.single.create_surface(&backend, &desc, &native) == G2D_OK);
        assert(registered_ops.single.upload(&backend, native, &ref) == G2D_OK);
        const G2DRect rect{0, 0, 15, 9}, full{0, 0, desc.width, desc.height};
        const G2DOperation cpu{G2D_OP_BLIT, 0, &ref, &ref, rect, 4, 5, {}, 0};
        const G2DDriverOperation alias{sizeof(G2DDriverOperation), G2D_OP_BLIT, 0, native, native, rect, 4, 5, {}, 0};
        std::array<G2DDriverOperation, G2D_MAX_COMMANDS> operations{};
        operations.fill(alias);
        const auto copies = d.copies;
        // The third maximum-size batch forces wrap regardless of the
        // current tail from the self-test.
        for (uint64_t sequence = 1; sequence <= 3; ++sequence)
        {
            for (size_t i = 0; i < operations.size(); ++i)
                assert(g2d_execute(&cpu) == G2D_OK);
            const G2DDriverFence ticket{260, sequence};
            const auto result = registered_ops.submit_batch(&backend, operations.data(), operations.size(), ticket);
            assert(result == G2D_OK || result == G2D_PENDING);
            Device::sleep(&d, 100000);
            assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_OK);
        }
        assert(d.copies == copies + 3 * 2 * G2D_MAX_COMMANDS);
        assert(registered_ops.single.download(&backend, native, &full, &out) == G2D_OK && observed == expected);
        registered_ops.single.release_surface(&backend, native);
        assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
    }
    puts("PASS A480U 8 MiB GGTT excludes high-only holes and runs wrapped maximum BLT batches in a low 32 KiB ring");
}

void gen95_secondary_pipe_recovery(const Gen95Board &board)
{
    Device d;
    const auto aperture = d.firmware_display(83, 37, 384, G2D_RGBA8888, 0, 8U * 1024 * 1024, 1);
    const auto original = d.visible_scanout();
    const auto pci = d.set_gen95(board);
    auto io = d.io();
    gpu::SkylakeGpu gpu;
    const G2DSurfaceDesc desc{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    assert(gpu.start(pci, &io, true) == G2D_OK);
    const auto writes = d.writes;
    const auto allocations = d.allocations;
    const uint32_t enabled = 1U << 31;
    for (const auto &[reg, bad] : std::array<std::array<uint32_t, 2>, 9>{{
             {0x45400, 1U << 28},                  // No reads into the unpowered well.
             {0x711ac, d.registers[0x711ac] + 4096}, // Live base differs from the boot framebuffer.
             {0x6101c, d.registers[0x6101c] ^ 1},   // Pipe B source size differs.
             {0x68980, enabled}, {0x68a80, enabled}, // Both B scalers must be disabled.
             {0x71280, enabled},                   // An overlay on the selected pipe.
             {0x70080, 0x27},                      // A cursor on Pipe A.
             {0x70180, d.registers[0x71180]},       // Another enabled primary.
             {0x72380, enabled},                   // A plane on Pipe C.
         }})
    {
        const auto saved = d.registers[reg];
        d.registers[reg] = bad;
        assert(gpu.configure_display(desc, aperture) == G2D_UNSUPPORTED);
        assert(d.writes == writes && d.allocations == allocations);
        d.registers[reg] = saved;
    }
    d.vblank_stalled = true;
    assert(gpu.configure_display(desc, aperture) == G2D_UNSUPPORTED);
    assert(d.writes == writes && d.allocations == allocations);
    d.vblank_stalled = false;
    assert(gpu.configure_display(desc, aperture) == G2D_OK);
    gpu::IntelSurface *surface{};
    std::vector<uint8_t> pixels(d.firmware.size(), 0x93);
    G2DSurfaceView input{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
    assert(gpu.create(desc, &surface) == G2D_OK && gpu.upload(surface, input) == G2D_OK);
    d.drop_display_power_on_flip = true;
    assert(gpu.present(surface) == G2D_DEVICE_LOST && d.visible_scanout() == original);
    const size_t pinned = d.memory.size();
    assert(gpu.stop() == G2D_DEVICE_LOST && pinned && d.memory.size() == pinned);
    d.registers[0x45400] |= 1U << 30;
    d.drop_display_power_on_flip = false;
    d.registers[0x6f940] = 1U << 28; // PSR2 becomes active before the firmware plane can be restored.
    assert(gpu.stop() == G2D_DEVICE_LOST && d.memory.size() == pinned && d.visible_scanout() == original);
    d.registers[0x6f940] = 0;
    d.vblank_stalled = true;
    assert(gpu.stop() == G2D_TIMED_OUT && d.memory.size() == pinned);
    d.vblank_stalled = false;
    assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
    assert(d.visible_scanout() == original && gpu.firmware_output_preserved());
    puts("PASS Gen9.5 Pipe B rejects ambiguous or stalled output and pins scanout through power loss");
}

void gen95_backend(void (*live_draws)(const char *) = nullptr)
{
    GpuPciDevice id{};
    id.vendor = 0x8086;
    id.class_code = 0x030000;
    id.device = 0x3ea3;
    assert(gpu::intel_gen95(id) == gpu::IntelGen95::WhiskeyLake);
    id.device = 0x87c0;
    assert(gpu::intel_gen95(id) == gpu::IntelGen95::AmberLakeKaby);
    id.device = 0x87ca;
    assert(gpu::intel_gen95(id) == gpu::IntelGen95::AmberLakeCoffee);
    for (uint16_t other : {0x1916, 0x3e95, 0x3185, 0x8a52, 0x9a49, 0x9bc7})
    {
        id.device = other;
        assert(gpu::intel_gen95(id) == gpu::IntelGen95::None);
    }
    id.device = 0x9bc8;
    id.class_code = 0x020000;
    assert(gpu::intel_gen95(id) == gpu::IntelGen95::None);
    id.class_code = 0x030000;
    id.vendor = 0x10de;
    assert(gpu::intel_gen95(id) == gpu::IntelGen95::None);

    constexpr Gen95Board boards[]{
        // Early Kaby Lake GT1, then a Coffee Lake GT3 with a fused EU.
        {0x5906, 1, 0x02c00000, {0xffffc0c0, 0, 0}, 84, 0x80000088, 0x02000105, 0x4010, 0x10000040},
        {0x3ea5, 0, 0x06800000, {0xff000000, 0xff010000, 0}, 329, 0x80050088, 0x02000005, 0x4010, 0x40},
        {0x5917, 7, 0x02800000, {0xff000000, 0, 0}, 168, 0x80000088, 0x02000105, 0x4010, 0x40},
        {0x593b, 6, 0x0e800000, {0xff000000, 0xff000000, 0xff000000}, 504, 0x80058088, 0x02000105, 0x4010, 0x40},
        {0x9bc8, 3, 0x02800000, {0xff000000, 0, 0}, 168, 0x80000088, 0x02000005, 0x4010, 0x40},
    };
    // Fail first on the product registration and end-to-end scanout path if
    // firmware's single active primary on another pipe is rejected.
    managed_backend(true, false, &boards[2], 1);
    managed_backend(true, false, &boards[1], 2);
    for (const auto &board : boards) managed_backend(true, false, &board);
    gen95_secondary_pipe_recovery(boards[2]);
    gen95_ggtt_firmware_reservations(boards[2]);
    gen95_fragmented_ggtt();
    gen95_a480u_ring_aperture();
    gen95_firmware_composition(boards[2], Gen95Gop::Psr2, live_draws);
    gen95_firmware_composition(boards[4], Gen95Gop::Foreign, live_draws);
    gen95_firmware_composition(boards[1], Gen95Gop::Blitter, nullptr);
    gen95_firmware_composition(boards[2], Gen95Gop::Tiled, nullptr);
    gen95_firmware_composition(boards[1], Gen95Gop::PageOffset, nullptr);
    gen95_firmware_composition(boards[2], Gen95Gop::DisjointFence, nullptr);
    gen95_corrupt_first_output(boards[2], false);
    gen95_corrupt_first_output(boards[1], true);
    render_pixel_rejection(&boards[0]);
    render_pixel_rejection(&boards[4]);
    puts("PASS Gen9.5 Kaby Lake and Comet Lake retain BCS after RCS pixel rejection");

    Device d;
    constexpr Gen95Board unreadable{0x3ea0, 1, 0xffffffffU, {}, 0, 0, 0, 0, 0};
    auto pci = d.set_gen95(unreadable);
    auto io = d.io();
    auto mismatched = pci;
    mismatched.device = 0x9bc8;
    gpu::SkylakeBackend backend;
    assert(backend.initialize(pci, &io) == G2D_UNSUPPORTED && d.writes.empty());
    assert(backend.initialize(mismatched, &io, true) == G2D_INVALID && d.writes.empty());
    d.registers[0x229c] = 0; // Permit RCS admission to reach the invalid fuse check.
    assert(backend.initialize(pci, &io, true) == G2D_OK && backend.install() == G2D_OK);
    assert(g2d_driver_capabilities() == (G2D_CAP_FILL | G2D_CAP_BLIT) && d.fills && d.copies);
    assert(!d.resets && !d.render_submissions);
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
    assert(d.registers[0x4090] == 5 && d.registers[0x940c] == 0x4010 && d.registers[0x4ab8] == 0x40);
    puts("PASS Gen9.5 PCI identity and unreadable topology retain the firmware/BCS path");
}

int main(int argc, char **argv)
{
    if (argc > 1 && !std::strcmp(argv[1], "--gen95"))
    {
        gen95_backend();
        return 0;
    }
    if (argc > 1 && !std::strcmp(argv[1], "--poll-model"))
    {
        poll_model(1000, 2);
        for (const auto latency : {50000ULL, 150000ULL, 500000ULL, 2000000ULL})
            poll_model(latency);
        poll_clock_budget(false);
        poll_clock_budget(true);
        return 0;
    }
    if (argc > 1 && !std::strcmp(argv[1], "--poll-posting-model"))
    {
        for (const auto latency : {1000ULL, 50000ULL, 150000ULL, 500000ULL, 2000000ULL})
            poll_model(latency, 32, 230000);
        return 0;
    }
    ordered_native_frame(0);
    ordered_native_frame(1);
    ordered_native_frame(2);
    ordered_native_quarantine();
    native_window_copy_groups(false);
    native_window_copy_groups(true);
    for (const uint64_t latency : {1000ULL, 150000ULL, 500000ULL, 2000000ULL})
    {
        disjoint_group_model(latency);
        disjoint_group_model(latency, true);
    }
    independent_cursor_and_primary(false);
    independent_cursor_and_primary(true);
    {
        Device          d;
        gpu::SkylakeGpu gpu;
        auto            pci = d.descriptor();
        auto            io  = d.io();
        assert(gpu.start(pci, &io) == G2D_OK && gpu.healthy());
        assert(d.pci[1] == 0x00100006 && d.memory.size() == 2 && d.flushes == 2);
        assert(gpu.start(pci, &io) == G2D_BUSY);

        const G2DSurfaceDesc desc{37, 19, 37 * 4 + 12, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
        gpu::IntelSurface   *source{}, *target{};
        assert(gpu.create(desc, &source) == G2D_OK && gpu.create(desc, &target) == G2D_OK);
        std::vector<uint8_t> input(desc.stride_bytes * desc.height, 0x5a);
        std::vector<uint8_t> expected(input.size(), 0x19), actual(input.size(), 0x19);
        for (uint32_t i = 0; i < input.size(); ++i)
            input[i] = uint8_t(i * 29 + i / 13);
        G2DSurfaceView in{desc, input.data(), input.size(), G2D_ACCESS_READ};
        G2DSurfaceView reference{desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
        G2DSurfaceView out{desc, actual.data(), actual.size(), G2D_ACCESS_WRITE};
        assert(gpu.upload(source, in) == G2D_OK && gpu.upload(target, reference) == G2D_OK);

        uint32_t             words[32]{};
        gpu::IntelBltEncoder encoder(gpu::IntelGeneration::Skylake, words, 32);
        const G2DRect        area{2, 3, 21, 11};
        const G2DColor       color{17, 83, 201, 127};
        assert(encoder.fill(target->linear, area, color) == G2D_OK);
        assert(g2d_fill_rect(&reference, &area, color) == G2D_OK);
        assert(encoder.copy(target->linear, 7, 5, source->linear, area) == G2D_OK);
        assert(g2d_blit(&reference, 7, 5, &in, &area, G2D_COPY_RGBA, 0) == G2D_OK);
        assert(encoder.finish(false) == G2D_OK);
        const G2DDriverFence ticket{91, 1};
        assert(gpu.submit(words, encoder.count(), ticket) == G2D_PENDING);
        assert(gpu.wait(ticket) == G2D_OK && d.last_fence == 1);
        assert(gpu.download(target, {0, 0, desc.width, desc.height}, out) == G2D_OK);
        assert(actual == expected); // Includes untouched pixels and per-row padding.
        assert(d.fills == 1 && d.copies == 1 && d.barriers == 0 && d.fences == 1);

        assert(gpu.release(source) == G2D_OK && gpu.release(target) == G2D_OK);
        assert(gpu.stop() == G2D_OK && gpu.stop() == G2D_OK);
        assert(d.memory.empty() && d.table == d.original && d.pci[1] == 0x00100002 && d.registers[kAck] == 0);
    }
    {
        Device          d;
        gpu::SkylakeGpu gpu;
        auto            pci = d.descriptor(0x1912);
        auto            io  = d.io();
        assert(!gpu::SkylakeGpu::supports(pci)); // The non-target HD 530 ID is not admitted.
        assert(gpu.start(pci, &io) == G2D_UNSUPPORTED && d.writes.empty());
        pci                   = d.descriptor();
        d.registers[kGfxMode] = 1U << 15;
        assert(gpu.start(pci, &io) == G2D_BUSY);
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original && d.registers[kAck] == 0);
    }
    backend_frame_and_native_presentation();
    partial_transfer_and_scanout_history();
    small_copy_observation_budget();
    display_flip_delay_and_recovery();
    managed_backend(false);
    managed_backend(true);
    managed_backend(false, true);
    managed_backend(true, true);
    for (const auto format : {G2D_RGBA8888, G2D_BGRA8888})
        resident_device_frames(format);
    display_admission_and_changes();
    render_ownership_and_retry();
    render_pixel_rejection();
    render_compute_sync_range();
    ordered_clipped_render_group();
    backend_pixel_rejection_failures();
    dual_engine_quarantine();
    std::puts(
        "Skylake Gen9: BCS/Execlists exact pixels, resident batches, display, retry and dual-engine quarantine passed");
}
