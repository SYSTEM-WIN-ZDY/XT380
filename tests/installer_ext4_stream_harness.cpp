// SPDX-License-Identifier: Apache-2.0
// Real indexed importer/verifier, with exact bounded source-read fault cuts.
#include <installer/ext4_verify.h>
#include "import_fixture.inc"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

struct Source
{
    int fd;
    uint64_t bytes, calls = 0, fail_at = 0, maximum_offset = 0, corrupt_at = 1;
    size_t maximum_read = 0;
    bool failed = false, corrupt = false;
    Memory *target = nullptr;
    size_t target_events_at_failure = 0;

    explicit Source(const char *name)
    {
        fd = open(name, O_RDONLY); assert(fd >= 0);
        struct stat status{}; assert(fstat(fd, &status) == 0);
        bytes = uint64_t(status.st_size);
    }
    ~Source() { close(fd); }
    static int read(void *opaque, uint64_t offset, void *output, size_t length)
    {
        auto &source = *static_cast<Source *>(opaque);
        assert(!source.failed && length && length <= 131072);
        assert(offset <= source.bytes && length <= source.bytes - offset);
        source.maximum_read = std::max(source.maximum_read, length);
        source.maximum_offset = std::max(source.maximum_offset, offset);
        if (++source.calls == source.fail_at)
        {
            source.failed = true;
            if (source.target) source.target_events_at_failure = source.target->events.size();
            return -EIO;
        }
        assert(pread(source.fd, output, length, off_t(offset)) == ssize_t(length));
        if (source.corrupt && source.calls == source.corrupt_at)
        {
            if (source.target) source.target_events_at_failure = source.target->events.size();
            static_cast<uint8_t *>(output)[0] ^= 0x80;
        }
        return 0;
    }
    xjpak2::DataReader reader() { return {read, this, bytes}; }
};

struct Target
{
    Bytes image;
    Source *source;
    uint64_t calls = 0;
    static bool read(void *opaque, uint64_t offset, void *output, size_t bytes)
    {
        auto &target = *static_cast<Target *>(opaque);
        assert(!target.source->failed); // A source fault must stop target callbacks too.
        assert(offset <= target.image.size() && bytes <= target.image.size() - offset);
        ++target.calls;
        std::memcpy(output, target.image.data() + offset, bytes);
        return true;
    }
};

static void corrupt_target(Bytes &image)
{
    Memory memory; memory.current = image;
    xjext4::Volume volume;
    assert(volume.mount(read_memory, &memory, image.size()) == 0);
    const uint8_t name[] = "/dir/payload";
    xjext4::Inode inode;
    assert(lookup(volume, {name, sizeof(name) - 1}, inode) == 0);
    assert(get16(inode.block_map) == 0xf30a && get16(inode.block_map + 6) == 0);
    assert(get16(inode.block_map + 2) && get32(inode.block_map + 12) == 0);
    uint64_t block = get32(inode.block_map + 20) | uint64_t(get16(inode.block_map + 18)) << 32;
    assert(block && block < image.size() / 4096);
    image[size_t(block * 4096)] ^= 0x80;
}

int main(int argc, char **argv)
{
    assert(argc >= 3);
    const std::string command = argv[1];
    if (command == "format") { assert(argc == 3); format_image(argv[2], 32, 4); return 0; }
    Bytes package = load(argv[2]);
    Source source(argv[3]);
    auto reader = source.reader();
    if (command == "import")
    {
        assert(argc == 8);
        const std::string mode = argv[6];
        source.fail_at = std::stoull(argv[7]); source.corrupt = mode == "crc" || mode == "crc-small";
        if (mode == "crc-small") { source.corrupt_at = source.fail_at; source.fail_at = 0; }
        Memory memory; memory.current = memory.durable = load(argv[4]); source.target = &memory;
        Import import;
        xjpak2::Limits limits;
        assert(xjinstaller::ext4_import_prepare(package.data(), package.size(), limits,
                   *import.workspace, import.requirements, &reader) == 0);
        assert(!source.calls && memory.events.empty());
        if (mode == "revalidate") package.back() ^= 1;
        xjinstaller::Ext4ImportStatus status;
        xjext4::Performance performance{};
        auto io = device(memory); io.performance = &performance;
        int error = xjinstaller::ext4_import_apply_fresh(io, 1730000010, *import.workspace, status);
        if (mode == "ok")
        {
            assert(!error && status.complete && !status.writer_open && !status.io_failed);
            assert(status.data_bytes_committed == import.workspace->plan.data_bytes);
            assert(source.maximum_read == 131072 && source.maximum_offset > 0xffffffffULL);
            assert(performance.small_files_committed == 41 && performance.small_batches_committed >= 3);
        }
        else if (mode == "fault" || mode == "fault-small")
        {
            assert(error == -EIO && source.failed && source.calls == source.fail_at);
            assert(status.io_failed && status.writer_open && !status.complete);
            assert(memory.events.size() == source.target_events_at_failure);
        }
        else if (mode == "crc" || mode == "crc-small")
        {
            assert(error == -EUCLEAN && !status.io_failed && status.writer_open && !status.complete);
            assert(memory.events.size() == source.target_events_at_failure);
        }
        else { assert(mode == "revalidate" && error < 0 && !source.calls && memory.events.empty()); }
        if (mode == "fault-small" || mode == "crc-small")
            assert(status.data_bytes_committed == 0 && performance.small_files_committed == 0);
        if (import.workspace->used)
        {
            const size_t events = memory.events.size(); const uint64_t calls = source.calls;
            assert(xjinstaller::ext4_import_apply_fresh(device(memory), 1730000011,
                       *import.workspace, status) == (error ? error : -EBUSY));
            assert(events == memory.events.size() && calls == source.calls);
        }
        save(argv[5], memory.durable);
        std::cout << "INDEXED IMPORT " << mode << " RESULT " << error << " SOURCE-READS " << source.calls
                  << " SMALL-BATCHES " << performance.small_batches_committed
                  << " SMALL-FILES " << performance.small_files_committed << '\n';
    }
    else
    {
        assert(command == "verify" && argc == 7);
        const std::string mode = argv[5];
        source.fail_at = std::stoull(argv[6]); source.corrupt = mode == "crc-both" || mode == "crc-source";
        Target target{load(argv[4]), &source};
        if (mode == "crc-both" || mode == "crc-target") corrupt_target(target.image);
        auto work = std::make_unique<xjinstaller::Ext4VerifyWorkspace>();
        auto volume = std::make_unique<xjext4::Volume>();
        std::vector<xjpak2::Record> records(1024);
        std::vector<xjinstaller::Ext4VerifyEntry> entries(1024);
        work->records = records.data(); work->entries = entries.data(); work->capacity = records.size();
        work->volume = volume.get();
        xjpak2::Limits limits; uint8_t uuid[16];
        for (unsigned i = 0; i < 16; ++i) uuid[i] = uint8_t(97 + i);
        xjinstaller::Ext4VerifyDevice io{Target::read, &target, target.image.size()};
        xjinstaller::Ext4VerifyStatus status;
        int error = xjinstaller::ext4_verify_package(package.data(), package.size(), limits, io, uuid,
                                                      *work, &status, nullptr, &reader);
        if (mode == "ok")
        {
            assert(!error && status.complete && status.data_bytes_verified == work->plan.data_bytes);
            assert(source.maximum_read == 131072 && source.maximum_offset > 0xffffffffULL);
        }
        else if (mode == "fault")
            assert(error == -EIO && source.failed && source.calls == source.fail_at && status.io_failed);
        else assert(error == -EUCLEAN && !status.io_failed && !status.complete);
        const uint64_t source_calls = source.calls, target_calls = target.calls;
        assert(xjinstaller::ext4_verify_package(package.data(), package.size(), limits, io, uuid,
                   *work, &status, nullptr, &reader) == (error ? error : -EBUSY));
        assert(source_calls == source.calls && target_calls == target.calls);
        std::cout << "INDEXED VERIFY " << mode << " RESULT " << error << " SOURCE-READS " << source.calls << '\n';
    }
}
