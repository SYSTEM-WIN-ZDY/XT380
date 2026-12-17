// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cerrno>
#include "ahci/ahci.h"
#include "AHCI_DEADLINE_SOURCE"

struct pci_device_t { uint32_t command; };
#define PCI_CONF_COMMAND 4
#define PCI_COMMAND_MASTER 4

static uint64_t ticks;
static hba_port *active;
static hba_cmdh headers[32];
static hba_cmdt tables[32];
static unsigned issued;
static uint8_t observed_command;
static uint16_t observed_prdt;
static uint16_t observed_options;
static bool accelerated;
static bool freeze_clock;
static unsigned mode;
static bool refuse_bus_master_disable;
static char timeout_diagnostic[512];
struct DmaOwnershipHalt {};
enum { Success, TaskError, DeviceFault, TransportError, Timeout, ShortTransfer, ReadyBusy, FinalError,
       CompletionAfterDeadline, ErrorAfterDeadline, ReadyAfterDeadline, ActiveAfterDeadline,
       FinalBusy, FinalDrq, FinalBusyError, FinalBusyTimeout };

uint64_t nanoTime()
{
    if (!freeze_clock) ticks += 1000000000ULL;
    if (active && issued && !active->regs[HBA_RPxCI] &&
        (mode == FinalBusy || mode == FinalDrq || mode == FinalBusyError))
    {
        active->regs[HBA_RPxTFD] &= ~(HBA_PxTFD_BSY | HBA_PxTFD_DRQ);
        if (mode == FinalBusyError) active->regs[HBA_RPxTFD] |= HBA_PxTFD_DF;
    }
    if (mode == ReadyAfterDeadline && !issued && ticks >= 2000000000ULL &&
        (active->regs[HBA_RPxTFD] & HBA_PxTFD_BSY))
    {
        // The initial busy observation preceded a long scheduling lapse.
        ticks += 60000000000ULL;
        active->regs[HBA_RPxTFD] &= ~HBA_PxTFD_BSY;
    }
    if (active && issued && active->regs[HBA_RPxCI] &&
        (mode == CompletionAfterDeadline || mode == ErrorAfterDeadline || mode == ActiveAfterDeadline))
    {
        // The loop already saw PxCI set, then hardware completed while the
        // caller was descheduled. A final device error must still fail.
        ticks += 60000000000ULL;
        headers[0].transferred_size = headers[0].prdt_len ? tables[0].entries[0].byte_count + 1 : 0;
        active->regs[HBA_RPxCI] = 0;
        if (mode == ErrorAfterDeadline) active->regs[HBA_RPxTFD] |= HBA_PxTFD_DF;
        if (mode == ActiveAfterDeadline) active->regs[HBA_RPxSACT] = 1;
    }
    if (active && active->regs[HBA_RPxCI] && !issued)
    {
        ++issued;
        observed_command = tables[0].command_fis[2];
        observed_prdt = headers[0].prdt_len;
        observed_options = headers[0].options;
        if (mode == Success || mode == ShortTransfer || mode == ReadyAfterDeadline ||
            mode == FinalBusy || mode == FinalDrq || mode == FinalBusyError || mode == FinalBusyTimeout)
        {
            headers[0].transferred_size = headers[0].prdt_len ? tables[0].entries[0].byte_count + 1 : 0;
            if (mode == ShortTransfer && headers[0].transferred_size) --headers[0].transferred_size;
            active->regs[HBA_RPxCI] = 0;
            if (mode == FinalBusy || mode == FinalBusyError || mode == FinalBusyTimeout)
                active->regs[HBA_RPxTFD] |= HBA_PxTFD_BSY;
            if (mode == FinalDrq) active->regs[HBA_RPxTFD] |= HBA_PxTFD_DRQ;
        }
        else if (mode == TaskError) active->regs[HBA_RPxTFD] |= HBA_PxTFD_ERR;
        else if (mode == DeviceFault) active->regs[HBA_RPxTFD] |= HBA_PxTFD_DF;
        else if (mode == TransportError) active->regs[HBA_RPxIS] |= HBA_PxINTR_HBF;
        else if (mode == FinalError)
        {
            active->regs[HBA_RPxCI] = 0;
            active->regs[HBA_RPxTFD] |= HBA_PxTFD_DF;
        }
    }
    return ticks;
}

void write_serial_fmt(const char *format, ...)
{
    if (!strstr(format, "AHCI deadline:")) return;
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(timeout_diagnostic, sizeof(timeout_diagnostic), format, arguments);
    va_end(arguments);
}
bool try_write_serial_fmt(const char *format, ...)
{
    if (strstr(format, "AHCI deadline:"))
    {
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(timeout_diagnostic, sizeof(timeout_diagnostic), format, arguments);
        va_end(arguments);
    }
    return true;
}
void write_serial_string(const char *) {}
void io_mfence() {}
void delay_us_hp(uint64_t) {}
void delay_ms_hp(uint64_t) {}
uint64_t page_virt_to_phys(uint64_t value) { return value; }
uint64_t driver_virt_to_phys(uint64_t value) { return value; }
void *phys_to_virt(uint64_t value) { return (void *)value; }
bool ahci_get_accel() { return accelerated; }
uint32_t pci_read_command(pci_device_t *device, uint8_t) { return device->command; }
void pci_write_command(pci_device_t *device, uint8_t, uint32_t command)
{
    if (!refuse_bus_master_disable) device->command = command;
}

// Hardware W1C behavior for the in-memory register model.
#undef hba_clear_reg
#define hba_clear_reg(reg) ((reg) = 0)
#include "ahci_production_helpers.inc"
#include "AHCI_UTILS_SOURCE"
#include "AHCI_ATA_SOURCE"

static hba_reg_t registers[32];
static ahci_hba controller;
static hba_port port;
static hba_device disk;
static pci_device_t pci;

static void setup(unsigned behavior = Success)
{
    memset(registers, 0, sizeof(registers));
    memset(&controller, 0, sizeof(controller));
    memset(&port, 0, sizeof(port));
    memset(&disk, 0, sizeof(disk));
    memset(headers, 0, sizeof(headers));
    memset(tables, 0, sizeof(tables));
    ticks = 0;
    freeze_clock = false;
    refuse_bus_master_disable = false;
    timeout_diagnostic[0] = 0;
    issued = 0;
    observed_command = 0;
    observed_prdt = observed_options = 0;
    mode = behavior;
    registers[HBA_RPxCMD] = HBA_PxCMD_ST | HBA_PxCMD_FRE;
    registers[HBA_RPxSSTS] = 0x103;
    registers[HBA_RPxTFD] = 0x50;
    controller.cmd_slots = 1;
    controller.ports[0] = &port;
    pci.command = PCI_COMMAND_MASTER | 2;
    controller.pci_device = &pci;
    port.regs = registers;
    port.hba = &controller;
    port.device = &disk;
    port.cmdlst = headers;
    port.cmd_tables[0] = &tables[0];
    port.cmd_table_phys[0] = (uintptr_t)&tables[0];
    disk.hba = &controller;
    disk.port = &port;
    disk.flags = HBA_DEV_FEXTLBA | HBA_DEV_FFLUSH | HBA_DEV_FFLUSH_EXT;
    disk.max_lba = 1ULL << 32;
    disk.block_size = 512;
    active = &port;
}

static void identify_tests()
{
    uint16_t identify[256] = {};
    hba_device parsed = {};
    identify[60] = 0x5678;
    identify[61] = 0x123;
    identify[83] = 0x4000 | (1 << 10) | (1 << 12) | (1 << 13);
    identify[100] = 0x3456;
    identify[101] = 0x12;
    identify[230] = 0x9999;
    identify[106] = 0x4000 | (1 << 12) | (1 << 13) | 3;
    identify[117] = 2048;
    ahci_parse_dev_info(&parsed, identify);
    assert(parsed.max_lba == 0x123456 && parsed.block_size == 4096 && parsed.block_per_sec == 8);
    assert((parsed.flags & (HBA_DEV_FFLUSH | HBA_DEV_FFLUSH_EXT)) == (HBA_DEV_FFLUSH | HBA_DEV_FFLUSH_EXT));
    identify[83] = 0xffff; // Invalid word: ignore its capability bits and LBA48 capacity.
    identify[106] = 0;
    ahci_parse_dev_info(&parsed, identify);
    assert(parsed.max_lba == 0x1235678 && parsed.block_size == 512);
    assert(!(parsed.flags & (HBA_DEV_FEXTLBA | HBA_DEV_FFLUSH | HBA_DEV_FFLUSH_EXT)));
    identify[106] = 0x5000;
    identify[117] = 257;
    ahci_parse_dev_info(&parsed, identify);
    assert(parsed.block_size == 0);
}

int main()
{
    AhciDeadline stalled(0, 3);
    assert(!stalled.expired(0, 30) && !stalled.expired(0, 30) && stalled.expired(0, 30));
    assert(stalled.poll_count() == 3 && stalled.stagnant_polls() == 3 && !stalled.clock_available());
    stalled.restart(0);
    for (uint64_t tick = 1; tick < 30; ++tick)
    {
        assert(!stalled.expired(tick, 30));
        assert(!stalled.expired(tick, 30) && !stalled.expired(tick, 30));
    }
    assert(stalled.expired(30, 30));
    assert(stalled.elapsed_ns() == 30 && stalled.sample_ns() == 30 && stalled.clock_progress());
    identify_tests();
    setup();
    assert(sata_flush(&disk) == 0 && issued == 1 && observed_command == ATA_FLUSH_CACHE_EXT);
    assert(observed_prdt == 0 && !(observed_options & (HBA_CMDH_WRITE | HBA_CMDH_ATAPI)));
    assert(tables[0].entries[0].byte_count == 0 && !tables[0].entries[0].data_base);
    for (unsigned i = 4; i < sizeof(sata_reg_fis); ++i) assert(tables[0].command_fis[i] == 0);
    setup();
    disk.flags = HBA_DEV_FFLUSH;
    assert(sata_flush(&disk) == 0 && observed_command == ATA_FLUSH_CACHE);
    setup();
    disk.flags = HBA_DEV_FEXTLBA;
    assert(sata_flush(&disk) == -EOPNOTSUPP && issued == 0);
    setup();
    disk.flags |= HBA_DEV_FATAPI;
    assert(sata_flush(&disk) == -EOPNOTSUPP && issued == 0);

    for (unsigned behavior : {TaskError, DeviceFault, TransportError, Timeout})
    {
        setup(behavior);
        int error = behavior == Timeout ? -ETIMEDOUT : -EIO;
        assert(sata_flush(&disk) == error && port.io_error == error && issued == 1);
        assert(!(registers[HBA_RPxCMD] & HBA_PxCMD_ST));
        assert(registers[HBA_RPxCI] == 1); // Software did not pretend to clear the command.
        assert(sata_flush(&disk) == error && issued == 1); // No replay after ambiguity.
        if (behavior == Timeout)
        {
            assert(strstr(timeout_diagnostic, "opcode=0xea"));
            assert(strstr(timeout_diagnostic, "elapsed_ns=30000000000 budget_ns=30000000000"));
            assert(strstr(timeout_diagnostic, "clock_available=1 clock_progress=1"));
        }
    }
    setup(ReadyBusy);
    registers[HBA_RPxTFD] |= HBA_PxTFD_BSY;
    assert(sata_flush(&disk) == -ETIMEDOUT && issued == 0);
    setup(FinalError);
    assert(sata_flush(&disk) == -EIO && port.io_error == -EIO && issued == 1);
    setup(CompletionAfterDeadline);
    assert(sata_flush(&disk) == 0 && !port.io_error && issued == 1 && !timeout_diagnostic[0]);
    setup(ErrorAfterDeadline);
    assert(sata_flush(&disk) == -EIO && port.io_error == -EIO && issued == 1);
    setup(ActiveAfterDeadline);
    assert(sata_flush(&disk) == -EIO && port.io_error == -EIO && issued == 1);
    for (unsigned behavior : {FinalBusy, FinalDrq})
    {
        setup(behavior);
        assert(sata_flush(&disk) == 0 && !port.io_error && issued == 1);
    }
    setup(FinalBusyError);
    assert(sata_flush(&disk) == -EIO && port.io_error == -EIO && issued == 1);
    setup(FinalBusyTimeout);
    assert(sata_flush(&disk) == -ETIMEDOUT && port.io_error == -ETIMEDOUT && issued == 1);
    assert(strstr(timeout_diagnostic, "opcode=0xea"));
    assert(sata_flush(&disk) == -ETIMEDOUT && issued == 1);
    setup(ReadyAfterDeadline);
    registers[HBA_RPxTFD] |= HBA_PxTFD_BSY;
    assert(sata_flush(&disk) == 0 && !port.io_error && issued == 1 && !timeout_diagnostic[0]);
    setup();
    registers[HBA_RPxSSTS] = 0;
    assert(sata_flush(&disk) == -ENODEV && issued == 0);
    setup(Timeout);
    registers[HBA_RPxCMD] |= HBA_PxCMD_CR;
    bool halted = false;
    try { sata_flush(&disk); }
    catch (DmaOwnershipHalt &) { halted = true; }
    assert(halted && controller.quarantined && port.io_error == -ETIMEDOUT);
    assert(!(pci.command & PCI_COMMAND_MASTER));
    setup(Timeout);
    registers[HBA_RPxCMD] |= HBA_PxCMD_FR;
    refuse_bus_master_disable = true;
    halted = false;
    try { sata_flush(&disk); }
    catch (DmaOwnershipHalt &) { halted = true; }
    assert(halted && controller.quarantined && (pci.command & PCI_COMMAND_MASTER));

    alignas(4096) uint8_t buffer[512] = {};
    setup(ShortTransfer);
    blkio_req request = {(uintptr_t)buffer, 16, 512, BLKIO_WRITE, -1};
    sata_submit(&disk, &request);
    assert(request.status == -EIO && port.io_error == -EIO);
    setup();
    request = {(uintptr_t)buffer, 16, 512, BLKIO_WRITE, -1};
    sata_submit(&disk, &request);
    assert(request.status == 0 && observed_command == ATA_WRITE_DMA_EXT);
    setup(CompletionAfterDeadline);
    request = {(uintptr_t)buffer, 16, 512, BLKIO_WRITE, -1};
    sata_submit(&disk, &request);
    assert(request.status == 0 && !port.io_error && headers[0].transferred_size == 512);
    for (bool fast : {false, true})
    {
        for (unsigned behavior : {FinalBusy, FinalDrq})
        {
            setup(behavior);
            accelerated = fast;
            request = {(uintptr_t)buffer, 16, 512, BLKIO_WRITE, -1};
            sata_submit(&disk, &request);
            assert(!request.status && !port.io_error && issued == 1 && headers[0].transferred_size == 512);
        }
    }
    accelerated = false;
    setup();
    request = {(uintptr_t)buffer, 0, 0, BLKIO_WRITE, -1};
    sata_submit(&disk, &request);
    assert(request.status == 0 && issued == 0); // Zero-length data I/O is not a flush.
    setup();
    port.cmd_tables[0] = nullptr;
    assert(sata_flush(&disk) == -EBUSY && issued == 0); // Never allocates at request time.
    puts("AHCI non-data flush, IDENTIFY geometry, final errors, timeouts, DMA quarantine and short I/O passed");
}
