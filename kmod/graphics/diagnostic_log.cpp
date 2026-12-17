#include <errno.h>
#include <fs/vfs/vfs.h>
#include <graphics/diagnostic_log.h>
#include <proto.hpp>
#include <rng.h>
#include <task/scheduler.h>

// build_id.ld labels the GNU ELF note emitted by --build-id=sha1. Read it
// from the loaded module so replacing the file on disk cannot change the ID.
struct GraphicsBuildIdNote
{
    uint32_t name_size, value_size, type;
    char     owner[4];
    uint8_t  value[20];
};
extern "C" const GraphicsBuildIdNote graphics_build_id_note __attribute__((visibility("hidden")));

namespace {
constexpr size_t kRecordBytes = 1024, kRecords = 256, kFileLimit = 4 * 1024 * 1024;
constexpr char   kCurrent[]  = "/var/log/xj380/graphics-current.log";
constexpr char   kPrevious[] = "/var/log/xj380/graphics-previous.log";
constexpr char   kFallback[] = "/tmp/xj380-graphics.log";
struct Record
{
    char   bytes[kRecordBytes];
    size_t length;
    uint64_t ready;
};
Record   records[kRecords];
uint64_t head, tail;
uint64_t dropped;
unsigned started;
bool     capped;
// The one file worker rotates the previous boot before it starts draining
// records. Share its staging space between those phases, off the kernel stack.
char pending[32 * 1024];

// Multiple product workers may enqueue after input-owner separation. Reserve
// a ticket before touching a slot, then publish a whole record. The consumer
// stops at an unfinished ticket instead of reading partial bytes. Producers
// never wait for the worker they may have interrupted; CAS attempts are finite.
bool enqueue(const char *data, size_t length)
{
    if (__atomic_load_n(&capped, __ATOMIC_ACQUIRE)) return false;
    if (length > kRecordBytes)
    {
        __atomic_add_fetch(&dropped, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    uint64_t at = __atomic_load_n(&head, __ATOMIC_RELAXED);
    for (unsigned attempts = 0; attempts < 8; ++attempts)
    {
        if (at - __atomic_load_n(&tail, __ATOMIC_ACQUIRE) >= kRecords) break;
        if (!__atomic_compare_exchange_n(&head, &at, at + 1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) continue;
        auto &record = records[at % kRecords];
        memcpy(record.bytes, data, length);
        record.length = length;
        __atomic_store_n(&record.ready, at + 1, __ATOMIC_RELEASE);
        return true;
    }
    __atomic_add_fetch(&dropped, 1ULL, __ATOMIC_RELAXED);
    return false;
}

size_t take(char *output, size_t capacity, bool *first_too_large = nullptr)
{
    size_t used = 0;
    uint64_t at = __atomic_load_n(&tail, __ATOMIC_RELAXED);
    while (at != __atomic_load_n(&head, __ATOMIC_ACQUIRE))
    {
        const auto &record = records[at % kRecords];
        if (__atomic_load_n(&record.ready, __ATOMIC_ACQUIRE) != at + 1) break;
        if (record.length > capacity - used)
        {
            if (!used && first_too_large) *first_too_large = true;
            break;
        }
        memcpy(output + used, record.bytes, record.length);
        used += record.length;
        __atomic_store_n(&tail, ++at, __ATOMIC_RELEASE);
    }
    return used;
}

struct Format
{
    char   bytes[kRecordBytes];
    size_t used{};
    bool   truncated{};
};

uint8_t format_char(Writer *writer, char byte)
{
    auto &output = *static_cast<Format *>(writer->data);
    if (output.used < sizeof(output.bytes))
        output.bytes[output.used++] = byte;
    else
        output.truncated = true;
    return 1;
}

bool regular(vfs_node_t file)
{
    return file &&
           !(file->type & (file_dir | file_symlink | file_block | file_stream | file_fbdev | file_pipe | file_socket));
}

vfs_node_t open_file(const char *path)
{
    auto *file = vfs_open(path);
    if (!file)
    {
        if (vfs_mkfile(path)) return nullptr;
        file = vfs_open(path);
    }
    if (regular(file)) return file;
    if (file) vfs_close(file);
    return nullptr;
}

bool truncate_file(vfs_node_t file)
{
    if (vfs_resize(file, 0)) return false;
    // FAT publishes truncation to its directory entry on the next synced write.
    char empty = 0;
    return vfs_write(file, &empty, 0, 0) == 0 && !file->size;
}

bool preserve_previous(vfs_node_t current)
{
    if (current->size > kFileLimit) return false;
    auto *previous = open_file(kPrevious);
    if (!previous) return false;
    bool   good = truncate_file(previous);
    size_t offset = 0;
    while (good && offset < current->size)
    {
        size_t count = current->size - offset;
        if (count > sizeof(pending)) count = sizeof(pending);
        const size_t read = vfs_read(current, pending, offset, count);
        if (!read || read > count)
        {
            good = false;
            break;
        }
        size_t done = 0;
        while (done < read)
        {
            const size_t written = vfs_write(previous, pending + done, offset + done, read - done);
            if (!written || written > read - done)
            {
                good = false;
                break;
            }
            done += written;
        }
        offset += read;
        scheduler_sleep_ns(1000000ULL);
    }
    if (vfs_close(previous)) good = false;
    return good;
}

vfs_node_t prepare_file()
{
    // The existing serial logger creates this directory before GUI startup.
    // Use only the longstanding exported VFS API, preserving USB kernel ABI.
    auto *directory = vfs_open("/var/log/xj380");
    if (!directory) return nullptr;
    const bool valid = (directory->type & file_dir) && !(directory->type & file_symlink);
    vfs_close(directory);
    if (!valid) return nullptr;
    auto *current = open_file(kCurrent);
    if (!current) return nullptr;
    if ((current->size && !preserve_previous(current)) || !truncate_file(current))
    {
        vfs_close(current);
        return nullptr;
    }
    return current;
}

void worker(void *)
{
    vfs_node_t  file = nullptr;
    const char *path = kCurrent;
    while (!file)
    {
        file = prepare_file();
        if (!file)
        {
            file = open_file(kFallback);
            if (file && !truncate_file(file))
            {
                vfs_close(file);
                file = nullptr;
            }
            path = kFallback;
        }
        else
            path = kCurrent;
        if (!file) scheduler_sleep_ns(1000000000ULL);
    }
    // Pair the two log streams with the same header. Keep it in the pending
    // block so a short write cannot move frame data ahead of it.
    const uint32_t boot_id[] = {kernel_random_u32(), kernel_random_u32(), kernel_random_u32(), kernel_random_u32()};
    const char hex[] = "0123456789abcdef";
    char build_id[sizeof(graphics_build_id_note.value) * 2 + 1]{};
    for (size_t i = 0; i < sizeof(graphics_build_id_note.value); ++i)
    {
        const uint8_t byte = graphics_build_id_note.value[i];
        build_id[i * 2]     = hex[byte >> 4];
        build_id[i * 2 + 1] = hex[byte & 15];
    }
    size_t count = size_t(snprintf(pending, sizeof(pending),
                                  "graphics timing: file=%s (FRAME_TIME / INTEL_BATCH) boot_id=%08x%08x%08x%08x "
                                  "module_build_id=%s\n",
                                  path, unsigned(boot_id[0]), unsigned(boot_id[1]), unsigned(boot_id[2]),
                                  unsigned(boot_id[3]), build_id));
    write_serial_string(pending);
    size_t   done = 0, offset = 0;
    uint64_t reported = 0;
    bool     writing_header = true;
    for (;;)
    {
        if (done == count)
        {
            writing_header = false;
            count = done = 0;
            const size_t remaining = kFileLimit - 256 - offset;
            bool first_too_large = false;
            const uint64_t lost = __atomic_load_n(&dropped, __ATOMIC_RELAXED);
            if (lost != reported)
            {
                count    = size_t(snprintf(pending, sizeof(pending), "GRAPHICS_LOG_DROPPED records=%llu total=%llu\n",
                                           (unsigned long long)(lost - reported), (unsigned long long)lost));
                reported = lost;
            }
            else
                count = take(pending, remaining < sizeof(pending) ? remaining : sizeof(pending), &first_too_large);
            // Keep every whole record that fits. An unpublished ticket or an
            // empty queue cannot tell us that the file has reached its limit.
            if (first_too_large || count > remaining)
            {
                __atomic_store_n(&capped, true, __ATOMIC_RELEASE);
                count = size_t(
                    snprintf(pending, sizeof(pending), "GRAPHICS_LOG_LIMIT bytes=%llu\n", (unsigned long long)offset));
            }
        }
        const bool backlog = __atomic_load_n(&tail, __ATOMIC_RELAXED) != __atomic_load_n(&head, __ATOMIC_ACQUIRE);
        if (done < count)
        {
            const size_t written = vfs_write(file, pending + done, offset, count - done);
            if (!written || written > count - done)
            {
                scheduler_sleep_ns(1000000000ULL);
                continue; // Retain this block and exact offset through short/error writes.
            }
            done   += written;
            offset += written;
            if (done == count && __atomic_load_n(&capped, __ATOMIC_ACQUIRE)) break;
        }
        // Batch normal traffic instead of forcing a filesystem transaction
        // for every frame. Drain immediately if records accumulated during I/O.
        const uint64_t queued = __atomic_load_n(&head, __ATOMIC_ACQUIRE) - __atomic_load_n(&tail, __ATOMIC_RELAXED);
        if (writing_header || done < count || backlog || queued >= kRecords / 4)
            scheduler_sleep_ns(1000000ULL);
        else
            scheduler_sleep_ns(count ? 100000000ULL : 250000000ULL);
    }
    vfs_close(file);
}
} // namespace

void graphics_diagnostics_vprintf(const char *format, va_list args)
{
    if (!format || __atomic_load_n(&capped, __ATOMIC_ACQUIRE)) return;
    Format  output{};
    Writer  writer{&output, format_char};
    vwprintf(&writer, format, args);
    if (output.truncated)
        __atomic_add_fetch(&dropped, 1ULL, __ATOMIC_RELAXED);
    else if (output.used)
        enqueue(output.bytes, output.used);
}

void graphics_diagnostics_printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    graphics_diagnostics_vprintf(format, args);
    va_end(args);
}

bool graphics_diagnostics_start()
{
    if (__atomic_load_n(&started, __ATOMIC_ACQUIRE) == 2) return true;
    static uint64_t next_attempt;
    const uint64_t  now = nanoTime();
    if (now < next_attempt) return false;
    next_attempt      = now + 1000000000ULL;
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&started, &expected, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return expected == 2;
    const int64_t tid = int64_t(create_kernel_thread((void *)worker, nullptr, (char *)"gfx-log", nullptr));
    __atomic_store_n(&started, tid < 0 ? 0U : 2U, __ATOMIC_RELEASE);
    return tid >= 0;
}
