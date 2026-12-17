// SPDX-License-Identifier: Apache-2.0
#include "../OpenXJ380/driver/fs/ext4/write.h"
#include "../OpenXJ380/include/efi/root_binding.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "root_validator_production.inc"

using Bytes = std::vector<uint8_t>;
struct Device
{
    Bytes bytes;
    Bytes durable;
    unsigned writes = 0, flushes = 0, reads = 0;
    unsigned mutation_calls = 0;
    std::vector<bool> events;
    int mutation_cut = -1;
    unsigned validation_reads = 0;
    int fail_validation_read = -1;
    bool guarded = true, accepted = false, in_validation = false;
    bool through = false, persist_failed = false, tear_failed = false;
};

static bool read_device(void *opaque, uint64_t offset, void *output, xjext4::Size size)
{
    auto &device = *static_cast<Device *>(opaque);
    assert(offset <= device.bytes.size() && size <= device.bytes.size() - offset);
    ++device.reads;
    if (device.in_validation && int(device.validation_reads++) == device.fail_validation_read) return false;
    std::memcpy(output, device.bytes.data() + offset, size);
    return true;
}

static bool write_device(void *opaque, uint64_t offset, const void *input, xjext4::Size size)
{
    auto &device = *static_cast<Device *>(opaque);
    // This assertion catches the first mutation, rather than only inspecting
    // final bytes after a rejected mount has already changed its journal.
    assert(!device.guarded || device.accepted);
    assert(offset <= device.bytes.size() && size <= device.bytes.size() - offset);
    ++device.writes;
    device.events.push_back(false);
    bool fail = int(device.mutation_calls++) == device.mutation_cut;
    if (!fail || device.persist_failed || device.tear_failed)
    {
        xjext4::Size amount = fail && device.tear_failed ? size / 2 : size;
        std::memcpy(device.bytes.data() + offset, input, amount);
        if (!device.durable.empty() && (device.through || (fail && (device.persist_failed || device.tear_failed))))
            std::memcpy(device.durable.data() + offset, input, amount);
    }
    return !fail;
}

static bool flush_device(void *opaque)
{
    auto &device = *static_cast<Device *>(opaque);
    assert(!device.guarded || device.accepted);
    ++device.flushes;
    device.events.push_back(true);
    bool fail = int(device.mutation_calls++) == device.mutation_cut;
    if (!device.durable.empty() && (!fail || device.persist_failed)) device.durable = device.bytes;
    return !fail;
}

struct Validation
{
    RootValidation check;
    Device *device;
    unsigned calls = 0;
};

static int checked_validator(void *opaque, const xjext4::Volume &volume)
{
    auto &validation = *static_cast<Validation *>(opaque);
    auto &device = *validation.device;
    assert(validation.calls++ == 0 && !device.writes && !device.flushes);
    device.in_validation = true;
    int error = validate_bound_root(&validation.check, volume);
    device.in_validation = false;
    device.accepted = error == 0;
    return error;
}

static Bytes load(const char *path)
{
    std::ifstream stream(path, std::ios::binary);
    assert(stream.good());
    return Bytes(std::istreambuf_iterator<char>(stream), {});
}

static void save(const char *path, const Bytes &bytes)
{
    std::ofstream stream(path, std::ios::binary);
    stream.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    assert(stream.good());
}

static void clean_super(const Bytes &bytes)
{
    const auto *super = bytes.data() + 1024;
    assert(!(xj_root_binding_le32(super + 0x60) & 4U) && !xj_root_binding_le32(super + 0xe8));
}

static void hold_unlinked_victim(xjext4::WriteSession &session, Device &device)
{
    xjext4::Inode root, victim;
    assert(session.view().read_inode(2, root) == 0);
    assert(session.view().lookup(root, "victim", victim) == 0);
    assert(session.unlink(2, "victim", 1730000001, true) == 0);
    assert(session.view().read_inode(victim.number, victim) == 0 && !victim.links && victim.size);
    unsigned writes = device.writes, flushes = device.flushes;
    assert(session.close() == -EBUSY && !session.failed());
    assert(writes == device.writes && flushes == device.flushes);
    assert(xj_root_binding_le32(device.bytes.data() + 1024 + 0xe8) == victim.number);
}

static void shutdown_cases(Device &device, Validation &validation, const XJ_ROOT_BINDING &binding,
                           const Bytes &original, xjext4::WriteWorkspace &workspace,
                           std::unique_ptr<xjext4::WriteSession> &session, const char *output, bool cuts)
{
    hold_unlinked_victim(*session, device);
    device.events.clear(); device.mutation_calls = 0;
    assert(session->shutdown() == 0);
    clean_super(device.bytes);
    save(output, device.bytes);
    const auto events = device.events;
    assert(!events.empty());
    unsigned stopped = device.mutation_calls;
    assert(session->shutdown() == -EINVAL && device.mutation_calls == stopped);
    if (!cuts)
    {
        std::cout << "held orphan blocks close without I/O; quiesced shutdown clears orphan head and RECOVER\n";
        return;
    }
    auto first_flush = std::find(events.begin(), events.end(), true);
    assert(first_flush != events.end());
    std::vector<unsigned> cut_points{0, unsigned(first_flush - events.begin()),
                                     unsigned(events.size() / 2), unsigned(events.size() - 1)};
    std::sort(cut_points.begin(), cut_points.end());
    cut_points.erase(std::unique(cut_points.begin(), cut_points.end()), cut_points.end());
    unsigned states = 0;
    for (unsigned model = 0; model < 4; ++model)
    {
        for (unsigned cut : cut_points)
        {
            device = Device{}; device.bytes = original;
            validation = Validation{{&binding, {}}, &device};
            session = std::make_unique<xjext4::WriteSession>();
            xjext4::WriteDevice io{read_device, write_device, flush_device, &device, device.bytes.size(), nullptr};
            assert(session->open(io, workspace, checked_validator, &validation) == 0);
            hold_unlinked_victim(*session, device);
            device.durable = device.bytes;
            device.events.clear(); device.mutation_calls = 0;
            device.through = model == 1 || model == 3;
            device.persist_failed = model == 2;
            device.tear_failed = model == 3;
            device.mutation_cut = int(cut);
            assert(session->shutdown() == -EIO && session->failed());
            stopped = device.mutation_calls;
            assert(session->shutdown() == -EIO && device.mutation_calls == stopped);
            std::string prefix = std::string(output) + ".model" + std::to_string(model) + ".cut" + std::to_string(cut);
            save((prefix + ".crash.img").c_str(), device.durable);
            Bytes crash = device.durable;
            device = Device{}; device.bytes = std::move(crash);
            validation = Validation{{&binding, {}}, &device};
            session = std::make_unique<xjext4::WriteSession>();
            assert(session->open(io, workspace, checked_validator, &validation) == 0);
            assert(session->close() == 0);
            clean_super(device.bytes);
            save((prefix + ".native.img").c_str(), device.bytes);
            ++states;
        }
    }
    std::cout << states << " shutdown write/flush failure states recovered under four persistence models\n";
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    const std::string mode(argv[1]);
    const Bytes original = load(argv[2]);
    const Bytes raw_binding = load(argv[4]);
    assert(raw_binding.size() == sizeof(XJ_ROOT_BINDING));
    XJ_ROOT_BINDING binding;
    std::memcpy(&binding, raw_binding.data(), sizeof(binding));
    assert(xj_root_binding_valid(&binding));
    auto workspace = std::make_unique<xjext4::WriteWorkspace>();
    Device device{};
    device.bytes = original;
    device.guarded = mode != "legacy-api";
    Validation validation{{&binding, {}}, &device};
    validation.check.kernel_on_esp = mode == "esp-boot" || mode == "esp-reject";
    auto session = std::make_unique<xjext4::WriteSession>();
    xjext4::WriteDevice io{read_device, write_device, flush_device, &device, device.bytes.size(), nullptr};
    int error = mode == "legacy-api" ? session->open(io, *workspace) :
                session->open(io, *workspace, checked_validator, &validation);
    if (error) std::cerr << "open error " << error << " validation calls " << validation.calls << " writes " << device.writes << " flushes " << device.flushes << '\n';
    if (mode == "reject" || mode == "reject-structural" || mode == "esp-reject" || mode == "missing-kernel")
    {
        assert(error < 0 && (mode == "missing-kernel" ? error == -ENOENT : session->failed()) &&
               validation.calls == (mode == "reject-structural" ? 0U : 1U));
        assert(!device.writes && !device.flushes && device.bytes == original);
        assert(session->sync() < 0 && session->close() < 0);
        assert(!device.writes && !device.flushes);
        save(argv[3], device.bytes);
        std::cout << "root validation rejected before writes/flushes; callback once; failure latched\n";
        return 0;
    }
    if (error) std::cerr << "unexpected open error " << error << " validation calls " << validation.calls << '\n';
    assert(error == 0);
    assert(validation.calls == (mode == "legacy-api" ? 0U : 1U));
    if (mode == "shutdown" || mode == "shutdown-cuts")
    {
        shutdown_cases(device, validation, binding, original, *workspace, session, argv[3], mode == "shutdown-cuts");
        return 0;
    }
    unsigned validation_reads = device.validation_reads;
    // The caller's stack validation context is discarded after open. Later
    // sync/close must not reenter it or retain the binding pointer.
    validation.check.binding = nullptr;
    assert(session->sync() == 0 && session->close() == 0);
    assert(validation.calls == (mode == "legacy-api" ? 0U : 1U));
    if (mode == "read-cuts")
    {
        // A committed two-block kernel can be entirely in the recovered
        // overlay/cache. There is then no backing read to inject here. The
        // clean fixture independently requires and tests real device reads.
        for (unsigned cut = 0; cut < validation_reads; ++cut)
        {
            device = Device{}; device.bytes = original;
            device.fail_validation_read = int(cut);
            validation = Validation{{&binding, {}}, &device};
            session = std::make_unique<xjext4::WriteSession>();
            error = session->open(io, *workspace, checked_validator, &validation);
            assert(error < 0 && session->failed() && validation.calls == 1);
            assert(!device.writes && !device.flushes && device.bytes == original);
            assert(session->close() < 0);
        }
        std::cout << "all " << validation_reads << " validator read cuts rejected with zero writes/flushes\n";
        save(argv[3], original);
        return 0;
    }
    save(argv[3], device.bytes);
    std::cout << "strict initial root validation accepted before first I/O mutation; callback once; "
              << device.writes << " writes, " << device.flushes << " flushes\n";
}
