// Interpret instructions independently decoded by Intel IGA from the shipped
// native kernel bytes. This checks integer math/messages against the real CPU
// backend. It does not model EU timing, cache coherence, or hardware execution.
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <graphics/accel2d.h>
#include <vector>

namespace {
enum Opcode
{
    Mov,
    Add,
    Mul,
    Shr,
    Shl,
    And,
    Or,
    Cmp,
    Quot,
    Read,
    Write,
    End
};
enum Condition
{
    Eq,
    Ne,
    Lt,
    Gt
};
struct Operand
{
    uint32_t value;
    uint8_t  reg, sub, vertical, width, horizontal, immediate, packed, negate, bytes;
};
struct Instruction
{
    Opcode  op;
    uint8_t lanes, dest, dest_sub, dest_horizontal, predicated, flag, condition;
    Operand first, second;
    uint8_t dest_bytes;
};
struct Program
{
    const char        *name;
    uint32_t           mode;
    const Instruction *instructions;
    uint32_t           count;
};
#include "intel_pixel_decoded.inc"

uint32_t lane_value(const Operand &operand, const uint32_t *regs, uint32_t lane)
{
    uint32_t value;
    if (operand.immediate)
    {
        value = operand.packed ? (operand.value >> (lane * 4)) & 15 : operand.value;
        if (operand.packed && value & 8) value |= 0xfffffff0U; // Native immediate type V is signed nibble.
    }
    else
    {
        const uint32_t element = operand.sub + (lane / operand.width) * operand.vertical +
                                 (lane % operand.width) * operand.horizontal;
        const uint32_t offset = operand.reg * 32 + element * operand.bytes;
        assert((operand.bytes == 2 || operand.bytes == 4) && offset + operand.bytes <= 128 * 32);
        value = 0;
        std::memcpy(&value, reinterpret_cast<const uint8_t *>(regs) + offset, operand.bytes);
    }
    return operand.negate ? 0U - value : value;
}

void execute(const Program &program, const std::array<uint32_t, 8> &parameters, uint32_t group_x, uint32_t group_y,
             std::vector<uint8_t> &source, std::vector<uint8_t> &destination, std::vector<uint8_t> &output)
{
    uint32_t regs[128 * 8]{};
    bool     flags[2][8]{};
    regs[1] = group_x;
    regs[6] = group_y;
    std::memcpy(regs + 8, parameters.data(), 32);
    bool ended = false;
    for (uint32_t pc = 0; pc < program.count; ++pc)
    {
        const auto &instruction = program.instructions[pc];
        assert(!ended && (instruction.lanes == 1 || instruction.lanes == 8));
        if (instruction.op == End)
        {
            assert(pc + 1 == program.count);
            ended = true;
            continue;
        }
        if (instruction.op == Read || instruction.op == Write)
        {
            assert(program.mode != 7 || instruction.op == Write); // Fill must not load source/old destination.
            auto &storage = instruction.op == Write ? output : instruction.second.value ? destination : source;
            assert(instruction.lanes == 8);
            for (uint32_t lane = 0; lane < 8; ++lane)
            {
                if (instruction.predicated && !flags[instruction.flag][lane]) continue;
                const uint32_t address = regs[instruction.first.reg * 8 + lane];
                assert(!(address & 3) && address <= storage.size() && 4 <= storage.size() - address);
                if (instruction.op == Read)
                    std::memcpy(regs + instruction.dest * 8 + lane, storage.data() + address, 4);
                else
                    std::memcpy(storage.data() + address, regs + (instruction.first.reg + 1) * 8 + lane, 4);
            }
            continue;
        }
        std::array<uint32_t, 8> a{}, b{}, result{};
        for (uint32_t lane = 0; lane < instruction.lanes; ++lane)
        {
            a[lane] = lane_value(instruction.first, regs, lane);
            b[lane] = lane_value(instruction.second, regs, lane);
            switch (instruction.op)
            {
            case Mov: result[lane] = a[lane]; break;
            case Add: result[lane] = a[lane] + b[lane]; break;
            case Mul: result[lane] = a[lane] * b[lane]; break;
            case Shr: result[lane] = a[lane] >> (b[lane] & 31); break;
            case Shl: result[lane] = a[lane] << (b[lane] & 31); break;
            case And: result[lane] = a[lane] & b[lane]; break;
            case Or: result[lane] = a[lane] | b[lane]; break;
            case Quot:
                assert(b[lane]);
                result[lane] = a[lane] / b[lane];
                break;
            case Cmp:
                flags[instruction.flag][lane] = instruction.condition == Eq   ? a[lane] == b[lane]
                                                : instruction.condition == Ne ? a[lane] != b[lane]
                                                : instruction.condition == Lt ? a[lane] < b[lane]
                                                                              : a[lane] > b[lane];
                break;
            default: assert(false);
            }
        }
        if (instruction.op == Cmp) continue;
        for (uint32_t lane = 0; lane < instruction.lanes; ++lane)
        {
            if (instruction.predicated && !flags[instruction.flag][lane]) continue;
            const uint32_t offset = instruction.dest * 32 +
                                    (instruction.dest_sub + lane * instruction.dest_horizontal) * instruction.dest_bytes;
            assert((instruction.dest_bytes == 2 || instruction.dest_bytes == 4) &&
                   offset + instruction.dest_bytes <= 128 * 32);
            std::memcpy(reinterpret_cast<uint8_t *>(regs) + offset, &result[lane], instruction.dest_bytes);
        }
    }
    assert(ended);
}

void reference(const Program &program, G2DSurfaceView &output, const G2DSurfaceView &source, uint32_t threshold)
{
    const G2DRect full{0, 0, output.desc.width, output.desc.height};
    if (program.mode < 4 || program.mode == 8 || program.mode == 9)
        assert(g2d_composite(&output, 0, 0, &source, &full, program.mode < 4 ? program.mode : program.mode - 4) ==
               G2D_OK);
    else if (program.mode < 7)
        assert(g2d_blit(&output, 0, 0, &source, &full, program.mode - 4, threshold) == G2D_OK);
    else if (program.mode == 10)
        assert(g2d_blit(&output, 0, 0, &source, &full, G2D_COPY_RGB_OPAQUE, 0) == G2D_OK);
    else
    {
        G2DColor color{uint8_t(threshold), uint8_t(threshold >> 8), uint8_t(threshold >> 16), uint8_t(threshold >> 24)};
        if (output.desc.format == G2D_BGRA8888)
        {
            const auto r = color.r;
            color.r      = color.b;
            color.b      = r;
        }
        assert(g2d_fill_rect(&output, &full, color) == G2D_OK);
    }
}

void alpha_matrix(const Program &program, uint32_t swap)
{
    std::vector<uint8_t> source(32), destination(32), output(32), expected(32);
    const G2DSurfaceDesc src_desc{8, 1, 32, swap ? G2D_BGRA8888 : G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc dst_desc{8, 1, 32, program.mode == 7 && swap ? G2D_BGRA8888 : G2D_RGBA8888,
                                  G2D_ALPHA_STRAIGHT};
    for (uint32_t colors = 0; colors < 3; ++colors)
        for (uint32_t pair = 0; pair < 65536; pair += 8)
        {
            for (uint32_t lane = 0; lane < 8; ++lane)
            {
                source[lane * 4]          = uint8_t((pair + lane) * 17 + 19);
                source[lane * 4 + 1]      = uint8_t((pair + lane) * 29 + 71);
                source[lane * 4 + 2]      = uint8_t((pair + lane) * 43 + 3);
                source[lane * 4 + 3]      = uint8_t(pair + lane);
                destination[lane * 4]     = uint8_t((pair + lane) * 41 + 97);
                destination[lane * 4 + 1] = uint8_t((pair + lane) * 11 + 137);
                destination[lane * 4 + 2] = uint8_t((pair + lane) * 37 + 173);
                destination[lane * 4 + 3] = uint8_t((pair + lane) >> 8);
                // Integer straight-alpha normalization can temporarily exceed
                // 255 when rounded output alpha is small. The CPU casts each
                // channel separately; a native pack must not spill into its neighbor.
                if (colors)
                    for (uint32_t channel = 0; channel < 3; ++channel)
                    {
                        source[lane * 4 + channel]      = colors == 1 || channel == 2 ? 255 : 0;
                        destination[lane * 4 + channel] = colors == 1 || channel != 1 ? 255 : 0;
                    }
            }
            expected = destination;
            output.assign(32, 0xa7);
            const uint32_t threshold = program.mode == 7 ? pair | ((pair ^ 0x39afU) << 16) : pair / 256;
            G2DSurfaceView src{src_desc, source.data(), source.size(), G2D_ACCESS_READ};
            G2DSurfaceView dst{dst_desc, expected.data(), expected.size(), G2D_ACCESS_READ_WRITE};
            reference(program, dst, src, threshold);
            execute(program, {32, 0, 32, 0, 8, 1, swap, threshold}, 0, 0, source, destination, output);
            if (output != expected)
            {
                std::fprintf(stderr, "pixel program %s swap=%u pair=%u mismatch\n", program.name, swap, pair);
                for (uint32_t i = 0; i < output.size(); ++i)
                    if (output[i] != expected[i])
                    {
                        std::fprintf(stderr, "byte=%u got=%u expected=%u\n", i, output[i], expected[i]);
                        break;
                    }
                assert(false);
            }
        }
}

void pitches_offsets_and_tails(const Program &program)
{
    constexpr uint32_t   width = 19, height = 3, source_pitch = 112, destination_pitch = 128;
    constexpr uint32_t   source_offset = 16, destination_offset = 32;
    std::vector<uint8_t> source(source_offset + source_pitch * height + 32);
    std::vector<uint8_t> destination(destination_offset + destination_pitch * height + 32), output;
    for (uint32_t i = 0; i < source.size(); ++i)
        source[i] = uint8_t(i * 37 + i / 7);
    for (uint32_t i = 0; i < destination.size(); ++i)
        destination[i] = uint8_t(i * 29 + i / 13);
    output                        = destination;
    auto                 expected = destination;
    const G2DSurfaceDesc s{width, height, source_pitch, G2D_BGRA8888, G2D_ALPHA_STRAIGHT};
    const G2DSurfaceDesc d{width, height, destination_pitch, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    G2DSurfaceView       src{s, source.data() + source_offset, source.size() - source_offset, G2D_ACCESS_READ};
    G2DSurfaceView       dst{d, expected.data() + destination_offset, expected.size() - destination_offset,
                       G2D_ACCESS_READ_WRITE};
    reference(program, dst, src, 123);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < (width + 7) / 8; ++x)
            execute(program,
                    {source_pitch, source_offset, destination_pitch, destination_offset, width, height, 1, 123}, x, y,
                    source, destination, output);
    assert(output == expected); // All row padding, prefix, suffix and masked tail lanes.
}
} // namespace

int main()
{
    for (const auto &program : programs)
    {
        alpha_matrix(program, 0);
        alpha_matrix(program, 1);
        pitches_offsets_and_tails(program);
    }
    std::printf(
        "Intel native pixel bytes: %zu programs, all 65536 alpha pairs, both byte orders, pitched tails passed\n",
        sizeof(programs) / sizeof(programs[0]));
}
