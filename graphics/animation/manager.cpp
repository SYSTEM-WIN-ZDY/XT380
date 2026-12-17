#include <graphics/animation.h>
#include <graphics/animation_core.h>
#include <graphics/animation_notification.h>
#include <cpu/lock.h>
#include <errno.h>
#include <krlibc.h>
#include <proto.hpp>
#include <syscall/pxapi.h>

namespace
{

// Bounded storage avoids allocating in the frame path. This limits animation
// resources only; it does not limit applications, windows, or application launches.
constexpr unsigned int kAnimationCapacity = 256;
constexpr uint64_t kFrameIntervalNs = 16666666ULL;
constexpr long long kMaximumCoordinate = 2147483647LL;

struct AnimationEntry
{
    pcb_t             owner;
    WINDOWLS         *window;
    XAnimDesc         description;
    AnimationTimeline timeline;
    XAnimSnapshot     snapshot;
    uint64_t          notification_channel;
    uint64_t          queued_sequence;
    uint64_t          acknowledged_sequence;
    bool              used;
    bool              started;
    bool              published;
    bool              pause_requested;
    bool              finish_requested;
};

struct AnimationDamage
{
    int      old_x, old_y, new_x, new_y;
    uint32_t width, height;
    bool     changed;
};

static AnimationEntry entries[kAnimationCapacity];
static spin_t         state_lock = SPIN_INIT;
static unsigned int   entry_count;
static uint64_t       next_handle;
static uint64_t       last_tick_ns;
static bool           tick_started;

static bool terminal(const AnimationEntry &entry)
{
    return entry.snapshot.state == XANIM_COMPLETED || entry.snapshot.state == XANIM_CANCELLED;
}

static AnimationEntry *find_entry(pcb_t owner, XAnimHandle handle)
{
    if (handle == 0) return NULL;
    for (AnimationEntry &entry : entries)
    {
        if (entry.used && entry.owner == owner && entry.snapshot.handle == handle) return &entry;
    }
    return NULL;
}

static void cancel_entry(AnimationEntry &entry)
{
    if (terminal(entry)) return;
    entry.snapshot.state = XANIM_CANCELLED;
    ++entry.snapshot.sequence;
    entry.published = true;
}

static bool valid_description(const XAnimDesc &description)
{
    if (description.size != sizeof(description) || description.version != XANIM_ABI_VERSION ||
        description.reserved || description.reserved64[0] || description.reserved64[1] ||
        (description.flags & ~(XANIM_FROM_CURRENT | XANIM_NOTIFY)) ||
        description.duration_ms > XANIM_MAX_TIME_MS || description.delay_ms > XANIM_MAX_TIME_MS ||
        description.value_count == 0 || description.value_count > XANIM_VALUE_LIMIT ||
        !animation_curve_supported(description.curve))
        return false;

    if (description.target != XANIM_TARGET_WINDOW_POSITION && description.target != XANIM_TARGET_VALUE)
        return false;
    if (description.target == XANIM_TARGET_WINDOW_POSITION && description.value_count != 2) return false;
    if (description.target == XANIM_TARGET_VALUE && (description.flags & XANIM_FROM_CURRENT)) return false;
    for (unsigned int i = description.value_count; i < XANIM_VALUE_LIMIT; ++i)
    {
        if (description.from[i] || description.to[i]) return false;
    }
    return true;
}

static bool coordinate_fits(int coordinate, uint32_t extent)
{
    return extent != 0 && extent <= kMaximumCoordinate &&
           (long long)coordinate + extent <= kMaximumCoordinate;
}

// The caller holds the lifetime lock, so window and its task cannot be freed.
// Sheet membership and geometry are still checked under the sheet metadata lock.
static bool read_position(WINDOWLS *window, int *x, int *y, const XAnimDesc &description)
{
    bool valid = false;
    lock_sheet_manager();
    SHEET *sheet = window->w_sheet;
    if (sheet && sheet_contains(sht_img, sheet))
    {
        valid = coordinate_fits(description.to[0], sheet->width) &&
                coordinate_fits(description.to[1], sheet->height) &&
                ((description.flags & XANIM_FROM_CURRENT) ||
                 (coordinate_fits(description.from[0], sheet->width) &&
                  coordinate_fits(description.from[1], sheet->height)));
        *x = sheet->bx;
        *y = sheet->by;
    }
    unlock_sheet_manager();
    return valid;
}

static void sample_entry(AnimationEntry &entry, uint64_t now_ns)
{
    if (terminal(entry)) return;
    AnimationSample sample   = animation_timeline_sample(&entry.timeline, now_ns);
    XAnimI32        progress = animation_curve_evaluate(entry.description.curve, sample.progress);
    bool changed = !entry.published || entry.snapshot.state != sample.state ||
                   entry.snapshot.progress != sample.progress ||
                   entry.snapshot.elapsed_ms != sample.elapsed_ns / 1000000;
    entry.snapshot.state      = sample.state;
    entry.snapshot.progress   = sample.progress;
    entry.snapshot.elapsed_ms = sample.elapsed_ns / 1000000;
    for (unsigned int i = 0; i < entry.description.value_count; ++i)
    {
        int value = animation_interpolate(entry.description.from[i], entry.description.to[i], progress);
        if (entry.snapshot.values[i] != value) changed = true;
        entry.snapshot.values[i] = value;
    }
    if (changed) ++entry.snapshot.sequence;
    entry.published = true;
}

static void apply_position(AnimationEntry &entry, AnimationDamage *damage)
{
    if (!entry.window || entry.description.target != XANIM_TARGET_WINDOW_POSITION ||
        entry.snapshot.state == XANIM_PENDING || entry.snapshot.state == XANIM_CANCELLED)
        return;
    // Pausing during the delay must not apply an explicit start position early.
    if (entry.snapshot.state == XANIM_PAUSED && entry.timeline.held_ns < entry.timeline.delay_ns) return;

    lock_sheet_manager();
    SHEET *sheet = entry.window->w_sheet;
    if (sheet && sheet_contains(sht_img, sheet) &&
        coordinate_fits(entry.snapshot.values[0], sheet->width) &&
        coordinate_fits(entry.snapshot.values[1], sheet->height))
    {
        int x = entry.snapshot.values[0];
        int y = entry.snapshot.values[1];
        if (sheet->bx != x || sheet->by != y)
        {
            *damage = {sheet->bx, sheet->by, x, y, sheet->width, sheet->height, true};
            // Publish both axes in one short transaction. Compositor snapshots
            // must never observe the X of one animation frame and the Y of another.
            sheet->bx = x;
            sheet->by = y;
            sheet_manager_note_mutation();
        }
    }
    else
    {
        cancel_entry(entry);
    }
    unlock_sheet_manager();
}

static void initialize_entry(AnimationEntry &entry, uint64_t now_ns, AnimationDamage *previous_damage)
{
    if (entry.description.target == XANIM_TARGET_WINDOW_POSITION)
    {
        // A later request wins even if slot reuse placed it earlier in the
        // array. Unstarted requests never move the window or overwrite it later.
        for (AnimationEntry &other : entries)
        {
            if (other.used && other.window == entry.window &&
                other.description.target == XANIM_TARGET_WINDOW_POSITION && !terminal(other) &&
                other.snapshot.handle > entry.snapshot.handle)
            {
                cancel_entry(entry);
                return;
            }
        }
        for (AnimationEntry &other : entries)
        {
            if (&other == &entry || !other.used || other.window != entry.window ||
                other.description.target != XANIM_TARGET_WINDOW_POSITION || terminal(other))
                continue;
            if (other.started)
            {
                sample_entry(other, now_ns);
                apply_position(other, previous_damage);
            }
            cancel_entry(other);
        }
        int x = 0, y = 0;
        if (!read_position(entry.window, &x, &y, entry.description))
        {
            cancel_entry(entry);
            return;
        }
        if (entry.description.flags & XANIM_FROM_CURRENT)
        {
            entry.description.from[0] = x;
            entry.description.from[1] = y;
        }
    }
    animation_timeline_start(&entry.timeline, now_ns, entry.description.delay_ms * 1000000ULL,
                             entry.description.duration_ms * 1000000ULL);
    if (entry.pause_requested) animation_timeline_pause(&entry.timeline, now_ns);
    if (entry.finish_requested) animation_timeline_finish(&entry.timeline);
    entry.started = true;
}

static void queue_rectangle(int x, int y, uint32_t width, uint32_t height)
{
    // Clip with wide arithmetic before passing coordinates to the existing
    // damage queue. Offscreen signed coordinates must not overflow its ints.
    long long right = (long long)x + width;
    long long bottom = (long long)y + height;
    if (x >= (long long)sht_img->scrx || y >= (long long)sht_img->scry || right <= 0 || bottom <= 0) return;
    int left = x < 0 ? 0 : x;
    int top = y < 0 ? 0 : y;
    int clipped_right = right > sht_img->scrx ? (int)sht_img->scrx : (int)right;
    int clipped_bottom = bottom > sht_img->scry ? (int)sht_img->scry : (int)bottom;
    refresh_part_sheet(sht_img, left, top, clipped_right, clipped_bottom);
}

static void queue_damage(const AnimationDamage &damage)
{
    if (!damage.changed) return;
    queue_rectangle(damage.old_x, damage.old_y, damage.width, damage.height);
    queue_rectangle(damage.new_x, damage.new_y, damage.width, damage.height);
}

} // namespace

XAnimResult graphics_animation_start(pcb_t owner, WINDOWLS *window, const XAnimDesc &description,
                                    XAnimHandle *handle)
{
    if (!owner || !window || !handle) return -EINVAL;
    if (!valid_description(description)) return -EINVAL;
    if (!window->w_task || window->w_task->parent_group != owner) return -EPERM;
    if (description.target == XANIM_TARGET_WINDOW_POSITION &&
        (window->type != XWIN_NORMAL && window->type != XWIN_FRAME_OFF))
        return -EINVAL;
    if (description.target == XANIM_TARGET_WINDOW_POSITION && window->is_maximized) return -EBUSY;

    int x = 0, y = 0;
    if (description.target == XANIM_TARGET_WINDOW_POSITION && !read_position(window, &x, &y, description))
        return -ERANGE;
    uint64_t channel = 0;
    if ((description.flags & XANIM_NOTIFY) && !animation_notification_channel(window, &channel)) return -EINVAL;

    spin_lock(&state_lock);
    AnimationEntry *available = NULL;
    for (AnimationEntry &entry : entries)
    {
        if (!entry.used)
        {
            available = &entry;
            break;
        }
    }
    if (!available || next_handle == ~(uint64_t)0)
    {
        spin_unlock(&state_lock);
        return available ? -EOVERFLOW : -ENOSPC;
    }
    AnimationEntry &entry = *available;
    entry                      = {};
    entry.owner                = owner;
    entry.window               = window;
    entry.description          = description;
    entry.notification_channel = channel;
    entry.snapshot.size        = sizeof(entry.snapshot);
    entry.snapshot.version     = XANIM_ABI_VERSION;
    entry.snapshot.handle      = ++next_handle;
    entry.snapshot.tag         = description.tag;
    entry.snapshot.value_count = description.value_count;
    entry.snapshot.sequence = 1;
    for (unsigned int i = 0; i < description.value_count; ++i) entry.snapshot.values[i] = description.from[i];
    if (description.flags & XANIM_FROM_CURRENT)
    {
        entry.snapshot.values[0] = x;
        entry.snapshot.values[1] = y;
    }
    entry.used = true;
    *handle = entry.snapshot.handle;
    __atomic_add_fetch(&entry_count, 1U, __ATOMIC_RELEASE);
    spin_unlock(&state_lock);
    return 0;
}

XAnimResult graphics_animation_control(pcb_t owner, XAnimHandle handle, XAnimU32 operation)
{
    if (operation < XANIM_PAUSE || operation > XANIM_FINISH) return -EINVAL;
    uint64_t now = nanoTime();
    spin_lock(&state_lock);
    AnimationEntry *entry = find_entry(owner, handle);
    if (!entry)
    {
        spin_unlock(&state_lock);
        return -ENOENT;
    }
    if (!terminal(*entry))
    {
        if (operation == XANIM_CANCEL) cancel_entry(*entry);
        else if (operation == XANIM_FINISH)
        {
            entry->finish_requested = true;
            if (entry->started) animation_timeline_finish(&entry->timeline);
        }
        else
        {
            entry->pause_requested = operation == XANIM_PAUSE;
            if (entry->started)
            {
                if (entry->pause_requested) animation_timeline_pause(&entry->timeline, now);
                else animation_timeline_resume(&entry->timeline, now);
            }
        }
    }
    spin_unlock(&state_lock);
    return 0;
}

XAnimResult graphics_animation_query(pcb_t owner, XAnimHandle handle, XAnimSnapshot *snapshot)
{
    spin_lock(&state_lock);
    AnimationEntry *entry = find_entry(owner, handle);
    if (entry) *snapshot = entry->snapshot;
    spin_unlock(&state_lock);
    return entry ? 0 : -ENOENT;
}

void graphics_animation_acknowledge(pcb_t owner, XAnimHandle handle, XAnimU64 sequence)
{
    spin_lock(&state_lock);
    AnimationEntry *entry = find_entry(owner, handle);
    if (entry && sequence <= entry->snapshot.sequence)
    {
        if (sequence > entry->acknowledged_sequence) entry->acknowledged_sequence = sequence;
        if (entry->queued_sequence && sequence >= entry->queued_sequence) entry->queued_sequence = 0;
    }
    spin_unlock(&state_lock);
}

XAnimResult graphics_animation_release(pcb_t owner, XAnimHandle handle)
{
    spin_lock(&state_lock);
    AnimationEntry *entry = find_entry(owner, handle);
    if (entry)
    {
        *entry = {};
        __atomic_sub_fetch(&entry_count, 1U, __ATOMIC_RELEASE);
    }
    spin_unlock(&state_lock);
    return entry ? 0 : -ENOENT;
}

void graphics_animation_tick(uint64_t now_ns)
{
    if (__atomic_load_n(&entry_count, __ATOMIC_ACQUIRE) == 0) return;
    if (tick_started && now_ns - last_tick_ns < kFrameIntervalNs) return;
    tick_started = true;
    last_tick_ns = now_ns;

    window_lifetime_lock();
    for (unsigned int index = 0; index < kAnimationCapacity; ++index)
    {
        AnimationDamage previous_damage = {}, damage = {};
        WINDOWLS *notify_window = NULL;
        uint64_t handle = 0, tag = 0, sequence = 0, channel = 0;
        spin_lock(&state_lock);
        AnimationEntry &entry = entries[index];
        if (entry.used && entry.window)
        {
            if (!terminal(entry))
            {
                if (!entry.started) initialize_entry(entry, now_ns, &previous_damage);
                if (entry.started && !terminal(entry))
                {
                    sample_entry(entry, now_ns);
                    apply_position(entry, &damage);
                }
            }
            if ((entry.description.flags & XANIM_NOTIFY) && entry.published && !entry.queued_sequence &&
                entry.snapshot.sequence > entry.acknowledged_sequence)
            {
                notify_window = entry.window;
                handle = entry.snapshot.handle;
                tag = entry.snapshot.tag;
                sequence = entry.snapshot.sequence;
                channel = entry.notification_channel;
            }
        }
        spin_unlock(&state_lock);
        queue_damage(previous_damage);
        queue_damage(damage);

        if (notify_window && animation_try_notify(notify_window, handle, tag, channel))
        {
            spin_lock(&state_lock);
            // Process exit may retire an entry while notification delivery is
            // outside the state lock. Never publish into a recycled slot.
            if (entry.used && entry.snapshot.handle == handle && entry.acknowledged_sequence < sequence)
                entry.queued_sequence = sequence;
            spin_unlock(&state_lock);
        }
    }
    window_lifetime_unlock();
}

void graphics_animation_cancel_position(SHEET *sheet)
{
    if (!sheet || __atomic_load_n(&entry_count, __ATOMIC_ACQUIRE) == 0) return;
    spin_lock(&state_lock);
    for (AnimationEntry &entry : entries)
    {
        if (entry.used && entry.window && entry.window->w_sheet == sheet &&
            entry.description.target == XANIM_TARGET_WINDOW_POSITION)
            cancel_entry(entry);
    }
    spin_unlock(&state_lock);
}

void graphics_animation_forget_window(WINDOWLS *window)
{
    spin_lock(&state_lock);
    for (AnimationEntry &entry : entries)
    {
        if (!entry.used || entry.window != window) continue;
        cancel_entry(entry);
        entry.window = NULL;
        entry.queued_sequence = 0;
    }
    spin_unlock(&state_lock);
}

void graphics_animation_process_exit(pcb_t owner)
{
    spin_lock(&state_lock);
    for (AnimationEntry &entry : entries)
    {
        if (!entry.used || entry.owner != owner) continue;
        entry = {};
        __atomic_sub_fetch(&entry_count, 1U, __ATOMIC_RELEASE);
    }
    spin_unlock(&state_lock);
}
