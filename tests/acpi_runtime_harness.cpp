// SPDX-License-Identifier: Apache-2.0
#include <acpi/runtime.h>
#include <acpi/battery.h>
#include <uacpi/acpi.h>
#include <uacpi/kernel_api.h>
#include <uacpi/uacpi.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

thread_local uint64_t           test_flags = 0x202;
static std::atomic<bool>        stopping;
static std::atomic<uint64_t>    clock_offset;
static std::vector<std::thread> threads;
static std::mutex               thread_lock;
static std::mutex               io_lock;
static std::string              serial_log;
static uint32_t                 ports[65536]{};
static uint8_t                  ec_memory[256]{};
static uint8_t                  command, address, phase, busy, output;
static unsigned                 reads, writes, global_checks;
static bool                     timeout_ec, ec_query_pending;
alignas(64) static acpi_facs facs{};
struct Stop
{
};

uint64_t nanoTime()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count() + clock_offset.load();
}

void test_cli()
{
    test_flags &= ~0x200ULL;
}
void test_restore_flags(uint64_t flags)
{
    test_flags = flags;
}
void *get_current_task()
{
    return &test_flags;
}
bool scheduler_is_enabled()
{
    return true;
}

void scheduler_sleep_ns(uint64_t ns)
{
    assert(test_flags & 0x200);
    if (stopping.load()) throw Stop{};
    std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
}

size_t create_kernel_thread(void *entry, void *argument, char *, void *)
{
    std::lock_guard<std::mutex> lock(thread_lock);
    threads.emplace_back([entry, argument] {
        try
        {
            ((void (*)(void *))entry)(argument);
        } catch (const Stop &)
        {
        }
    });
    return threads.size();
}

void write_serial_string(const char *text)
{
    std::lock_guard<std::mutex> lock(io_lock);
    serial_log += text;
    fputs(text, stdout);
    fflush(stdout);
}

int write_serial_fmt(const char *format, ...)
{
    char    buffer[2048];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    write_serial_string(buffer);
    return length;
}

static void firmware_lock_owned()
{
    assert(__atomic_load_n(&facs.global_lock, __ATOMIC_ACQUIRE) & 2);
    ++global_checks;
}

uint8_t inb(uint16_t port)
{
    std::lock_guard<std::mutex> lock(io_lock);
    if (port == 0x66)
    {
        if (timeout_ec) return 2;
        if (busy)
        {
            --busy;
            return 2;
        }
        return (output ? 1 : 0) | (ec_query_pending ? 0x20 : 0);
    }
    if (port == 0x62)
    {
        firmware_lock_owned();
        assert(output);
        output = 0;
        ++reads;
        return command == 0x84 ? 0x42 : ec_memory[address];
    }
    return (uint8_t)ports[port];
}

uint16_t inw(uint16_t port)
{
    std::lock_guard<std::mutex> lock(io_lock);
    return (uint16_t)ports[port];
}

uint32_t inl(uint16_t port)
{
    std::lock_guard<std::mutex> lock(io_lock);
    return ports[port];
}

void outb(uint16_t port, uint8_t value)
{
    std::lock_guard<std::mutex> lock(io_lock);
    if (port == 0x66)
    {
        firmware_lock_owned();
        assert(!busy && (value == 0x80 || value == 0x81 || value == 0x84));
        command = value;
        phase   = 0;
        busy    = 2;
        if (value == 0x84)
        {
            output           = 1;
            ec_query_pending = false;
        }
        return;
    }
    if (port == 0x62)
    {
        firmware_lock_owned();
        assert(!busy);
        if (!phase++)
        {
            address = value;
            if (command == 0x80) output = 1;
        }
        else
        {
            assert(command == 0x81);
            ec_memory[address] = value;
            ++writes;
        }
        busy = 2;
        return;
    }
    ports[port] = value;
}

void outw(uint16_t port, uint16_t value)
{
    std::lock_guard<std::mutex> lock(io_lock);
    if (port == 0x1000)
        ports[port] &= ~value;
    else
        ports[port] = value;
}

void outl(uint16_t port, uint32_t value)
{
    std::lock_guard<std::mutex> lock(io_lock);
    ports[port] = value;
}

static std::vector<uint8_t> read_file(const char *path)
{
    std::ifstream stream(path, std::ios::binary);
    assert(stream.good());
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

static void checksum(void *table, size_t bytes, size_t offset)
{
    auto *data   = (uint8_t *)table;
    data[offset] = 0;
    unsigned sum = 0;
    for (size_t i = 0; i != bytes; ++i)
        sum += data[i];
    data[offset] = (uint8_t)-sum;
}

static void sdt(void *table, size_t bytes, const char *signature)
{
    auto *header = (acpi_sdt_hdr *)table;
    memcpy(header->signature, signature, 4);
    header->length   = bytes;
    header->revision = 6;
    memcpy(header->oemid, "XJ380 ", 6);
    checksum(table, bytes, offsetof(acpi_sdt_hdr, checksum));
}

static uint64_t battery_previous_sample;

static void battery_set(uint64_t field, uint64_t value, uint64_t notification = 0x80)
{
    AcpiBatterySnapshot previous{};
    acpi_battery_get_snapshot(&previous);
    battery_previous_sample = previous.updated_ns;
    uacpi_object *values[] = {uacpi_object_create_integer(field), uacpi_object_create_integer(value),
                             uacpi_object_create_integer(notification)};
    uacpi_object_array arguments{values, 3};
    assert(uacpi_execute(nullptr, "BSET", &arguments) == UACPI_STATUS_OK);
    for (auto *object : values) uacpi_object_unref(object);
}

static AcpiBatterySnapshot battery_wait(bool present, bool valid, unsigned percent = 0, unsigned count = 1)
{
    AcpiBatterySnapshot snapshot{};
    for (unsigned attempt = 0; attempt != 3000; ++attempt)
    {
        acpi_battery_get_snapshot(&snapshot);
        if (snapshot.available && snapshot.updated_ns > battery_previous_sample &&
            snapshot.present == present && snapshot.valid == valid &&
            (!valid || (snapshot.percent == percent && snapshot.battery_count == count)))
            return snapshot;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    fprintf(stderr, "Battery wait: present=%u valid=%u percent=%u count=%u\n", snapshot.present,
            snapshot.valid, snapshot.percent, snapshot.battery_count);
    std::abort();
}

static void battery_checks()
{
    auto first = battery_wait(true, true, 55);
    assert(first.discharging && !first.charging);
    for (unsigned percent : {0, 10, 11, 20, 21, 100})
    {
        battery_set(1, percent);
        battery_wait(true, true, percent);
    }
    battery_set(6, 1, 0x81); // Malformed _BIX falls back to valid _BIF.
    battery_set(1, 35);
    battery_wait(true, true, 35);
    battery_set(2, 200, 0x81); // Percentage uses last-full capacity, not design capacity.
    battery_wait(true, true, 17);
    battery_set(5, 2);
    for (unsigned attempt = 0; attempt != 3000; ++attempt)
    {
        AcpiBatterySnapshot current{};
        acpi_battery_get_snapshot(&current);
        if (current.charging && !current.discharging) break;
        assert(attempt != 2999);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    battery_set(0, 0);
    battery_wait(false, false);
    battery_set(0, 1);
    battery_set(1, 0xFFFFFFFF);
    battery_wait(true, false);
    battery_set(1, 35);
    battery_set(2, 0, 0x81);
    battery_wait(true, false);
    battery_set(2, 100, 0x81);
    battery_wait(true, true, 35);
    battery_set(6, 2, 0x81); // Both static information packages are malformed.
    battery_wait(true, false);
    battery_set(6, 3);
    battery_wait(true, false); // Malformed dynamic status must not become 0%.
    battery_set(6, 0);
    battery_set(1, 50);
    battery_set(3, 1, 0x81);
    battery_set(4, 0xFFFFFFFF, 0x81);
    battery_wait(true, true, 50); // A single charge-unit battery needs no voltage conversion.
    battery_set(7, 1);
    battery_wait(true, false); // Aggregation needs the unknown battery's voltage.
    battery_set(4, 11000, 0x81);
    battery_set(8, 0);
    battery_wait(true, true, 16, 2); // 550 / (1100 + 2200), rather than mean(50%, 0%).
    battery_set(3, 0, 0x81);
    battery_wait(true, true, 2, 2); // Mixed mWh/mAh units: 50 / (100 + 2200).
    battery_set(7, 0);
    battery_set(1, 300);
    battery_wait(true, true, 100); // Firmware overfull readings are clamped.
    battery_set(2, 0xFFFFFFFE, 0x81);
    battery_set(1, 0x7FFFFFFF);
    battery_set(3, 1, 0x81);
    battery_set(4, 0xFFFFFFFE, 0x81);
    battery_wait(true, true, 50); // Percentage arithmetic must not overflow.
    battery_set(7, 1);
    battery_set(9, 0xFFFFFFFE, 0x81);
    battery_set(11, 0xFFFFFFFE, 0x81);
    battery_wait(true, false); // Capacity sum overflow is unknown, not a wrapped percentage.
    battery_set(7, 0);
    battery_set(0, 2);
    battery_wait(true, false); // Failed _STA preserves a known battery's presence.
    battery_set(0, 1);
    battery_wait(true, true, 50);
    battery_set(12, 350);
    bool running = false;
    for (unsigned attempt = 0; attempt != 3000; ++attempt)
    {
        uint64_t value = 0;
        assert(uacpi_eval_simple_integer(nullptr, "BRUN", &value) == UACPI_STATUS_OK);
        if (value) { running = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(running);
    assert(acpi_battery_stop()); // Drain an in-flight AML Sleep, before the S5 preparation below.
    uint64_t before = 0, after = 0;
    assert(uacpi_eval_simple_integer(nullptr, "BCNT", &before) == UACPI_STATUS_OK);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    assert(uacpi_eval_simple_integer(nullptr, "BCNT", &after) == UACPI_STATUS_OK && before == after);
    clock_offset = 31000000000ULL;
    AcpiBatterySnapshot stale{};
    acpi_battery_get_snapshot(&stale);
    assert(stale.present && !stale.valid);
    char text[256];
    size_t length = acpi_battery_format_status(text, sizeof(text));
    assert(length == strlen(text) && strstr(text, "state=unknown\n") && strstr(text, "capacity_percent=-1\n"));
    char small[2] = {'x', 'x'};
    assert(acpi_battery_format_status(small, sizeof(small)) == 1 && small[1] == '\0');
    assert(acpi_battery_format_status(nullptr, 0) == 0);
    clock_offset = 0;
    puts("Battery AML: thresholds, BIX/BIF, presence, notifications, invalid/stale data, "
         "energy aggregation and S5 drain PASS");
}

int main(int argc, char **argv)
{
    assert(argc == 4 || argc == 5);
    std::string scenario = argv[3];
    auto        dsdt     = read_file(argv[1]);
    auto        ssdt     = read_file(argv[2]);
    auto        battery  = argc == 5 ? read_file(argv[4]) : std::vector<uint8_t>{};
    memcpy(facs.signature, "FACS", 4);
    facs.length  = sizeof(facs);
    facs.version = 2;
    acpi_fadt fadt{};
    fadt.x_dsdt          = (uintptr_t)dsdt.data();
    fadt.x_firmware_ctrl = (uintptr_t)&facs;
    fadt.pm1a_evt_blk    = 0x1000;
    fadt.pm1a_cnt_blk    = 0x1004;
    fadt.pm1_evt_len     = 4;
    fadt.pm1_cnt_len     = 2;
    fadt.sci_int         = 9;
    sdt(&fadt, sizeof(fadt), "FACP");
    std::vector<uint8_t> ecdt(sizeof(acpi_ecdt) + sizeof("\\_SB.EC0"));
    auto                *ec = (acpi_ecdt *)ecdt.data();
    ec->ec_data             = {1, 8, 0, 1, 0x62};
    ec->ec_control          = {1, 8, 0, 1, 0x66};
    memcpy(ec->ec_id, "\\_SB.EC0", sizeof("\\_SB.EC0"));
    sdt(ec, ecdt.size(), "ECDT");
    unsigned             entries = scenario == "ecdt" || !battery.empty() ? 3 : 2;
    std::vector<uint8_t> xsdt(sizeof(acpi_sdt_hdr) + entries * sizeof(uint64_t));
    uint64_t             addresses[] = {(uintptr_t)&fadt, (uintptr_t)ssdt.data(), (uintptr_t)ec};
    if (!battery.empty()) addresses[2] = (uintptr_t)battery.data();
    memcpy(xsdt.data() + sizeof(acpi_sdt_hdr), addresses, entries * 8);
    sdt(xsdt.data(), xsdt.size(), "XSDT");
    acpi_rsdp rsdp{};
    memcpy(rsdp.signature, "RSD PTR ", 8);
    rsdp.revision  = 2;
    rsdp.length    = sizeof(rsdp);
    rsdp.xsdt_addr = (uintptr_t)xsdt.data();
    checksum(&rsdp, 20, offsetof(acpi_rsdp, checksum));
    checksum(&rsdp, sizeof(rsdp), offsetof(acpi_rsdp, extended_checksum));
    BOOT_CONFIG boot{};
    boot.FADT        = (uintptr_t)&fadt;
    boot.acpi_rsdp   = (uintptr_t)&rsdp;
    boot.boot_flags  = BOOT_FLAG_ACPI_ROOT;
    ports[0x1004]    = 1; // Firmware has already enabled ACPI mode.
    ec_memory[0x21]  = scenario == "pts-failure" ? 0 : 0x5A;
    timeout_ec       = scenario == "ec-timeout";
    ec_query_pending = scenario == "query";
    if (scenario == "old-loader") boot.boot_flags = 0;
    acpi_runtime_start(&boot);
    if (scenario == "battery") battery_checks();
    if (scenario == "query")
    {
        bool delivered = false;
        for (unsigned i = 0; i != 2000; ++i)
        {
            {
                std::lock_guard<std::mutex> lock(io_lock);
                delivered = ports[0x700] == 0x42;
            }
            if (delivered) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        assert(delivered);
    }
    uint16_t a = 0, b = 0;
    auto     prepared = acpi_runtime_prepare_s5(&a, &b);
    if (scenario == "old-loader")
        assert(prepared == AcpiSleepPreparation::Unavailable && threads.empty());
    else if (scenario == "pts-failure" || scenario == "ec-timeout")
    {
        assert(prepared == AcpiSleepPreparation::Failed);
        assert(acpi_runtime_prepare_s5(&a, &b) == AcpiSleepPreparation::Failed);
        uint64_t count = 0;
        assert(uacpi_eval_simple_integer(nullptr, "PCNT", &count) == UACPI_STATUS_OK && count == 1);
        if (scenario == "ec-timeout") assert(ports[0x700] != 0x55 && !writes);
    }
    else
    {
        assert(prepared == AcpiSleepPreparation::Ready && a == 5 << 10 && b == 6 << 10);
        assert(ports[0x700] == 0x55 && ec_memory[0x20] == 0xA5 && reads && writes && global_checks);
        uint64_t count = 0;
        assert(uacpi_eval_simple_integer(nullptr, "PCNT", &count) == UACPI_STATUS_OK && count == 1);
        assert(acpi_runtime_prepare_s5(&a, &b) == AcpiSleepPreparation::Ready);
        assert(uacpi_eval_simple_integer(nullptr, "PCNT", &count) == UACPI_STATUS_OK && count == 1);
    }
    if (scenario != "old-loader") uacpi_state_reset();
    stopping = true;
    for (auto &thread : threads)
        thread.join();
    puts(serial_log.c_str());
    printf("Scenario %s passed.\n", scenario.c_str());
}
