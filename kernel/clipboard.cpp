#include <clipboard.h>
#include <cpu/lock.h>
#include <errno.h>
#include <ime_utf8.h>
#include <proto.hpp>
#include <syscall/xapi_user.h>
#include <user/user.h>

namespace {

constexpr unsigned kPasteLimit = 128, kProcessPasteLimit = 8;
constexpr uint64_t kMemoryLimit   = 128ULL * 1024 * 1024;
constexpr uint64_t kPasteLifetime = 30000000000ULL;

struct Snapshot
{
    uint64_t  refs, allocation, epoch, revision, move_paste;
    XClipInfo info;
    uint64_t  offsets[XCLIP_FORMAT_LIMIT];
    // Payload bytes follow this header. Published snapshots are immutable.
};

struct Paste
{
    pcb_t     owner;
    Snapshot *snapshot;
    uint64_t  id, window, control, deadline;
    uint32_t  formats;
};

spin_t    state_lock = SPIN_INIT;
Snapshot *current;
Paste     pastes[kPasteLimit];
uint64_t  epoch = 1, sequence, memory_used;

static bool valid_text(const char *text, uint64_t bytes)
{
    for (uint64_t offset = 0; offset < bytes;)
    {
        size_t n = ime_utf8_scalar_bytes(text + offset, (size_t)(bytes - offset));
        if (!n) return false; // Includes embedded NULs and malformed scalars.
        offset += n;
    }
    return true;
}

static bool valid_payload(uint32_t format, const uint8_t *data, uint64_t bytes)
{
    if (format == XCLIP_TEXT) return bytes <= XCLIP_TEXT_LIMIT && valid_text((const char *)data, bytes);
    if (format == XCLIP_RGBA8)
    {
        if (bytes < sizeof(XClipImage)) return false;
        XClipImage image;
        memcpy(&image, data, sizeof(image));
        return image.size == sizeof(image) && image.version == XCLIP_ABI_VERSION && !image.reserved && image.width &&
               image.height && image.width <= 8192 && image.height <= 8192 &&
               (uint64_t)image.width * image.height <= 8388608 && image.stride == image.width * 4 &&
               bytes == sizeof(image) + (uint64_t)image.stride * image.height;
    }
    if (format != XCLIP_FILES || bytes < sizeof(XClipFiles) || bytes > XCLIP_TEXT_LIMIT) return false;
    XClipFiles files;
    memcpy(&files, data, sizeof(files));
    if (files.size != sizeof(files) || files.version != XCLIP_ABI_VERSION || !files.count ||
        files.count > XCLIP_FILE_LIMIT || files.operation > XCLIP_FILE_MOVE)
        return false;
    uint64_t header = sizeof(files) + (uint64_t)files.count * sizeof(XClipPath);
    if (header > bytes) return false;
    for (unsigned i = 0; i < files.count; ++i)
    {
        XClipPath path;
        memcpy(&path, data + sizeof(files) + i * sizeof(path), sizeof(path));
        if (path.offset < header || path.bytes < 3 || path.bytes > XCLIP_PATH_LIMIT || path.offset > bytes ||
            path.bytes > bytes - path.offset)
            return false;
        const char *text = (const char *)data + path.offset;
        if (text[0] != '/' || text[path.bytes - 1] || !valid_text(text, path.bytes - 1)) return false;
        // File references are absolute canonical paths, never shell commands.
        for (unsigned start = 1, j = 1; j < path.bytes; ++j)
        {
            if (text[j] != '/' && text[j] != '\0') continue;
            unsigned count = j - start;
            if (!count || (count == 1 && text[start] == '.') ||
                (count == 2 && text[start] == '.' && text[start + 1] == '.'))
                return false;
            start = j + 1;
        }
    }
    return true;
}

static void release(Snapshot *snapshot)
{
    if (!snapshot) return;
    spin_lock(&state_lock);
    bool destroy = --snapshot->refs == 0;
    if (destroy) memory_used -= snapshot->allocation;
    spin_unlock(&state_lock);
    if (destroy) free(snapshot);
}

static Paste *find_paste(pcb_t owner, uint64_t id)
{
    for (Paste &paste : pastes)
        if (paste.snapshot && paste.owner == owner && paste.id == id) return &paste;
    return NULL;
}

static Snapshot *pin(pcb_t owner, uint64_t id, uint32_t format, uint64_t now, XClipInfo *info)
{
    Snapshot *snapshot = NULL;
    spin_lock(&state_lock);
    Paste *paste = find_paste(owner, id);
    if (paste && paste->snapshot->epoch == epoch && now < paste->deadline &&
        (!format || (format <= XCLIP_FILES && (paste->formats & XCLIP_FORMAT_BIT(format)))))
    {
        snapshot = paste->snapshot;
        ++snapshot->refs;
        if (info)
        {
            *info         = snapshot->info;
            info->window  = paste->window;
            info->control = paste->control;
            // Report only formats negotiated by the target window.
            info->count = 0;
            for (unsigned i = 0; i < snapshot->info.count; ++i)
                if (paste->formats & XCLIP_FORMAT_BIT(snapshot->info.entries[i].format))
                    info->entries[info->count++] = snapshot->info.entries[i];
            for (unsigned i = info->count; i < XCLIP_FORMAT_LIMIT; ++i)
                info->entries[i] = {};
        }
    }
    spin_unlock(&state_lock);
    return snapshot;
}

static bool allowed()
{
    return user_session_is_ready() && current_user && task_effective_user() &&
           user_uid(task_effective_user()) == user_uid(current_user);
}

} // namespace

XClipResult clipboard_publish(const XClipOffer &offer, bool from_user)
{
    if (offer.size != sizeof(offer) || offer.version != XCLIP_ABI_VERSION || offer.reserved || !offer.count ||
        offer.count > XCLIP_FORMAT_LIMIT)
        return -EINVAL;
    uint64_t total = sizeof(Snapshot), seen = 0;
    for (unsigned i = 0; i < offer.count; ++i)
    {
        const XClipData &entry = offer.entries[i];
        if (entry.reserved || entry.format < XCLIP_TEXT || entry.format > XCLIP_FILES ||
            (seen & XCLIP_FORMAT_BIT(entry.format)) || entry.bytes > XCLIP_DATA_LIMIT || (entry.bytes && !entry.data) ||
            entry.bytes > XCLIP_DATA_LIMIT + sizeof(Snapshot) - total)
            return -EINVAL;
        if (entry.format == XCLIP_TEXT && entry.bytes > XCLIP_TEXT_LIMIT) return -E2BIG;
        seen  |= XCLIP_FORMAT_BIT(entry.format);
        total += entry.bytes;
    }
    spin_lock(&state_lock);
    uint64_t initial_epoch = epoch;
    bool     available     = total <= kMemoryLimit - memory_used;
    if (available) memory_used += total; // Reserve staging memory before allocating.
    spin_unlock(&state_lock);
    if (!available) return -EAGAIN;
    Snapshot *snapshot = (Snapshot *)malloc((size_t)total);
    if (!snapshot)
    {
        spin_lock(&state_lock);
        memory_used -= total;
        spin_unlock(&state_lock);
        return -ENOMEM;
    }
    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->refs              = 1;
    snapshot->allocation        = total;
    snapshot->epoch             = initial_epoch;
    snapshot->info.size         = sizeof(XClipInfo);
    snapshot->info.version      = XCLIP_ABI_VERSION;
    snapshot->info.count        = offer.count;
    uint64_t          offset    = sizeof(Snapshot);
    page_directory_t *directory = from_user ? xapi_current_pagedir() : NULL;
    for (unsigned i = 0; i < offer.count; ++i)
    {
        const XClipData &entry       = offer.entries[i];
        uint8_t         *destination = (uint8_t *)snapshot + offset;
        bool             copied      = true;
        if (from_user)
            copied = copy_from_user_pagedir(directory, destination, (void *)entry.data, entry.bytes);
        else if (entry.bytes)
            memcpy(destination, (void *)entry.data, entry.bytes);
        if (!copied || !valid_payload(entry.format, destination, entry.bytes))
        {
            release(snapshot);
            return copied ? -EINVAL : -EFAULT;
        }
        snapshot->offsets[i]       = offset;
        snapshot->info.entries[i]  = {entry.format, 0, entry.bytes};
        offset                    += entry.bytes;
    }
    spin_lock(&state_lock);
    Snapshot   *previous = NULL;
    XClipResult result   = -ESTALE;
    if (epoch == initial_epoch)
    {
        snapshot->revision      = ++sequence;
        snapshot->info.revision = sequence;
        previous                = current;
        current                 = snapshot;
        result                  = (XClipResult)sequence;
    }
    spin_unlock(&state_lock);
    release(result < 0 ? snapshot : previous);
    return result;
}

XClipResult clipboard_set_text(const char *text, uint64_t bytes)
{
    XClipOffer offer = {};
    offer.size       = sizeof(offer);
    offer.version    = XCLIP_ABI_VERSION;
    offer.count      = 1;
    offer.entries[0] = {XCLIP_TEXT, 0, (uint64_t)text, bytes};
    return clipboard_publish(offer, false);
}

void clipboard_expire()
{
    uint64_t  now = nanoTime();
    Snapshot *garbage[kPasteLimit];
    unsigned  count = 0;
    spin_lock(&state_lock);
    for (Paste &paste : pastes)
    {
        // A claimed file move stays exclusive until explicit completion or exit.
        if (paste.snapshot && now >= paste.deadline && paste.snapshot->move_paste != paste.id)
        {
            garbage[count++] = paste.snapshot;
            paste            = {};
        }
    }
    spin_unlock(&state_lock);
    for (unsigned i = 0; i < count; ++i)
        release(garbage[i]);
}

XClipResult clipboard_begin_paste(pcb_t owner, uint64_t window, uint64_t control, uint32_t formats)
{
    if (!owner || (formats & ~XCLIP_ALL_FORMATS)) return -EINVAL;
    clipboard_expire();
    // A zero-format request carries a copy/cut/select command. It binds the
    // command to a window lifetime without needing preexisting clipboard data.
    Snapshot *empty = NULL;
    if (!formats)
    {
        spin_lock(&state_lock);
        bool     available     = sizeof(Snapshot) <= kMemoryLimit - memory_used;
        uint64_t initial_epoch = epoch;
        if (available) memory_used += sizeof(Snapshot);
        spin_unlock(&state_lock);
        if (!available) return -EAGAIN;
        empty = (Snapshot *)malloc(sizeof(Snapshot));
        if (!empty)
        {
            spin_lock(&state_lock);
            memory_used -= sizeof(Snapshot);
            spin_unlock(&state_lock);
            return -ENOMEM;
        }
        memset(empty, 0, sizeof(*empty));
        empty->refs         = 1;
        empty->allocation   = sizeof(Snapshot);
        empty->epoch        = initial_epoch;
        empty->info.size    = sizeof(XClipInfo);
        empty->info.version = XCLIP_ABI_VERSION;
    }
    uint64_t    now    = nanoTime();
    XClipResult result = -ENODATA;
    spin_lock(&state_lock);
    unsigned owned = 0;
    Paste   *slot  = NULL;
    for (Paste &paste : pastes)
    {
        if (paste.snapshot && paste.owner == owner) ++owned;
        if (!paste.snapshot && !slot) slot = &paste;
    }
    uint32_t available = 0;
    if (current)
        for (unsigned i = 0; i < current->info.count; ++i)
            available |= XCLIP_FORMAT_BIT(current->info.entries[i].format);
    Snapshot *snapshot = formats ? current : empty;
    if (snapshot && snapshot->epoch == epoch && (!formats || (formats & available)))
    {
        if (!slot || owned >= kProcessPasteLimit)
            result = -EAGAIN;
        else
        {
            uint64_t id = ++sequence;
            *slot       = {owner, snapshot, id, window, control, now + kPasteLifetime, formats};
            ++snapshot->refs;
            result = (XClipResult)id;
        }
    }
    spin_unlock(&state_lock);
    release(empty);
    return result;
}

XClipResult clipboard_info(pcb_t owner, uint64_t paste, XClipInfo *info)
{
    Snapshot *snapshot = pin(owner, paste, 0, nanoTime(), info);
    if (!snapshot) return -ESTALE;
    release(snapshot);
    return 0;
}

XClipResult clipboard_read(pcb_t owner, uint64_t paste, uint32_t format, void *buffer, uint64_t capacity, bool to_user)
{
    Snapshot *snapshot = pin(owner, paste, format, nanoTime(), NULL);
    if (!snapshot) return -ESTALE;
    XClipResult result = -ENODATA;
    for (unsigned i = 0; i < snapshot->info.count; ++i)
    {
        if (snapshot->info.entries[i].format != format) continue;
        uint64_t bytes = snapshot->info.entries[i].bytes;
        if (capacity < bytes)
            result = -ENOSPC;
        else if (bytes && !buffer)
            result = -EFAULT;
        else
        {
            const uint8_t *source = (const uint8_t *)snapshot + snapshot->offsets[i];
            bool           copied = true;
            if (to_user)
                copied = copy_to_user_pagedir(xapi_current_pagedir(), buffer, source, bytes);
            else if (bytes)
                memcpy(buffer, source, bytes);
            result = copied ? (XClipResult)bytes : -EFAULT;
        }
        break;
    }
    release(snapshot);
    return result;
}

XClipResult clipboard_finish(pcb_t owner, uint64_t id, uint32_t result)
{
    if (result & ~XCLIP_FINISH_MOVED) return -EINVAL;
    Snapshot *snapshot = NULL, *previous = NULL;
    spin_lock(&state_lock);
    Paste *paste = find_paste(owner, id);
    if (paste && (!result || paste->snapshot->move_paste == id))
    {
        snapshot = paste->snapshot;
        if (result && current == snapshot)
        {
            previous = current;
            current  = NULL;
        }
        if (snapshot->move_paste == id) snapshot->move_paste = result ? (uint64_t)-1 : 0;
        *paste = {};
    }
    spin_unlock(&state_lock);
    release(previous);
    release(snapshot);
    return snapshot ? 0 : -ESTALE;
}

static void cancel(pcb_t owner, uint64_t window, bool all)
{
    Snapshot *garbage[kPasteLimit];
    unsigned  count = 0;
    spin_lock(&state_lock);
    for (Paste &paste : pastes)
    {
        if (!paste.snapshot || (!all && (paste.owner != owner || (window && paste.window != window)))) continue;
        // Closing a window must not reassign a move lease while its worker is
        // still copying files. The worker finishes it, or process exit reaps it.
        if (window && paste.snapshot->move_paste == paste.id) continue;
        if (paste.snapshot->move_paste == paste.id) paste.snapshot->move_paste = 0;
        garbage[count++] = paste.snapshot;
        paste            = {};
    }
    spin_unlock(&state_lock);
    for (unsigned i = 0; i < count; ++i)
        release(garbage[i]);
}

void clipboard_cancel_window(pcb_t owner, uint64_t window)
{
    cancel(owner, window, false);
}

void clipboard_process_exit(pcb_t owner)
{
    cancel(owner, 0, false);
}

void clipboard_reset_session()
{
    // Revoke every ticket in the same transaction as the epoch change.
    Snapshot *garbage[kPasteLimit + 1];
    unsigned  count = 0;
    spin_lock(&state_lock);
    ++epoch;
    if (current) garbage[count++] = current;
    current = NULL;
    for (Paste &paste : pastes)
    {
        if (paste.snapshot) garbage[count++] = paste.snapshot;
        paste = {};
    }
    spin_unlock(&state_lock);
    for (unsigned i = 0; i < count; ++i)
        release(garbage[i]);
}

XClipResult clipboard_syscall(uint64_t operation, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    if (!allowed()) return -EACCES;
    tcb_t             task      = get_current_task();
    pcb_t             owner     = task ? task->parent_group : NULL;
    page_directory_t *directory = xapi_current_pagedir();
    if (!owner || !directory) return -EFAULT;
    if (operation == XCLIP_PUBLISH)
    {
        XClipOffer offer;
        if (!copy_from_user_pagedir(directory, &offer, (void *)a, sizeof(offer))) return -EFAULT;
        return clipboard_publish(offer, true);
    }
    if (operation == XCLIP_PASTE_READ)
    {
        if (b < XCLIP_TEXT || b > XCLIP_FILES) return -EINVAL;
        return clipboard_read(owner, a, (uint32_t)b, (void *)c, d, true);
    }
    if (operation == XCLIP_PASTE_FINISH)
    {
        if (b & ~(uint64_t)XCLIP_FINISH_MOVED) return -EINVAL;
        return clipboard_finish(owner, a, (uint32_t)b);
    }
    if (operation == XCLIP_PASTE_INFO || operation == XCLIP_QUERY)
    {
        XClipInfo   info   = {};
        XClipResult result = 0;
        if (operation == XCLIP_PASTE_INFO)
            result = clipboard_info(owner, a, &info);
        else
        {
            spin_lock(&state_lock);
            if (current)
                info = current->info;
            else
                result = -ENODATA;
            spin_unlock(&state_lock);
        }
        if (result < 0) return result;
        return copy_to_user_pagedir(directory, (void *)b, &info, sizeof(info)) ? 0 : -EFAULT;
    }
    if (operation == XCLIP_CLAIM_MOVE)
    {
        XClipResult result = -ESTALE;
        uint64_t    now    = nanoTime();
        spin_lock(&state_lock);
        Paste *paste = find_paste(owner, a);
        if (paste && now < paste->deadline)
        {
            Snapshot *snapshot = paste->snapshot;
            for (unsigned i = 0; i < snapshot->info.count; ++i)
            {
                if (snapshot->info.entries[i].format != XCLIP_FILES ||
                    !(paste->formats & XCLIP_FORMAT_BIT(XCLIP_FILES)))
                    continue;
                XClipFiles files;
                memcpy(&files, (uint8_t *)snapshot + snapshot->offsets[i], sizeof(files));
                if (files.operation != XCLIP_FILE_MOVE)
                    result = -EINVAL;
                else if (snapshot->move_paste && snapshot->move_paste != a)
                    result = -EBUSY;
                else
                {
                    snapshot->move_paste = a;
                    paste->deadline      = (uint64_t)-1;
                    result               = 0;
                }
            }
        }
        spin_unlock(&state_lock);
        return result;
    }
    if (operation == XCLIP_CLEAR)
    {
        Snapshot *previous = NULL;
        spin_lock(&state_lock);
        if (current && current->revision == a)
        {
            previous = current;
            current  = NULL;
        }
        spin_unlock(&state_lock);
        release(previous);
        return previous ? 0 : -ESTALE;
    }
    return -EINVAL;
}
