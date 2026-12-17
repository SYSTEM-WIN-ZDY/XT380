// SPDX-License-Identifier: Apache-2.0
#include <array>
#include <atomic>
#include <mutex>
#include <thread>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#define PCI_DEVICE_MAX 256
#define PCI_COMMAND_IO 1
#define PCI_COMMAND_MEMORY 2
#define PCI_COMMAND_MASTER 4
#define PCI_RCMD_DISABLE_INTR 1024
struct Bar { uint64_t address, size; bool mmio; };
struct Operations
{
    uint32_t (*read)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*write)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
};
struct pci_device_t
{
    uint16_t vendor_id, device_id, segment;
    uint8_t bus, slot, func;
    Bar bars[6];
    Operations *op;
};
static pci_device_t pci;
pci_device_t *pci_devices[PCI_DEVICE_MAX];
static std::array<uint8_t, 256> configuration, registers, ports;
static std::map<uint64_t, std::vector<uint8_t>> frames;
static uint64_t physical;
static std::atomic<uint64_t> ticks;
static thread_local unsigned spin_depth;
struct spin_t { std::mutex value; };
#define SPIN_INIT {}
static void spin_lock(spin_t *lock) { lock->value.lock(); ++spin_depth; }
static void spin_unlock(spin_t *lock) { --spin_depth; lock->value.unlock(); }
static unsigned notifications, frees;
enum Mode { Normal, Short, Zero, Oversize, InvalidId, Stall, Jump };
static Mode response;
static bool schedulable = true;
static void host_notify();
uint32_t get_pci_num() { return 1; }
uint64_t nanoTime() { assert(!spin_depth); return ticks += 1000000; }
bool scheduler_is_enabled() { return schedulable; }
void scheduler_yield() { assert(!spin_depth); std::this_thread::yield(); }
void write_serial_fmt(const char *, ...) { assert(!spin_depth); }
void write_serial_string(const char *) { assert(!spin_depth); }

void *phys_to_virt(uint64_t address)
{
    if (address >= 0x1000 && address < 0x1100) return registers.data() + address - 0x1000;
    for (auto &entry : frames)
        if (address >= entry.first && address - entry.first < entry.second.size())
            return entry.second.data() + address - entry.first;
    assert(false);
    return nullptr;
}

uint64_t alloc_frames_dma32(size_t pages)
{
    uint64_t result = physical;
    frames[result].resize(pages * 4096);
    physical += pages * 4096;
    return result;
}

void free_frames(uint64_t address, size_t) { ++frees; assert(frames.erase(address)); }
static uint32_t pci_read(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t offset)
{
    uint32_t value;
    memcpy(&value, configuration.data() + offset, 4);
    return value;
}

static void pci_write(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t offset, uint32_t value)
{
    memcpy(configuration.data() + offset, &value, 4);
}

static uint32_t host_mmio_read(volatile uint8_t *p, unsigned offset, unsigned width)
{
    if (p == registers.data() && offset == 4) return 1; // VERSION_1
    uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i) value |= uint32_t(p[offset + i]) << (i * 8);
    return value;
}

static void host_mmio_write(volatile uint8_t *p, unsigned offset, unsigned width, uint32_t value)
{
    for (unsigned i = 0; i < width; ++i) p[offset + i] = uint8_t(value >> (i * 8));
    if (p == registers.data() + 64) host_notify();
}

static uint32_t host_io_read(uint16_t port, unsigned width)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i) value |= uint32_t(ports[port - 0x200 + i]) << (i * 8);
    return value;
}

static void host_io_write(uint16_t port, unsigned width, uint32_t value)
{
    for (unsigned i = 0; i < width; ++i) ports[port - 0x200 + i] = uint8_t(value >> (i * 8));
    if (port == 0x210) host_notify();
}

#include "driver.inc"

static void host_notify()
{
    ++notifications;
    if (response == Stall) return;
    assert(device.descriptors && device.descriptors[0].flags == 2);
    size_t bytes = response == Short ? 7 : kBufferBytes;
    memset(device.buffer, 0x20 + notifications % 100, bytes);
    auto *entries = reinterpret_cast<volatile Used *>(device.used + 2);
    unsigned slot = device.used[1] % device.size;
    entries[slot].id = response == InvalidId ? 1 : 0;
    entries[slot].length = response == Zero ? 0 : response == Oversize ? kBufferBytes + 1 : bytes;
    device.used[1] += response == Jump ? 2 : 1;
}

static void config32(unsigned offset, uint32_t value) { memcpy(configuration.data() + offset, &value, 4); }

static void reset(bool modern)
{
    device = {};
    configuration = registers = ports = {};
    frames.clear();
    physical = 0x100000;
    ticks = notifications = frees = 0;
    response = Normal;
    pci = {};
    static Operations operations = {pci_read, pci_write};
    pci.op = &operations;
    pci.vendor_id = 0x1af4;
    pci.device_id = modern ? 0x1044 : 0x1005;
    pci_devices[0] = &pci;
    if (modern)
    {
        pci.bars[0] = {0x1000, 256, true};
        configuration[0x34] = 0x40;
        config32(0x40, 9 | (0x50 << 8) | (16 << 16) | (1 << 24));
        config32(0x4c, 56);
        config32(0x50, 9 | (20 << 16) | (2 << 24));
        config32(0x58, 64);
        config32(0x5c, 4);
        registers[24] = 8;
    }
    else
    {
        pci.bars[0] = {0x200, 32, false};
        ports[12] = 8;
    }
}

int main()
{
    for (bool modern : {false, true})
    {
        reset(modern);
        virtio_rng_init();
        assert(device.ready && bool(device.common) == modern && !frees);
        std::array<uint8_t, 1100> output;
        output.fill(0xcc);
        assert(virtio_rng_read(output.data() + 1, 1098, false));
        assert(output.front() == 0xcc && output.back() == 0xcc && notifications >= 3);
        assert(output[1] != output[513]);
        // Exercise both ring-slot reuse and the full 16-bit index rollover.
        for (unsigned request = 0; request < 66000; ++request)
            assert(virtio_rng_read(output.data(), 512, false));
        assert(notifications > 65536 && device.consumed < 1024);
        reset(modern);
        response = Short;
        virtio_rng_init();
        assert(virtio_rng_read(output.data(), 44, false) && notifications >= 7);
        for (Mode failure : {Zero, Oversize, InvalidId, Jump})
        {
            reset(modern);
            response = failure;
            virtio_rng_init();
            output.fill(0xcc);
            assert(!virtio_rng_read(output.data(), output.size(), false));
            for (auto byte : output) assert(byte == 0);
            assert(!device.ready && !frees && frames.size() == 2);
        }
        reset(modern);
        response = Stall;
        virtio_rng_init();
        assert(!virtio_rng_read(output.data(), 44, true) && ticks == 0);
        schedulable = false;
        assert(!virtio_rng_read(output.data(), 44, false) && ticks == 0);
        schedulable = true;
        assert(!virtio_rng_read(output.data(), 44, false) && ticks >= kTimeout && !frees);
        // A late completion still targets pinned memory and can be collected.
        response = Normal;
        host_notify();
        assert(virtio_rng_read(output.data(), 44, true));
        std::vector<std::thread> readers;
        for (unsigned worker = 0; worker < 8; ++worker)
            readers.emplace_back([] {
                std::array<uint8_t, 44> bytes;
                for (unsigned request = 0; request < 128; ++request)
                    assert(virtio_rng_read(bytes.data(), bytes.size(), false));
            });
        for (auto &reader : readers) reader.join();
    }
    reset(true);
    configuration[0x51] = 0x40; // cyclic capability list
    virtio_rng_init();
    assert(!device.ready && frames.empty());
    reset(true);
    config32(0x58, 255); // notify capability crosses the BAR boundary
    virtio_rng_init();
    assert(!device.ready && frames.empty());
    puts("virtio RNG modern/legacy, short reads, malformed DMA, nonblocking, timeout and late completion passed");
}
