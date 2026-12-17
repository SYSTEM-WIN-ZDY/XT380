// Execute the production SVGA MMIO ring writer, not a model of GPU rendering.
#include "../kmod/gpu/svga/svga_fifo.h"
#include <cassert>
#include <cstdio>
#include <vector>

int main()
{
    std::vector<uint32_t> memory(260, 0xaca5ca5a);
    gpu::SvgaFifo         fifo;
    assert(fifo.initialize(nullptr, 1024, 80) == G2D_INVALID);
    assert(fifo.initialize(memory.data(), 1024, 1020) == G2D_INVALID);
    memory[4] = 1 | 64;
    assert(fifo.initialize(memory.data(), 1024, 80) == G2D_OK);
    assert(fifo.capabilities() == 65 && memory[14] == 0 && memory[2] == 80 && memory[3] == 80);
    std::vector<uint32_t> command(235);
    for (unsigned i = 0; i < command.size(); ++i)
        command[i] = 0x50000000 + i;
    assert(fifo.write(command.data(), 235) == G2D_OK && memory[2] == 1020);
    assert(fifo.progress() == G2D_PENDING);
    const auto full = memory;
    assert(fifo.write(command.data(), 1) == G2D_BUSY && memory == full);
    // The host releases a prefix. Publish a packet straddling the ring's last dword.
    memory[3] = 200;
    assert(fifo.write(command.data(), 30) == G2D_OK && memory[2] == 196 && memory[14] == 0);
    assert(memory[255] == command[0] && memory[20] == command[1] && memory[48] == command[29]);
    for (unsigned round = 0; round < 70000; ++round)
    {
        memory[3] = memory[2];
        assert(fifo.progress() == G2D_OK);
        const uint32_t old = memory[2];
        uint32_t       stream[]{round, round ^ 0xaaf0aa0f, round + 1};
        assert(fifo.write(stream, 3) == G2D_OK);
        for (unsigned i = 0; i < 3; ++i)
            assert(memory[(80 + (old - 80 + i * 4) % 944) / 4] == stream[i]);
        assert(memory[2] == 80 + (old - 80 + 12) % 944 && memory[14] == 0);
    }
    for (unsigned index = 0; index < 4; ++index)
    {
        const auto saved   = memory;
        memory[index]      = index < 2 ? memory[index] + 4 : 1024;
        const auto corrupt = memory;
        assert(fifo.progress() == G2D_DEVICE_LOST);
        assert(fifo.write(command.data(), 1) == G2D_DEVICE_LOST && memory == corrupt);
        memory = saved;
    }
    assert(memory[256] == 0xaca5ca5a && memory[259] == 0xaca5ca5a);
    fifo.reset();
    // The four-register legacy layout must not read or overwrite extended header fields.
    assert(fifo.initialize(memory.data(), 1024, 16) == G2D_OK && !fifo.capabilities() && !fifo.fence());
    const uint32_t update[]{1, 0, 0, 64, 48};
    assert(fifo.write(update, 5) == G2D_OK);
    for (unsigned i = 0; i < 5; ++i)
        assert(memory[4 + i] == update[i]);
    assert(fifo.write(command.data(), 252) == G2D_UNSUPPORTED);
    std::puts("SVGA FIFO: atomic publication, backpressure, wrap, corrupt progress and legacy headers passed");
}
