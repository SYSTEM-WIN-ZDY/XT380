// SPDX-License-Identifier: Apache-2.0
// Scripted PCI/task-file boundary for the complete production IDE driver.
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ide/ide.h>
#include <mutex>
#include <thread>
#include <vector>

#include "ide_production.inc"

enum class MockPhase : uint8_t
{
    Idle,
    Identify,
    Read,
    Write
};

struct MockDisk
{
    bool     present;
    uint64_t sectors;
    bool     lba48;
    bool     flush;
    bool     extended_flush;
    bool     logical_512;
};

struct CommandRecord
{
    uint8_t  command;
    uint8_t  unit;
    uint64_t lba;
    unsigned sectors;
    bool     extended;
};

struct MockPort
{
    uint16_t  base;
    uint16_t  control;
    MockDisk  disks[2];
    uint16_t  identify[256];
    uint8_t   task[8];
    uint8_t   selected;
    uint8_t   status;
    MockPhase phase;
    unsigned  identify_word;
    unsigned  sector;
    unsigned  remaining;
    uint64_t  lba;
    bool      extended;
    bool      busy_forever;
    unsigned  busy_polls;
    bool      command_error;
    bool      late_error;
    bool      no_lba;
    bool      high_bank;
    unsigned  feature_writes;
    uint8_t   high_count;
    uint8_t   high_lba[3];
};

static MockPort      ports[8];
static unsigned      port_count;
static CommandRecord commands[128];
static unsigned      command_count;
static uint8_t       write_first_byte;
static unsigned      write_sectors;
static MockPort     *last_port;

static MockPort *port_for(uint16_t address)
{
    for (unsigned i = 0; i < port_count; ++i)
    {
        if (address == ports[i].control || (address >= ports[i].base && address < ports[i].base + 8)) return &ports[i];
    }
    assert(false && "unexpected IDE port");
    return nullptr;
}

static MockDisk *selected_disk(MockPort &port)
{
    assert(port.selected < 2);
    return &port.disks[port.selected];
}

static void make_identify(MockPort &port)
{
    memset(port.identify, 0, sizeof(port.identify));
    MockDisk *disk = selected_disk(port);
    if (!port.no_lba) port.identify[49] = 1U << 9;
    port.identify[83] = 0x4000;
    if (disk->lba48) port.identify[83] |= 1U << 10;
    if (disk->flush) port.identify[83] |= 1U << 12;
    if (disk->extended_flush) port.identify[83] |= 1U << 13;
    if (disk->lba48)
    {
        port.identify[100] = uint16_t(disk->sectors);
        port.identify[101] = uint16_t(disk->sectors >> 16);
        port.identify[102] = uint16_t(disk->sectors >> 32);
        port.identify[103] = uint16_t(disk->sectors >> 48);
    }
    else
    {
        port.identify[60] = uint16_t(disk->sectors);
        port.identify[61] = uint16_t(disk->sectors >> 16);
    }
    port.identify[106] = 0x4000 | (1U << 12);
    if (disk->logical_512) port.identify[117] = 256;
    // The model and serial are deliberately deterministic for registration logs.
    for (unsigned i = 0; i < 20; ++i)
        port.identify[27 + i] = uint16_t('X' << 8 | 'J');
    for (unsigned i = 0; i < 10; ++i)
        port.identify[10 + i] = uint16_t('3' << 8 | '8');
}

static void configure_port(unsigned index, uint16_t base, uint16_t control, MockDisk master, MockDisk slave)
{
    assert(index < 8);
    ports[index]          = {};
    ports[index].base     = base;
    ports[index].control  = control;
    ports[index].disks[0] = master;
    ports[index].disks[1] = slave;
    ports[index].selected = 0;
    ports[index].status   = master.present ? 0x40 : 0;
    ++port_count;
}

static void reset_driver()
{
    port_count = command_count = write_sectors = 0;
    last_port                                  = nullptr;
    memset(ports, 0, sizeof(ports));
    memset(commands, 0, sizeof(commands));
    memset(ide_devices, 0, sizeof(ide_devices));
    memset(ide_channels, 0, sizeof(ide_channels));
    ide_channel_count = 0;
    host_devices.clear();
    host_durable.clear();
    host_sources.clear();
    host_pci_count = 0;
    memset(pci_devices, 0, sizeof(pci_devices));
    host_mutex_count = 0;
    host_clock.store(0);
    host_stopped_clock = false;
    host_runtime       = false;
    host_interrupts    = true;
    host_schedulable   = true;
}

static void direct_channel(MockDisk disk)
{
    configure_port(0, 0x1f0, 0x3f6, disk, {});
    ide_channel_count       = 1;
    ide_channels[0].command = 0x1f0;
    ide_channels[0].control = 0x3f6;
    ide_channels[0].number  = 0;
    ide_channels[0].present = true;
    mutex_create(&ide_channels[0].mutex, false);
}

static uint8_t status_value(MockPort &port)
{
    if (port.busy_forever) return IDE_STATUS_BSY;
    if (port.busy_polls)
    {
        --port.busy_polls;
        if (!port.busy_polls) port.status = port.command_error ? IDE_STATUS_ERR : 0x40;
        return IDE_STATUS_BSY | (port.command_error ? IDE_STATUS_ERR : 0);
    }
    return port.status;
}

static uint64_t command_lba(const MockPort &port, bool extended)
{
    uint64_t value = uint64_t(port.task[3]) | (uint64_t(port.task[4]) << 8) | (uint64_t(port.task[5]) << 16);
    if (extended)
        value |= uint64_t(port.high_lba[0]) << 24 | uint64_t(port.high_lba[1]) << 32 | uint64_t(port.high_lba[2]) << 40;
    else
        value |= uint64_t(port.task[6] & 0x0f) << 24;
    return value;
}

static unsigned command_sectors(const MockPort &port, bool extended)
{
    unsigned value = extended ? (unsigned(port.high_count) << 8) | port.task[2] : port.task[2];
    return value ? value : 256;
}

static uint8_t inb(uint16_t address)
{
    MockPort &port = *port_for(address);
    last_port      = &port;
    if (address == port.control || address == port.base + 7) return status_value(port);
    unsigned reg = address - port.base;
    if (reg == 4 || reg == 5 || reg == 1) return port.task[reg];
    return 0;
}

static uint16_t inw(uint16_t address)
{
    MockPort &port = *port_for(address);
    assert(address == port.base && port.phase == MockPhase::Identify);
    uint16_t value = port.identify[port.identify_word++];
    if (port.identify_word == 256)
    {
        port.phase  = MockPhase::Idle;
        port.status = 0x40;
    }
    return value;
}

static void start_pio(MockPort &port, uint8_t command)
{
    MockDisk *disk = selected_disk(port);
    if (!disk->present)
    {
        port.status = 0;
        return;
    }
    bool     extended = command == IDE_CMD_READ_SECTORS_EXT || command == IDE_CMD_WRITE_SECTORS_EXT;
    unsigned count    = command_sectors(port, extended);
    port.extended     = extended;
    port.lba          = command_lba(port, extended);
    port.remaining    = count;
    port.sector       = 0;
    if (command_count < sizeof(commands) / sizeof(commands[0]))
        commands[command_count++] = {command, port.selected, port.lba, count, extended};
    if (port.command_error)
    {
        port.phase  = MockPhase::Idle;
        port.status = IDE_STATUS_ERR;
        return;
    }
    port.phase =
        command == IDE_CMD_WRITE_SECTORS || command == IDE_CMD_WRITE_SECTORS_EXT ? MockPhase::Write : MockPhase::Read;
    port.status = IDE_STATUS_DRQ | 0x40;
}

static void outb(uint16_t address, uint8_t value)
{
    MockPort &port = *port_for(address);
    last_port      = &port;
    if (address == port.control)
    {
        (void)value;
        return;
    }
    unsigned reg = address - port.base;
    if (reg == 6)
    {
        port.selected = (value & 0x10) ? 1 : 0;
        port.task[6]  = value;
        port.status   = selected_disk(port)->present ? 0x40 : 0;
        return;
    }
    if (reg >= 1 && reg <= 5)
    {
        port.task[reg] = value;
        if (reg == 1) { port.high_bank = ++port.feature_writes == 1; }
        else if (reg == 2 && port.high_bank)
            port.high_count = value;
        else if (port.high_bank && reg >= 3 && reg <= 5)
            port.high_lba[reg - 3] = value;
        return;
    }
    if (reg != 7) return;
    if (value == IDE_CMD_IDENTIFY)
    {
        MockDisk *disk = selected_disk(port);
        if (!disk->present)
        {
            port.status = 0;
            return;
        }
        make_identify(port);
        port.task[4]       = 0;
        port.task[5]       = 0;
        port.identify_word = 0;
        port.phase         = MockPhase::Identify;
        port.status        = IDE_STATUS_DRQ | 0x40;
    }
    else if (value == IDE_CMD_READ_SECTORS || value == IDE_CMD_WRITE_SECTORS || value == IDE_CMD_READ_SECTORS_EXT ||
             value == IDE_CMD_WRITE_SECTORS_EXT)
    {
        start_pio(port, value);
        port.feature_writes = 0;
        port.high_bank      = false;
    }
    else if (value == IDE_CMD_CACHE_FLUSH || value == IDE_CMD_CACHE_FLUSH_EXT)
    {
        port.phase  = MockPhase::Idle;
        port.status = port.command_error ? IDE_STATUS_ERR : 0x40;
    }
    else
        assert(false && "unexpected ATA command");
}

static void outw(uint16_t address, uint16_t value)
{
    (void)address;
    (void)value;
    assert(false && "ATAPI data path is covered by ide_atapi_harness");
}

static uint8_t pattern(uint64_t lba, unsigned byte)
{
    return uint8_t((lba * 13 + byte * 7 + 0x31) & 0xff);
}

static void insw(uint16_t address, void *output, unsigned long count)
{
    MockPort &port = *port_for(address);
    if (port.phase == MockPhase::Identify)
    {
        auto *words = static_cast<uint16_t *>(output);
        assert(count == 256);
        for (unsigned long i = 0; i < count; ++i)
            words[i] = inw(address);
        return;
    }
    assert(address == port.base && port.phase == MockPhase::Read && count == 256 && port.remaining);
    auto *bytes = static_cast<uint8_t *>(output);
    for (unsigned i = 0; i < 512; ++i)
        bytes[i] = pattern(port.lba + port.sector, i);
    ++port.sector;
    --port.remaining;
    if (!port.remaining)
    {
        port.phase  = MockPhase::Idle;
        port.status = port.late_error ? IDE_STATUS_ERR : 0x40;
    }
    else
        port.status = IDE_STATUS_DRQ | 0x40;
}

static void outsw(uint16_t address, const void *input, unsigned long count)
{
    MockPort &port = *port_for(address);
    assert(address == port.base && port.phase == MockPhase::Write && count == 256 && port.remaining);
    const auto *bytes = static_cast<const uint8_t *>(input);
    if (!write_sectors) write_first_byte = bytes[0];
    ++write_sectors;
    ++port.sector;
    --port.remaining;
    if (!port.remaining)
    {
        port.phase  = MockPhase::Idle;
        port.status = port.late_error ? IDE_STATUS_ERR : 0x40;
    }
    else
        port.status = IDE_STATUS_DRQ | 0x40;
}

static void prepare_direct(MockDisk disk)
{
    reset_driver();
    direct_channel(disk);
    assert(ide_detect_device(0, 0) == 0);
    assert(ide_devices[0].exists && ide_devices[0].device_type == IDE_DEVICE_ATA);
}

struct MockController
{
    pci_device_t device;
    uint32_t     command;
    uint32_t     bars[4];
};

static MockController controllers[16];

static uint32_t pci_read(uint32_t bus, uint32_t slot, uint32_t function, uint32_t segment, uint32_t offset)
{
    for (unsigned i = 0; i < host_pci_count; ++i)
    {
        MockController *controller = nullptr;
        for (unsigned j = 0; j < sizeof(controllers) / sizeof(controllers[0]); ++j)
            if (pci_devices[i] == &controllers[j].device) controller = &controllers[j];
        assert(controller);
        if (controller->device.bus != bus || controller->device.slot != slot || controller->device.func != function ||
            controller->device.segment != segment)
            continue;
        if (offset == PCI_CONF_COMMAND) return controller->command;
        if (offset >= 0x10 && offset < 0x20 && !(offset & 3)) return controller->bars[(offset - 0x10) / 4];
    }
    return 0;
}

static pci_device_op_t pci_ops = {pci_read};

static void add_controller(unsigned index, uint32_t class_code, uint32_t command, uint32_t bar0, uint32_t bar1,
                           uint32_t bar2, uint32_t bar3)
{
    controllers[index]                    = {};
    controllers[index].command            = command;
    controllers[index].bars[0]            = bar0;
    controllers[index].bars[1]            = bar1;
    controllers[index].bars[2]            = bar2;
    controllers[index].bars[3]            = bar3;
    controllers[index].device.class_code  = class_code;
    controllers[index].device.header_type = 0;
    controllers[index].device.segment     = 0;
    controllers[index].device.bus         = 0;
    controllers[index].device.slot        = uint8_t(index + 1);
    controllers[index].device.func        = 0;
    controllers[index].device.op          = &pci_ops;
    pci_devices[index]                    = &controllers[index].device;
}

static void test_identify_and_boundaries()
{
    MockDisk disk28 = {true, 0x01000000, false, true, false, true};
    prepare_direct(disk28);
    assert(!ide_devices[0].lba48 && ide_devices[0].sectors == disk28.sectors);
    assert(ide_devices[0].flush_command == IDE_CMD_CACHE_FLUSH);

    MockDisk disk48 = {true, (1ULL << 32) + 1234, true, true, true, true};
    prepare_direct(disk48);
    assert(ide_devices[0].lba48 && ide_devices[0].sectors == disk48.sectors);
    assert(ide_devices[0].flush_command == IDE_CMD_CACHE_FLUSH_EXT);

    MockDisk four_kn = {true, 4096, true, true, true, false};
    reset_driver();
    direct_channel(four_kn);
    assert(ide_detect_device(0, 0) == -EOPNOTSUPP && !ide_devices[0].exists);

    MockDisk chs = {true, 4096, false, true, false, true};
    reset_driver();
    direct_channel(chs);
    ports[0].no_lba = true;
    assert(ide_detect_device(0, 0) == -EOPNOTSUPP);

    prepare_direct(disk48);
    std::vector<uint8_t> buffer(130 * 512);
    assert(ide_read(0, buffer.data(), 130, 0) == 0 && command_count == 2);
    assert(!commands[0].extended && commands[0].sectors == 128);
    assert(!commands[1].extended && commands[1].lba == 128 && commands[1].sectors == 2);
    for (unsigned i = 0; i < 130; ++i)
        assert(buffer[i * 512] == pattern(i, 0));

    command_count = 0;
    buffer.resize(4 * 512);
    assert(ide_read(0, buffer.data(), 4, (1ULL << 28) - 2) == 0);
    assert(command_count == 1 && commands[0].extended && commands[0].lba == (1ULL << 28) - 2);
    assert(ide_write(0, buffer.data(), 1, (1ULL << 32) + 7) == 0);
    assert(commands[1].extended && commands[1].lba == (1ULL << 32) + 7 && write_sectors == 1);

    unsigned before = command_count;
    assert(ide_read(0, buffer.data(), 2, disk48.sectors - 1) == -EINVAL && command_count == before);
    assert(ide_read(0, nullptr, 1, 0) == -EINVAL && command_count == before);
    assert(ide_read(0, buffer.data(), 1, size_t(1ULL << 48)) == -EINVAL && command_count == before);
}

static void test_errors_and_runtime_guards()
{
    MockDisk disk = {true, (1ULL << 32) + 1234, true, true, true, true};
    prepare_direct(disk);
    ports[0].command_error = true;
    uint8_t buffer[512]    = {};
    assert(ide_read(0, buffer, 1, 0) == -EIO && ide_channels[0].failed);
    unsigned before = command_count;
    assert(ide_read(0, buffer, 1, 0) == -EIO && command_count == before);

    prepare_direct(disk);
    ports[0].command_error = true;
    ports[0].busy_polls    = 2;
    assert(ide_read(0, buffer, 1, 0) == -EIO && ide_channels[0].failed);

    prepare_direct(disk);
    ports[0].late_error = true;
    assert(ide_read(0, buffer, 1, 0) == -EIO && ide_channels[0].failed);

    prepare_direct(disk);
    ports[0].busy_forever = true;
    host_stopped_clock    = true;
    assert(ide_read(0, buffer, 1, 0) == -ETIMEDOUT && ide_channels[0].failed);
    host_stopped_clock = false;

    prepare_direct(disk);
    host_runtime             = true;
    host_schedulable         = false;
    unsigned commands_before = command_count;
    assert(ide_read(0, buffer, 1, 0) == -EIO && command_count == commands_before);
    host_schedulable = true;
    host_interrupts  = false;
    assert(ide_read(0, buffer, 1, 0) == -EIO && command_count == commands_before);
    host_interrupts = true;

    std::vector<std::thread> readers;
    std::vector<uint8_t>     results(4 * 512);
    for (unsigned i = 0; i < 4; ++i)
        readers.emplace_back([&, i] { assert(ide_read(0, results.data() + i * 512, 1, i) == 0); });
    for (auto &reader : readers)
        reader.join();
    assert(host_lock_entries.load() >= 4);
}

static void test_setup_and_sources()
{
    reset_driver();
    configure_port(0, 0x1e0, 0x2e6, {true, 4096, true, true, true, true}, {});
    configure_port(1, 0x170, 0x376, {true, 8192, false, false, false, true}, {});
    add_controller(0, 0x010101, PCI_COMMAND_IO, 0x1e1, 0x2e5, 0, 0);
    host_pci_count = 1;
    ide_setup();
    assert(host_devices.size() == 2 && host_sources.size() == 2);
    assert(host_durable[0] && !host_durable[1]);
    assert(host_sources[0].controller == pci_devices[0] && host_sources[0].ide_channel == 0);
    assert(host_sources[1].controller == pci_devices[0] && host_sources[1].ide_channel == 1);
    assert(strcmp(host_devices[0].drive_name, "ide0") == 0 && strcmp(host_devices[1].drive_name, "ide2") == 0);
    assert(host_devices[0].ioctl(&host_devices[0], IOBLKSYNC, nullptr) == 0);
    assert(host_devices[1].ioctl(&host_devices[1], IOBLKSYNC, nullptr) == -EOPNOTSUPP);

    reset_driver();
    configure_port(0, 0x1f0, 0x3f6, {true, 4096, false, true, false, true}, {});
    add_controller(0, 0x010100, 0, 0, 0, 0, 0);
    host_pci_count = 1;
    ide_setup();
    assert(host_devices.empty() && ide_channel_count == 0);

    reset_driver();
    configure_port(0, 0x1f0, 0x3f6, {true, 4096, false, true, false, true}, {});
    add_controller(0, 0x010100, PCI_COMMAND_IO, 0, 0, 0, 0);
    add_controller(1, 0x010100, PCI_COMMAND_IO, 0, 0, 0, 0);
    host_pci_count = 2;
    ide_setup();
    assert(host_devices.empty());

    reset_driver();
    for (unsigned i = 0; i < IDE_MAX_CONTROLLERS + 1; ++i)
        add_controller(i, 0x010100, PCI_COMMAND_IO, 0, 0, 0, 0);
    host_pci_count = IDE_MAX_CONTROLLERS + 1;
    ide_setup();
    assert(host_devices.empty() && ide_channel_count == 0);
}

static void test_wsod()
{
    MockDisk disk = {true, (1ULL << 32) + 1234, true, true, true, true};
    prepare_direct(disk);
    WsodDiskTarget target      = {3, &ide_devices[0]};
    uint8_t        buffer[512] = {};
    assert(ide_wsod_write(&target, (1ULL << 32) + 4, buffer, 1) == 0);
    assert(ide_wsod_flush(&target) == 0);
    __atomic_store_n(&ide_channels[0].active, true, __ATOMIC_RELEASE);
    assert(ide_wsod_write(&target, 0, buffer, 1) == -EBUSY);
    __atomic_store_n(&ide_channels[0].active, false, __ATOMIC_RELEASE);
    assert(ide_wsod_write(&target, ide_devices[0].sectors, buffer, 1) == -EINVAL);
}

int main()
{
    test_identify_and_boundaries();
    test_errors_and_runtime_guards();
    test_setup_and_sources();
    test_wsod();
    printf("ide_ata: identify, LBA28/LBA48, PCI setup, errors, runtime locks, and WSOD passed\n");
}
