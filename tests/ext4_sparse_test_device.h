#pragma once
// SPDX-License-Identifier: Apache-2.0
// Original host-only durable page overlay; never linked into the kernel.

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace ext4_sparse_test
{
constexpr size_t page_bytes = 4096;
using Page = std::array<uint8_t, page_bytes>;

class Device
{
public:
    using Snapshot = std::map<uint64_t, Page>;
    // base is opened read-only. Neither successful writes nor crash injection
    // can alter it. Memory scales with pages touched, not logical disk bytes.
    explicit Device(const char *path, size_t page_budget = 16384) : page_budget_(page_budget)
    {
        static_assert(sizeof(off_t) >= 8, "large sparse tests require 64-bit host offsets");
        fd_ = ::open(path, O_RDONLY | O_NOFOLLOW);
        struct stat info = {};
        if (fd_ < 0 || fstat(fd_, &info) || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
            uint64_t(info.st_size) % page_bytes)
        {
            if (fd_ >= 0) ::close(fd_);
            throw std::runtime_error("a readable regular sparse image is required");
        }
        bytes = uint64_t(info.st_size);
    }

    ~Device() { ::close(fd_); }
    Device(const Device &) = delete;
    Device &operator=(const Device &) = delete;

    uint64_t bytes = 0, read_bytes = 0, written_bytes = 0;
    uint64_t reads = 0, writes = 0, flushes = 0, operation = 0;
    int64_t fail_at = -1;
    bool write_through = false, failed_persists = false;
    uint64_t highest_written_byte = 0;

    static bool read(void *context, uint64_t offset, void *output, size_t count)
    {
        auto &device = *static_cast<Device *>(context);
        ++device.reads;
        device.read_bytes += count;
        if (!output || offset > device.bytes || count > device.bytes - offset) return false;
        auto *destination = static_cast<uint8_t *>(output);
        while (count)
        {
            uint64_t number = offset / page_bytes;
            size_t within = size_t(offset % page_bytes);
            size_t amount = std::min(count, page_bytes - within);
            auto found = device.live_.find(number);
            if (found == device.live_.end())
            {
                if (!device.base_read(offset, destination, amount)) return false;
            }
            else std::memcpy(destination, found->second.data() + within, amount);
            offset += amount;
            destination += amount;
            count -= amount;
        }
        return true;
    }

    static bool write(void *context, uint64_t offset, const void *input, size_t count)
    {
        auto &device = *static_cast<Device *>(context);
        ++device.writes;
        device.written_bytes += count;
        if (!input || offset > device.bytes || count > device.bytes - offset) return false;
        const bool failed = int64_t(device.operation++) == device.fail_at;
        if (failed && !device.failed_persists) return false;
        const auto *source = static_cast<const uint8_t *>(input);
        const uint64_t end = offset + count;
        while (count)
        {
            uint64_t number = offset / page_bytes;
            size_t within = size_t(offset % page_bytes);
            size_t amount = std::min(count, page_bytes - within);
            Page &page = device.edit_page(number);
            std::memcpy(page.data() + within, source, amount);
            if (device.write_through || failed)
            {
                Page &persisted = device.edit_page(device.durable_, number);
                std::memcpy(persisted.data() + within, source, amount);
            }
            offset += amount;
            source += amount;
            count -= amount;
        }
        device.highest_written_byte = std::max(device.highest_written_byte, end);
        return !failed;
    }

    static bool flush(void *context)
    {
        auto &device = *static_cast<Device *>(context);
        ++device.flushes;
        const bool failed = int64_t(device.operation++) == device.fail_at;
        if (!failed || device.failed_persists) device.durable_ = device.live_;
        return !failed;
    }

    void crash()
    {
        live_ = durable_;
        fail_at = -1;
        operation = 0;
    }

    size_t live_pages() const { return live_.size(); }
    size_t durable_pages() const { return durable_.size(); }

    Snapshot snapshot() const { return durable_; }

    void restore(const Snapshot &snapshot)
    {
        live_ = durable_ = snapshot;
        read_bytes = written_bytes = reads = writes = flushes = operation = highest_written_byte = 0;
        fail_at = -1;
        write_through = failed_persists = false;
    }

    // Test-fixture corruption, deliberately outside the counted native I/O.
    void seed_bytes(uint64_t offset, const void *input, size_t count)
    {
        uint64_t old_writes = writes, old_bytes = written_bytes, old_operation = operation;
        uint64_t old_highest = highest_written_byte;
        int64_t old_failure = fail_at;
        bool old_through = write_through, old_persisted = failed_persists;
        fail_at = -1;
        write_through = true;
        if (!write(this, offset, input, count)) throw std::runtime_error("invalid sparse fixture patch");
        writes = old_writes;
        written_bytes = old_bytes;
        operation = old_operation;
        highest_written_byte = old_highest;
        fail_at = old_failure;
        write_through = old_through;
        failed_persists = old_persisted;
    }

    // Materialize with apply_overlay() from ext4_sparse_image.py, which first
    // sparsely clones the immutable base under a physical byte budget.
    void save_durable(const char *path) const
    {
        int output = ::open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (output < 0) throw std::runtime_error("cannot create a fresh sparse overlay");
        try
        {
            const uint8_t magic[8] = {'X', 'J', 'S', 'P', 'R', 'S', '1', 0};
            append(output, magic, sizeof(magic));
            append_u64(output, bytes);
            append_u64(output, durable_.size());
            for (const auto &entry : durable_)
            {
                append_u64(output, entry.first * page_bytes);
                append(output, entry.second.data(), entry.second.size());
            }
            if (fsync(output)) throw std::runtime_error("cannot flush sparse overlay");
            ::close(output);
        }
        catch (...)
        {
            ::close(output);
            ::unlink(path);
            throw;
        }
    }

private:
    int fd_ = -1;
    size_t page_budget_;
    Snapshot live_, durable_;

    bool base_read(uint64_t offset, void *output, size_t count)
    {
        auto *destination = static_cast<uint8_t *>(output);
        while (count)
        {
            ssize_t completed = pread(fd_, destination, count, off_t(offset));
            if (completed < 0 && errno == EINTR) continue;
            if (completed <= 0) return false;
            offset += uint64_t(completed);
            destination += completed;
            count -= size_t(completed);
        }
        return true;
    }

    Page &edit_page(uint64_t number)
    {
        return edit_page(live_, number);
    }

    Page &edit_page(Snapshot &pages, uint64_t number)
    {
        auto found = pages.find(number);
        if (found != pages.end()) return found->second;
        if (pages.size() == page_budget_)
            throw std::runtime_error("sparse test overlay exceeded its page budget");
        Page page = {};
        const uint64_t offset = number * page_bytes;
        size_t available = size_t(std::min<uint64_t>(page_bytes, bytes - offset));
        if (!base_read(offset, page.data(), available)) throw std::runtime_error("short sparse base page");
        return pages.emplace(number, page).first->second;
    }

    static void append(int descriptor, const void *input, size_t count)
    {
        const auto *source = static_cast<const uint8_t *>(input);
        while (count)
        {
            ssize_t completed = ::write(descriptor, source, count);
            if (completed < 0 && errno == EINTR) continue;
            if (completed <= 0) throw std::runtime_error("short sparse overlay write");
            source += completed;
            count -= size_t(completed);
        }
    }

    static void append_u64(int descriptor, uint64_t value)
    {
        uint8_t encoded[8];
        for (unsigned index = 0; index < 8; ++index) encoded[index] = uint8_t(value >> (8 * index));
        append(descriptor, encoded, sizeof(encoded));
    }
};
} // namespace ext4_sparse_test
