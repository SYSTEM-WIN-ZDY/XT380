#include <algorithm>
#include <array>
#include <vector>
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <thread>

struct Node
{
    std::string path, data;
    size_t      size{};
    uint64_t    type{};
};
using vfs_node_t = Node *;
enum
{
    file_dir     = 1,
    file_symlink = 2,
    file_block   = 4,
    file_stream  = 8,
    file_fbdev   = 16,
    file_pipe    = 32,
    file_socket  = 64
};
static std::map<std::string, std::unique_ptr<Node>> files;
static bool     producing, readonly_var, readonly_all, rotation_failure, feed_limit, fail_thread;
static unsigned sleeps, stop_after  = 80, serial_calls, thread_calls, failures;
static unsigned random_calls;
static std::string serial_header;
static size_t   fs_calls, max_write = SIZE_MAX;
static uint64_t clock_ns = 1;
static std::vector<size_t>   write_sizes;
static std::vector<uint64_t> delays;
struct Stop
{
};
static Node *add(const std::string &path, const std::string &data = {}, uint64_t type = 0)
{
    auto node    = std::make_unique<Node>();
    node->path   = path;
    node->data   = data;
    node->size   = data.size();
    node->type   = type;
    auto *result = node.get();
    files[path]  = std::move(node);
    return result;
}
static void fs()
{
    assert(!producing);
    ++fs_calls;
}
static vfs_node_t vfs_open(const char *path)
{
    fs();
    auto i = files.find(path);
    return i == files.end() ? nullptr : i->second.get();
}
static int vfs_mkfile(const char *path)
{
    fs();
    if (readonly_all || (readonly_var && !std::strncmp(path, "/var", 4))) return -1;
    if (files.count(path)) return -1;
    add(path);
    return 0;
}
static int vfs_close(vfs_node_t)
{
    fs();
    return 0;
}
static int vfs_resize(vfs_node_t file, size_t size)
{
    fs();
    if (readonly_all || (readonly_var && !file->path.compare(0, 4, "/var"))) return -1;
    file->data.resize(size);
    return 0; // FAT's vnode size remains stale until a synced write.
}
static size_t vfs_read(vfs_node_t file, void *output, size_t offset, size_t count)
{
    fs();
    count = std::min(count, file->data.size() - offset);
    std::memcpy(output, file->data.data() + offset, count);
    return count;
}
static size_t vfs_write(vfs_node_t file, void *data, size_t offset, size_t count)
{
    fs();
    if (readonly_all || (readonly_var && !file->path.compare(0, 4, "/var"))) return SIZE_MAX;
    if (rotation_failure && file->path.find("previous") != std::string::npos && count) return SIZE_MAX;
    if (count && failures)
    {
        --failures;
        return SIZE_MAX;
    }
    count = std::min(count, max_write);
    if (count) write_sizes.push_back(count);
    if (file->data.size() < offset + count) file->data.resize(offset + count);
    std::memcpy(file->data.data() + offset, data, count);
    file->size = file->data.size();
    return count;
}
struct Writer;
using Handler = uint8_t (*)(Writer *, char);
struct Writer
{
    void   *data;
    Handler handler;
};
static size_t vwprintf(Writer *writer, const char *format, va_list args)
{
    char output[4096];
    int  count = std::vsnprintf(output, sizeof(output), format, args);
    assert(count >= 0 && count < int(sizeof(output)));
    for (int i = 0; i < count; ++i)
        writer->handler(writer, output[i]);
    return size_t(count);
}
static void write_serial_string(const char *header)
{
    assert(!producing);
    serial_header = header;
    ++serial_calls;
}
static uint32_t kernel_random_u32()
{
    const uint32_t boot_id[] = {0x01234567, 0x89abcdef, 0x00112233, 0x44556677};
    assert(!producing && random_calls < 4);
    return boot_id[random_calls++];
}
static uint64_t nanoTime()
{
    return clock_ns;
}
static size_t create_kernel_thread(void *, void *, char *name, void *)
{
    assert(!producing && !std::strcmp(name, "gfx-log"));
    ++thread_calls;
    return fail_thread ? SIZE_MAX : 0;
}
void        graphics_diagnostics_printf(const char *, ...);
static void scheduler_sleep_ns(uint64_t duration)
{
    assert(!producing);
    clock_ns += duration;
    delays.push_back(duration);
    if (feed_limit)
        for (unsigned i = 0; i < 64; ++i) graphics_diagnostics_printf("%s\n", std::string(511, 'C').c_str());
    if (++sleeps > stop_after) throw Stop{};
}
static std::atomic<bool> pause_first{}, first_reserved{}, release_first{};
static void diagnostic_before_copy(uint64_t ticket)
{
    if (!pause_first.load() || ticket != 0) return;
    first_reserved.store(true, std::memory_order_release);
    while (!release_first.load(std::memory_order_acquire)) std::this_thread::yield();
}
#include "graphics_diagnostic_log_production.inc"

static void capture(const char *value)
{
    const auto before = fs_calls;
    producing         = true;
    graphics_diagnostics_printf("%s", value);
    producing = false;
    assert(fs_calls == before && !serial_calls);
}
static void run_worker()
{
    sleeps = 0;
    try
    {
        worker(nullptr);
    } catch (const Stop &)
    {
    };
}
static void queue_concurrency()
{
    struct Sample
    {
        uint64_t sequence, check;
        char     padding[48];
    };
    constexpr uint64_t count = 20000;
    std::atomic<bool>  done{};
    uint64_t           accepted = 0, seen = 0, last = 0;
    std::thread        producer([&] {
        for (uint64_t i = 1; i <= count; ++i)
        {
            Sample row{};
            row.sequence = i;
            row.check    = i ^ 0x123456789abcdefULL;
            std::memset(row.padding, int(i & 255), sizeof(row.padding));
            auto before = __atomic_load_n(&head, __ATOMIC_RELAXED);
            enqueue(reinterpret_cast<char *>(&row), sizeof(row));
            if (before != __atomic_load_n(&head, __ATOMIC_RELAXED)) ++accepted;
        }
        done.store(true, std::memory_order_release);
    });
    for (;;)
    {
        Sample rows[7];
        size_t bytes = take(reinterpret_cast<char *>(rows), sizeof(rows));
        assert(!(bytes % sizeof(Sample)));
        for (size_t n = 0; n < bytes / sizeof(Sample); ++n)
        {
            auto &r = rows[n];
            assert(r.sequence > last && r.check == (r.sequence ^ 0x123456789abcdefULL));
            for (char c : r.padding)
                assert(uint8_t(c) == uint8_t(r.sequence));
            last = r.sequence;
            ++seen;
        }
        if (!bytes && done.load(std::memory_order_acquire) &&
            __atomic_load_n(&head, __ATOMIC_ACQUIRE) == __atomic_load_n(&tail, __ATOMIC_RELAXED))
            break;
        std::this_thread::yield();
    }
    producer.join();
    assert(seen == accepted && accepted + dropped == count);
}
static void queue_multiple_producers()
{
    struct Row { uint64_t writer, sequence, checksum; char payload[40]; };
    constexpr unsigned writers = 4, count = 20000;
    std::atomic<unsigned> done{};
    std::atomic<uint64_t> accepted{};
    std::vector<std::thread> threads;
    for (unsigned w = 0; w < writers; ++w)
        threads.emplace_back([&, w] {
            for (unsigned n = 0; n < count; ++n)
            {
                Row row{}; row.writer = w; row.sequence = n;
                row.checksum = (uint64_t(w) << 32 | n) ^ 0x123456789abcdefULL;
                memset(row.payload, int(n % 251), sizeof(row.payload));
                if (enqueue(reinterpret_cast<char *>(&row), sizeof(row))) ++accepted;
            }
            ++done;
        });
    uint64_t seen = 0;
    std::array<uint64_t, writers> last{};
    std::array<bool, writers> have{};
    while (done != writers || __atomic_load_n(&head, __ATOMIC_ACQUIRE) != __atomic_load_n(&tail, __ATOMIC_RELAXED))
    {
        Row rows[7]; const auto bytes = take(reinterpret_cast<char *>(rows), sizeof(rows));
        assert(bytes % sizeof(Row) == 0);
        for (unsigned n = 0; n < bytes / sizeof(Row); ++n)
        {
            const auto &r = rows[n];
            assert(r.writer < writers && r.sequence < count);
            assert(r.checksum == ((r.writer << 32 | r.sequence) ^ 0x123456789abcdefULL));
            assert(!have[r.writer] || r.sequence > last[r.writer]);
            have[r.writer] = true; last[r.writer] = r.sequence;
            for (char c : r.payload) assert(uint8_t(c) == r.sequence % 251);
            ++seen;
        }
        if (!bytes) std::this_thread::yield();
    }
    for (auto &thread : threads) thread.join();
    assert(seen == accepted && seen + __atomic_load_n(&dropped, __ATOMIC_RELAXED) == writers * count);
}
static void queue_unpublished_ticket()
{
    pause_first = true;
    std::thread first([] { assert(enqueue("first\n", 6)); });
    while (!first_reserved.load(std::memory_order_acquire)) std::this_thread::yield();
    assert(enqueue("second\n", 7));
    char output[64]{};
    assert(take(output, sizeof(output)) == 0);
    release_first.store(true, std::memory_order_release);
    first.join();
    assert(take(output, sizeof(output)) == 13 && !memcmp(output, "first\nsecond\n", 13));
    assert(take(output, sizeof(output)) == 0 && dropped == 0);
}
int main(int argc, char **argv)
{
    assert(argc == 3);
    const std::string scenario = argv[1];
    add("/var/log/xj380", {}, file_dir);
    if (scenario == "mpsc") { queue_multiple_producers(); return 0; }
    if (scenario == "unpublished") { queue_unpublished_ticket(); return 0; }
    if (scenario == "concurrent")
    {
        queue_concurrency();
        return 0;
    }
    if (scenario == "start")
    {
        fail_thread = true;
        assert(!graphics_diagnostics_start() && thread_calls == 1);
        assert(!graphics_diagnostics_start() && thread_calls == 1);
        clock_ns    += 1000000000ULL;
        fail_thread  = false;
        assert(graphics_diagnostics_start() && thread_calls == 2);
        assert(graphics_diagnostics_start() && thread_calls == 2);
        return 0;
    }
    std::string expected = "FRAME_TIME id=7 kind=full total_us=123456\nINTEL_BATCH seq=8 status=0\n";
    capture(expected.c_str());
    if (scenario == "batch")
    {
        for (unsigned i = 0; i < 70; ++i)
        {
            const std::string row(1024, char('A' + i % 26));
            capture(row.c_str());
            expected += row;
        }
    }
    if (scenario == "rotate-large") add(kCurrent, std::string(65543, 'R'));
    if (scenario == "rotate" || scenario == "rotate-failure")
    {
        add(kCurrent, "previous boot");
        add(kPrevious, "older and longer boot record");
        rotation_failure = scenario == "rotate-failure";
    }
    if (scenario == "short") max_write = 7;
    if (scenario == "retry") failures = 3;
    if (scenario == "readonly") readonly_var = true;
    if (scenario == "unavailable")
    {
        readonly_all = true;
        run_worker();
        assert(!files.count(kCurrent) && head != tail);
        readonly_all = false;
        serial_calls = 0;
    }
    if (scenario == "overflow")
        for (unsigned i = 0; i < 500; ++i)
            capture("entire record\n");
    if (scenario == "format") capture(std::string(2048, 'Z').c_str());
    if (scenario == "limit")
    {
        feed_limit = true;
        stop_after = 20000;
    }
    run_worker();
    const char *path = scenario == "readonly" || scenario == "rotate-failure" ? kFallback : kCurrent;
    assert(files.count(path));
    const auto &data = files.at(path)->data;
    const std::string header = std::string("graphics timing: file=") + path +
                               " (FRAME_TIME / INTEL_BATCH) boot_id=0123456789abcdef0011223344556677" +
                               " module_build_id=" + argv[2] + '\n';
    assert(random_calls == 4 && serial_header == header && data.compare(0, header.size(), header) == 0);
    assert(data.find(expected) != std::string::npos);
    assert(serial_calls == 1); // No FRAME_TIME/INTEL_BATCH reaches serial or the screen observer.
    if (scenario == "overflow" || scenario == "format")
        assert(data.find("GRAPHICS_LOG_DROPPED") != std::string::npos);
    else if (scenario != "limit")
        assert(data == header + expected);
    if (scenario == "rotate") assert(files.at(kPrevious)->data == "previous boot");
    if (scenario == "rotate-failure") assert(files.at(kCurrent)->data == "previous boot");
    if (scenario == "rotate-large")
    {
        assert(files.at(kPrevious)->data == std::string(65543, 'R'));
        assert((write_sizes == std::vector<size_t>{32768, 32768, 7, header.size(), expected.size()}));
    }
    if (scenario == "batch")
    {
        assert((write_sizes == std::vector<size_t>{header.size(), expected.size() - 39 * 1024, 32768, 7 * 1024}));
        assert(delays.at(0) == 1000000 && delays.at(1) == 1000000 && delays.at(2) == 1000000);
        assert(delays.at(3) == 100000000 && delays.at(4) == 250000000);
    }
    if (scenario == "short")
        for (size_t i = 0; i + 1 < write_sizes.size(); ++i) assert(delays.at(i) == 1000000);
    if (scenario == "limit")
    {
        assert(capped && data.size() <= kFileLimit && data.find("GRAPHICS_LOG_LIMIT") != std::string::npos);
        const size_t prefix = header.size() + expected.size();
        const size_t rows   = (kFileLimit - 256 - prefix) / 512;
        assert(data.find("GRAPHICS_LOG_LIMIT") == prefix + rows * 512 && !dropped);
        auto before = head;
        graphics_diagnostics_printf("after cap");
        assert(head == before);
    }
    std::puts("PASS file-only graphics diagnostics, bounded capture and writer");
}
