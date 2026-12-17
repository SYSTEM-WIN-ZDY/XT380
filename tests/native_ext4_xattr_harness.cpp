// SPDX-License-Identifier: Apache-2.0
// Reuse the first-party durable device model; Linux tools run as host processes.
#define main namespace_test_main
#include "native_ext4_namespace_harness.cpp"
#undef main

static bool refuse_owner_allocation = false;
static size_t read_calls = 0;
extern "C" void *__real_calloc(size_t, size_t);
extern "C" void *__wrap_calloc(size_t count, size_t size)
{
    return refuse_owner_allocation ? nullptr : __real_calloc(count, size);
}

static bool xattr_write_device(void *context, uint64_t offset, const void *data, Size bytes)
{
    bool completed = write_device(context, offset, data, bytes);
    auto &device = *static_cast<Device *>(context);
    // A failed sector write may reach stable storage even on a device whose
    // successful writes otherwise remain cached until flush.
    if (!completed && device.failed_persists) memcpy(device.durable.data() + offset, data, bytes);
    return completed;
}

static WriteDevice xattr_io(Device &device)
{
    auto read = [](void *context, uint64_t offset, void *data, Size bytes)
    { ++read_calls; return read_device(context, offset, data, bytes); };
    return {read, xattr_write_device, flush_device, &device, device.current.size(), nullptr};
}

static std::string large_value(unsigned variant = 0)
{
    std::string value(600, '\0');
    for (unsigned i = 0; i < value.size(); ++i) value[i] = char((i * 73 + variant * 29) & 255);
    return value;
}

static std::string attribute(const WriteSession &session, uint32_t number, const char *name)
{
    Size length = 0;
    int error = session.view().get_xattr(number, name, nullptr, 0, length);
    require(error == 0, "get attribute size");
    std::string value(length, '\0');
    require(session.view().get_xattr(number, name, value.data(), value.size(), length) == 0 &&
            length == value.size(), "get complete binary attribute");
    return value;
}

static int apply_xattr(WriteSession &session, unsigned scenario)
{
    uint32_t number = find(session, 2, "source").number;
    if (scenario == 3 || scenario == 6) return session.remove_xattr(number, "user.big", 1730000900);
    if (scenario == 4 || scenario == 7) return session.unlink(2, "source", 1730000900);
    std::string value = scenario == 0 ? std::string("b\0dy", 4) : large_value(scenario == 2 || scenario == 5 ? 1 : 0);
    return session.set_xattr(number, scenario == 0 ? "user.body" : "user.big", value.data(), value.size(),
                             scenario == 2 ? 2 : 0, 1730000900);
}

static bool changed_xattr(WriteSession &session, unsigned scenario)
{
    if (scenario == 4 || scenario == 7) return missing(session, 2, "source");
    uint32_t number = find(session, 2, "source").number;
    Size length = 0;
    int error = session.view().get_xattr(number, scenario == 0 ? "user.body" : "user.big", nullptr, 0, length);
    if (scenario == 3 || scenario == 6)
    { require(error == 0 || error == -ENODATA, "remove old or new state"); return error == -ENODATA; }
    if (scenario == 2 || scenario == 5)
    {
        require(error == 0, "replace attribute remains present");
        std::string actual = attribute(session, number, "user.big");
        require(actual == large_value() || actual == large_value(1), "replace atomic old or new value");
        return actual == large_value(1);
    }
    if (error == -ENODATA) return false;
    require(error == 0, "set old or new state");
    require(attribute(session, number, scenario == 0 ? "user.body" : "user.big") ==
            (scenario == 0 ? std::string("b\0dy", 4) : large_value()), "set complete binary value");
    return true;
}

static int count_raw(void *context, uint8_t index, const char *, const void *, Size)
{
    if (index == 201) ++*static_cast<unsigned *>(context);
    return 0;
}

static void presentation(WriteSession &session)
{
    uint32_t number = find(session, 2, "source").number;
    require(session.remove_xattr(number, "user.big", 1730000900) == 0, "make room for raw namespace cases");
    std::string longest(255, 'q');
    require(session.set_xattr_raw(number, 0, "user.shadow", "opaque0", 7, 0, 1730000900) == 0 &&
            session.set_xattr_raw(number, 7, "posix_acl_access", "opaque7", 7, 0, 1730000900) == 0 &&
            session.set_xattr_raw(number, 1, longest.c_str(), "longraw", 7, 0, 1730000900) == 0,
            "create raw namespace collisions and overlong public name");
    require(session.set_xattr(number, "user.normal", "ordinary", 8, 0, 1730000900) == 0 &&
            session.remove_xattr(number, "user.normal", 1730000900) == 0,
            "ordinary repacking preserves every hidden raw key");
    Size required = 0;
    require(session.view().list_xattr(number, nullptr, 0, required) == 0, "presentation size query");
    std::string names(required, '\0');
    require(session.view().list_xattr(number, names.data(), names.size(), required) == 0 &&
            names == std::string("user.linux\0", 11), "only round-trip-addressable standard names are listed");
    require(session.view().get_xattr(number, "user.shadow", nullptr, 0, required) == -ENODATA &&
            session.view().get_xattr(number, "system.posix_acl_access", nullptr, 0, required) == -ENODATA,
            "standard getter does not alias hidden raw keys");
    char value[7];
    require(session.view().get_xattr_raw(number, 0, "user.shadow", value, sizeof(value), required) == 0 &&
            required == 7 && !memcmp(value, "opaque0", 7), "raw index-zero collision retained");
    require(session.view().get_xattr_raw(number, 7, "posix_acl_access", value, sizeof(value), required) == 0 &&
            required == 7 && !memcmp(value, "opaque7", 7), "raw system namespace collision retained");
    require(session.view().get_xattr_raw(number, 1, longest.c_str(), value, sizeof(value), required) == 0 &&
            required == 7 && !memcmp(value, "longraw", 7), "overlong public name retained through raw API");
    // Linux e2fsck rejects namespace index zero itself as an invalid name.
    // Its preservation/presentation assertions above remain useful for native
    // raw callers; remove that one unsupported Linux name before checking the
    // persisted, Linux-valid system collision and 255-byte raw short name.
    require(session.remove_xattr_raw(number, 0, "user.shadow", 1730000900) == 0,
            "remove the Linux-invalid index-zero fixture before independent fsck");
    require(session.view().get_xattr_raw(number, 7, "posix_acl_access", value, sizeof(value), required) == 0 &&
            required == 7 && !memcmp(value, "opaque7", 7), "Linux-valid collision persists after cleanup");
    require(session.view().get_xattr_raw(number, 1, longest.c_str(), value, sizeof(value), required) == 0 &&
            required == 7 && !memcmp(value, "longraw", 7), "Linux-valid long short-name persists after cleanup");
}

static void exercise(WriteSession &session)
{
    Inode initial = find(session, 2, "source");
    uint32_t number = initial.number;
    require(attribute(session, number, "user.linux") == "Linux generated body", "Linux inode-body attribute");
    require(attribute(session, number, "user.big") == large_value(), "Linux external binary attribute");
    char tiny[2];
    Size required = 0;
    require(session.view().get_xattr(number, "user.big", tiny, sizeof(tiny), required) == -ERANGE &&
            required == 600, "get ERANGE carries required size");
    require(session.set_xattr(number, "user.big", "x", 1, 1, 1730000900) == -EEXIST, "CREATE existing");
    require(session.set_xattr(number, "user.absent", "x", 1, 2, 1730000900) == -ENODATA, "REPLACE missing");
    require(session.set_xattr(number, "user.empty", nullptr, 0, 1, 1730000900) == 0, "empty attribute create");
    require(attribute(session, number, "user.empty").empty(), "empty value round trip");
    require(session.set_xattr_raw(number, 201, "private", "opaque", 6, 0, 1730000900) == 0,
            "unknown namespace create");
    require(session.set_xattr(number, "security.native", "native", 6, 0, 1730000900) == 0,
            "security namespace");
    int trusted = session.set_xattr(number, "trusted.native", "root", 4, 0, 1730000900);
    if (trusted) std::cerr << "trusted error=" << trusted << '\n';
    require(trusted == 0, "trusted namespace");
    require(session.set_xattr(number, "system.native", "sys", 3, 0, 1730000900) == 0, "system namespace");
    require(session.set_xattr(number, "user.big", large_value(1).data(), 600, 2, 1730000900) == 0,
            "external replace");
    require(attribute(session, number, "user.big") == large_value(1), "external replacement bytes");
    unsigned unknown = 0;
    require(session.view().list_xattr_raw(number, count_raw, &unknown) == 0 && unknown == 1,
            "unknown index survives ordinary writes");
    required = 0;
    require(session.view().list_xattr(number, nullptr, 0, required) == 0 && required > 0, "list size query");
    std::string names(required, '\0');
    require(session.view().list_xattr(number, names.data(), names.size() - 1, required) == -ERANGE,
            "list ERANGE");
    require(session.view().list_xattr(number, names.data(), names.size(), required) == 0 &&
            names.find("user.empty\0", 0, 11) != std::string::npos && names.find("private") == std::string::npos,
            "POSIX list hides unknown namespace");
    char raw[6];
    require(session.view().get_xattr_raw(number, 201, "private", raw, sizeof(raw), required) == 0 &&
            required == 6 && !memcmp(raw, "opaque", 6), "unknown raw value preserved");
    require(session.remove_xattr_raw(number, 201, "private", 1730000900) == 0, "unknown remove");
    for (const char *name : {"user.big", "user.empty", "security.native", "trusted.native", "system.native"})
        require(session.remove_xattr(number, name, 1730000900) == 0, "remove stored attribute");
    Inode final = find(session, 2, "source");
    require(final.xattr_block == 0 && final.blocks_512 == initial.blocks_512 - session.view().block_size() / 512 &&
            final.mtime == initial.mtime && final.ctime == 1730000900, "last external release and ctime only");
    require(attribute(session, number, "user.linux") == "Linux generated body", "body survives repacking");
    const char linux_value[] = "Linux generated body";
    require(session.set_xattr(number, "user.linux", linux_value, sizeof(linux_value) - 1, 2, 0x80000000ULL) == 0 &&
            find(session, 2, "source").ctime == 0x80000000ULL, "xattr ctime epoch after 2038");
}

int main(int argc, char **argv)
{
    require(argc == 5, "input output scenario normal|crash|exercise|bad");
    std::ifstream input(argv[1], std::ios::binary);
    std::vector<uint8_t> original((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    unsigned scenario = unsigned(std::stoul(argv[3]));
    std::string mode = argv[4];
    auto workspace = std::make_unique<WriteWorkspace>();
    Device device(original);
    auto session = std::make_unique<WriteSession>();
    require(session->open(xattr_io(device), *workspace) == 0, "xattr fixture mount");
    if (mode == "bad")
    {
        uint32_t number = find(*session, 2, "source").number;
        Size required = 0;
        require(session->view().get_xattr(number, "user.big", nullptr, 0, required) == -int(scenario),
                "malformed/unsupported attribute rejected");
        device.writes = 0;
        require(session->set_xattr(number, "user.new", "x", 1, 0, 1730000900) == -int(scenario) &&
                !device.writes, "malformed attribute mutation issues no write");
        return 0;
    }
    if (mode == "exercise" || mode == "presentation")
    {
        if (mode == "exercise") exercise(*session);
        else presentation(*session);
        require(session->close() == 0, "exercise close");
        fsck(argv[2], device.durable);
        return 0;
    }
    device.calls = 0;
    require(apply_xattr(*session, scenario) == 0 && changed_xattr(*session, scenario), "successful xattr operation");
    if (scenario >= 5)
        require(attribute(*session, find(*session, 2, "other").number, "user.big") == large_value(), "shared peer unchanged");
    require(session->close() == 0, "normal xattr close");
    size_t closed_reads = read_calls;
    require(session->set_xattr(2, "user.closed", "x", 1, 0, 1730000900) == -EINVAL && read_calls == closed_reads,
            "closed session rejects mutation before device access");
    size_t calls = device.calls;
    fsck(argv[2], device.durable);
    if (mode == "normal") return 0;
    if (mode == "torn" || mode == "oom")
    {
        device = Device(original);
        session = std::make_unique<WriteSession>();
        require(session->open(xattr_io(device), *workspace) == 0, "torn-checkpoint fixture mount");
        device.calls = 0;
        device.short_offset = find(*session, 2, "source").xattr_block * session->view().block_size();
        device.short_prefix = scenario == 5 ? 8 : 100;
        require(apply_xattr(*session, scenario) == -EIO && session->failed() && device.short_seen,
                "tear the external EA home checkpoint after durable journal commit");
        device.current = device.durable;
        device.short_offset = std::numeric_limits<uint64_t>::max();
        if (mode == "oom")
        {
            session = std::make_unique<WriteSession>();
            size_t writes = device.writes;
            refuse_owner_allocation = true;
            int rejected = session->open(xattr_io(device), *workspace);
            refuse_owner_allocation = false;
            require(!rejected && !session->failed() && device.writes > writes && changed_xattr(*session, scenario),
                    "bounded owner census recovers without any temporary calloc");
            require(session->close() == 0, "allocation-independent recovery close");
            fsck(argv[2], device.durable);
            return 0;
        }
        session = std::make_unique<WriteSession>();
        require(session->open(xattr_io(device), *workspace) == 0 && changed_xattr(*session, scenario),
                "repair torn external block from complete journal after-state");
        if (scenario == 5)
            require(attribute(*session, find(*session, 2, "other").number, "user.big") == large_value(),
                    "shared peer survives torn checkpoint");
        require(session->close() == 0, "torn recovery close");
        fsck(argv[2], device.durable);
        return 0;
    }
    unsigned states = 0;
    for (bool through : {false, true}) for (bool persists : {false, true})
        for (size_t cut = 0; cut < (mode == "latch" ? 1 : calls); ++cut)
        {
            device = Device(original);
            session = std::make_unique<WriteSession>();
            require(session->open(xattr_io(device), *workspace) == 0, "crash fixture mount");
            device.calls = 0;
            device.cut = cut;
            device.write_through = through;
            device.failed_persists = persists;
            int error = apply_xattr(*session, scenario);
            if (!error) error = session->close();
            require(error == -EIO && session->failed(), "xattr I/O failure latches");
            size_t stopped = device.calls;
            size_t stopped_reads = read_calls;
            require(session->set_xattr(2, "user.stopped", "x", 1, 0, 1730000900) == -EIO &&
                    session->close() == -EIO && device.calls == stopped && read_calls == stopped_reads,
                    "failed session stops all further mutation I/O");
            device.current = device.durable;
            device.cut = std::numeric_limits<size_t>::max();
            session = std::make_unique<WriteSession>();
            int recovery = session->open(xattr_io(device), *workspace);
            if (recovery) std::cerr << "recovery=" << recovery << " cut=" << cut << " through=" << through <<
                                      " persists=" << persists << " scenario=" << scenario << '\n';
            require(recovery == 0, "recover xattr transaction");
            changed_xattr(*session, scenario);
            if (scenario >= 5)
                require(attribute(*session, find(*session, 2, "other").number, "user.big") == large_value(),
                        "shared peer unchanged after crash");
            require(session->close() == 0, "recovered xattr close");
            fsck(argv[2], device.durable);
            ++states;
        }
    std::cout << states << " xattr crash states checked by Linux fsck\n";
    return 0;
}
