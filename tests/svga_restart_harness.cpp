// Exercise production PCI/owner admission and MMIO reuse without privileged I/O.
#include <array>
#include <cassert>
#include <cstdio>
#include <vector>

#define private public
#include "../kmod/gpu/svga/vmware_svga.h"
#undef private

namespace {
struct Host
{
    std::array<uint32_t, 64> registers{};
    std::array<uint32_t, 6> bars{0x801, 0xe0000000, 0xf0000000, 0, 0, 0};
    std::vector<uint8_t> vram = std::vector<uint8_t>(8 * 1024 * 1024);
    std::array<uint32_t, 1024> fifo{};
    unsigned maps{}, writes{};
    uint32_t identity{0x040515ad};
    uint64_t clock{};
    GpuPciDevice pci{};
    gpu::VmwareSvga device;

    Host()
    {
        registers[1] = 1;
        registers[2] = 64;
        registers[3] = 48;
        registers[4] = registers[5] = 1024;
        registers[7] = 32;
        registers[9] = 0xff0000;
        registers[10] = 0xff00;
        registers[11] = 0xff;
        registers[12] = 256;
        registers[13] = bars[1];
        registers[15] = vram.size();
        registers[17] = 0x8000;
        registers[18] = bars[2];
        registers[19] = sizeof(fifo);
        registers[20] = 1;
        registers[30] = 20;
        pci.vendor = 0x15ad;
        pci.device = 0x0405;
        pci.bars[0] = {0x800, 0, 0};
        pci.bars[1] = {bars[1], vram.size(), 1};
        pci.bars[2] = {bars[2], sizeof(fifo), 1};
        pci.cookie = this;
    }
} *host;
} // namespace

void write_serial_fmt(const char *, ...) {}
extern "C" uint32_t gpu_pci_read32(const GpuPciDevice *pci, uint32_t offset)
{
    assert(pci->cookie == host);
    if (!offset) return host->identity;
    if (offset == 4) return 7;
    assert(offset >= 0x10 && offset < 0x28);
    return host->bars[(offset - 0x10) / 4];
}
extern "C" void gpu_pci_write32(const GpuPciDevice *pci, uint32_t offset, uint32_t)
{
    assert(pci->cookie == host && offset == 4);
}
extern "C" G2DStatus gpu_mmio_map(const GpuPciDevice *, uint32_t bar, uint64_t offset, uint64_t bytes, void **mapped)
{
    assert(!offset);
    ++host->maps;
    if (bar == 1) { assert(bytes == host->vram.size()); *mapped = host->vram.data(); }
    else { assert(bar == 2 && bytes == sizeof(host->fifo)); *mapped = host->fifo.data(); }
    return G2D_OK;
}
extern "C" uint64_t gpu_now_ns() { return host->clock; }
extern "C" void gpu_sleep_ns(uint64_t ns) { host->clock += ns; }
extern "C" G2DStatus gpu_dma_allocate(uint64_t, GpuDmaBuffer *) { assert(false); return G2D_NO_MEMORY; }
extern "C" void gpu_dma_release(GpuDmaBuffer *buffer) { assert(!buffer->data); }

namespace gpu {
uint32_t VmwareSvga::read(uint32_t index) const
{
    assert(this == &host->device && index < host->registers.size());
    return host->registers[index];
}
void VmwareSvga::write(uint32_t index, uint32_t value) const
{
    assert(this == &host->device && index < host->registers.size());
    ++host->writes;
    host->registers[index] = value;
}
} // namespace gpu

int main()
{
    Host model;
    host = &model;
    auto &device = model.device;
    assert(device.restart() == G2D_BUSY);
    assert(device.start(model.pci, 64, 48) == G2D_OK && model.maps == 2);
    assert(device.restart() == G2D_BUSY && !device.stopped());
    assert(device.stop() == G2D_OK && device.stopped());
    const auto old_writes = model.writes;
    model.registers[1] = 1;
    assert(device.restart() == G2D_BUSY && model.writes == old_writes);
    model.registers[1] = 0;
    model.registers[20] = 1;
    assert(device.restart() == G2D_BUSY && model.writes == old_writes);
    model.registers[20] = 0;
    model.identity ^= 1;
    assert(device.restart() == G2D_DEVICE_LOST && model.writes == old_writes);
    model.identity ^= 1;
    model.bars[2] += 4096;
    assert(device.restart() == G2D_DEVICE_LOST && model.writes == old_writes);
    model.bars[2] -= 4096;
    for (uint32_t prior : {7U, 0xfffffff0U, 0xfffffff0U})
        for (int32_t advance : {-3, 0, 11, 31})
        {
            device.next_fence_ = prior;
            model.fifo[6] = prior + advance;
            assert(device.restart() == G2D_OK);
            assert(device.next_fence_ == (advance > 0 ? prior + advance : prior));
            assert(model.maps == 2 && !device.stopped());
            assert(device.stop() == G2D_OK && device.stopped());
        }
    device.native_fault_ = true;
    assert(device.restart() == G2D_BUSY);
    device.native_fault_ = false;
    device.device_pending_ = true;
    assert(device.restart() == G2D_BUSY);
    std::puts("SVGA restart: PCI/BAR identity, current owner, serial fences and repeated MMIO reuse passed");
}
