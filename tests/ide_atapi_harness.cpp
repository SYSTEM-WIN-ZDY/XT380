// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ide/ide.h>
#include <vector>

enum Mode
{
    Optical12,
    Optical16,
    UnitAttention,
    NoMedium,
    BadCapacity,
    BadPacketSize,
    SplitPhase,
    OddPhase,
    ShortData,
    OversizedPhase,
    WrongDirection,
    BusyTimeout,
    CommandError,
    LateCommandError,
    Ata
};
enum Phase
{
    Idle,
    Identify,
    Command,
    Data,
    AtaWrite
};
static Mode                 mode;
static Phase                phase;
static uint8_t              registers[8];
static uint8_t              status;
static uint8_t              reason;
static unsigned             words;
static unsigned             packets;
static unsigned             reads;
static unsigned             writes;
static unsigned             delays;
static unsigned             bulk_calls, scalar_data_words;
static bool                 inside_bulk;
static bool                 attention_seen;
static bool                 irq_disabled;
static std::vector<uint8_t> command;
static std::vector<uint8_t> reply;
static size_t               cursor;
static size_t               phase_end;
static constexpr uint16_t   base = IDE_SECONDARY_DATA_PORT;

static void store_be32(uint8_t *buffer, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        buffer[i] = uint8_t(value >> (24 - 8 * i));
}

static uint8_t inb(uint16_t port)
{
    if (port == base + 0x206)
    {
        ++delays;
        return status;
    }
    assert(port >= base && port <= base + 7);
    unsigned reg = port - base;
    if (reg == 7) return status;
    if (phase == Command && reg == 2) return 1;
    if (phase == Data)
    {
        if (reg == 2) return mode == WrongDirection ? 0 : 2;
        size_t bytes = phase_end - cursor;
        if (mode == OversizedPhase && command[0] == 0xa8) bytes = 2050;
        if (reg == 4) return uint8_t(bytes);
        if (reg == 5) return uint8_t(bytes >> 8);
    }
    if (reg == 2) return reason;
    return registers[reg];
}

static void begin_packet()
{
    ++packets;
    const uint8_t opcode = command[0];
    reply.clear();
    cursor = 0;
    if ((mode == UnitAttention && !attention_seen && opcode == 0x25) || (mode == NoMedium && opcode == 0x25) ||
        mode == CommandError || (mode == LateCommandError && opcode == 0xa8 && reads))
    {
        attention_seen = true;
        phase          = Idle;
        status         = 0x41;
        return;
    }
    if (opcode == 0x25)
    {
        reply.resize(8);
        store_be32(reply.data(), 65535);
        store_be32(reply.data() + 4, mode == BadCapacity ? 513 : 2048);
    }
    else if (opcode == 3)
    {
        reply.resize(18);
        reply[0] = 0x70;
        reply[2] = mode == NoMedium ? 2 : 6;
    }
    else if (opcode == 0xa8)
    {
        uint32_t blocks =
            (uint32_t(command[6]) << 24) | (uint32_t(command[7]) << 16) | (uint32_t(command[8]) << 8) | command[9];
        assert(blocks && blocks <= 31 && blocks * 2048 <= 65534);
        ++reads;
        uint32_t lba =
            (uint32_t(command[2]) << 24) | (uint32_t(command[3]) << 16) | (uint32_t(command[4]) << 8) | command[5];
        reply.resize(mode == ShortData ? 1024 : blocks * 2048);
        for (size_t i = 0; i < reply.size(); ++i)
            reply[i] = uint8_t(lba + i / 2048);
    }
    else
        assert(false);
    phase     = Data;
    status    = mode == BusyTimeout ? 0x80 : 0x48;
    phase_end = mode == SplitPhase && reply.size() == 2048 ? 512 : reply.size();
    if (mode == OddPhase && reply.size() == 2048) phase_end = 513;
}

static void outb(uint16_t port, uint8_t value)
{
    if (port == base + 0x206)
    {
        assert(value == 2);
        irq_disabled = true;
        return;
    }
    assert(port >= base && port <= base + 7);
    unsigned reg   = port - base;
    registers[reg] = value;
    if (reg != 7) return;
    if (value == IDE_CMD_IDENTIFY)
    {
        if (mode != Ata)
        {
            registers[4] = 0x14;
            registers[5] = 0xeb;
            phase        = Idle;
            status       = 0x41;
        }
        else
        {
            phase  = Identify;
            status = 0x48;
            words  = 0;
        }
    }
    else if (value == IDE_CMD_IDENTIFY_PACKET)
    {
        phase  = Identify;
        status = 0x48;
        words  = 0;
    }
    else if (value == IDE_CMD_PACKET)
    {
        assert(irq_disabled && registers[1] == 0);
        assert((unsigned(registers[4]) | (unsigned(registers[5]) << 8)) > 0);
        command.clear();
        phase  = Command;
        status = 0x48;
    }
    else if (value == IDE_CMD_READ_SECTORS)
    {
        assert(mode == Ata);
        phase = Data;
        reply.assign(512, 0x5a);
        cursor    = 0;
        phase_end = reply.size();
        status    = 0x48;
    }
    else if (value == IDE_CMD_WRITE_SECTORS)
    {
        assert(mode == Ata);
        phase  = AtaWrite;
        words  = 0;
        status = 0x48;
    }
    else if (value == IDE_CMD_CACHE_FLUSH)
    {
        assert(mode == Ata);
        phase  = Idle;
        status = 0x40;
    }
    else
        assert(false);
}

static uint16_t inw(uint16_t port)
{
    assert(port == base);
    if (phase == Identify)
    {
        unsigned index  = words++;
        uint16_t result = 0;
        if (index == 0 && mode != Ata)
            result = uint16_t(0x8500 | (mode == Optical16 ? 1 : mode == BadPacketSize ? 3 : 0));
        if (index == 60 && mode == Ata) result = 32;
        if (index == 49 && mode == Ata) result = 1U << 9;
        if (index == 83 && mode == Ata) result = 0x5000;
        if (words == 256)
        {
            phase  = Idle;
            status = 0x40;
        }
        return result;
    }
    assert(phase == Data && cursor < phase_end);
    if (!inside_bulk) ++scalar_data_words;
    uint16_t word = reply[cursor++];
    if (cursor < phase_end) word |= uint16_t(reply[cursor++]) << 8;
    if (cursor == phase_end)
    {
        if (phase_end < reply.size())
            phase_end = reply.size();
        else
        {
            phase  = Idle;
            status = 0x40;
            reason = 3;
        }
    }
    return word;
}

static void insw(uint16_t port, void *output, unsigned long count)
{
    if (phase == Identify)
    {
        auto *data = static_cast<uint16_t *>(output);
        for (unsigned long i = 0; i < count; ++i)
            data[i] = inw(port);
        return;
    }
    assert(port == base && count && phase == Data && count <= (phase_end - cursor) / 2);
    ++bulk_calls;
    inside_bulk = true;
    auto *bytes = static_cast<uint8_t *>(output);
    for (unsigned long i = 0; i < count; ++i)
    {
        uint16_t word    = inw(port);
        bytes[i * 2]     = uint8_t(word);
        bytes[i * 2 + 1] = uint8_t(word >> 8);
    }
    inside_bulk = false;
}

static void outw(uint16_t port, uint16_t value)
{
    assert(port == base);
    if (phase == AtaWrite)
    {
        assert(value == 0x5a5a);
        if (++words == 256)
        {
            ++writes;
            phase  = Idle;
            status = 0x40;
        }
        return;
    }
    assert(phase == Command);
    command.push_back(uint8_t(value));
    command.push_back(uint8_t(value >> 8));
    if (command.size() == (mode == Optical16 ? 16U : 12U)) begin_packet();
}

static void outsw(uint16_t port, const void *input, unsigned long count)
{
    auto *data = static_cast<const uint8_t *>(input);
    for (unsigned long i = 0; i < count; ++i)
        outw(port, uint16_t(data[i * 2]) | (uint16_t(data[i * 2 + 1]) << 8));
}
#include "ide_production.inc"

static void reset(Mode next)
{
    mode   = next;
    phase  = Idle;
    status = 0x40;
    reason = 0;
    words = packets = reads = writes = delays = 0;
    bulk_calls = scalar_data_words = 0;
    inside_bulk                    = false;
    attention_seen = irq_disabled = false;
    memset(registers, 0, sizeof(registers));
    memset(ide_devices, 0, sizeof(ide_devices));
    memset(ide_channels, 0, sizeof(ide_channels));
    ide_channel_count       = 2;
    ide_channels[1].command = base;
    ide_channels[1].control = base + 0x206;
    ide_channels[1].number  = 1;
    ide_channels[1].present = true;
    command.clear();
    reply.clear();
    cursor = phase_end = 0;
}

int main()
{
    unsigned checks = 0;
    for (Mode value : {Optical12, Optical16, UnitAttention})
    {
        reset(value);
        assert(ide_detect_device(1, 0) == 0);
        assert(ide_devices[2].exists && ide_devices[2].device_type == IDE_DEVICE_ATAPI);
        assert(ide_devices[2].sector_size == 2048 && ide_devices[2].sectors == 65536);
        assert(ide_devices[2].packet_bytes == (value == Optical16 ? 16 : 12));
        assert(packets == (value == UnitAttention ? 3U : 1U) && irq_disabled && delays);
        uint8_t  buffer[4096];
        unsigned before_bulk = bulk_calls;
        assert(ide_read(2, buffer, 2, 3) == 0 && reads == 1);
        assert(bulk_calls == before_bulk + 1 && !scalar_data_words);
        for (size_t i = 0; i < sizeof(buffer); ++i)
            assert(buffer[i] == (i < 2048 ? 3 : 4));
        unsigned before = packets;
        assert(ide_write(2, buffer, 1, 0) < 0 && !writes && packets == before);
        assert(ide_flush(2) == 0 && packets == before);
        assert(ide_read(2, buffer, 2, 65535) < 0 && packets == before);
        ++checks;
    }
    for (Mode value : {NoMedium, BadCapacity, BadPacketSize})
    {
        reset(value);
        assert(ide_detect_device(1, 0) < 0 && !ide_devices[2].exists);
        ++checks;
    }
    for (Mode value : {SplitPhase, OddPhase, ShortData, OversizedPhase, WrongDirection, BusyTimeout, CommandError})
    {
        reset(Optical12);
        assert(ide_detect_device(1, 0) == 0);
        mode = value;
        uint8_t buffer[2048 + 2];
        memset(buffer, 0xcc, sizeof(buffer));
        int result = ide_read(2, buffer + 1, 1, 5);
        assert(value == SplitPhase || value == OddPhase ? result == 0 : result < 0);
        assert(buffer[0] == 0xcc && buffer[2049] == 0xcc && !writes);
        if (value == OddPhase) assert(scalar_data_words == 2);
        ++checks;
    }
    for (Mode value : {Optical12, Optical16, LateCommandError})
    {
        reset(value == Optical16 ? Optical16 : Optical12);
        assert(ide_detect_device(1, 0) == 0);
        mode = value;
        std::vector<uint8_t> buffer(63 * 2048 + 2, 0xcc);
        unsigned             before = packets;
        int                  result = ide_read(2, buffer.data() + 1, 63, 7);
        if (value == LateCommandError)
            assert(result < 0 && reads == 1 && packets == before + 2);
        else
        {
            assert(result == 0 && reads == 3 && packets == before + 3);
            for (size_t i = 0; i < 63 * 2048; ++i)
                assert(buffer[i + 1] == uint8_t(7 + i / 2048));
            assert(!scalar_data_words);
        }
        assert(buffer.front() == 0xcc && buffer.back() == 0xcc && !writes);
        before = packets;
        assert(ide_read(2, nullptr, 0, 65536) == 0 && packets == before);
        ++checks;
    }
    reset(Ata);
    assert(ide_detect_device(1, 0) == 0 && ide_devices[2].sector_size == 512);
    uint8_t buffer[512];
    assert(ide_read(2, buffer, 1, 0) == 0);
    for (auto byte : buffer)
        assert(byte == 0x5a);
    assert(ide_write(2, buffer, 1, 1) == 0 && writes == 1);
    assert(ide_flush(2) == 0 && !packets);
    printf("ide_atapi: %u transport scenarios plus ATA regression passed (ASan/UBSan)\n", checks);
}
