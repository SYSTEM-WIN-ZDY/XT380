#include <graphics/task_dock.h>
#include <cpu/lock.h>
#include <fs/vfs/vfs.h>
#include <input_method.h>
#include <krlibc.h>

namespace
{
constexpr unsigned kIconSlots = 32;
constexpr size_t kMaxEncodedBytes = 2 * 1024 * 1024;
enum IconState { Empty, Pending, Decoding, Ready, Failed };

struct Icon
{
    TaskDockIcon id;
    unsigned references;
    IconState state;
    uint64_t hash, used;
    uint8_t *encoded;
    size_t length;
    SHEET_BUFFER pixels[64 * 64];
};

static spin_t cache_lock = SPIN_INIT;
static Icon icons[kIconSlots];
static uint64_t sequence, use_sequence;
static TaskDockIconStats stats;

static Icon *find_icon(TaskDockIcon id)
{
    if (!id) return NULL;
    for (Icon &icon : icons) if (icon.id == id) return &icon;
    return NULL;
}

static uint64_t hash_bytes(const uint8_t *bytes, size_t length)
{
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < length; ++i) hash = (hash ^ bytes[i]) * 1099511628211ULL;
    return hash;
}
}

TaskDockIcon prepare_task_dock_icon(const char *path)
{
    if (!path || !*path) return 0;
    vfs_node_t file = vfs_open(path);
    if (!file) return 0;
    // Even an existing decoded entry cannot confer another process's access.
    // vfs_read repeats this check and performs the actual read as the caller.
    constexpr uint16_t nonregular = file_dir | file_block | file_stream | file_fbdev | file_keyboard |
                                    file_mouse | file_pipe | file_socket | file_epoll | file_ptmx | file_pts;
    if (!vfs_check_access(file, NULL, IME_FILE_READ) || !file->size || file->size > kMaxEncodedBytes ||
        (file->type & nonregular))
    {
        vfs_close(file);
        return 0;
    }
    size_t length = file->size;
    uint8_t *encoded = (uint8_t *)malloc(length);
    bool read = encoded && vfs_read(file, encoded, 0, length) == length;
    vfs_close(file);
    if (!read)
    {
        free(encoded);
        return 0;
    }

    uint64_t hash = hash_bytes(encoded, length);
    spin_lock(&cache_lock);
    ++stats.reads;
    spin_unlock(&cache_lock);
    for (unsigned index = 0; index < kIconSlots; ++index)
    {
        // Retain before comparing outside the lock: a large encoded buffer
        // must never be compared or freed while interrupts are masked.
        spin_lock(&cache_lock);
        Icon &candidate = icons[index];
        bool match = candidate.id && candidate.hash == hash && candidate.length == length &&
                     candidate.state != Failed;
        TaskDockIcon id = match ? candidate.id : 0;
        const uint8_t *previous = match ? candidate.encoded : NULL;
        if (match) ++candidate.references;
        spin_unlock(&cache_lock);
        if (!match) continue;
        if (memcmp(previous, encoded, length) == 0)
        {
            free(encoded);
            spin_lock(&cache_lock);
            ++stats.hits;
            candidate.used = ++use_sequence;
            spin_unlock(&cache_lock);
            return id;
        }
        release_task_dock_icon(id);
    }

    spin_lock(&cache_lock);
    Icon *slot = NULL;
    for (Icon &icon : icons)
        if (!icon.references && icon.state != Decoding && (!slot || icon.used < slot->used)) slot = &icon;
    if (!slot)
    {
        spin_unlock(&cache_lock);
        free(encoded);
        return 0; // A placeholder does not prevent the application from opening.
    }
    uint8_t *retired = slot->encoded;
    if (slot->id) ++stats.evictions;
    TaskDockIcon id = ++sequence;
    if (!id) id = ++sequence;
    slot->id = id;
    slot->references = 1;
    slot->state = Pending;
    slot->hash = hash;
    slot->used = ++use_sequence;
    slot->encoded = encoded;
    slot->length = length;
    spin_unlock(&cache_lock);
    free(retired);
    return id;
}

void retain_task_dock_icon(TaskDockIcon id)
{
    spin_lock(&cache_lock);
    Icon *icon = find_icon(id);
    if (icon) ++icon->references;
    spin_unlock(&cache_lock);
}

void release_task_dock_icon(TaskDockIcon id)
{
    spin_lock(&cache_lock);
    Icon *icon = find_icon(id);
    if (icon && icon->references) --icon->references;
    spin_unlock(&cache_lock);
}

const SHEET_BUFFER *task_dock_icon_pixels(TaskDockIcon id)
{
    spin_lock(&cache_lock);
    Icon *icon = find_icon(id);
    const SHEET_BUFFER *pixels = icon && icon->state == Ready ? icon->pixels : NULL;
    spin_unlock(&cache_lock);
    // The caller owns a retained icon, which pins this immutable pixel buffer.
    return pixels;
}

bool process_task_dock_icon()
{
    spin_lock(&cache_lock);
    Icon *job = NULL;
    for (Icon &icon : icons)
        if (icon.state == Pending && icon.references) { job = &icon; break; }
    if (!job)
    {
        spin_unlock(&cache_lock);
        return false;
    }
    job->state = Decoding; // Pins the slot even if its last window closes.
    TaskDockIcon id = job->id;
    spin_unlock(&cache_lock);

    uint64_t started = nanoTime();
    bool decoded = decode_task_dock_icon(job->encoded, job->length, job->pixels);
    uint64_t elapsed = nanoTime() - started;
    spin_lock(&cache_lock);
    // Generation handles keep a late result associated with its old icon;
    // replacing a window's icon never redirects an already-running decode.
    if (job->id == id && job->state == Decoding) job->state = decoded ? Ready : Failed;
    ++stats.decodes;
    if (!decoded) ++stats.failures;
    if (elapsed > stats.longest_decode_ns) stats.longest_decode_ns = elapsed;
    spin_unlock(&cache_lock);
    return true;
}

TaskDockIconStats task_dock_icon_stats()
{
    spin_lock(&cache_lock);
    TaskDockIconStats result = stats;
    spin_unlock(&cache_lock);
    return result;
}
