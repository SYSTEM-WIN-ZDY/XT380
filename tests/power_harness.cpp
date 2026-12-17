// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "power_under_test.cpp"
#include "power_acpi.h"
#include "power_pci.h"

uint64_t                  test_cr3, test_flags;
uint64_t                  unmapped_page;
bool                      test_bsp;
static uint32_t           io_values[65536], io_w1c[65536];
static unsigned           elapsed_ms, mode_ready_ms;
static bool               mode_requested;
static page_table_t       page_table;
static constexpr uint64_t original_entry = 0x33007, firmware_entry = 0x44003;
static unsigned           reloads, resets, capsules, finishes;
static size_t             cache_flush_write_count;
static EFI_RESET_TYPE     last_reset;
static bool               hypervisor;
static bool               expect_wake_prepared;
static AcpiSleepPreparation aml_preparation = AcpiSleepPreparation::Unavailable;
static unsigned           preparation_calls;
static unsigned           pci_count, pci_reads;
static uint32_t           pci_config[4][64];
pci_device_t             *pci_devices[PCI_DEVICE_MAX];
struct PciWrite
{
    uint32_t slot, offset, value;
};
static std::vector<PciWrite> pci_writes;

uint32_t get_pci_num()
{
    return pci_count;
}

uint32_t pci_read(uint32_t, uint32_t slot, uint32_t, uint32_t, uint32_t offset)
{
    assert(slot < 4 && !(offset & 3) && offset < 256);
    ++pci_reads;
    return pci_config[slot][offset / 4];
}

static void fake_pci_write(uint32_t, uint32_t slot, uint32_t, uint32_t, uint32_t offset, uint32_t value)
{
    assert(slot < 4 && offset >= 0x44 && offset <= 0xFC && !(offset & 3));
    pci_writes.push_back({slot, offset, value});
    pci_config[slot][offset / 4] = value & ~0x8000u;
}

static uint32_t legacy_pci_read(uint32_t b, uint32_t d, uint32_t f, uint32_t s, uint32_t o)
{
    return pci_read(b, d, f, s, o);
}
static char        vendor[12];
static std::string log_text;
struct IoWrite
{
    unsigned width, port, value;
};
static std::vector<IoWrite> writes;

AcpiSleepPreparation acpi_runtime_prepare_s5(uint16_t *a, uint16_t *b)
{
    if (expect_wake_prepared && !preparation_calls) assert(finishes == 0 && (test_flags & 0x200));
    ++preparation_calls;
    if (aml_preparation == AcpiSleepPreparation::Ready) { *a = 5 << 10; *b = 6 << 10; }
    return aml_preparation;
}
struct Halted
{
};

void test_reload_cr3(uint64_t value)
{
    assert(value == test_cr3 && !(test_flags & 0x200));
    ++reloads;
}

void test_cli()
{
    test_flags &= ~0x200ULL;
}

void test_sti()
{
    test_flags |= 0x200;
}

void test_restore_flags(uint64_t flags)
{
    assert(page_table.entries[0].value == original_entry);
    test_flags = flags;
}

void test_cache_flush()
{
    assert(!(test_flags & 0x200));
    cache_flush_write_count = writes.size();
}

[[noreturn]] void test_halt()
{
    assert(!(test_flags & 0x200));
    throw Halted{};
}

void asm_cpuid(uint32_t leaf, uint32_t, uint32_t *eax, uint32_t *ebx, uint32_t *ecx, uint32_t *edx)
{
    *eax = *ebx = *ecx = *edx = 0;
    if (leaf == 1)
        *ecx = hypervisor ? 1u << 31 : 0;
    else if (leaf == 0x40000000)
    {
        assert(hypervisor);
        *eax = 0x40000001;
        memcpy(ebx, vendor, 4);
        memcpy(ecx, vendor + 4, 4);
        memcpy(edx, vendor + 8, 4);
    }
}

void outb(uint16_t port, uint8_t value)
{
    writes.push_back({8, port, value});
    io_values[port] = (value & ~io_w1c[port]) | (io_values[port] & io_w1c[port] & ~value);
    if (port == 0xB2 && value == 0xA1) mode_requested = true;
}

void outw(uint16_t port, uint16_t value)
{
    writes.push_back({16, port, value});
    io_values[port] = (value & ~io_w1c[port]) | (io_values[port] & io_w1c[port] & ~value);
}

void outl(uint16_t port, uint32_t value)
{
    writes.push_back({32, port, value});
    io_values[port] = (value & ~io_w1c[port]) | (io_values[port] & io_w1c[port] & ~value);
}

uint8_t inb(uint16_t port)
{
    return (uint8_t)io_values[port];
}

uint16_t inw(uint16_t port)
{
    return (uint16_t)io_values[port];
}

uint32_t inl(uint16_t port)
{
    return io_values[port];
}

void delay_ms_hp(uint64_t value)
{
    elapsed_ms += value;
    if (mode_requested && mode_ready_ms && elapsed_ms >= mode_ready_ms) io_values[0x1004] |= 1;
}

void write_serial_string(const char *text)
{
    log_text += text;
}

int write_serial_fmt(const char *format, ...)
{
    char    buffer[512];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    log_text += buffer;
    return length;
}

int ext4fs_finish_all()
{
    assert(test_flags & 0x200);
    assert(page_table.entries[0].value == original_entry);
    ++finishes;
    return 0;
}

static void EFIAPI reset(EFI_RESET_TYPE type, EFI_STATUS status, UINTN bytes, void *data)
{
    assert(!(test_flags & 0x200));
    assert(page_table.entries[0].value == firmware_entry);
    assert(status == EFI_SUCCESS && !bytes && !data);
    if (expect_wake_prepared)
    {
        assert(finishes == 1 && io_values[0x1002] == 0x4101 && io_values[0x1022] == 0xFF);
        if (pci_count) assert(pci_writes.size() == 1 && pci_config[0][0x44 / 4] == 3);
    }
    ++resets;
    last_reset = type;
}

static EFI_STATUS EFIAPI capsule(EFI_CAPSULE_HEADER **, UINTN, EFI_PHYSICAL_ADDRESS)
{
    ++capsules;
    return EFI_UNSUPPORTED;
}

static void initial(const char *hypervisor_vendor = nullptr)
{
    page_table                    = {};
    page_table.entries[0].value   = original_entry;
    page_table.entries[256].value = firmware_entry;
    test_cr3                      = (uint64_t)&page_table;
    test_flags                    = 0x202;
    reloads = resets = capsules = finishes = 0;
    writes.clear();
    memset(io_values, 0, sizeof(io_values));
    memset(io_w1c, 0, sizeof(io_w1c));
    unmapped_page = 0;
    test_bsp = true;
    elapsed_ms = mode_ready_ms = 0;
    cache_flush_write_count    = 0;
    mode_requested             = false;
    pci_count = pci_reads = 0;
    memset(pci_devices, 0, sizeof(pci_devices));
    memset(pci_config, 0, sizeof(pci_config));
    pci_writes.clear();
    log_text.clear();
    hypervisor           = hypervisor_vendor != nullptr;
    expect_wake_prepared = false;
    aml_preparation = AcpiSleepPreparation::Unavailable;
    preparation_calls = 0;
    memset(vendor, 0, sizeof(vendor));
    if (hypervisor_vendor) memcpy(vendor, hypervisor_vendor, sizeof(vendor));
}

static EFI_RUNTIME_SERVICES valid_runtime()
{
    EFI_RUNTIME_SERVICES runtime{};
    runtime.Hdr.Signature  = EFI_RUNTIME_SERVICES_SIGNATURE;
    runtime.Hdr.HeaderSize = sizeof(runtime);
    auto reset_pointer     = reset;
    auto capsule_pointer   = capsule;
    // Populate the firmware's standard slots, independently of the header.
    memcpy((uint8_t *)&runtime + 0x68, &reset_pointer, sizeof(reset_pointer));
    memcpy((uint8_t *)&runtime + 0x70, &capsule_pointer, sizeof(capsule_pointer));
    return runtime;
}

static void runtime_guards()
{
    EFI_SYSTEM_TABLE system{};
    for (EFI_RESET_TYPE type : {EfiResetShutdown, EfiResetCold})
    {
        for (uint64_t flags : {0x202ULL, 0x2ULL})
        {
            initial();
            EFI_RUNTIME_SERVICES runtime = valid_runtime();
            system.RuntimeServices       = &runtime;
            test_flags                   = flags;
            try_efi_reset(&system, type);
            assert(resets == 1 && !capsules && last_reset == type);
            assert(test_flags == flags && reloads == 2);
            assert(page_table.entries[0].value == original_entry);
            assert(log_text.find("returned unexpectedly") != std::string::npos);
        }
    }

    for (unsigned failure = 0; failure != 7; ++failure)
    {
        initial();
        EFI_RUNTIME_SERVICES runtime = valid_runtime();
        system.RuntimeServices       = &runtime;
        EFI_SYSTEM_TABLE *pointer    = &system;
        switch (failure)
        {
        case 0: pointer = nullptr; break;
        case 1: system.RuntimeServices = nullptr; break;
        case 2: runtime.Hdr.Signature = 0; break;
        case 3: runtime.Hdr.HeaderSize = 0x68; break;
        case 4: runtime.ResetSystem = nullptr; break;
        case 5:
            page_table.entries[256].value = 0;
            pointer                       = (EFI_SYSTEM_TABLE *)1; // Must never be dereferenced without a map.
            break;
        case 6:
            test_cr3 = 0;
            pointer  = (EFI_SYSTEM_TABLE *)1;
            break;
        }
        try_efi_reset(pointer, EfiResetShutdown);
        assert(!resets && !capsules && writes.empty());
        assert(test_flags == 0x202 && reloads == (failure < 5 ? 2u : 0u));
        assert(page_table.entries[0].value == original_entry);
        assert(log_text.find("skipped") != std::string::npos);
    }

    initial();
    EFI_RUNTIME_SERVICES runtime = valid_runtime();
    runtime.Hdr.HeaderSize       = 0x70; // The complete ResetSystem slot is sufficient.
    system.RuntimeServices       = &runtime;
    try_efi_reset(&system, EfiResetShutdown);
    assert(resets == 1 && !capsules);
}

static void virtual_port_policy()
{
    BOOT_CONFIG boot{};
    const char *unsupported_vendors[] = {nullptr, "VMwareVMware", "Microsoft Hv", "UnknownVm123"};
    for (const char *unsupported : unsupported_vendors)
    {
        for (int qemu_hint : {0, 1})
        {
            initial(unsupported);
            boot.is_qemu = qemu_hint;
            poweroff_fallback(&boot);
            assert(writes.empty());
            qemu_poweroff_fallback();
            vmware_poweroff_fallback();
            assert(writes.empty());
        }
    }
    for (const char *qemu : {"TCGTCGTCGTCG", "KVMKVMKVM\0\0\0"})
    {
        initial(qemu);
        boot.is_qemu = 1;
        poweroff_fallback(&boot);
        assert(writes.size() == 2);
        assert(writes[0].width == 16 && writes[0].port == 0x604 && writes[0].value == 0x2000);
        assert(writes[1].width == 16 && writes[1].port == 0xB004 && writes[1].value == 0x2000);
        initial(qemu);
        boot.is_qemu = 0;
        poweroff_fallback(&boot);
        assert(writes.empty());
    }
    initial("VBoxVBoxVBox");
    boot.is_qemu = 0;
    poweroff_fallback(&boot);
    assert(writes.size() == 1);
    assert(writes[0].width == 16 && writes[0].port == 0x4004 && writes[0].value == 0x3400);

    initial();
    poweroff_fallback(nullptr);
    assert(writes.empty());
}

static void shutdown_failure_halts()
{
    initial();
    EFI_RUNTIME_SERVICES runtime = valid_runtime();
    EFI_SYSTEM_TABLE     system{};
    system.RuntimeServices = &runtime;
    BOOT_CONFIG boot{};
    try
    {
        power_shutdown(&system, &boot);
        __builtin_unreachable();
    } catch (const Halted &)
    {
    }
    assert(finishes == 1 && resets == 1 && !capsules && writes.empty());
    assert(last_reset == EfiResetShutdown && page_table.entries[0].value == original_entry);
    assert(log_text.find("ResetSystem(shutdown)") < log_text.find("returned unexpectedly"));
    assert(log_text.find("system halted") != std::string::npos);
}

static void table_checksum(void *table, size_t bytes)
{
    auto *header     = (ACPI_TABLE_HEADER *)table;
    header->length   = bytes;
    header->Checksum = 0;
    uint8_t sum      = 0;
    for (size_t i = 0; i < bytes; ++i)
        sum += ((uint8_t *)table)[i];
    header->Checksum = (uint8_t)-sum;
}

static FixedAcpiDescriptionTable valid_fadt()
{
    FixedAcpiDescriptionTable fadt{};
    memcpy(fadt.h.sign, "FACP", 4);
    fadt.h.version    = 5;
    fadt.pm1a_cnt_blk = 0x1004;
    fadt.pm1_cnt_len  = 2;
    fadt.pm1a_evt_blk = 0x1000;
    fadt.pm1_evt_len  = 4;
    fadt.gpe0_blk     = 0x1020;
    fadt.gpe0_blk_len = 4;
    fadt.smi_cmd      = 0xB2;
    fadt.acpi_enable  = 0xA1;
    table_checksum(&fadt, sizeof(fadt));
    return fadt;
}

static void fixed_register_preparation()
{
    initial();
    auto fadt  = valid_fadt();
    fadt.flags = ACPI_FADT_PCIE_WAKE;
    table_checksum(&fadt, sizeof(fadt));
    BOOT_CONFIG           boot{(uint64_t)&fadt, 0};
    AcpiShutdownRegisters registers{};
    io_values[0x1004] = 1;
    io_values[0x1000] = 0xC500;
    io_w1c[0x1000]    = 0xFFFF;
    io_values[0x1002] = 0x0501; // Power button, RTC and timer enables.
    io_values[0x1020] = 0x85;
    io_values[0x1021] = 0x42;
    io_w1c[0x1020] = io_w1c[0x1021] = 0xFF;
    io_values[0x1022] = io_values[0x1023] = 0xFF;
    assert(acpi_prepare_shutdown(&boot, &registers));
    assert(!elapsed_ms && !mode_requested);
    assert(io_values[0x1004] == 1);
    assert(io_values[0x1002] == 0x4101); // PCI wake disabled, power button retained.
    assert(io_values[0x1000] == 0x0100); // Unrelated power-button status retained.
    assert(!io_values[0x1020] && !io_values[0x1021]);
    assert(io_values[0x1022] == 0xFF && io_values[0x1023] == 0xFF);
    assert(writes.size() == 4);

    initial();
    fadt.flags |= ACPI_FADT_CONTROL_POWER_BUTTON;
    table_checksum(&fadt, sizeof(fadt));
    io_values[0x1004] = 1;
    io_values[0x1020] = 0x11;
    io_values[0x1022] = 0x22;
    assert(acpi_prepare_shutdown(&boot, &registers));
    assert(io_values[0x1020] == 0x11 && io_values[0x1022] == 0x22 && writes.size() == 2);

    initial();
    mode_ready_ms = 20;
    assert(acpi_prepare_shutdown(&boot, &registers));
    assert(mode_requested && elapsed_ms == 20 && io_values[0x1004] == 1);
    assert(writes[0].port == 0xB2 && writes[0].width == 8 && writes[0].value == 0xA1);

    initial();
    assert(!acpi_prepare_shutdown(&boot, &registers));
    assert(mode_requested && elapsed_ms == 3000 && writes.size() == 1);
    assert(!io_values[0x1002]); // Timeout cannot proceed to wake or sleep writes.
    initial();
    test_bsp = false;
    assert(!acpi_prepare_shutdown(&boot, &registers) && writes.empty() && !elapsed_ms);
    io_values[0x1004] = 1;
    assert(acpi_prepare_shutdown(&boot, &registers) && !mode_requested);
}

static void fadt_lengths_and_gas()
{
    initial();
    auto    fadt = valid_fadt();
    uint8_t legacy[116];
    memcpy(legacy, &fadt, sizeof(legacy));
    table_checksum(legacy, sizeof(legacy));
    BOOT_CONFIG           boot{(uint64_t)legacy, 0};
    AcpiShutdownRegisters registers{};
    assert(acpi_shutdown_registers(&boot, &registers));
    assert(registers.control[0].address == 0x1004 && registers.control[0].bytes == 2);
    uint16_t a, b;
    assert(!acpi_get_s5_sleep_types((const FixedAcpiDescriptionTable *)legacy, &a, &b));

    fadt.x_pm1a_cnt_blk = {1, 16, 0, 2, 0x2004};
    fadt.pm1_cnt_len    = 4;
    table_checksum(&fadt, sizeof(fadt));
    boot.FADT = (uint64_t)&fadt;
    assert(acpi_shutdown_registers(&boot, &registers));
    assert(registers.control[0].address == 0x2004 && registers.control[0].bytes == 2);
    uint32_t mmio_control = 1;
    fadt.x_pm1a_cnt_blk   = {0, 32, 0, 3, (uint64_t)&mmio_control};
    table_checksum(&fadt, sizeof(fadt));
    assert(acpi_shutdown_registers(&boot, &registers));
    assert(acpi_power_read(registers.control[0]) == 1);
    acpi_power_write(registers.control[0], 0xAABB0001);
    assert(mmio_control == 0xAABB0001 && writes.empty());

    for (unsigned invalid = 0; invalid != 8; ++invalid)
    {
        initial();
        fadt = valid_fadt();
        switch (invalid)
        {
        case 0: fadt.h.sign[0] = 'X'; break;
        case 1: fadt.pm1a_cnt_blk = 0xFFFF; break;
        case 2: fadt.gpe0_blk_len = 3; break;
        case 3: fadt.gpe0_blk = 0xFFFF; break;
        case 4: fadt.x_pm1a_cnt_blk = {2, 16, 0, 2, 0x2004}; break;
        case 5: fadt.x_pm1a_cnt_blk = {1, 16, 1, 2, 0x2004}; break;
        case 6: fadt.x_pm1a_cnt_blk = {1, 16, 0, 3, 0x2004}; break;
        case 7: fadt.pm1a_cnt_blk = 0; break;
        }
        table_checksum(&fadt, sizeof(fadt));
        assert(!acpi_prepare_shutdown(&boot, &registers) && writes.empty());
    }
    initial();
    fadt             = valid_fadt();
    fadt.h.Checksum ^= 1;
    assert(!acpi_prepare_shutdown(&boot, &registers) && writes.empty());
    fadt          = valid_fadt();
    fadt.h.length = 4097;
    assert(!acpi_prepare_shutdown(&boot, &registers) && writes.empty());
}

static void reduced_registers()
{
    initial();
    auto fadt  = valid_fadt();
    fadt.flags = ACPI_FADT_HW_REDUCED;
    // Reserved legacy fields are deliberately invalid on a reduced platform.
    fadt.pm1a_cnt_blk = fadt.gpe0_blk = 0xFFFF;
    fadt.pm1_cnt_len = fadt.gpe0_blk_len = 1;
    fadt.sleep_control_reg               = {1, 8, 0, 1, 0x1104};
    fadt.sleep_status_reg                = {1, 8, 0, 1, 0x1108};
    table_checksum(&fadt, sizeof(fadt));
    BOOT_CONFIG           boot{(uint64_t)&fadt, 0};
    AcpiShutdownRegisters registers{};
    assert(acpi_prepare_shutdown(&boot, &registers));
    assert(registers.reduced && writes.empty() && !mode_requested);
    table_checksum(&fadt, 244);
    assert(!acpi_prepare_shutdown(&boot, &registers) && writes.empty());
}

static void s5_entry_and_bounds()
{
    initial();
    auto fadt = valid_fadt();
    struct DsdtFixture
    {
        ACPI_TABLE_HEADER h;
        uint8_t           aml[14];
    } __attribute__((packed));
    DsdtFixture dsdt{};
    memcpy(dsdt.h.sign, "DSDT", 4);
    const uint8_t package[] = {0x08, '\\', '_', 'S', '5', '_', 0x12, 6, 2, 0x0A, 5, 0x0A, 6};
    memcpy(dsdt.aml, package, sizeof(package));
    table_checksum(&dsdt, sizeof(dsdt));
    fadt.x_dsdt       = (uint64_t)&dsdt;
    fadt.pm1b_cnt_blk = 0x1014;
    table_checksum(&fadt, sizeof(fadt));
    BOOT_CONFIG boot{(uint64_t)&fadt, 0};
    io_values[0x1004] = 0x4207; // SCI_EN, BM_RLD, GBL_RLS and unrelated bits.
    io_values[0x1014] = 0x0103;
    assert(acpi_poweroff(&boot));
    assert(test_flags == 0x202 && cache_flush_write_count == writes.size() - 2);
    const auto &a_type  = writes[writes.size() - 4];
    const auto &b_type  = writes[writes.size() - 3];
    const auto &a_sleep = writes[writes.size() - 2];
    const auto &b_sleep = writes[writes.size() - 1];
    assert(a_type.width == 16 && a_type.port == 0x1004 && a_type.value == 0x5603);
    assert(b_type.width == 16 && b_type.port == 0x1014 && b_type.value == 0x1903);
    assert(a_sleep.value == (a_type.value | 0x2000) && b_sleep.value == (b_type.value | 0x2000));

    for (unsigned invalid = 0; invalid != 6; ++invalid)
    {
        initial();
        memcpy(dsdt.aml, package, sizeof(package));
        switch (invalid)
        {
        case 0: dsdt.aml[7] = 0x3F; break; // PkgLength escapes the table.
        case 1: dsdt.aml[7] = 3; break;    // First integer escapes its package.
        case 2: dsdt.aml[8] = 1; break;    // Only one element is declared.
        case 3: dsdt.aml[10] = 8; break;   // Sleep type is only three bits.
        case 4: dsdt.aml[9] = 0x0E; break; // Truncated QWord integer.
        case 5: dsdt.aml[7] = 0xC0; break; // Missing multi-byte PkgLength payload.
        }
        table_checksum(&dsdt, sizeof(dsdt));
        io_values[0x1004] = 1;
        assert(!acpi_poweroff(&boot) && writes.empty());
    }
    initial();
    memcpy(dsdt.aml, package, sizeof(package));
    table_checksum(&dsdt, sizeof(dsdt));
    dsdt.h.Checksum ^= 1;
    assert(!acpi_poweroff(&boot) && writes.empty());

    initial();
    table_checksum(&dsdt, sizeof(dsdt));
    fadt.flags             = ACPI_FADT_HW_REDUCED;
    fadt.sleep_control_reg = {1, 8, 0, 1, 0x1104};
    fadt.sleep_status_reg  = {1, 8, 0, 1, 0x1108};
    table_checksum(&fadt, sizeof(fadt));
    io_values[0x1104] = 0xC3;
    io_values[0x1108] = 0x80;
    io_w1c[0x1108]    = 0xFF;
    assert(acpi_poweroff(&boot));
    assert(writes.size() == 3 && writes[0].port == 0x1108 && writes[0].value == 0x80);
    assert(writes[1].width == 8 && writes[1].port == 0x1104 && writes[1].value == 0xD7);
    assert(writes[2].port == 0x1104 && writes[2].value == 0xF7);
    assert(cache_flush_write_count == 2 && test_flags == 0x202);
}

static void wake_preparation_precedes_firmware()
{
    initial();
    auto fadt  = valid_fadt();
    fadt.flags = ACPI_FADT_PCIE_WAKE;
    table_checksum(&fadt, sizeof(fadt));
    BOOT_CONFIG          boot{(uint64_t)&fadt, 0};
    EFI_RUNTIME_SERVICES runtime = valid_runtime();
    EFI_SYSTEM_TABLE     system{};
    system.RuntimeServices = &runtime;
    io_values[0x1004]      = 1;
    io_values[0x1002]      = 0x0501;
    io_values[0x1022]      = 0xFF;
    pci_device_op_t ops{pci_read, fake_pci_write};
    pci_device_t    network{};
    network.op               = &ops;
    network.class_code       = 0x020000;
    network.capability_point = 0x40;
    pci_devices[0]           = &network;
    pci_count                = 1;
    pci_config[0][0x40 / 4]  = 0x08000001;
    pci_config[0][0x44 / 4]  = 0x8103;
    expect_wake_prepared     = true;
    aml_preparation         = AcpiSleepPreparation::Ready;
    try
    {
        power_shutdown(&system, &boot);
    } catch (const Halted &)
    {
    }
    assert(resets == 1 && finishes == 1 && last_reset == EfiResetShutdown);
    assert(preparation_calls == 2);
}

static void aml_failure_cannot_bypass_preparation()
{
    initial();
    auto fadt = valid_fadt();
    BOOT_CONFIG boot{(uint64_t)&fadt, 0};
    io_values[0x1004] = 1;
    aml_preparation = AcpiSleepPreparation::Failed;
    assert(!acpi_poweroff(&boot) && writes.empty());
    aml_preparation = AcpiSleepPreparation::Ready;
    assert(acpi_poweroff(&boot)); // Uses evaluated types, even without a constant DSDT package.
    assert((writes.back().value & (7 << 10)) == (5 << 10));
}

static void pci_pme_policy()
{
    initial();
    pci_device_op_t ops{pci_read, fake_pci_write};
    pci_device_t    devices[4]{};
    for (unsigned i = 0; i != 4; ++i)
    {
        devices[i].slot             = i;
        devices[i].class_code       = i == 1 ? 0x0C0330 : i == 2 ? 0x010601 : 0x020000;
        devices[i].capability_point = 0x40;
        devices[i].op               = &ops;
        pci_devices[i]              = &devices[i];
        pci_config[i][1]            = 0xF00D0007; // Command/Status must remain untouched.
        pci_config[i][0x40 / 4]     = 0x4805;
        pci_config[i][0x48 / 4]     = 0x08000001;
        pci_config[i][0x4C / 4]     = 0xA55A8103;
    }
    pci_count               = 4;
    pci_config[3][0x40 / 4] = 0x4005; // Cycle, no PM capability.
    power_prepare_pci_wake();
    assert(pci_writes.size() == 2);
    for (unsigned i = 0; i != 2; ++i)
    {
        assert(pci_writes[i].slot == i && pci_writes[i].offset == 0x4C && pci_writes[i].value == 0xA55A8003);
        assert(pci_config[i][0x4C / 4] == 0xA55A0003);
    }
    for (unsigned i = 0; i != 4; ++i)
        assert(pci_config[i][1] == 0xF00D0007);
    assert(pci_config[2][0x4C / 4] == 0xA55A8103 && pci_config[3][0x4C / 4] == 0xA55A8103);
    assert(pci_reads <= 8);

    for (unsigned invalid = 0; invalid != 6; ++invalid)
    {
        initial();
        devices[0].op               = &ops;
        devices[0].capability_point = 0x40;
        pci_devices[0]              = &devices[0];
        pci_count                   = PCI_DEVICE_MAX + 1; // Bounded even if the count is corrupt.
        pci_config[0][0x40 / 4]     = 0x08000001;
        pci_config[0][0x44 / 4]     = 0x8103;
        pci_device_op_t legacy{legacy_pci_read, fake_pci_write};
        switch (invalid)
        {
        case 0: devices[0].capability_point = 0x41; break;
        case 1:
            devices[0].capability_point = 0xFC;
            pci_config[0][63]           = 0x08000001;
            break;
        case 2: pci_config[0][0x40 / 4] = 0xFF05; break;
        case 3: pci_config[0][0x40 / 4] = 1; break; // No PME support.
        case 4: pci_config[0][0x44 / 4] = ~uint32_t(0); break;
        case 5: devices[0].op = &legacy; break;
        }
        power_prepare_pci_wake();
        assert(pci_writes.empty() && pci_reads <= 2);
    }
}

int main()
{
    runtime_guards();
    virtual_port_policy();
    shutdown_failure_halts();
    fixed_register_preparation();
    fadt_lengths_and_gas();
    reduced_registers();
    s5_entry_and_bounds();
    wake_preparation_precedes_firmware();
    aml_failure_cannot_bypass_preparation();
    pci_pme_policy();
}
