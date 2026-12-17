#pragma once

#include <stdint.h>

namespace ps2 {
// Boot-only transaction owner. The caller must still have local IRQs and the
// boot scheduler disabled. Runtime observers never use this command interface.
struct BootIo
{
    void *context;
    uint8_t (*read)(void *, uint16_t);
    void (*write)(void *, uint16_t, uint8_t);
    uint64_t (*clock)(void *);
    void (*pause)(void *);
    bool (*preserve_key)(void *, uint8_t);
};

struct BootIdentity
{
    uint8_t id{}, before[3]{}, identify[3]{}, modes[3]{}, capabilities[3]{}, configured[3]{};
    bool before_valid{}, identify_valid{}, modes_valid{}, capabilities_valid{}, configured_valid{};
    bool synaptics{}, enabled{}, recovered{};
    unsigned error{}, query_error{}, step{}, retries{}, keys{}, keys_lost{}, discarded_aux{};
};

class BootQuery
{
  public:
    // All limits also have iteration bounds, so a stalled clock cannot hang boot.
    static constexpr uint64_t ReplyNs = 200000000ULL;
    static constexpr uint64_t QueryNs = 800000000ULL;
    static constexpr unsigned SpinLimit = 200000;

    explicit BootQuery(const BootIo &io) : io_(io) {}

    BootIdentity run()
    {
        // Preserve the shipped controller policy, but inhibit the keyboard
        // clock during AUX commands. Already queued key bytes are retained.
        if (!controller(0xa8) || !controller(0x60) || !input_ready() || !write(0x60, 0x47) ||
            !controller(0xad))
        {
            info_.error = 1;
            controller(0xae);
            return info_;
        }
        bool success = reset();
        if (success)
        {
            query_start_ = now();
            querying_ = true;
            success = command(0xf5) && status(info_.before);
            info_.before_valid = success;
            if (success)
            {
                success = query(0, info_.identify);
                info_.identify_valid = success;
                info_.synaptics = success && info_.identify[1] == 0x47;
            }
            if (success && info_.synaptics)
            {
                success = query(1, info_.modes);
                info_.modes_valid = success;
                if (success)
                {
                    success = query(2, info_.capabilities);
                    info_.capabilities_valid = success;
                }
            }
            querying_ = false;
            if (!success)
            {
                info_.query_error = info_.step;
                info_.recovered = true;
                // A missing argument ACK leaves device state uncertain. A
                // bounded fresh reset/configuration omits all optional queries.
                success = reset();
                if (!success) success = reset();
            }
        }
        if (success)
        {
            success = configure(true);
            if (!success && !info_.configured_valid)
            {
                info_.query_error = info_.step;
                info_.recovered = true;
                if (reset()) success = configure(false);
            }
        }
        if (!success) info_.error = info_.step ? info_.step : 2;
        // A keyboard clock left inhibited would break login even on AUX failure.
        if (!controller(0xae) && !info_.error) info_.error = 3;
        return info_;
    }

  private:
    BootIo io_;
    BootIdentity info_{};
    uint64_t query_start_{};
    bool querying_{};

    uint64_t now() { return io_.clock(io_.context); }
    bool expired(uint64_t start, uint64_t limit)
    {
        const auto time = now();
        return time < start || time - start >= limit ||
               (querying_ && (time < query_start_ || time - query_start_ >= QueryNs));
    }
    bool write(uint16_t port, uint8_t byte)
    {
        io_.write(io_.context, port, byte);
        return true;
    }
    bool input_ready()
    {
        const auto start = now();
        for (unsigned i = 0; i < SpinLimit && !expired(start, ReplyNs); ++i)
        {
            if (!(io_.read(io_.context, 0x64) & 2)) return true;
            io_.pause(io_.context);
        }
        return false;
    }
    bool controller(uint8_t byte) { return input_ready() && write(0x64, byte); }
    bool receive(uint8_t &byte, uint64_t limit = ReplyNs)
    {
        const auto start = now();
        for (unsigned i = 0; i < SpinLimit && !expired(start, limit); ++i)
        {
            const uint8_t status = io_.read(io_.context, 0x64);
            if (status & 1)
            {
                const auto value = io_.read(io_.context, 0x60);
                if (!(status & 0x20))
                {
                    if (!preserve_key(value)) return false;
                }
                else
                {
                    if (status & 0xc0) return false;
                    byte = value;
                    return true;
                }
            }
            io_.pause(io_.context);
        }
        return false;
    }
    bool command(uint8_t byte)
    {
        ++info_.step;
        for (unsigned retry = 0; retry < 3; ++retry)
        {
            if (!controller(0xd4) || !input_ready() || !write(0x60, byte)) return false;
            uint8_t response;
            if (!receive(response)) return false;
            if (response == 0xfa) return true;
            if (response != 0xfe) return false;
            ++info_.retries;
        }
        return false;
    }
    bool preserve_key(uint8_t value)
    {
        ++info_.keys;
        if (io_.preserve_key(io_.context, value)) return true;
        ++info_.keys_lost;
        return false;
    }
    bool reset()
    {
        // Reset terminates firmware motion reporting. Retain keyboard bytes
        // while draining old AUX bytes before sending a new command sequence.
        for (unsigned i = 0; i < 256; ++i)
        {
            const auto status = io_.read(io_.context, 0x64);
            if (!(status & 1)) break;
            const auto value = io_.read(io_.context, 0x60);
            if (status & 0x20) ++info_.discarded_aux;
            else
            {
                if (!preserve_key(value)) return false;
            }
            if (i == 255) return false;
        }
        uint8_t bat, id;
        return command(0xff) && receive(bat, 1000000000ULL) && bat == 0xaa && receive(id) && id == 0 &&
               command(0xf6);
    }
    bool status(uint8_t (&bytes)[3])
    {
        if (!command(0xe9)) return false;
        for (auto &byte : bytes)
            if (!receive(byte)) return false;
        return true;
    }
    bool query(uint8_t argument, uint8_t (&bytes)[3])
    {
        // Synaptics TouchPad Interfacing Guide, PS/2 query protocol. F5
        // terminates any earlier resolution sequence. E9 only queries; no
        // F3/20 mode-write sequence or absolute protocol is introduced.
        if (!command(0xf5)) return false;
        for (int shift = 6; shift >= 0; shift -= 2)
            if (!command(0xe8) || !command((argument >> shift) & 3)) return false;
        return status(bytes);
    }
    bool configure(bool query_status)
    {
        // Restore the exact shipped relative-mouse settings after queries.
        // F4 is last: motion cannot be mistaken for F2/E9 command replies.
        if (!command(0xf3) || !command(200) || !command(0xe8) || !command(3) || !command(0xe6) ||
            !command(0xf2) || !receive(info_.id)) return false;
        if (query_status)
        {
            info_.configured_valid = status(info_.configured);
            if (!info_.configured_valid) return false;
        }
        info_.enabled = command(0xf4);
        return info_.enabled;
    }
};
} // namespace ps2
