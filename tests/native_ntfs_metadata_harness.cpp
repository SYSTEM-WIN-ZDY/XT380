// SPDX-License-Identifier: Apache-2.0
// Original NTFS transaction fault model. Never opens host block devices.
#include "write.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
struct Storage
{
    struct Io
    {
        bool     flush;
        unsigned ordinal;
        uint64_t offset;
        size_t   length;
    };
    std::vector<uint8_t> visible, durable;
    unsigned             writes = 0, flushes = 0, fail_write = 0, fail_flush = 0;
    bool                 trace = false;
    std::vector<Io>      events;
};
static bool read_image(void *p, uint64_t at, void *out, size_t n)
{
    auto &s = *static_cast<Storage *>(p);
    if (at > s.visible.size() || n > s.visible.size() - at) abort();
    memcpy(out, s.visible.data() + at, n);
    return true;
}
static bool write_image(void *p, uint64_t at, const void *input, size_t n)
{
    auto &s = *static_cast<Storage *>(p);
    if (at > s.visible.size() || n > s.visible.size() - at || (at | n) % (s.visible[11] | unsigned(s.visible[12]) << 8))
        abort();
    ++s.writes;
    if (s.trace) s.events.push_back({false, s.writes, at, n});
    if (s.writes == s.fail_write)
    {
        memcpy(s.visible.data() + at, input, n / 2);
        return false;
    }
    memcpy(s.visible.data() + at, input, n);
    return true;
}
static bool flush_image(void *p)
{
    auto &s = *static_cast<Storage *>(p);
    ++s.flushes;
    if (s.trace) s.events.push_back({true, s.flushes, 0, 0});
    if (s.flushes == s.fail_flush) return false;
    s.durable = s.visible;
    return true;
}

static int execute(xjntfs::WriteSession &session, xjntfs::Volume &v, xjntfs::Workspace &w, const char *operation)
{
    xjntfs::Inode root, inode, dir;
    size_t        done  = 0;
    int           error = v.root(root, w);
    if (error) return error;
    if (!strcmp(operation, "create")) return session.create(root, "new.txt", false, 133700000000000000ULL, inode);
    if (!strncmp(operation, "create:", 7))
        return session.create(root, operation + 7, false, 133700000000000000ULL, inode);
    if (!strcmp(operation, "prepare-recovery"))
        return session.create(root, "recovered.txt", false, 133700000000000000ULL, inode);
    if (!strncmp(operation, "fill:", 5))
    {
        unsigned count = unsigned(strtoul(operation + 5, nullptr, 10));
        for (unsigned i = 0; i < count; ++i)
        {
            char name[48];
            if (!(i % 60))
            {
                snprintf(name, sizeof(name), "bucket-%u", i / 60);
                error = session.create(root, name, true, 133700000000000000ULL, dir);
                if (error) return error;
            }
            snprintf(name, sizeof(name), "entry-%03u", i);
            error = session.create(dir, name, false, 133700000000000000ULL, inode);
            if (error) return error;
        }
        return 0;
    }
    if (!strcmp(operation, "mkdir")) return session.create(root, "newdir", true, 133700000000000000ULL, inode);
    if (!strcmp(operation, "unlink")) return session.unlink(root, "data.bin");
    if (!strcmp(operation, "rmdir")) return session.unlink(root, "newdir");
    if (!strcmp(operation, "rename")) return session.rename(root, "data.bin", root, "Renamed-中文.bin");
    if (!strcmp(operation, "move"))
    {
        error = v.lookup(root, "newdir", dir, w);
        return error ? error : session.rename(root, "data.bin", dir, "moved.bin");
    }
    if (!strcmp(operation, "recover")) return 0;
    error = v.lookup(root, "data.bin", inode, w);
    if (error) return error;
    if (!strcmp(operation, "grow")) return session.resize(inode, 20000, 133700000000000000ULL);
    if (!strcmp(operation, "shrink")) return session.resize(inode, 17, 133700000000000000ULL);
    if (!strcmp(operation, "pwrite"))
    {
        std::vector<uint8_t> data(6000, 0xb6);
        return session.pwrite(inode, 14000, data.data(), data.size(), 133700000000000000ULL, done);
    }
    return -22;
}
using Snapshot = std::vector<std::pair<std::string, std::vector<uint8_t>>>;
static int capture(xjntfs::Volume &volume, xjntfs::Workspace &work, const xjntfs::Inode &dir, const std::string &path,
                   Snapshot &out, unsigned depth = 0)
{
    if (depth > 4) return -1;
    std::vector<xjntfs::DirectoryEntry> entries;
    auto                                collect = [](void *p, const xjntfs::DirectoryEntry &entry) -> int {
        static_cast<std::vector<xjntfs::DirectoryEntry> *>(p)->push_back(entry);
        return 0;
    };
    int error = volume.list_directory(dir, collect, &entries, work);
    if (error) return error;
    for (const auto &entry : entries)
    {
        if ((entry.reference & 0xffffffffffffULL) < 16) continue;
        xjntfs::Inode inode;
        error = volume.read_inode(entry.reference, inode, work);
        if (error) return error;
        std::string          name = path + entry.name + (inode.directory ? "/" : "");
        std::vector<uint8_t> data;
        if (!inode.directory)
        {
            if (inode.size > 4 * 1024 * 1024) return -1;
            data.resize(size_t(inode.size));
            size_t done;
            error = volume.read(inode, 0, data.data(), data.size(), done, work);
            if (error || done != data.size()) return -1;
        }
        out.emplace_back(name, std::move(data));
        if (inode.directory)
        {
            error = capture(volume, work, inode, name, out, depth + 1);
            if (error) return error;
        }
    }
    std::sort(out.begin(), out.end());
    return 0;
}
static Snapshot state(Storage &storage)
{
    auto          volume = std::make_unique<xjntfs::Volume>();
    auto          work   = std::make_unique<xjntfs::Workspace>();
    xjntfs::Inode root;
    Snapshot      result;
    int           error = volume->mount(read_image, &storage, storage.visible.size(), *work);
    if (!error) error = volume->root(root, *work);
    if (!error) error = capture(*volume, *work, root, "/", result);
    if (error)
    {
        fprintf(stderr, "state error %d\n", error);
        abort();
    }
    return result;
}
static int matrix(const std::vector<uint8_t> &base, const char *operation, bool imported = false)
{
    unsigned             cases = 0, recovery_cases = 0;
    std::vector<uint8_t> dirty = imported ? base : std::vector<uint8_t>();
    Storage              original;
    original.visible = original.durable = base;
    Snapshot before                     = imported ? Snapshot() : state(original), after;
    unsigned writes = 0, flushes = 0;
    {
        Storage s;
        s.visible = s.durable = base;
        auto v                = std::make_unique<xjntfs::Volume>();
        auto w                = std::make_unique<xjntfs::Workspace>();
        auto ws               = std::make_unique<xjntfs::WriteWorkspace>();
        auto session          = std::make_unique<xjntfs::WriteSession>();
        int  error            = session->open({read_image, write_image, flush_image, &s, base.size()}, *v, *w, *ws);
        if (!error) error = execute(*session, *v, *w, operation);
        if (error)
        {
            fprintf(stderr, "baseline %s %d\n", operation, error);
            return 2;
        }
        writes  = s.writes;
        flushes = s.flushes;
        after   = state(s);
    }
    for (unsigned mode = 0; mode < 2; ++mode)
        for (unsigned cut = 1; cut <= (mode ? flushes : writes); ++cut)
            for (unsigned persist = 0; persist < 2; ++persist)
            {
                Storage s;
                s.visible = s.durable = base;
                s.fail_write          = mode ? 0 : cut;
                s.fail_flush          = mode ? cut : 0;
                {
                    auto v       = std::make_unique<xjntfs::Volume>();
                    auto w       = std::make_unique<xjntfs::Workspace>();
                    auto ws      = std::make_unique<xjntfs::WriteWorkspace>();
                    auto session = std::make_unique<xjntfs::WriteSession>();
                    int  error   = session->open({read_image, write_image, flush_image, &s, base.size()}, *v, *w, *ws);
                    if (!error) error = execute(*session, *v, *w, operation);
                    if (error != -5 || !session->failed())
                    {
                        fprintf(stderr, "fault not latched %s %u %u %u error %d\n", operation, mode, cut, persist,
                                error);
                        return 3;
                    }
                    unsigned io = s.writes + s.flushes;
                    if (session->sync() != -5 || s.writes + s.flushes != io)
                    {
                        fprintf(stderr, "retry issued I/O\n");
                        return 4;
                    }
                }
                s.visible    = persist ? s.visible : s.durable;
                s.durable    = s.visible;
                s.fail_write = s.fail_flush = 0;
                s.writes = s.flushes = 0;
                {
                    auto check   = std::make_unique<xjntfs::Volume>();
                    auto scratch = std::make_unique<xjntfs::Workspace>();
                    int  ro      = check->mount(read_image, &s, base.size(), *scratch);
                    if (ro && dirty.empty()) dirty = s.visible;
                }
                auto v        = std::make_unique<xjntfs::Volume>();
                auto w        = std::make_unique<xjntfs::Workspace>();
                auto ws       = std::make_unique<xjntfs::WriteWorkspace>();
                auto recovery = std::make_unique<xjntfs::WriteSession>();
                int  error    = recovery->open({read_image, write_image, flush_image, &s, base.size()}, *v, *w, *ws);
                if (error)
                {
                    fprintf(stderr, "recovery %s mode %u cut %u persist %u error %d\n", operation, mode, cut, persist,
                            error);
                    return 5;
                }
                Snapshot actual = state(s);
                if (actual != after && (imported || actual != before))
                {
                    fprintf(stderr, "mixed transaction %s %u %u %u\n", operation, mode, cut, persist);
                    return 6;
                }
                ++cases;
            }
    // Repeat power loss at every boundary of a recovery that actually redoes
    // metadata, then recover again. Restart repair-only images are insufficient.
    if (dirty.empty())
    {
        fprintf(stderr, "no dirty image captured\n");
        return 7;
    }
    for (unsigned attempt = 0; attempt < 2; ++attempt)
    {
        Storage s;
        s.visible = s.durable = dirty;
        auto v                = std::make_unique<xjntfs::Volume>();
        auto w                = std::make_unique<xjntfs::Workspace>();
        auto ws               = std::make_unique<xjntfs::WriteWorkspace>();
        auto session          = std::make_unique<xjntfs::WriteSession>();
        int  error            = session->open({read_image, write_image, flush_image, &s, base.size()}, *v, *w, *ws);
        if (error) return 8;
        if (s.writes > 2) break; // The earliest failure may only tear a clean restart.
        // Select a durable dirty restart by failing immediately before the
        // final home-page flush of a normal transaction.
        Storage prepare;
        prepare.visible = prepare.durable = base;
        prepare.fail_flush                = flushes - 2;
        auto pv                           = std::make_unique<xjntfs::Volume>();
        auto pw                           = std::make_unique<xjntfs::Workspace>();
        auto pws                          = std::make_unique<xjntfs::WriteWorkspace>();
        auto ps                           = std::make_unique<xjntfs::WriteSession>();
        error = ps->open({read_image, write_image, flush_image, &prepare, base.size()}, *pv, *pw, *pws);
        if (!error) error = execute(*ps, *pv, *pw, operation);
        if (error != -5) return 9;
        dirty = prepare.durable;
    }
    unsigned recovery_writes = 0, recovery_flushes = 0;
    {
        Storage s;
        s.visible = s.durable = dirty;
        auto v                = std::make_unique<xjntfs::Volume>();
        auto w                = std::make_unique<xjntfs::Workspace>();
        auto ws               = std::make_unique<xjntfs::WriteWorkspace>();
        auto session          = std::make_unique<xjntfs::WriteSession>();
        if (session->open({read_image, write_image, flush_image, &s, base.size()}, *v, *w, *ws)) return 10;
        recovery_writes  = s.writes;
        recovery_flushes = s.flushes;
    }
    if (recovery_writes <= 2) return 11;
    for (unsigned mode = 0; mode < 2; ++mode)
        for (unsigned cut = 1; cut <= (mode ? recovery_flushes : recovery_writes); ++cut)
            for (unsigned persist = 0; persist < 2; ++persist)
            {
                Storage s;
                s.visible = s.durable = dirty;
                s.fail_write          = mode ? 0 : cut;
                s.fail_flush          = mode ? cut : 0;
                {
                    auto v        = std::make_unique<xjntfs::Volume>();
                    auto w        = std::make_unique<xjntfs::Workspace>();
                    auto ws       = std::make_unique<xjntfs::WriteWorkspace>();
                    auto recovery = std::make_unique<xjntfs::WriteSession>();
                    if (recovery->open({read_image, write_image, flush_image, &s, base.size()}, *v, *w, *ws) != -5)
                        return 12;
                }
                s.visible    = persist ? s.visible : s.durable;
                s.durable    = s.visible;
                s.fail_write = s.fail_flush = 0;
                auto v                      = std::make_unique<xjntfs::Volume>();
                auto w                      = std::make_unique<xjntfs::Workspace>();
                auto ws                     = std::make_unique<xjntfs::WriteWorkspace>();
                auto recovery               = std::make_unique<xjntfs::WriteSession>();
                int  error = recovery->open({read_image, write_image, flush_image, &s, base.size()}, *v, *w, *ws);
                if (error || state(s) != after)
                {
                    fprintf(stderr, "repeat recovery failed %d %u %u %u\n", error, mode, cut, persist);
                    return 13;
                }
                ++recovery_cases;
            }
    printf("{\"cases\":%u,\"recovery_cases\":%u,\"writes\":%u,\"flushes\":%u}\n", cases, recovery_cases, writes,
           flushes);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) return 1;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 1;
    fseeko(f, 0, SEEK_END);
    size_t bytes = size_t(ftello(f));
    fseeko(f, 0, SEEK_SET);
    if (bytes > 128 * 1024 * 1024) return 1;
    Storage s;
    s.visible.resize(bytes);
    if (fread(s.visible.data(), 1, bytes, f) != bytes) return 1;
    fclose(f);
    s.durable = s.visible;
    s.trace   = argc > 3 && !strcmp(argv[3], "trace");
    if (!strcmp(argv[2], "matrix")) return argc > 3 ? matrix(s.visible, argv[3]) : 1;
    if (!strcmp(argv[2], "recover-matrix")) return matrix(s.visible, "recover", true);

    auto v       = std::make_unique<xjntfs::Volume>();
    auto w       = std::make_unique<xjntfs::Workspace>();
    auto ws      = std::make_unique<xjntfs::WriteWorkspace>();
    auto session = std::make_unique<xjntfs::WriteSession>();
    if (argc > 3 && !strncmp(argv[3], "write:", 6)) s.fail_write = unsigned(strtoul(argv[3] + 6, nullptr, 10));
    if (argc > 3 && !strncmp(argv[3], "flush:", 6)) s.fail_flush = unsigned(strtoul(argv[3] + 6, nullptr, 10));
    unsigned logical_sector =
        argc > 3 && !strncmp(argv[3], "geometry:", 9) ? unsigned(strtoul(argv[3] + 9, nullptr, 10)) : 0;
    int error = session->open({read_image, write_image, flush_image, &s, bytes, logical_sector}, *v, *w, *ws);
    printf("{\"open\":%d", error);
    if (!error)
    {
        error       = execute(*session, *v, *w, argv[2]);
        size_t done = !error && !strcmp(argv[2], "pwrite") ? 6000 : 0;
        printf(",\"result\":%d,\"done\":%zu", error, done);
    }
    bool  persist = argc > 4 && !strcmp(argv[4], "persist");
    auto &saved   = persist ? s.visible : s.durable;
    f             = fopen(argv[1], "wb");
    if (!f || fwrite(saved.data(), 1, saved.size(), f) != saved.size()) return 1;
    fclose(f);
    printf(",\"writes\":%u,\"flushes\":%u,\"failed\":%s}\n", s.writes, s.flushes, session->failed() ? "true" : "false");
    for (const auto &event : s.events)
        printf("{\"event\":\"%s\",\"ordinal\":%u,\"offset\":%llu,\"length\":%zu}\n", event.flush ? "flush" : "write",
               event.ordinal, static_cast<unsigned long long>(event.offset), event.length);
    return 0;
}
