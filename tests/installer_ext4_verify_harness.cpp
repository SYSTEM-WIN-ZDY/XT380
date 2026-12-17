// SPDX-License-Identifier: Apache-2.0
// Actual native format/import plus the independent read-only manifest gate.
#include <installer/ext4_verify.h>
#include "import_fixture.inc"

struct ReadOnly
{
    const Bytes *bytes;
    uint64_t calls = 0, fail_at = 0;
    bool failed = false;
    size_t maximum_read = 0;
};

static bool readonly_read(void *opaque, uint64_t offset, void *output, size_t bytes)
{
    auto &reader = *static_cast<ReadOnly *>(opaque);
    assert(!reader.failed); // A second backend submission after error is a bug.
    assert(offset <= reader.bytes->size() && bytes <= reader.bytes->size() - offset);
    if (bytes > reader.maximum_read) reader.maximum_read = bytes;
    assert(bytes <= 131072);
    if (++reader.calls == reader.fail_at) { reader.failed = true; return false; }
    std::memcpy(output, reader.bytes->data() + offset, bytes);
    return true;
}

struct Verification
{
    std::unique_ptr<xjinstaller::Ext4VerifyWorkspace> work = std::make_unique<xjinstaller::Ext4VerifyWorkspace>();
    std::unique_ptr<xjext4::Volume> volume = std::make_unique<xjext4::Volume>();
    std::vector<xjpak2::Record> records;
    std::vector<xjinstaller::Ext4VerifyEntry> entries;
    xjpak2::Limits limits;
    uint8_t uuid[16];
    ProgressCheck progress;

    explicit Verification(size_t capacity = 1024) : records(capacity), entries(capacity)
    {
        work->records = records.data(); work->entries = entries.data();
        work->volume = volume.get(); work->capacity = capacity;
        for (unsigned i = 0; i < 16; ++i) uuid[i] = uint8_t(97 + i);
    }
    int run(const Bytes &package, ReadOnly &reader, xjinstaller::Ext4VerifyStatus *status)
    {
        xjinstaller::Ext4VerifyDevice io{readonly_read, &reader, reader.bytes->size()};
        xjinstaller::ProgressObserver observer{ProgressCheck::update, &progress};
        return xjinstaller::ext4_verify_package(package.data(), package.size(), limits, io, uuid,
                                               *work, status, &observer);
    }
};

static uint64_t full_check(const Bytes &package, const Bytes &image, bool success, bool wrong_uuid = false)
{
    ReadOnly reader{&image};
    Verification verify;
    if (wrong_uuid) verify.uuid[0] ^= 1;
    xjinstaller::Ext4VerifyStatus status;
    int result = verify.run(package, reader, &status);
    if (success && result)
        std::cerr << "manifest error " << result << " records=" << status.records_verified
                  << " names=" << status.names_verified << " groups=" << status.groups_verified << '\n';
    assert(success ? result == 0 : result < 0);
    assert(status.complete == success && !status.io_failed && !reader.failed);
    uint64_t calls = reader.calls;
    if (success)
    {
        assert(verify.progress.calls && verify.progress.previous.completed == verify.progress.previous.total);
        assert(status.records_verified == verify.work->plan.count);
        assert(status.names_verified == verify.work->plan.count - 1);
        assert(status.data_bytes_verified == verify.work->plan.data_bytes);
        assert(status.groups_verified == (image.size() / 4096 + 32767) / 32768);
    }
    assert(verify.run(package, reader, &status) == (success ? -EBUSY : result));
    assert(calls == reader.calls);
    std::cout << "VERIFY " << result << " READS " << calls << " MAXREAD " << reader.maximum_read
              << " REGULAR-BYTES " << status.data_bytes_verified << '\n';
    return calls;
}

int main(int argc, char **argv)
{
    assert(argc >= 4);
    std::string mode = argv[1];
    Bytes package = load(argv[2]);
    if (mode == "make")
    {
        assert(argc == 6);
        format_image(argv[3], std::stoull(argv[4]), unsigned(std::stoul(argv[5])));
        Memory memory;
        memory.current = memory.durable = load(argv[3]);
        Import import;
        assert(import.prepare(package) == 0);
        xjinstaller::Ext4ImportStatus status;
        assert(xjinstaller::ext4_import_apply_fresh(device(memory), 1730000010, *import.workspace, status) == 0);
        assert(status.complete && !status.writer_open);
        save(argv[3], memory.durable);
        full_check(package, memory.durable, true);
    }
    else
    {
        Bytes image = load(argv[3]);
        const Bytes original = image, original_package = package;
        if (mode == "check") full_check(package, image, true);
        else if (mode == "reject") full_check(package, image, false);
        else if (mode == "wrong-uuid") full_check(package, image, false, true);
        else if (mode == "package-reject" || mode == "wide-limits")
        {
            ReadOnly reader{&image}; Verification verify;
            if (mode == "wide-limits") { verify.limits.max_path = 8192; verify.limits.max_depth = 256; }
            xjinstaller::Ext4VerifyStatus status;
            assert(verify.run(package, reader, &status) < 0 && !reader.calls);
            std::cout << "PACKAGE REFUSED ZERO IO\n";
        }
        else if (mode == "arenas")
        {
            for (unsigned kind = 0; kind < 10; ++kind)
            {
                ReadOnly reader{&image}; Verification verify;
                auto &work = *verify.work;
                xjinstaller::Ext4VerifyStatus local;
                auto *status = &local;
                if (kind == 0) work.entries = reinterpret_cast<xjinstaller::Ext4VerifyEntry *>(work.records);
                if (kind == 1) work.records = reinterpret_cast<xjpak2::Record *>(package.data());
                if (kind == 2) work.volume = reinterpret_cast<xjext4::Volume *>(&work);
                if (kind == 3) work.entries = reinterpret_cast<xjinstaller::Ext4VerifyEntry *>(
                    reinterpret_cast<uint8_t *>(work.entries) + 1);
                if (kind == 4) work.entries = reinterpret_cast<xjinstaller::Ext4VerifyEntry *>(UINTPTR_MAX - 15);
                if (kind == 5) status = reinterpret_cast<xjinstaller::Ext4VerifyStatus *>(package.data());
                if (kind == 6) work.capacity = 0;
                if (kind == 7) work.volume = nullptr;
                if (kind == 8) status = reinterpret_cast<xjinstaller::Ext4VerifyStatus *>(&work.name[1]);
                if (kind == 9) std::memset(verify.uuid, 0, 16);
                assert(verify.run(package, reader, status) == -EINVAL && !reader.calls);
            }
            std::cout << "10 ARENA/INPUT REFUSALS ZERO IO\n";
        }
        else if (mode == "read-faults")
        {
            uint64_t all = full_check(package, image, true);
            for (uint64_t cut : {uint64_t(1), uint64_t(2), uint64_t(5), uint64_t(10), uint64_t(30), all / 2, all})
            {
                assert(cut && cut <= all);
                ReadOnly reader{&image, 0, cut}; Verification verify;
                xjinstaller::Ext4VerifyStatus status;
                assert(verify.run(package, reader, &status) == -EIO && reader.failed && reader.calls == cut);
                assert(status.io_failed && !status.complete);
                assert(verify.run(package, reader, &status) == -EIO && reader.calls == cut);
            }
            std::cout << "7 FIRST-ERROR READ STOPS, NO RETRY\n";
        }
        else std::abort();
        assert(image == original && package == original_package);
    }
    std::cout << "PASS actual read-only manifest: " << mode << '\n';
    return 0;
}
