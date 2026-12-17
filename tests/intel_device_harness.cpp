// Independent register/physical-memory consumer for the production Haswell
// owner. These are protocol and lifetime tests, not physical Intel acceptance.
#include "../kmod/gpu/intel/intel_backend.h"
#include "../kmod/gpu/intel/intel_pixel_programs.h"
#include "intel_resident_frame_cases.h"
#include "intel_resident_recovery_cases.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <graphics/managed_compositor.h>
#include <map>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

uint64_t graphics_perf_test_intel_sync_bytes();

namespace {
constexpr uint32_t kTail = 0x22030, kHead = 0x22034, kStart = 0x22038, kControl = 0x2203c, kMode = 0x2209c;
constexpr uint32_t kPower = 0xa188, kAck = 0x130044, kFlush = 0x101008;
constexpr uint32_t kRenderTail = 0x2030, kRenderHead = 0x2034, kRenderStart = 0x2038;
constexpr uint32_t kRenderControl = 0x203c, kRenderMode = 0x209c;
constexpr uint32_t kFirst = 128U * 1024 * 1024 / 4096, kPages = 256U * 1024 * 1024 / 4096;
constexpr uint32_t kDisplayPower = 0x45400, kDisplayWellOn = 1U << 30;

struct Device;
Device       *active;
G2DDriverOps3 registered_ops{};
void         *registered_context{};
bool          locked{};

enum class Engine { None, Blt, Render };

struct Device
{
    struct PixelWrite
    {
        uint64_t address{};
        uint32_t prior{};
        Engine   engine{};
    };
    PixelWrite last_write{};
    Engine     stale_writer{};
    uint32_t   stale_reads{};
    bool       stall_render_to_blt{};
    std::array<uint32_t, 64>             pci{};
    std::map<uint32_t, uint32_t>         registers;
    std::map<uint64_t, GpuDmaBuffer>     memory;
    std::vector<uint32_t>                table, original;
    std::vector<uint8_t>                 firmware;
    std::vector<std::array<uint32_t, 2>> writes;
    std::vector<G2DRect>                 copy_rects;
    uint64_t                             clock{}, physical{0x1400000};
    uint32_t mappings{}, allocations{}, releases{}, draws{}, flushes{}, fences{}, barriers{};
    uint32_t render_draws{}, render_fences{}, render_submissions{}, render_copies{};
    uint32_t fail_allocation{};
    bool     boot_ready{true}, wake_refused{}, sleep_refused{}, consume{true};
    bool     corrupt_render_tail{}, corrupt_render_pixels{}, corrupt_peek_pixels{}, refuse_render_disable{};
    bool     refuse_flip{}, lose_display_power{};
    uint32_t flip_delay_polls{}, flip_polls_remaining{}, flip_target{}, display_pipe_offset{};

    explicit Device(uint32_t ggms = 1, bool render = false) : table(ggms * 1024 * 1024 / 4)
    {
        assert(!active);
        active                 = this;
        pci[0]                 = 0x04168086;
        pci[1]                 = 0x00100002; // capabilities status bit + memory, initially no bus mastering
        pci[0x34 / 4]          = 0xd0;
        pci[0xd0 / 4]          = 1;
        pci[0x50 / 4]          = ggms << 8;
        registers[kMode]       = 1U << 9;
        registers[kRenderMode] = 1U << 9;
        registers[0x229c]      = render ? 0 : 1U << 9; // Partial-capability controls retain an unavailable RCS.
        for (uint32_t i = 0; i < table.size(); ++i)
            table[i] = (i * 4096U) | ((i < kFirst || i >= kFirst + kPages) ? 1 : 2);
        original = table;
    }

    ~Device()
    {
        assert(memory.empty());
        active = nullptr;
    }

    GpuPciDevice descriptor()
    {
        GpuPciDevice result{};
        result.vendor     = 0x8086;
        result.device     = 0x0416;
        result.class_code = 0x030000;
        result.bars[0]    = {0xe0000000, 4 * 1024 * 1024, 1};
        result.bars[2]    = {0xd0000000, 256 * 1024 * 1024, 1};
        result.cookie     = this;
        return result;
    }

    static uint32_t read(void *context, uint32_t offset)
    {
        auto &d = *static_cast<Device *>(context);
        // PRI_SURF reads can revert a prior ring flip on real Haswell. The
        // production owner writes it and verifies the read-only live register.
        assert(offset != 0x7019c && offset != 0x7119c && offset != 0x7219c);
        if ((offset >= 0x71000 && offset < 0x73000) || offset == 0x6101c || offset == 0x6201c)
            assert(d.registers[kDisplayPower] & kDisplayWellOn);
        if (offset == kFlush) return 0;
        if (offset != kPower && offset != kAck) assert(d.registers[kAck] & 1);
        if (offset == kRenderTail && d.corrupt_render_tail && d.render_submissions) return d.registers[offset] ^ 8;
        return d.registers[offset];
    }

    static void write(void *context, uint32_t offset, uint32_t value)
    {
        auto &d = *static_cast<Device *>(context);
        d.writes.push_back({offset, value});
        if (offset == kPower)
        {
            assert((value >> 16) == 1 && !(value & 0xfffe));
            d.registers[kPower] = value & 1;
            if ((value & 1) ? !d.wake_refused : !d.sleep_refused) d.registers[kAck] = value & 1;
            return;
        }
        assert(d.registers[kAck] & 1);
        const uint32_t primary_surface = 0x7019c + d.display_pipe_offset;
        // Only the firmware's selected primary may be flipped.
        assert(offset < 0x40000 || offset >= 0x100000 || offset == primary_surface);
        if (offset == primary_surface)
        {
            assert(!d.display_pipe_offset || (d.registers[kDisplayPower] & kDisplayWellOn));
            assert(!(value & ((256U * 1024) - 1)));
            d.registers[offset] = value;
            if (d.refuse_flip)
            {
                d.flip_polls_remaining = 0;
                return;
            }
            if (d.flip_delay_polls)
            {
                d.flip_target          = value;
                d.flip_polls_remaining = d.flip_delay_polls;
                return;
            }
            d.registers[0x701ac + d.display_pipe_offset] = value;
            return;
        }
        if (offset == kFlush)
        {
            assert(value == 1);
            ++d.flushes;
            return;
        }
        if (offset == kMode || offset == kRenderMode)
        {
            assert(!(value & (1U << 25))); // Ring Idle is read-only.
            const uint32_t mask = value >> 16;
            d.registers[offset] = (d.registers[offset] & ~mask) | (value & mask);
            return;
        }
        if (offset == kStart || offset == kHead) assert(!(d.registers[kControl] & 1));
        if (offset == kRenderStart || offset == kRenderHead) assert(!(d.registers[kRenderControl] & 1));
        if (offset == kControl && (value & 1))
            assert((d.registers[kMode] & (1U << 8)) && (d.pci[1] & 4) && d.memory.size() >= 2);
        if (offset == kRenderControl && !(value & 1) && d.refuse_render_disable) return;
        d.registers[offset] = value;
        if (offset == kTail && (d.registers[kControl] & 1)) d.registers[kMode] &= ~(1U << 9);
        if (offset == kRenderTail && (d.registers[kRenderControl] & 1))
        {
            d.registers[kRenderMode] &= ~(1U << 9);
            ++d.render_submissions;
        }
    }

    static uint64_t now(void *context)
    {
        return static_cast<Device *>(context)->clock;
    }

    static void sleep(void *context, uint64_t ns)
    {
        auto &d  = *static_cast<Device *>(context);
        d.clock += ns;
        if (d.flip_polls_remaining && d.lose_display_power)
        {
            d.registers[kDisplayPower] &= ~kDisplayWellOn;
            d.flip_polls_remaining = 0;
            d.lose_display_power   = false;
        }
        if (d.flip_polls_remaining && !d.refuse_flip && !--d.flip_polls_remaining)
            d.registers[0x701ac + d.display_pipe_offset] = d.flip_target;
        if (d.consume && (d.registers[kControl] & 1) &&
            !(d.stall_render_to_blt && d.last_write.engine == Engine::Render))
            d.drain();
        if (d.consume && (d.registers[kRenderControl] & 1)) d.drain_render();
    }

    gpu::IntelRegisterIo io()
    {
        return {this, read, write, now, sleep};
    }

    uint64_t firmware_display(uint32_t width = 83, uint32_t height = 37, uint32_t pitch = 384,
                              uint32_t format = G2D_RGBA8888, uint32_t pipe = 0)
    {
        assert(pipe < 3);
        firmware.assign(uint64_t(pitch) * height, 0x51);
        display_pipe_offset = pipe * 0x1000;
        if (pipe) registers[kDisplayPower] |= kDisplayWellOn;
        registers[0x70180 + display_pipe_offset] = (1U << 31) | ((format == G2D_BGRA8888 ? 6U : 14U) << 26);
        registers[0x70188 + display_pipe_offset] = pitch;
        registers[0x7019c + display_pipe_offset] = 8 * 1024 * 1024;
        registers[0x701ac + display_pipe_offset] = 8 * 1024 * 1024;
        registers[0x6001c + display_pipe_offset] = (width - 1) << 16 | (height - 1);
        for (uint32_t i = 0; i < (firmware.size() + 4095) / 4096; ++i)
            table[8 * 1024 * 1024 / 4096 + i] = (0x30000000 + i * 4096) | 1;
        original = table;
        return descriptor().bars[2].address + 8 * 1024 * 1024;
    }

    uint8_t *translate(uint64_t address, uint32_t bytes)
    {
        assert(bytes <= 4096 - address % 4096);
        assert(address / 4096 < table.size());
        const uint64_t pte = table[address / 4096];
        assert((pte & 15) == 1);
        const uint64_t physical_page = (pte & 0xfffff000) | ((pte & 0x7f0) << 28);
        if (address >= 8 * 1024 * 1024 && address - 8 * 1024 * 1024 < firmware.size())
        {
            assert(physical_page == 0x30000000 + ((address - 8 * 1024 * 1024) & ~4095ULL));
            assert(bytes <= firmware.size() - (address - 8 * 1024 * 1024));
            return firmware.data() + address - 8 * 1024 * 1024;
        }
        assert(address / 4096 >= kFirst && address / 4096 < kFirst + kPages);
        for (auto &[base, allocation] : memory)
            if (physical_page >= base && physical_page - base < allocation.bytes)
                return static_cast<uint8_t *>(allocation.data) + physical_page - base + address % 4096;
        assert(false && "GGTT references retired or foreign DMA");
        return nullptr;
    }

    std::vector<uint8_t> visible_scanout()
    {
        std::vector<uint8_t> result(firmware.size());
        const uint64_t      address = registers[0x701ac + display_pipe_offset];
        for (uint64_t offset = 0; offset < result.size();)
        {
            uint32_t bytes = uint32_t(4096 - (address + offset) % 4096);
            if (bytes > result.size() - offset) bytes = uint32_t(result.size() - offset);
            std::memcpy(result.data() + offset, translate(address + offset, bytes), bytes);
            offset += bytes;
        }
        return result;
    }

    uint32_t get(uint64_t address)
    {
        uint32_t value;
        std::memcpy(&value, translate(address, 4), 4);
        return value;
    }

    void put(uint64_t address, uint32_t value)
    {
        std::memcpy(translate(address, 4), &value, 4);
    }

    uint32_t engine_read(uint64_t address, Engine reader)
    {
        // Inject a stale cache line only when the immediately preceding GPU
        // writer targeted this pixel and the other engine consumes it.
        if (stale_writer != Engine::None && last_write.engine == stale_writer &&
            last_write.engine != reader && last_write.address == address)
        {
            ++stale_reads;
            return last_write.prior;
        }
        return get(address);
    }

    void drain()
    {
        const uint32_t ring = registers[kStart], bytes = (registers[kControl] & 0x1ff000) + 4096;
        uint32_t       position = registers[kHead] & 0x1ffffc;
        const uint32_t tail     = registers[kTail];
        for (uint32_t budget = 0; position != tail; ++budget)
        {
            assert(budget < bytes / 4 && position < bytes);
            uint32_t packet[8]{};
            packet[0]      = get(ring + position);
            uint32_t count = 1;
            if (!packet[0]) {}
            else if ((packet[0] >> 29) == 2)
            {
                const uint32_t opcode = (packet[0] >> 22) & 127;
                count                 = (packet[0] & 255) + 2;
                assert(count == (opcode == 0x50 ? 6U : 8U) && (opcode == 0x50 || opcode == 0x53));
                assert(position + count * 4 <= bytes);
                for (uint32_t i = 1; i < count; ++i)
                    packet[i] = get(ring + position + i * 4);
                assert((packet[0] & 0x00300000) == 0x00300000 && (packet[1] >> 24) == 3);
                const uint32_t pitch = packet[1] & 65535, x = packet[2] & 65535, y = packet[2] >> 16;
                const uint32_t right = packet[3] & 65535, bottom = packet[3] >> 16;
                assert((packet[4] & 63) == 0 && right > x && bottom > y);
                assert(((packet[1] >> 16) & 255) == (opcode == 0x50 ? 0xf0 : 0xcc));
                if (opcode == 0x53) copy_rects.push_back({int32_t(x), int32_t(y), right - x, bottom - y});
                const uint64_t first = packet[4] + uint64_t(y) * pitch + uint64_t(x) * 4;
                const PixelWrite written{first, get(first), Engine::Blt};
                for (uint32_t row = y; row < bottom; ++row)
                    for (uint32_t column = x; column < right; ++column)
                    {
                        const uint32_t value = opcode == 0x50
                                                   ? packet[5]
                                                   : engine_read(packet[7] +
                                                                 uint64_t((packet[5] >> 16) + row - y) * packet[6] +
                                                                 uint64_t((packet[5] & 65535) + column - x) * 4,
                                                                 Engine::Blt);
                        put(packet[4] + uint64_t(row) * pitch + uint64_t(column) * 4, value);
                    }
                last_write = written;
                ++draws;
            }
            else
            {
                assert(((packet[0] >> 23) & 0x3f) == 0x26);
                count = (packet[0] & 63) + 2;
                assert(count == 4);
                for (uint32_t i = 1; i < count; ++i)
                    packet[i] = get(ring + position + i * 4);
                if (packet[0] & (1U << 14))
                {
                    assert(packet[0] & (1U << 18));
                    assert((packet[1] & 63) == 4);
                    put(packet[1] & ~63U, packet[2]);
                    put((packet[1] & ~63U) + 4, packet[3]);
                    ++fences;
                }
                else
                {
                    assert(!(packet[0] & (1U << 18)) && !packet[1] && !packet[2] && !packet[3]);
                    ++barriers;
                }
            }
            position += count * 4;
            if (position == bytes) position = 0;
        }
        registers[kHead]  = position;
        registers[kMode] |= 1U << 9;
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
            {gpu::kIntelPixel_haswell_source_over,    sizeof(gpu::kIntelPixel_haswell_source_over)   },
            {gpu::kIntelPixel_haswell_sheet,          sizeof(gpu::kIntelPixel_haswell_sheet)         },
            {gpu::kIntelPixel_haswell_coverage,       sizeof(gpu::kIntelPixel_haswell_coverage)      },
            {gpu::kIntelPixel_haswell_peek,           sizeof(gpu::kIntelPixel_haswell_peek)          },
            {gpu::kIntelPixel_haswell_copy,           sizeof(gpu::kIntelPixel_haswell_copy)          },
            {gpu::kIntelPixel_haswell_alpha_test,     sizeof(gpu::kIntelPixel_haswell_alpha_test)    },
            {gpu::kIntelPixel_haswell_rgb_zero_alpha, sizeof(gpu::kIntelPixel_haswell_rgb_zero_alpha)},
            {gpu::kIntelPixel_haswell_fill,           sizeof(gpu::kIntelPixel_haswell_fill)          },
            {gpu::kIntelPixel_haswell_sheet_mask,     sizeof(gpu::kIntelPixel_haswell_sheet_mask)    },
            {gpu::kIntelPixel_haswell_peek_resolve,   sizeof(gpu::kIntelPixel_haswell_peek_resolve)  },
            {gpu::kIntelPixel_haswell_copy_opaque,    sizeof(gpu::kIntelPixel_haswell_copy_opaque)   }
        };
        for (uint32_t mode = 0; mode < sizeof(programs) / sizeof(programs[0]); ++mode)
        {
            bool match = true;
            for (uint32_t word = 0; word < programs[mode].second / 4; ++word)
                if (get(address + word * 4) != programs[mode].first[word])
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
        assert(get(descriptor + 4) == (1U << 18) && get(descriptor + 12) == (0x80 | 3));
        assert(get(descriptor + 16) == (1U << 16) && get(descriptor + 20) == 1);
        const uint32_t          mode = program_mode(heap + get(descriptor));
        std::array<uint32_t, 8> params{};
        for (uint32_t i = 0; i < 8; ++i)
            params[i] = get(curbe + i * 4);
        assert(params[4] && groups == (params[4] + 7) / 8 && rows == params[5]);
        const auto raw_surface = [&](uint32_t binding) {
            const uint64_t state = heap + get(heap + 0x80 + binding * 4);
            assert(get(state) == ((4U << 29) | (0x1ffU << 18)));
            return uint64_t(get(state + 4));
        };
        const uint64_t src = raw_surface(0), dst = raw_surface(1), out = raw_surface(2);
        assert(dst == out && (mode == 7 || src != dst));
        if (mode == 4) ++render_copies;
        const uint64_t first = out + params[3];
        const PixelWrite written{first, get(first), Engine::Render};
        for (uint32_t y = 0; y < rows; ++y)
            for (uint32_t x = 0; x < params[4]; ++x)
            {
                const uint64_t source = src + params[1] + uint64_t(y) * params[0] + x * 4;
                const uint64_t target = dst + params[3] + uint64_t(y) * params[2] + x * 4;
                put(target, pixel(mode, mode == 7 ? 0 : engine_read(source, Engine::Render),
                                  mode == 7 ? 0 : engine_read(target, Engine::Render), params[6], params[7]));
            }
        last_write = written;
        ++render_draws;
        if (corrupt_render_pixels || (corrupt_peek_pixels && mode >= 8))
            put(out + params[3], get(out + params[3]) ^ 1);
    }

    void drain_render()
    {
        const uint64_t ring  = registers[kRenderStart];
        const uint32_t bytes = (registers[kRenderControl] & 0x1ff000) + 4096, tail = registers[kRenderTail];
        uint32_t       position = registers[kRenderHead] & 0x1ffffc;
        uint64_t       heap{}, curbe{}, descriptor{};
        for (uint32_t budget = 0; position != tail; ++budget)
        {
            assert(budget < bytes / 4 && position < bytes);
            const uint32_t header = get(ring + position);
            const uint32_t length = !header || header == 0x69040002 ? 1 : (header & 255) + 2;
            assert(position + length * 4 <= bytes);
            const auto word = [&](uint32_t i) {
                assert(i < length);
                return get(ring + position + i * 4);
            };
            if (!header || header == 0x69040002) {}
            else if (header == 0x7a000003)
            {
                if (word(1) & (1U << 14))
                {
                    assert((word(1) & ((1U << 24) | (1U << 20) | (1U << 18) | (1U << 5))) ==
                           ((1U << 24) | (1U << 20) | (1U << 18) | (1U << 5)));
                    put(word(2), word(3));
                    put(word(2) + 4, word(4));
                    ++render_fences;
                }
            }
            else if (header == 0x79190001)
                assert(word(1) == 0x60 && word(2) == 0);
            else if (header == 0x61010008)
            {
                heap = word(1) & ~4095U;
                for (uint32_t i = 1; i <= 5; ++i)
                    assert(word(i) == (heap | 1));
                assert(word(6) == ((heap + 4096) | 1) && word(9) == (heap | 1));
            }
            else if (header == 0x70000006)
            {
                // Independent SKU expectation: all root threads, while each
                // pixel workgroup still contains one SIMD8 thread.
                const uint32_t gt      = (pci[0] >> 20) & 3;
                const uint32_t threads = gt == 0 ? 70 : gt == 1 ? 140 : 280;
                assert(word(2) == (((threads - 1) << 16) | 0x44));
            }
            else if (header == 0x70040000)
                assert(word(1) == 0 || word(1) == (1U << 7));
            else if (header == 0x70010002)
            {
                assert(word(1) == 0 && word(2) == 32);
                curbe = heap + word(3);
            }
            else if (header == 0x70020002)
            {
                assert(word(1) == 0 && word(2) == 32);
                descriptor = heap + word(3);
            }
            else
            {
                assert(header == 0x71050009 && heap && curbe && descriptor);
                assert(!word(1) && !word(2) && !word(3) && !word(5) && !word(7) && word(8) == 1);
                assert(word(9) == 0xffffffffU && word(10) == 0xffffffffU);
                dispatch_render(heap, curbe, descriptor, word(4), word(6));
            }
            position = (position + length * 4) & (bytes - 1);
        }
        registers[kRenderHead]  = position;
        registers[kRenderMode] |= 1U << 9;
    }
};

void lifecycle(uint32_t ggms)
{
    Device          d(ggms);
    gpu::HaswellGpu gpu;
    auto            pci = d.descriptor();
    auto            io  = d.io();
    assert(gpu.start(pci, &io) == G2D_OK && gpu.healthy());
    assert(d.pci[1] == 0x00100006 && d.memory.size() == 2 && d.flushes == 2);
    assert(gpu.start(pci, &io) == G2D_BUSY);
    for (uint32_t format : {uint32_t(G2D_RGBA8888), uint32_t(G2D_BGRA8888)})
    {
        G2DSurfaceDesc     desc{83, 37, 83 * 4 + 28, format, G2D_ALPHA_STRAIGHT};
        gpu::IntelSurface *source{}, *target{};
        assert(gpu.create(desc, &source) == G2D_OK && gpu.create(desc, &target) == G2D_OK);
        assert(source->linear.pitch == 384 && source->linear.bytes >= 384 * 37);
        assert(!gpu.owns(nullptr) && gpu.owns(target));
        std::vector<uint8_t> input(desc.stride_bytes * desc.height, 0xa5), reference(input.size(), 0x5a);
        for (uint32_t i = 0; i < input.size(); ++i)
            input[i] = uint8_t(i * 37 + i / 41);
        G2DSurfaceView in{desc, input.data(), input.size(), G2D_ACCESS_READ_WRITE};
        G2DSurfaceView expected{desc, reference.data(), reference.size(), G2D_ACCESS_READ_WRITE};
        assert(gpu.upload(source, in) == G2D_OK && gpu.upload(target, expected) == G2D_OK);
        for (uint32_t frame = 1; frame <= 128; ++frame)
        {
            uint32_t             words[32]{};
            gpu::IntelBltEncoder encoder(gpu::IntelGeneration::Haswell, words, 32);
            G2DRect              area{int32_t(frame % 13), int32_t(frame % 7), 47, 19};
            G2DColor             color{uint8_t(frame), uint8_t(frame * 7), 27, uint8_t(frame * 11)};
            assert(encoder.fill(target->linear, area, color) == G2D_OK);
            assert(g2d_fill_rect(&expected, &area, color) == G2D_OK);
            assert(encoder.copy(target->linear, 11, 9, source->linear, area) == G2D_OK);
            assert(g2d_blit(&expected, 11, 9, &in, &area, G2D_COPY_RGBA, 0) == G2D_OK);
            assert(encoder.finish(false) == G2D_OK);
            const G2DDriverFence ticket{ggms, frame + (format - 1) * 128};
            assert(gpu.submit(words, encoder.count(), ticket) == G2D_PENDING);
            assert(gpu.submit(words, encoder.count(), {ggms, ticket.sequence + 1}) == G2D_BUSY);
            assert(gpu.poll(ticket) == G2D_PENDING && gpu.wait(ticket) == G2D_OK);
            std::vector<uint8_t> actual(reference.size(), 0x5a);
            G2DSurfaceView       out{desc, actual.data(), actual.size(), G2D_ACCESS_READ_WRITE};
            assert(gpu.download(target, {0, 0, desc.width, desc.height}, out) == G2D_OK);
            assert(actual == reference); // Every row-padding/untouched byte, not just the drawn rectangle.
        }
        gpu::IntelSurface foreign{};
        assert(gpu.release(&foreign) == G2D_INVALID);
        assert(gpu.release(source) == G2D_OK && gpu.release(target) == G2D_OK);
        assert(d.memory.size() == 2);
    }
    assert(d.draws == 512 && d.fences == 256);
    assert(gpu.stop() == G2D_OK && gpu.stop() == G2D_OK && !gpu.healthy());
    assert(d.table == d.original && d.memory.empty() && d.registers[kAck] == 0 && d.pci[1] == 0x00100002);
    assert(gpu.start(pci, &io) == G2D_OK && gpu.stop() == G2D_OK); // Clean stop permits reinitialization.
}

void admission()
{
    for (uint32_t variant = 0; variant < 12; ++variant)
    {
        Device          d;
        gpu::HaswellGpu gpu;
        auto            pci      = d.descriptor();
        auto            io       = d.io();
        G2DStatus       expected = G2D_INVALID;
        if (variant == 0)
        {
            pci.device = 0x1916;
            expected   = G2D_UNSUPPORTED;
        }
        if (variant == 1)
        {
            d.boot_ready = false;
            expected     = G2D_BUSY;
        }
        if (variant == 2) pci.bars[0].bytes = 2 * 1024 * 1024;
        if (variant == 3) d.pci[0] ^= 1;
        if (variant == 4) d.pci[0xd4 / 4] = 3;
        if (variant == 5)
        {
            d.pci[1] &= ~2U;
            expected  = G2D_UNSUPPORTED;
        }
        if (variant == 6)
        {
            d.pci[0x50 / 4] = 3 << 8;
            expected        = G2D_UNSUPPORTED;
        }
        if (variant == 7)
        {
            d.registers[kPower] = d.registers[kAck] = 1;
            expected                                = G2D_BUSY;
        }
        if (variant == 8)
        {
            d.registers[kControl] = 1;
            expected              = G2D_BUSY;
        }
        if (variant == 9)
        {
            d.table[kFirst + 16] |= 1;
            d.original            = d.table;
            expected              = G2D_BUSY;
        }
        if (variant == 10)
        {
            d.wake_refused = true;
            expected       = G2D_TIMED_OUT;
        }
        if (variant == 11) d.pci[0xd0 / 4] = 0xd000; // Capability cycle.
        assert(gpu.start(pci, &io) == expected);
        assert(d.memory.empty() && d.table == d.original && !(d.pci[1] & 4));
        assert(gpu.stop() == G2D_OK);
        if (variant <= 7 || variant == 11) assert(d.writes.empty());
    }
    for (uint32_t failure : {1U, 2U})
    {
        Device          d;
        gpu::HaswellGpu gpu;
        auto            io = d.io();
        d.fail_allocation  = failure;
        assert(gpu.start(d.descriptor(), &io) == G2D_NO_MEMORY);
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
    }
}

void display_admission()
{
    // Each rejected firmware layout must leave all device bytes/registers alone.
    for (unsigned failure = 0; failure < 30; ++failure)
    {
        Device         d;
        const unsigned pipe = failure >= 26 ? 1 + failure % 2 : 0;
        auto           aperture = d.firmware_display(83, 37, 384, G2D_RGBA8888, pipe);
        auto           pci      = d.descriptor();
        G2DSurfaceDesc desc{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        switch (failure)
        {
        case 0: pci.bars[2].memory = 0; break;
        case 1: aperture = pci.bars[2].address - 4096; break;
        case 2: aperture += pci.bars[2].bytes; break;
        case 3: aperture += 64; break;
        case 4: desc.stride_bytes = 83 * 4; break;
        case 5: desc.format = G2D_BGRA8888; break;
        case 6: desc.alpha_mode = G2D_ALPHA_OPAQUE; break;
        case 7: d.registers[0x70180] &= ~(1U << 31); break;
        case 8: d.registers[0x70180] |= 1U << 10; break;
        case 9: d.registers[0x70180] |= 1U << 15; break;
        case 10: d.registers[0x70180] |= 1U << 9; break;
        case 11: d.registers[0x701a4] = 1; break;
        case 12: d.registers[0x701ac] += 4096; break;
        case 13: d.registers[0x6001c] += 1; break;
        case 14: d.registers[0x43208] = 1U << 31; break;
        case 15: d.registers[0x43408] = 1U << 31; break;
        case 16: d.registers[0x64800] = 1U << 31; break;
        case 17: d.registers[0x64840] = 2U << 29; break;
        case 18: d.registers[0x203c] = 1; break;
        case 19: d.registers[0x70080] = 7; break;
        case 20: d.registers[0x70280] = 1U << 31; break;
        case 21:
            d.registers[0x45400] = 1U << 30;
            d.registers[0x71180] = 1U << 31;
            break;
        case 22:
            d.registers[0x45400] = 1U << 30;
            d.registers[0x72080] = 7;
            break;
        case 23:
            d.registers[0x45400] = 1U << 30;
            d.registers[0x71280] = 1U << 31;
            break;
        case 24: d.table[8 * 1024 * 1024 / 4096 + 1] &= ~1U; break;
        case 25: aperture = pci.bars[2].address + kFirst * 4096; break;
        case 26: d.registers[kDisplayPower] = 0; break; // Pipe B registers are inaccessible.
        case 27: d.registers[0x721ac] += 4096; break;
        case 28:
            d.registers[0x70180] = d.registers[0x71180];
            d.registers[0x701ac] = d.registers[0x711ac];
            break; // Even a second primary on the same aperture is ambiguous.
        case 29: d.registers[0x6201c] += 1; break;
        }
        d.original = d.table;
        gpu::HaswellGpu gpu;
        auto            io = d.io();
        assert(gpu.start(pci, &io) == G2D_OK);
        const auto writes = d.writes.size();
        assert(gpu.configure_display(desc, aperture) == G2D_UNSUPPORTED && d.writes.size() == writes);
        assert(gpu.stop() == G2D_OK && d.table == d.original && d.memory.empty());
    }
    for (unsigned change = 0; change < 6; ++change)
    {
        Device     d;
        const auto format   = change % 2 ? G2D_RGBA8888 : G2D_BGRA8888;
        const auto aperture = d.firmware_display(83, 37, 384, format);
        if (change & 1) d.registers[0x45400] = 1U << 30;
        gpu::HaswellGpu      gpu;
        auto                 io = d.io();
        const G2DSurfaceDesc desc{83, 37, 384, format, G2D_ALPHA_STRAIGHT};
        assert(gpu.start(d.descriptor(), &io) == G2D_OK);
        assert(gpu.configure_display(desc, aperture) == G2D_OK);
        assert(gpu.configure_display(desc, aperture) == G2D_BUSY);
        gpu::IntelSurface *source{};
        assert(gpu.create(desc, &source) == G2D_OK);
        std::vector<uint8_t> pixels(384 * 37, 0x51);
        for (uint32_t y = 0; y < 37; ++y)
            for (uint32_t x = 0; x < 83 * 4; ++x)
                pixels[y * 384 + x] = uint8_t(x + y * 37);
        G2DSurfaceView input{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
        assert(gpu.upload(source, input) == G2D_OK && gpu.present(source) == G2D_OK && d.visible_scanout() == pixels);
        const auto known_registers = d.registers;
        const uint32_t firmware_pte = d.table[8 * 1024 * 1024 / 4096 + 1];
        switch (change)
        {
        case 0: d.registers[0x701ac] += 4096; break;
        case 1: d.registers[0x70188] += 64; break;
        case 2: d.registers[0x64800] = 1U << 31; break;
        case 3: d.registers[0x71180] = 1U << 31; break;
        case 4: d.table[8 * 1024 * 1024 / 4096 + 1] += 4096; break;
        case 5: d.registers[0x45400] = 0; break; // Must reject BEFORE touching gated B/C registers.
        }
        const auto writes = d.writes.size();
        assert(gpu.present(source) == G2D_DEVICE_LOST && d.writes.size() == writes);
        d.registers = known_registers;
        d.table[8 * 1024 * 1024 / 4096 + 1] = firmware_pte;
        assert(gpu.stop() == G2D_OK && !gpu.firmware_output_preserved() && d.table == d.original && d.memory.empty());
    }
}

void display_flip_delay_and_recovery()
{
    {
        Device d;
        const auto aperture = d.firmware_display();
        gpu::HaswellGpu gpu;
        auto io = d.io();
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
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
        assert(d.visible_scanout() == pixels && gpu.firmware_output_preserved());
    }
    {
        Device d;
        const auto aperture = d.firmware_display();
        const auto original = d.visible_scanout();
        gpu::HaswellGpu gpu;
        auto io = d.io();
        const G2DSurfaceDesc desc{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.configure_display(desc, aperture) == G2D_OK);
        gpu::IntelSurface *surface{};
        assert(gpu.create(desc, &surface) == G2D_OK);
        std::vector<uint8_t> pixels(desc.stride_bytes * desc.height, 0x93);
        G2DSurfaceView input{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
        assert(gpu.upload(surface, input) == G2D_OK);
        d.refuse_flip = true;
        assert(gpu.present(surface) == G2D_TIMED_OUT && d.visible_scanout() == original);
        const auto pinned = d.memory.size();
        assert(pinned && gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
        assert(d.visible_scanout() == original && gpu.firmware_output_preserved());
    }
    {
        Device d;
        const auto aperture = d.firmware_display();
        gpu::HaswellGpu gpu;
        auto io = d.io();
        const G2DSurfaceDesc desc{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.configure_display(desc, aperture) == G2D_OK);
        gpu::IntelSurface *surface{};
        assert(gpu.create(desc, &surface) == G2D_OK);
        std::vector<uint8_t> pixels = d.firmware;
        for (uint32_t y = 0; y < desc.height; ++y)
            std::memset(pixels.data() + uint64_t(y) * desc.stride_bytes, 0x6b, desc.width * 4);
        G2DSurfaceView input{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
        assert(gpu.upload(surface, input) == G2D_OK && gpu.present(surface) == G2D_OK);
        d.refuse_flip = true;
        const auto pinned = d.memory.size();
        assert(gpu.stop() == G2D_TIMED_OUT && d.memory.size() == pinned);
        d.refuse_flip = false;
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
        assert(d.visible_scanout() == pixels && gpu.firmware_output_preserved());
    }
}

void display_power_lost_during_flip()
{
    Device d;
    const auto aperture = d.firmware_display(83, 37, 384, G2D_RGBA8888, 1);
    const auto original = d.visible_scanout();
    gpu::HaswellGpu gpu;
    auto io = d.io();
    const G2DSurfaceDesc desc{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.configure_display(desc, aperture) == G2D_OK);
    gpu::IntelSurface *source{};
    assert(gpu.create(desc, &source) == G2D_OK);
    d.flip_delay_polls = 3;
    d.lose_display_power = true;
    assert(gpu.present(source) == G2D_DEVICE_LOST && !(d.registers[kDisplayPower] & kDisplayWellOn));
    const auto pinned = d.memory.size();
    const auto mapped = d.table;
    assert(gpu.stop() == G2D_DEVICE_LOST && d.memory.size() == pinned && d.table == mapped);

    d.registers[kDisplayPower] = kDisplayWellOn;
    d.flip_delay_polls = 0;
    assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
    assert(d.visible_scanout() == original && gpu.firmware_output_preserved());
    std::puts("Haswell pipe B power loss: pinned scanouts until firmware restoration passed");
}

void managed_backend(bool render)
{
    Device              d(1, render);
    const auto          aperture = d.firmware_display();
    gpu::HaswellBackend backend;
    auto                io = d.io();
    assert(backend.initialize(d.descriptor(), &io) == G2D_OK);
    const uint32_t startup_blt_draws = render ? 10U : 8U;
    assert(d.draws == startup_blt_draws && d.barriers == startup_blt_draws && d.fences == (render ? 4U : 2U));
    assert(d.render_draws == (render ? 125U : 0U) && d.render_fences == (render ? 85U : 0U));
    assert(backend.install() == G2D_OK && registered_context == &backend);
    const G2DSurfaceDesc display{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    assert(backend.configure_display(display, aperture) == G2D_OK && backend.install_display() == G2D_OK);
    assert(backend.initialize(d.descriptor(), &io) == G2D_BUSY);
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
    if (render)
    {
        auto clipped  = rejected[1];
        clipped.mode  = G2D_BLEND_SOURCE_OVER;
        clipped.dst_x = desc.width;
        const G2DDriverFence ticket{7, 2};
        const auto submissions = d.render_submissions, fences = d.render_fences, draws = d.render_draws;
        const auto allocations = d.allocations;
        const auto synced      = graphics_perf_test_intel_sync_bytes();
        assert(registered_ops.submit_batch(&backend, &clipped, 1, ticket) == G2D_PENDING);
        assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_PENDING);
        assert(registered_ops.submit_batch(&backend, &clipped, 1, {7, 3}) == G2D_BUSY);
        d.drain_render();
        assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_OK);
        assert(d.render_submissions == submissions + 1 && d.render_fences == fences + 1);
        assert(d.render_draws == draws && d.allocations == allocations);
        assert(graphics_perf_test_intel_sync_bytes() == synced);
    }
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
        assert(g2d_submit_frame(commands.data(), commands.size(), nullptr, 0, &fence) == G2D_OK);
        assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
        G2DFenceInfo info{};
        assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == commands.size() && !info.cpu_commands);
        if (render)
        {
            assert(d.render_submissions == submissions + 1); // One accepted 128-operation RCS frame.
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
        // source pin. Every visible pixel and untouched scanout padding is checked.
        assert(g2d_submit_present(dst, nullptr, 0, &fence) == G2D_OK);
        assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
        assert(g2d_fence_info(fence, &info) == G2D_OK && !info.device_commands && !info.cpu_commands);
        g2d_fence_release(fence);
        assert(d.visible_scanout() == scanout);
        G2DDeviceStats stats{};
        assert(g2d_device_stats(&stats) == G2D_OK && stats.resident_surfaces == 2);
        if (!frame)
            upload_count = stats.uploads;
        else
            assert(stats.uploads == upload_count); // Unchanged inputs and GPU targets remain resident.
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
           backend.firmware_output_preserved() && d.visible_scanout() == visible);
    g2d_surface_release(src);
    g2d_surface_release(dst);
    g2d_surface_release(reference);
}

void region_transfers(bool render)
{
    Device              d(1, render);
    gpu::HaswellBackend backend;
    auto                io = d.io();
    assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
    assert(registered_ops.upload_region);
    uint64_t sequence = 200;
    for (uint32_t format : {uint32_t(G2D_RGBA8888), uint32_t(G2D_BGRA8888)})
    {
        const G2DSurfaceDesc desc{83, 37, 83 * 4 + 28, format, G2D_ALPHA_STRAIGHT};
        std::vector<uint8_t> input(desc.stride_bytes * desc.height, 0x37);
        G2DSurfaceView       host{desc, input.data(), input.size(), G2D_ACCESS_READ};
        void                *object{};
        assert(registered_ops.single.create_surface(&backend, &desc, &object) == G2D_OK);
        auto        *surface = static_cast<gpu::IntelSurface *>(object);
        auto        *pixels  = static_cast<uint8_t *>(surface->allocation->memory.data);
        const size_t bytes   = surface->allocation->memory.bytes;
        std::memset(pixels, 0xa9, bytes);
        assert(registered_ops.single.upload(&backend, object, &host) == G2D_OK);
        // Start from GPU-produced pixels, then patch a different CPU version.
        // Every byte outside each patch, including allocation/row padding,
        // must retain its native value rather than the stale CPU source.
        G2DDriverOperation fill{
            sizeof(G2DDriverOperation), G2D_OP_FILL, 0, object, nullptr, {1,  1,  81,  35 },
                 0, 0, {31, 71, 113, 197},
                 0
        };
        const G2DDriverFence ticket{91, ++sequence};
        assert(registered_ops.submit_batch(&backend, &fill, 1, ticket) == G2D_PENDING);
        d.drain();
        assert(registered_ops.single.poll_fence(&backend, ticket) == G2D_OK);
        const G2DRect patches[]{
            {0,  0,  1,  1 },
            {1,  1,  1,  2 },
            {15, 2,  3,  3 },
            {16, 3,  17, 4 },
            {82, 36, 1,  1 },
            {0,  4,  83, 1 },
            {0,  0,  83, 37}
        };
        for (const auto &rect : patches)
        {
            for (size_t i = 0; i < input.size(); ++i)
                input[i] = uint8_t(i * 37 + sequence);
            ++sequence;
            std::vector<uint8_t> expected(pixels, pixels + bytes);
            for (uint32_t y = 0; y < rect.height; ++y)
                std::memcpy(expected.data() + uint64_t(rect.y + y) * surface->linear.pitch + rect.x * 4,
                            input.data() + uint64_t(rect.y + y) * desc.stride_bytes + rect.x * 4, rect.width * 4);
            assert(registered_ops.upload_region(&backend, object, &host, &rect) == G2D_OK);
            assert(!std::memcmp(pixels, expected.data(), bytes));
            const G2DSurfaceDesc crop{rect.width, rect.height, rect.width * 4ULL + 12, format, G2D_ALPHA_STRAIGHT};
            std::vector<uint8_t> observed(crop.stride_bytes * crop.height, 0xd3);
            G2DSurfaceView       out{crop, observed.data(), observed.size(), G2D_ACCESS_WRITE};
            assert(registered_ops.single.download(&backend, object, &rect, &out) == G2D_OK);
            for (uint32_t y = 0; y < rect.height; ++y)
            {
                const auto *row = observed.data() + uint64_t(y) * crop.stride_bytes;
                assert(!std::memcmp(row, expected.data() + uint64_t(rect.y + y) * surface->linear.pitch + rect.x * 4,
                                    rect.width * 4));
                for (uint64_t x = rect.width * 4; x < crop.stride_bytes; ++x)
                    assert(row[x] == 0xd3);
            }
        }
        const std::vector<uint8_t> before(pixels, pixels + bytes);
        const auto                 writes = d.writes.size();
        for (const G2DRect rect : {
                 G2DRect{0,  0,  0,          1},
                 {0,  0,  1,          0},
                 {-1, 0,  1,          1},
                 {0,  -1, 1,          1},
                 {83, 0,  1,          1},
                 {0,  37, 1,          1},
                 {1,  0,  UINT32_MAX, 1}
        })
            assert(registered_ops.upload_region(&backend, object, &host, &rect) == G2D_INVALID);
        const G2DRect rect{0, 0, 1, 1};
        assert(registered_ops.upload_region(&backend, object, nullptr, &rect) == G2D_INVALID);
        assert(registered_ops.upload_region(&backend, object, &host, nullptr) == G2D_INVALID);
        assert(registered_ops.upload_region(&backend, nullptr, &host, &rect) == G2D_INVALID);
        host.access = G2D_ACCESS_WRITE;
        assert(registered_ops.upload_region(&backend, object, &host, &rect) == G2D_INVALID);
        host.access = G2D_ACCESS_READ;
        for (uint32_t variant = 0; variant < 4; ++variant)
        {
            auto invalid = host;
            if (variant == 0) --invalid.desc.width;
            if (variant == 1) invalid.bytes = 1;
            if (variant == 2) invalid.desc.format = format == G2D_RGBA8888 ? G2D_BGRA8888 : G2D_RGBA8888;
            if (variant == 3) invalid.desc.alpha_mode = G2D_ALPHA_OPAQUE;
            assert(registered_ops.upload_region(&backend, object, &invalid, &rect) == G2D_INVALID);
        }
        assert(d.writes.size() == writes && !std::memcmp(pixels, before.data(), bytes));
        registered_ops.single.release_surface(&backend, object);
        assert(registered_ops.upload_region(&backend, object, &host, &rect) == G2D_INVALID);
    }
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
}

void managed_region_upload(bool render)
{
    Device              d(1, render);
    gpu::HaswellBackend backend;
    auto                io = d.io();
    assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
    for (uint32_t format : {uint32_t(G2D_RGBA8888), uint32_t(G2D_BGRA8888)})
    {
        const G2DSurfaceDesc desc{65, 17, 65 * 4 + 12, format, G2D_ALPHA_STRAIGHT};
        G2DSurface          *src{}, *dst{};
        assert(g2d_surface_create(&desc, &src) == G2D_OK && g2d_surface_create(&desc, &dst) == G2D_OK);
        G2DSurfaceMap source{};
        assert(g2d_cpu_begin(src, G2D_ACCESS_WRITE, &source) == G2D_OK);
        std::memset(source.view.pixels, 0, source.view.bytes);
        const G2DRect full{0, 0, desc.width, desc.height};
        assert(g2d_fill_rect(&source.view, &full, {31, 71, 113, 197}) == G2D_OK);
        assert(g2d_cpu_end(&source, nullptr) == G2D_OK);
        assert(g2d_cpu_begin(dst, G2D_ACCESS_WRITE, &source) == G2D_OK);
        std::memset(source.view.pixels, 0, source.view.bytes);
        assert(g2d_cpu_end(&source, nullptr) == G2D_OK);
        G2DCommand command{
            sizeof(G2DCommand), G2D_OP_BLIT, G2D_COPY_RGBA, dst, src, {0, 0, desc.width, desc.height},
                 0, 0, {},
                 0
        };
        auto submit = [&]() {
            G2DFence *fence{};
            assert(g2d_submit_frame(&command, 1, nullptr, 0, &fence) == G2D_OK);
            assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
            G2DFenceInfo info{};
            assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == 1 && !info.cpu_commands);
            g2d_fence_release(fence);
        };
        submit();
        const auto allocations = d.allocations;
        for (const G2DRect rect : {
                 G2DRect{13, 7,  3, 2},
                 {64, 16, 1, 1},
                 {0,  0,  1, 1}
        })
        {
            G2DDeviceStats before{}, after{};
            assert(g2d_device_stats(&before) == G2D_OK);
            assert(g2d_cpu_begin(src, G2D_ACCESS_READ_WRITE, &source) == G2D_OK);
            assert(g2d_fill_rect(&source.view, &rect, {91, 17, 231, 123}) == G2D_OK);
            assert(g2d_cpu_end(&source, &rect) == G2D_OK);
            submit();
            assert(g2d_device_stats(&after) == G2D_OK && after.uploads == before.uploads + 1);
            assert(after.upload_bytes - before.upload_bytes == uint64_t(rect.width) * rect.height * 4);
            assert(d.allocations == allocations);
            G2DSurfaceMap observed{};
            assert(g2d_cpu_begin(src, G2D_ACCESS_READ, &source) == G2D_OK);
            assert(g2d_cpu_begin(dst, G2D_ACCESS_READ, &observed) == G2D_OK);
            assert(!std::memcmp(source.view.pixels, observed.view.pixels, source.view.bytes));
            assert(g2d_cpu_end(&source, nullptr) == G2D_OK && g2d_cpu_end(&observed, nullptr) == G2D_OK);
            submit();
            G2DDeviceStats unchanged{};
            assert(g2d_device_stats(&unchanged) == G2D_OK && unchanged.uploads == after.uploads);
        }
        // An evicted damage journal must still use a complete upload. A region
        // callback must not turn unknown history into uninitialized GPU pixels.
        G2DDeviceStats before{}, after{};
        assert(g2d_device_stats(&before) == G2D_OK);
        const G2DRect patch{3, 4, 2, 3};
        for (uint32_t version = 0; version < 32; ++version)
        {
            assert(g2d_cpu_begin(src, G2D_ACCESS_READ_WRITE, &source) == G2D_OK);
            assert(g2d_fill_rect(&source.view, &patch, {uint8_t(version), 51, 139, 213}) == G2D_OK);
            assert(g2d_cpu_end(&source, &patch) == G2D_OK);
        }
        submit();
        assert(g2d_device_stats(&after) == G2D_OK && after.uploads == before.uploads + 1);
        assert(after.upload_bytes - before.upload_bytes == uint64_t(desc.width) * desc.height * 4);
        assert(d.allocations == allocations);
        assert(g2d_trim_device_cache() == G2D_OK);
        before = after;
        submit();
        assert(g2d_device_stats(&after) == G2D_OK && after.uploads == before.uploads + 2);
        assert(after.upload_bytes - before.upload_bytes == uint64_t(desc.width) * desc.height * 8);
        G2DSurfaceMap observed{};
        assert(g2d_cpu_begin(src, G2D_ACCESS_READ, &source) == G2D_OK);
        assert(g2d_cpu_begin(dst, G2D_ACCESS_READ, &observed) == G2D_OK);
        assert(!std::memcmp(source.view.pixels, observed.view.pixels, source.view.bytes));
        assert(g2d_cpu_end(&source, nullptr) == G2D_OK && g2d_cpu_end(&observed, nullptr) == G2D_OK);
        g2d_surface_release(src);
        g2d_surface_release(dst);
    }
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
}

void managed_display_damage(bool render, uint32_t format)
{
    Device               d(1, render);
    const auto           aperture = d.firmware_display(83, 37, 384, format);
    auto                 io       = d.io();
    gpu::HaswellBackend  backend;
    const G2DSurfaceDesc display{83, 37, 384, format, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc desc{83, 37, 352, format, G2D_ALPHA_STRAIGHT};
    const G2DRect        full{0, 0, desc.width, desc.height};
    assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
    assert(backend.configure_display(display, aperture) == G2D_OK && backend.install_display() == G2D_OK);
    G2DSurface *source{}, *other{};
    assert(g2d_surface_create(&desc, &source) == G2D_OK && g2d_surface_create(&desc, &other) == G2D_OK);
    auto expected = d.firmware, alternate = d.firmware;
    auto change = [&](G2DSurface *surface, std::vector<uint8_t> &image, const G2DRect &area, uint8_t color) {
        G2DSurfaceMap map{};
        assert(g2d_cpu_begin(surface, G2D_ACCESS_READ_WRITE, &map) == G2D_OK);
        for (uint32_t y = uint32_t(area.y); y < uint32_t(area.y) + area.height; ++y)
            for (uint32_t x = uint32_t(area.x); x < uint32_t(area.x) + area.width; ++x)
                for (uint32_t channel = 0; channel < 4; ++channel)
                    static_cast<uint8_t *>(map.view.pixels)[y * desc.stride_bytes + x * 4 + channel] =
                        image[y * display.stride_bytes + x * 4 + channel] = uint8_t(color + channel * 29);
        assert(g2d_cpu_end(&map, &area) == G2D_OK);
    };
    uint32_t presents{};
    auto     present = [&](G2DSurface *surface, const std::vector<uint8_t> &image, const G2DRect &area, size_t count) {
        const auto copies = d.copy_rects.size();
        if (++presents & 1)
        {
            G2DFence *fence{};
            assert(g2d_submit_present(surface, nullptr, 0, &fence) == G2D_OK);
            assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
            G2DFenceInfo info{};
            assert(g2d_fence_info(fence, &info) == G2D_OK && !info.device_commands && !info.cpu_commands);
            g2d_fence_release(fence);
        }
        else
            assert(g2d_present_surface(surface) == G2D_OK);
        assert(d.copy_rects.size() == copies + count);
        const auto copied = d.copy_rects.back();
        if (copied.x != area.x || copied.y != area.y || copied.width != area.width || copied.height != area.height)
            std::fprintf(stderr, "Haswell present %u: copied %d,%d %ux%u, expected %d,%d %ux%u\n", presents, copied.x,
                             copied.y, copied.width, copied.height, area.x, area.y, area.width, area.height);
        assert(copied.x == area.x && copied.y == area.y && copied.width == area.width && copied.height == area.height);
        assert(d.visible_scanout() == image); // Visible pixels and firmware pitch padding in either slot.
    };
    change(source, expected, full, 31);
    present(source, expected, full, 2);
    change(source, expected, {2, 4, 3, 2}, 37);
    present(source, expected, full, 2); // Both private scanouts must be initialized before bounded copies.
    const auto allocations = d.allocations;
    G2DRect    previous{};
    for (uint32_t frame = 0; frame < 24; ++frame)
    {
        const G2DRect area{int32_t(2 + frame % 3), int32_t(4 + frame % 4), 3, 2};
        const auto    color = uint8_t(49 + frame * 7);
        if (frame & 1)
            change(source, expected, area, color);
        else
        {
            G2DCommand fill{};
            fill.struct_size = sizeof(fill);
            fill.type        = G2D_OP_FILL;
            fill.dst         = source;
            fill.rect        = area;
            fill.color       = {color, uint8_t(color + 29), uint8_t(color + 58), uint8_t(color + 87)};
            G2DFence *fence{};
            assert(g2d_submit_frame(&fill, 1, nullptr, 0, &fence) == G2D_OK);
            assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
            G2DFenceInfo info{};
            assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == 1 && !info.cpu_commands);
            g2d_fence_release(fence);
            const uint8_t channels[]{fill.color.r, fill.color.g, fill.color.b, fill.color.a};
            for (uint32_t y = uint32_t(area.y); y < uint32_t(area.y) + area.height; ++y)
                for (uint32_t x = uint32_t(area.x); x < uint32_t(area.x) + area.width; ++x)
                    for (uint32_t channel = 0; channel < 4; ++channel)
                        expected[y * display.stride_bytes + x * 4 + channel] =
                            channels[format == G2D_BGRA8888 && channel % 2 == 0 ? 2 - channel : channel];
        }
        // Both axis offsets change on every turn. The back slot needs the
        // previous update too, including only the two rectangles' pixels.
        present(source, expected, area, frame ? 2 : 1);
        if (frame)
        {
            const auto copied = d.copy_rects[d.copy_rects.size() - 2];
            assert(copied.x == previous.x && copied.y == previous.y && copied.width == previous.width &&
                   copied.height == previous.height);
        }
        assert(d.allocations == allocations);
        previous = area;
    }
    change(other, alternate, full, 181);
    present(other, alternate, full, 1); // A source switch invalidates both slots' old content.
    present(source, expected, full, 1);
    present(source, expected, full, 1);
    const G2DRect corner{82, 36, 1, 1};
    for (uint32_t version = 0; version < 96; ++version)
        change(source, expected, corner, uint8_t(version));
    present(source, expected, full, 1); // Expired source damage history cannot leave stale display pixels.
    const auto visible = d.visible_scanout();
    assert(g2d_trim_device_cache() == G2D_OK && d.visible_scanout() == visible);
    present(source, expected, full, 1); // Recreated resident object also replaces the entire displayed source.
    g2d_surface_release(other);
    g2d_surface_release(source);
    assert(d.visible_scanout() == visible); // The display owns a copy, not a reference to the producer.
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.firmware == visible);
    assert(d.memory.empty() && d.table == d.original && backend.firmware_output_preserved());
    std::printf("Haswell display damage: format=%u render=%u full=%u patch=%u bytes; 24 CPU/GPU updates passed\n",
                format, unsigned(render), desc.width * desc.height * 4, 3U * 2 * 4);
}

void resident_device_frames(uint32_t format, uint32_t pipe)
{
    Device               d(1, true);
    const auto           aperture = d.firmware_display(83, 37, 384, format, pipe);
    auto                 io       = d.io();
    gpu::HaswellBackend  backend;
    const G2DSurfaceDesc display{83, 37, 384, format, G2D_ALPHA_STRAIGHT};
    assert(backend.initialize(d.descriptor(), &io) == G2D_OK && backend.install() == G2D_OK);
    assert(backend.configure_display(display, aperture) == G2D_OK && backend.install_display() == G2D_OK);
    intel_resident_device_frames(d, display, "haswell");
    intel_resident_presentation_loss(d, backend, io, aperture, display, "haswell");
    const auto visible = d.visible_scanout();
    assert(g2d_unregister_driver(&backend) == G2D_OK && d.firmware == visible);
    assert(d.memory.empty() && d.table == d.original && backend.firmware_output_preserved());
    std::printf("Haswell firmware pipe %c, format %u: resident composition, scanout and restoration passed\n",
                'A' + int(pipe), format);
}

void display_damage_recovery()
{
    for (uint32_t failure = 0; failure < 3; ++failure)
    {
        // A timed-out BLT is permanently quarantined by the existing owner.
        // The child exits as an independent device power-off, preserving leak
        // checking for all healthy and retryable display-recovery paths.
        const pid_t child = failure == 2 ? fork() : 0;
        assert(child >= 0);
        if (child)
        {
            int status{};
            assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
            continue;
        }
        Device               d;
        const auto           aperture = d.firmware_display();
        auto                 io       = d.io();
        gpu::HaswellGpu      gpu;
        const G2DSurfaceDesc desc{83, 37, 384, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        const G2DRect        area{79, 34, 3, 2};
        gpu::IntelSurface   *source{};
        assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.create(desc, &source) == G2D_OK);
        assert(gpu.present(source, &area) == G2D_UNSUPPORTED && gpu.healthy());
        assert(gpu.configure_display(desc, aperture) == G2D_OK);
        auto           pixels = d.firmware;
        G2DSurfaceView input{desc, pixels.data(), pixels.size(), G2D_ACCESS_READ};
        assert(gpu.upload(source, input) == G2D_OK);
        assert(gpu.present(source, &area) == G2D_OK && gpu.present(source, &area) == G2D_OK);
        const auto visible = d.visible_scanout();
        for (uint32_t y = uint32_t(area.y); y < uint32_t(area.y) + area.height; ++y)
            std::memset(pixels.data() + y * desc.stride_bytes + area.x * 4, 0xa7, area.width * 4);
        assert(gpu.upload_region(source, input, area) == G2D_OK);
        d.refuse_flip = failure == 1;
        d.consume     = failure != 2;
        if (failure)
        {
            const auto pinned = d.memory.size();
            assert(gpu.present(source, &area) == G2D_TIMED_OUT && d.visible_scanout() == visible);
            if (failure == 2)
            {
                const auto mappings = d.table;
                assert(!gpu.healthy() && gpu.stop() == G2D_DEVICE_LOST && d.memory.size() == pinned);
                assert(d.table == mappings && !d.releases);
                d.consume = true;
                Device::sleep(&d, 100000); // Even a late fence cannot make unsafe mappings reclaimable.
                assert(gpu.stop() == G2D_DEVICE_LOST && d.memory.size() == pinned && d.table == mappings);
                assert(d.visible_scanout() == visible);
                _Exit(0);
            }
            assert(!gpu.healthy() && gpu.stop() == G2D_TIMED_OUT && d.memory.size() == pinned);
            d.refuse_flip = false;
            d.consume     = true;
            assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
            assert(!gpu.firmware_output_preserved()); // Existing lost-device recovery cannot save a front frame.
            continue;
        }
        assert(gpu.present(source, &area) == G2D_OK && d.visible_scanout() == pixels);
        const auto copied = d.copy_rects.back();
        assert(copied.x == area.x && copied.y == area.y && copied.width == area.width && copied.height == area.height);
        for (const G2DRect invalid : {
                 G2DRect{},
                 {-1, 0, 3, 4},
                 {0, -1, 3, 4},
                 {80, 0, 4, 1},
                 {0, 37, 1, 1},
                 {0, 0, ~uint32_t(0), 1},
                 {0x7fffffff, 0, 1, 1}
        })
        {
            assert(gpu.present(source, &invalid) == G2D_OK && d.visible_scanout() == pixels);
            const auto full = d.copy_rects.back();
            assert(!full.x && !full.y && full.width == desc.width && full.height == desc.height);
        }
        assert(gpu.release(source) == G2D_OK && gpu.stop() == G2D_OK && d.firmware == pixels);
        assert(d.memory.empty() && d.table == d.original && gpu.firmware_output_preserved());
    }
}

void render_topology()
{
    const uint16_t skus[3][7]{
        {0x0402, 0x0406, 0x0a02, 0x0a06, 0x0a0e, 0x0d02, 0x0d06},
        {0x0412, 0x0416, 0x0a12, 0x0a16, 0x0a1e, 0x0d12, 0x0d16},
        {0x0422, 0x0426, 0x0a22, 0x0a26, 0x0a2e, 0x0d22, 0x0d26}
    };
    for (uint32_t gt = 0; gt < 3; ++gt)
    {
        Device              d(1, true);
        gpu::HaswellBackend backend;
        auto                pci      = d.descriptor();
        auto                io       = d.io();
        const uint32_t      expected = gt == 0 ? 70 : gt == 1 ? 140 : 280;
        for (uint16_t id : skus[gt])
        {
            pci.device = id;
            assert(gpu::HaswellGpu::supports(pci) && gpu::HaswellGpu::maximum_render_threads(pci) == expected);
        }
        pci.device = skus[gt][1];
        d.pci[0]   = (uint32_t(pci.device) << 16) | pci.vendor;
        // Consume the real production startup streams for each GT profile,
        // including exact pixels in all modes and both channel orders.
        assert(backend.initialize(pci, &io) == G2D_OK && d.render_draws == 125 && d.render_fences == 85);
        assert(backend.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
        pci.device = 0x1916;
        assert(!gpu::HaswellGpu::supports(pci) && !gpu::HaswellGpu::maximum_render_threads(pci));
        pci.device = skus[gt][1];
        pci.vendor = 0x1234;
        assert(!gpu::HaswellGpu::maximum_render_threads(pci));
        pci.vendor     = 0x8086;
        pci.class_code = 0x010000;
        assert(!gpu::HaswellGpu::maximum_render_threads(pci));
    }
}

void render_ownership()
{
    {
        Device          d(1, true);
        gpu::HaswellGpu gpu;
        auto            io = d.io();
        assert(gpu.start(d.descriptor(), &io) == G2D_OK && gpu.enable_render() == G2D_OK);
        const auto allocations = d.allocations;
        const G2DDriverFence ticket{90, 1};
        assert(gpu.submit_render(nullptr, 0, ticket, 0) == G2D_PENDING);
        assert(gpu.poll(ticket) == G2D_PENDING && gpu.submit(nullptr, 0, {90, 2}) == G2D_BUSY);
        assert(gpu.wait(ticket) == G2D_OK && d.render_fences == 1 && !d.render_draws);
        assert(d.allocations == allocations);
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
    }
    for (uint32_t mode = 0; mode < 3; ++mode)
    {
        Device          d(1, true);
        gpu::HaswellGpu gpu;
        auto            io = d.io();
        if (!mode)
            d.registers[kRenderControl] = 1;
        else
            d.registers[0x229c] = mode == 1 ? 1U << 9 : 1U << 15;
        assert(gpu.start(d.descriptor(), &io) == G2D_OK);
        const auto writes = d.writes.size();
        assert(gpu.enable_render() == G2D_UNSUPPORTED && d.writes.size() == writes && d.memory.size() == 2);
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
    }
    for (uint32_t failure = 3; failure <= 5; ++failure)
    {
        Device          d(1, true);
        gpu::HaswellGpu gpu;
        auto            io = d.io();
        assert(gpu.start(d.descriptor(), &io) == G2D_OK);
        d.fail_allocation = failure;
        gpu::IntelComputeStorage heap{};
        if (failure < 5)
            assert(gpu.enable_render() == G2D_NO_MEMORY);
        else
        {
            assert(gpu.enable_render() == G2D_OK);
            assert(gpu.prepare_compute(2, &heap) == G2D_NO_MEMORY && !heap.data);
        }
        d.fail_allocation = 0;
        constexpr uint32_t heap_pages = 64, page_size = 4096;
        assert(gpu.enable_render() == G2D_OK && gpu.prepare_compute(heap_pages, &heap) == G2D_OK);
        assert(heap.data && heap.bytes == heap_pages * page_size && d.memory.size() == 5);
        gpu::IntelSurface   *target{};
        const G2DSurfaceDesc desc{16, 16, 64, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
        assert(gpu.create(desc, &target) == G2D_OK);
        const gpu::IntelPixelDispatch fill{
            G2D_OP_FILL, 0, target->linear, {},
               {0, 0, 16, 16},
               0, 0, 0, {207, 51, 99, 128}
        };
        uint32_t words[96]{}, count{};
        assert(gpu::intel_haswell_compute(heap, fill, words, 96, &count, gpu.render_threads()) == G2D_OK);
        const auto           allocations  = d.allocations;
        const uint64_t       heap_address = heap.address;
        std::vector<uint8_t> immutable(heap.bytes);
        std::memcpy(immutable.data(), heap.data, immutable.size());
        const auto *heap_data = heap.data;
        const auto synced = graphics_perf_test_intel_sync_bytes(), writes = d.writes.size();
        const G2DDriverFence ticket{91, 1};
        assert(gpu.submit_render(words, count, ticket, 0) == G2D_INVALID);
        assert(gpu.submit_render(words, count, ticket, heap_pages + 1) == G2D_INVALID);
        assert(gpu.submit_render(nullptr, 0, ticket, 1) == G2D_INVALID);
        assert(d.writes.size() == writes && graphics_perf_test_intel_sync_bytes() == synced);
        assert(gpu.submit_render(words, count, ticket, 1) == G2D_PENDING);
        assert(graphics_perf_test_intel_sync_bytes() - synced == page_size);
        assert(gpu.prepare_compute(2, &heap) == G2D_BUSY && !heap.data);
        assert(!std::memcmp(immutable.data(), heap_data, immutable.size()) && d.allocations == allocations);
        assert(gpu.submit(nullptr, 0, {91, 2}) == G2D_BUSY);
        assert(gpu.wait(ticket) == G2D_OK);
        assert(gpu.prepare_compute(1, &heap) == G2D_OK && heap.address == heap_address && d.allocations == allocations);
        std::array<uint32_t, 256> pixels{};
        G2DSurfaceView            output{desc, pixels.data(), sizeof(pixels), G2D_ACCESS_READ_WRITE};
        assert(gpu.download(target, {0, 0, 16, 16}, output) == G2D_OK);
        for (const uint32_t pixel : pixels)
            assert(pixel == 0x80cf3363U);
        assert(gpu.stop() == G2D_OK && d.memory.empty() && d.table == d.original);
    }
    std::puts("Haswell resident compute: 4096 of 262144 bytes synchronized; invalid page counts rejected");
    {
        Device              d(1, true);
        gpu::HaswellBackend backend;
        auto                io       = d.io();
        const auto          aperture = d.firmware_display(83, 37, 384, G2D_BGRA8888, 1);
        const G2DSurfaceDesc display{83, 37, 384, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
        d.corrupt_render_pixels = true;
        assert(backend.initialize(d.descriptor(), &io) == G2D_OK);
        assert(d.render_submissions == 1 && d.fences == 4 && d.memory.size() == 4);
        assert(!(d.registers[kRenderControl] & 1) && (d.registers[kControl] & 1) && (d.registers[kAck] & 1));
        bool blt_started = false;
        for (const auto &write : d.writes)
            if (write[0] == kControl)
            {
                assert(!blt_started); // No subsequent BCS control write during RCS fallback.
                blt_started = (write[1] & 1) != 0;
            }
        assert(blt_started);
        assert(backend.install() == G2D_OK && g2d_driver_capabilities() == (G2D_CAP_FILL | G2D_CAP_BLIT));
        assert(backend.configure_display(display, aperture) == G2D_OK && backend.install_display() == G2D_OK);
        G2DSurface *frame{};
        assert(g2d_surface_create(&display, &frame) == G2D_OK);
        const G2DCommand fill{sizeof(G2DCommand), G2D_OP_FILL, 0, frame, nullptr,
                              {0, 0, display.width, display.height}, 0, 0, {207, 51, 99, 128}, 0};
        G2DFence *fence{};
        assert(g2d_submit_frame(&fill, 1, nullptr, 0, &fence) == G2D_OK);
        assert(g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS * 2) == G2D_OK);
        G2DFenceInfo info{};
        assert(g2d_fence_info(fence, &info) == G2D_OK && info.device_commands == 1 && !info.cpu_commands);
        g2d_fence_release(fence);
        assert(g2d_present_surface(frame) == G2D_OK);
        const auto visible = d.visible_scanout();
        uint32_t pixel{};
        std::memcpy(&pixel, visible.data(), sizeof(pixel));
        assert(pixel == 0x80cf3363U && d.render_submissions == 1);
        g2d_surface_release(frame);
        assert(g2d_unregister_driver(&backend) == G2D_OK && d.firmware == visible);
        assert(d.memory.empty() && d.table == d.original && !(d.registers[kAck] & 1));
        std::puts("Haswell RCS pixel rejection: retained BLT admission, GPU fill and firmware pipe B scanout passed");
    }

    Device              peek(1, true);
    gpu::HaswellBackend peek_backend;
    auto                peek_io    = peek.io();
    peek.corrupt_peek_pixels       = true;
    assert(peek_backend.initialize(peek.descriptor(), &peek_io) == G2D_OK);
    assert(peek_backend.install() == G2D_OK);
    assert(g2d_driver_capabilities() == (G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE));
    assert(g2d_unregister_driver(&peek_backend) == G2D_OK && peek.memory.empty() && peek.table == peek.original);
}

void rejected_resident_handoff()
{
    for (Engine writer : {Engine::Blt, Engine::Render})
    {
        Device              d(1, true);
        auto                io = d.io();
        gpu::HaswellBackend backend;
        d.stale_writer = writer;
        assert(backend.initialize(d.descriptor(), &io) == G2D_OK);
        // Each engine's own startup test still passed. The probe observed a
        // stale pixel in the combined test, then ran BLT admission again.
        assert(d.stale_reads == 1 && d.fences == 6 && d.draws == 18);
        assert(!(d.registers[kRenderControl] & 1) && (d.registers[kControl] & 1));
        assert(backend.install() == G2D_OK && g2d_driver_capabilities() == (G2D_CAP_FILL | G2D_CAP_BLIT));
        assert(g2d_unregister_driver(&backend) == G2D_OK && d.memory.empty() && d.table == d.original);
    }
    const pid_t child = fork();
    assert(child >= 0);
    if (!child)
    {
        Device              d(1, true);
        auto                io = d.io();
        gpu::HaswellBackend backend;
        d.stall_render_to_blt = true;
        assert(backend.initialize(d.descriptor(), &io) == G2D_TIMED_OUT);
        assert(backend.install() == G2D_DEVICE_LOST && d.fences == 3);
        // The final BLT copy is still accepted and may own both surfaces.
        assert((d.registers[kHead] & 0x1ffffc) != d.registers[kTail]);
        assert((d.registers[kControl] & 1) && (d.registers[kAck] & 1) && (d.pci[1] & 4));
        assert(d.memory.size() >= 4 && d.table != d.original);
        _Exit(0);
    }
    int status{};
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    std::puts("Haswell resident BLT/RCS handoff: both stale-read directions and unretired-copy quarantine passed");
}

void render_quarantine()
{
    for (uint32_t failure = 0; failure < 3; ++failure)
    {
        const pid_t child = fork();
        assert(child >= 0);
        if (!child)
        {
            Device          d(1, true);
            gpu::HaswellGpu gpu;
            auto            io = d.io();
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
            uint32_t words[96]{}, count{};
            assert(gpu::intel_haswell_compute(heap, fill, words, 96, &count, gpu.render_threads()) == G2D_OK);
            d.consume             = false;
            d.corrupt_render_tail = failure == 1;
            assert(gpu.submit_render(words, count, {92, 1}, 1) == G2D_PENDING);
            const auto table = d.table;
            if (!failure) d.clock += G2D_DEVICE_TIMEOUT_NS;
            if (failure == 2) d.registers[0x229c] |= 1U << 9;
            assert(gpu.poll({92, 1}) == (!failure ? G2D_TIMED_OUT : G2D_DEVICE_LOST));
            assert(gpu.release(target) == G2D_DEVICE_LOST);
            assert(gpu.stop() == G2D_DEVICE_LOST && d.memory.size() == 6 && !d.releases && d.table == table);
            assert(d.registers[kAck] == 1 && (d.pci[1] & 4));
            _Exit(0);
        }
        int status{};
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    const pid_t child = fork();
    assert(child >= 0);
    if (!child)
    {
        Device              d(1, true);
        gpu::HaswellBackend backend;
        auto                io = d.io();
        d.corrupt_render_pixels = d.refuse_render_disable = true;
        assert(backend.initialize(d.descriptor(), &io) == G2D_DEVICE_LOST);
        assert(backend.install() == G2D_DEVICE_LOST && d.render_submissions == 1 && d.fences == 2);
        assert(d.memory.size() == 9 && d.releases == 4);
        assert((d.registers[kRenderControl] & 1) && (d.registers[kControl] & 1) && (d.registers[kAck] & 1));
        _Exit(0);
    }
    int status{};
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

void quarantine()
{
    // An actual boot owner intentionally retains quarantined allocations until
    // device reset/power-off. Isolate this case in a child whose _Exit is that
    // independent terminal shutdown; do not disable leak checking on healthy paths.
    const pid_t child = fork();
    assert(child >= 0);
    if (!child)
    {
        Device          d;
        gpu::HaswellGpu gpu;
        auto            io = d.io();
        assert(gpu.start(d.descriptor(), &io) == G2D_OK);
        d.consume = false;
        assert(gpu.submit(nullptr, 0, {3, 1}) == G2D_PENDING);
        const auto table  = d.table;
        d.clock          += G2D_DEVICE_TIMEOUT_NS;
        assert(gpu.poll({3, 1}) == G2D_TIMED_OUT);
        assert(gpu.stop() == G2D_DEVICE_LOST && d.memory.size() == 2 && !d.releases && d.table == table);
        assert(d.registers[kAck] == 1 && (d.pci[1] & 4));
        _Exit(0);
    }
    int status{};
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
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
    assert((offset == 0 && bytes == 2 * 1024 * 1024) ||
           (offset == 2 * 1024 * 1024 && bytes == active->table.size() * 4));
    ++active->mappings;
    *mapped = active->table.data(); // Registers use the explicitly supplied independent transport.
    return G2D_OK;
}

extern "C" G2DStatus gpu_dma_allocate(uint64_t bytes, GpuDmaBuffer *buffer)
{
    auto &d = *active;
    *buffer = {};
    if (++d.allocations == d.fail_allocation) return G2D_NO_MEMORY;
    assert((d.pci[1] & 4) && (d.registers[kAck] & 1));
    bytes      = (bytes + 4095) & ~4095ULL;
    void *data = std::aligned_alloc(4096, bytes);
    assert(data);
    std::memset(data, 0, bytes);
    *buffer = {d.physical, bytes, data};
    assert(d.memory.emplace(d.physical, *buffer).second);
    d.physical += bytes + 0x9000;
    return G2D_OK;
}

extern "C" void gpu_dma_release(GpuDmaBuffer *buffer)
{
    if (!buffer->data) return;
    assert(active->memory.erase(buffer->physical) == 1);
    ++active->releases;
    active->last_write = {}; // A retired GGTT address can be reused by another object.
    std::free(buffer->data);
    *buffer = {};
}

extern "C" uint32_t gpu_boot_display_ready()
{
    return active->boot_ready;
}
extern "C" uint64_t gpu_now_ns()
{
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
    std::vfprintf(stderr, format, args);
    va_end(args);
}
bool g2d_platform_can_run()
{
    return !locked;
}
bool g2d_platform_is_worker()
{
    return true;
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

int main()
{
    admission();
    lifecycle(1);
    lifecycle(2);
    display_admission();
    display_flip_delay_and_recovery();
    display_power_lost_during_flip();
    managed_backend(false);
    managed_backend(true);
    region_transfers(false);
    region_transfers(true);
    managed_region_upload(false);
    managed_region_upload(true);
    for (const auto format : {G2D_RGBA8888, G2D_BGRA8888})
    {
        managed_display_damage(false, format);
        managed_display_damage(true, format);
        for (uint32_t pipe : {0U, 1U, 2U}) resident_device_frames(format, pipe);
    }
    display_damage_recovery();
    render_ownership();
    render_topology();
    rejected_resident_handoff();
    render_quarantine();
    quarantine();
    std::puts("Haswell: BLT/RCS ownership, exact startup modes, 16x128 native mixed batches, desktop composition, "
              "resident heaps/snapshots, partial transfers, damage history fallback, display and dual-engine "
              "quarantine passed");
}
