#include <graphics/accel2d_display.h>
#include <graphics/accel2d_device_frame.h>
#include <graphics/accel2d_driver3.h>
#include <graphics/accel2d_external.h>
#include <graphics/accel2d_image.h>

#include "internal.h"

namespace {
struct ResidentSurface
{
    G2DSurface      *surface;
    void            *object;
    uint64_t         version, presented_version, bytes, used;
    uint32_t         users;
    ResidentSurface *next;
};

struct SurfaceEntry
{
    G2DSurface      *surface;
    void            *device_object;
    uint64_t         uploaded_version;
    ResidentSurface *resident;
    G2DRect          dirty;
    G2DDamage        dirty_regions;
    G2DSurfaceView   readback;
};
} // namespace

// A fence is also the queue-owned job. No caller stack, process, thread, or borrowed view is retained.
struct G2DFence
{
    uint32_t            references, cancel_requested, frame_gate;
    int32_t             status, device_status;
    uint32_t            state, completed_commands, cpu_commands, device_commands;
    uint64_t            sequence;
    G2DFence           *next;
    G2DCommand         *commands;
    uint32_t            command_count, clipped_commands;
    SurfaceEntry       *surfaces;
    uint32_t            surface_count;
    G2DFence          **dependencies;
    uint32_t            dependency_count;
    G2DDriverOperation  device_operation;
    G2DDriverFence      ticket;
    G2DSurfaceView      staging;
    G2DRect             download_rect;
    uint64_t            device_started_ns, last_quiesce_ns;
    uint64_t            before_enqueue_ns, processing_ns, fence_observed_ns, before_publish_ns;
    bool                quiesce_attempted;
    bool                frame, frame_started, native_frame, presentation, device_only, timed;
    uint64_t            display_generation;
    G2DDriverOperation *device_batch;
    G2DExternalCallback external_callback;
    G2DExternalRelease external_release;
    void              *external_context;
    uint32_t           completion_event;
};

namespace {
G2DFence      *queue_head, *queue_tail;
uint64_t       next_sequence;
uint32_t       executor, runtime_state;
G2DQueueStats  statistics;
G2DDeviceStats device_statistics;
uint64_t       published_capabilities;

struct Driver
{
    bool          registered, enabled, quarantined;
    char          name[64];
    uint64_t      capabilities, generation, sequence;
    G2DDriverOps  ops;
    G2DImageOps   image_ops;
    G2DDisplayOps display;
    decltype(G2DDisplayRegionOps::present_regions) present_regions;
    bool display_busy_preserves_scanout;
    G2DStatus (*submit_batch)(void *, const G2DDriverOperation *, uint32_t, G2DDriverFence);
    decltype(G2DDriverOps3::upload_region) upload_region;
    decltype(G2DDriverOps3::upload_regions) upload_regions;
    void            *context;
    G2DFence        *owner; // Only the FIFO head can own device objects or accepted work.
    ResidentSurface *resident;
    uint64_t         resident_clock;
} driver;
uint64_t next_device_generation;

// Only the executor mutates the driver. Producers bind to this generation
// under the FIFO lock without waiting for the current device callback.
uint64_t  frame_admission_generation;
G2DStatus frame_admission_status = G2D_UNSUPPORTED;
bool      display_admitted;
// The cache owns this pointer. Writers hold the executor and metadata lock;
// the executor and the recycling check may each read under their own gate.
const G2DSurface *last_presented_surface;

void set_last_presented_surface(const G2DSurface *surface)
{
    g2d_state_lock();
    last_presented_surface = surface;
    g2d_state_unlock();
}

void publish_frame_admission(G2DStatus status)
{
    g2d_state_lock();
    frame_admission_generation = status == G2D_OK ? driver.generation : 0;
    frame_admission_status     = status;
    display_admitted           = status == G2D_OK && driver.display.present;
    g2d_state_unlock();
}

void disable_driver()
{
    driver.enabled = false;
    publish_frame_admission(G2D_DEVICE_LOST);
    __atomic_store_n(&published_capabilities, 0ULL, __ATOMIC_RELEASE);
}

bool enter_executor()
{
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(&executor, &expected, 1U, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

void leave_executor()
{
    __atomic_store_n(&executor, 0U, __ATOMIC_RELEASE);
}

void increment(uint64_t *counter)
{
    __atomic_add_fetch(counter, 1ULL, __ATOMIC_RELAXED);
}

void set_state(G2DFence *job, uint32_t state)
{
    __atomic_store_n(&job->state, state, __ATOMIC_RELEASE);
}

bool cancelled(const G2DFence *job)
{
    return __atomic_load_n(&job->cancel_requested, __ATOMIC_ACQUIRE) != 0;
}

G2DOperation cpu_operation(const G2DCommand &command)
{
    return {command.type,           command.mode,  &command.dst->view, command.src ? &command.src->view : nullptr,
            command.rect,           command.dst_x, command.dst_y,      command.color,
            command.alpha_threshold};
}

void release_job_storage(G2DFence *job)
{
    // Reservations and device objects have already been retired. This function never holds a spin lock.
    for (uint32_t i = 0; i < job->surface_count; ++i)
        g2d_surface_release(job->surfaces[i].surface);
    for (uint32_t i = 0; i < job->dependency_count; ++i)
        g2d_fence_release(job->dependencies[i]);
    free(job->surfaces);
    free(job->dependencies);
    free(job->commands);
    free(job->device_batch);
    job->surfaces      = nullptr;
    job->dependencies  = nullptr;
    job->commands      = nullptr;
    job->device_batch  = nullptr;
    job->surface_count = job->dependency_count = 0;
}

void add_surface(G2DFence *job, G2DSurface *surface)
{
    if (!surface) return;
    for (uint32_t i = 0; i < job->surface_count; ++i)
        if (job->surfaces[i].surface == surface) return;
    g2d_surface_retain(surface);
    SurfaceEntry &entry = job->surfaces[job->surface_count++];
    entry               = {};
    entry.surface       = surface;
}

SurfaceEntry *entry_for(G2DFence *job, G2DSurface *surface)
{
    for (uint32_t i = 0; i < job->surface_count; ++i)
        if (job->surfaces[i].surface == surface) return &job->surfaces[i];
    return nullptr;
}

void discard_staging(G2DFence *job)
{
    free(job->staging.pixels);
    job->staging = {};
    for (uint32_t i = 0; i < job->surface_count; ++i)
    {
        free(job->surfaces[i].readback.pixels);
        job->surfaces[i].readback = {};
        job->surfaces[i].dirty    = {};
        job->surfaces[i].dirty_regions = {};
    }
}

void evict_resident(ResidentSurface **link)
{
    ResidentSurface *entry = *link;
    *link                  = entry->next;
    g2d_state_lock();
    entry->surface->resident_generation = 0;
    if (last_presented_surface == entry->surface) last_presented_surface = nullptr;
    g2d_state_unlock();
    driver.ops.release_surface(driver.context, entry->object);
    __atomic_sub_fetch(&device_statistics.resident_bytes, entry->bytes, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&device_statistics.resident_surfaces, 1U, __ATOMIC_RELAXED);
    increment(&device_statistics.cache_evictions);
    g2d_surface_release(entry->surface);
    free(entry);
}

void clear_resident()
{
    while (driver.resident)
        evict_resident(&driver.resident);
}

void reap_orphaned_resident()
{
    // Run only on the worker under the executor, outside the metadata lock.
    // One reference means the cache is the sole owner: every client, CPU map
    // and queued/completed fence has released this Surface, so no legal future
    // request can reuse it. Keep active clients resident; do not retain dead
    // CPU shadows and native backing until the unrelated LRU budget fills.
    if (!driver.enabled || driver.owner || driver.quarantined) return;
    for (ResidentSurface **link = &driver.resident; *link;)
        if (!(*link)->users && __atomic_load_n(&(*link)->surface->references, __ATOMIC_ACQUIRE) == 1)
            evict_resident(link);
        else
            link = &(*link)->next;
}

bool resident_has_current_pixels(const ResidentSurface &entry)
{
    return entry.version && entry.version == g2d_surface_content_version(entry.surface);
}

bool evict_oldest_resident(G2DFence *preserved_frame = nullptr)
{
    ResidentSurface **victim = nullptr;
    for (ResidentSurface **link = &driver.resident; *link; link = &(*link)->next)
    {
        const auto &entry = **link;
        if (entry.users ||
            (preserved_frame && (entry.surface == last_presented_surface || entry_for(preserved_frame, entry.surface))))
            continue;
        if (resident_has_current_pixels(entry) && !__atomic_load_n(&entry.surface->cpu_valid, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&entry.surface->references, __ATOMIC_ACQUIRE) != 1)
            continue;
        if (!victim || entry.used < (*victim)->used) victim = link;
    }
    if (!victim) return false;
    evict_resident(victim);
    return true;
}

G2DStatus make_resident_room(uint64_t bytes)
{
    if (bytes > G2D_DEVICE_CACHE_BYTES) return G2D_NO_MEMORY;
    // All cache admissions share one budget and eviction rule. Live GPU-only
    // images have no replacement pixels; pinned device objects are also unsafe
    // to reclaim. A live CPU-backed client can be uploaded on its next use.
    // An allocation with no published pixels can also be reclaimed.
    while (device_statistics.resident_bytes > G2D_DEVICE_CACHE_BYTES - bytes ||
           device_statistics.resident_surfaces >= G2D_DEVICE_CACHE_SURFACES)
        if (!evict_oldest_resident()) return G2D_NO_MEMORY;
    return G2D_OK;
}

bool surface_pixels_available(G2DSurface *surface)
{
    if (__atomic_load_n(&surface->cpu_valid, __ATOMIC_ACQUIRE)) return true;
    if (!driver.enabled || driver.quarantined) return false;
    for (ResidentSurface *entry = driver.resident; entry; entry = entry->next)
        if (entry->surface == surface) return resident_has_current_pixels(*entry);
    return false;
}

bool device_target_without_cpu_storage(const G2DSurface *surface)
{
    return !surface->image_capture && !surface->view.pixels;
}

G2DStatus attach_resident(G2DFence *job, SurfaceEntry *entry, bool overwrite)
{
    if (entry->resident) return G2D_OK;
    for (ResidentSurface *cached = driver.resident; cached; cached = cached->next)
        if (cached->surface == entry->surface)
        {
            entry->resident         = cached;
            entry->device_object    = cached->object;
            entry->uploaded_version = cached->version;
            ++cached->users;
            cached->used = ++driver.resident_clock;
            increment(&device_statistics.cache_hits);
            return G2D_OK;
        }
    // An explicit device target can obtain storage for a proven complete
    // overwrite. Other requests require their existing authoritative pixels.
    if (!__atomic_load_n(&entry->surface->cpu_valid, __ATOMIC_ACQUIRE) &&
        !(overwrite && device_target_without_cpu_storage(entry->surface)))
        return G2D_DEVICE_LOST;
    uint64_t  bytes  = entry->surface->view.desc.stride_bytes * entry->surface->view.desc.height;
    G2DStatus status = make_resident_room(bytes);
    if (status != G2D_OK) return status;
    ResidentSurface *cached = (ResidentSurface *)malloc(sizeof(ResidentSurface));
    if (!cached) return G2D_NO_MEMORY;
    *cached          = {};
    status          = driver.ops.create_surface(driver.context, &entry->surface->view.desc, &cached->object);
    // A packed allocation can need a larger contiguous span even when the
    // byte budget permits it. Each device-only retry frees one cold entry.
    // Preserve the displayed source and every surface this frame needs.
    while (job->device_only && status == G2D_NO_MEMORY && !cached->object && evict_oldest_resident(job))
        status = driver.ops.create_surface(driver.context, &entry->surface->view.desc, &cached->object);
    if (status != G2D_OK || !cached->object)
    {
        // Failure is required to leave object null; a non-null object on success is mandatory.
        free(cached);
        return status == G2D_OK ? G2D_DEVICE_LOST : status == G2D_PENDING ? G2D_UNSUPPORTED : status;
    }
    g2d_surface_retain(entry->surface);
    cached->surface      = entry->surface;
    cached->bytes        = bytes;
    cached->users        = 1;
    cached->used         = ++driver.resident_clock;
    cached->next         = driver.resident;
    driver.resident      = cached;
    entry->resident      = cached;
    entry->device_object = cached->object;
    g2d_state_lock();
    entry->surface->resident_generation = driver.generation;
    g2d_state_unlock();
    __atomic_add_fetch(&device_statistics.resident_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_add_fetch(&device_statistics.resident_surfaces, 1U, __ATOMIC_RELAXED);
    increment(&device_statistics.cache_misses);
    return G2D_OK;
}

void release_device_storage(G2DFence *job)
{
    // Only called after completion/rejection or successful quiesce, under the single-executor gate.
    for (uint32_t i = 0; i < job->surface_count; ++i)
    {
        SurfaceEntry &entry = job->surfaces[i];
        if (entry.resident)
        {
            --entry.resident->users;
            entry.resident = nullptr;
        }
        else if (entry.device_object)
            driver.ops.release_surface(driver.context, entry.device_object);
        entry.device_object    = nullptr;
        entry.uploaded_version = 0;
    }
    if (driver.owner == job) driver.owner = nullptr;
    discard_staging(job);
    // A fault discards every cached device version, only after quiesce has proved it safe.
    if (!driver.enabled && !driver.quarantined) clear_resident();
}

void finish(G2DFence *job, G2DStatus status)
{
    release_device_storage(job);
    if (job->timed && status == G2D_OK) job->before_publish_ns = g2d_platform_now();
    g2d_state_lock();
    queue_head = job->next;
    if (!queue_head) queue_tail = nullptr;
    for (uint32_t i = 0; i < job->surface_count; ++i)
        g2d_surface_unreserve(job->surfaces[i].surface);
    __atomic_sub_fetch(&statistics.queued_batches, 1U, __ATOMIC_RELAXED);
    set_state(job, G2D_FENCE_COMPLETE);
    // Release ordering makes committed CPU pixels and map availability visible to fence pollers.
    __atomic_store_n(&job->status, (int32_t)status, __ATOMIC_RELEASE);
    g2d_state_unlock();
    // The queue still owns the fence while external callers wake and drop their references.
    if (job->external_callback) g2d_platform_notify_completion(&job->completion_event);
    increment(&statistics.completed);
    if (status == G2D_CANCELLED) increment(&statistics.cancelled);
    if (status == G2D_DEPENDENCY_FAILED) increment(&statistics.dependency_failures);
    release_job_storage(job);
    g2d_fence_release(job); // Drop the queue's reference last, outside the metadata lock.
}

void command_completed(G2DFence *job, bool device)
{
    __atomic_add_fetch(&job->completed_commands, 1U, __ATOMIC_RELEASE);
    if (device)
    {
        __atomic_add_fetch(&job->device_commands, 1U, __ATOMIC_RELAXED);
        increment(&statistics.device_commands);
    }
    else
    {
        __atomic_add_fetch(&job->cpu_commands, 1U, __ATOMIC_RELAXED);
        increment(&statistics.cpu_commands);
    }
    set_state(job, G2D_FENCE_RUNNING);
    if (job->completed_commands == job->command_count) finish(job, G2D_OK);
}

ResidentSurface *find_resident_image(const G2DSurface *surface)
{
    ResidentSurface *resident = driver.resident;
    while (resident && resident->surface != surface)
        resident = resident->next;
    return resident && resident_has_current_pixels(*resident) ? resident : nullptr;
}

G2DStatus materialize_image(G2DSurface *surface, G2DStatus missing_image = G2D_DEVICE_LOST)
{
    if (__atomic_load_n(&surface->cpu_valid, __ATOMIC_ACQUIRE)) return G2D_OK;
    ResidentSurface *resident = find_resident_image(surface);
    if (!resident) return missing_image;
    if (!driver.enabled || driver.quarantined) return G2D_DEVICE_LOST;
    const G2DSurfaceDesc &desc = surface->view.desc;
    const G2DSurfaceDesc packed{desc.width, desc.height, uint64_t(desc.width) * 4, desc.format, desc.alpha_mode};
    const uint64_t bytes = packed.stride_bytes * packed.height;
    void *pixels = malloc((__SIZE_TYPE__)bytes);
    if (!pixels) return G2D_NO_MEMORY;
    G2DSurfaceView staging{packed, pixels, bytes, G2D_ACCESS_READ_WRITE};
    const G2DRect rect{0, 0, desc.width, desc.height};
    G2DStatus status = driver.ops.download(driver.context, resident->object, &rect, &staging);
    if (status == G2D_OK)
    {
        if (!surface->view.pixels)
        {
            // Unbacked surfaces use tight rows. Publish the completed
            // download as their CPU backing without copying it.
            surface->view.pixels = pixels;
            pixels               = nullptr;
        }
        else
        {
            // Keep pitch padding on existing writable surfaces untouched.
            for (uint32_t y = 0; y < desc.height; ++y)
                memcpy(static_cast<uint8_t *>(surface->view.pixels) + uint64_t(y) * desc.stride_bytes,
                       static_cast<uint8_t *>(pixels) + uint64_t(y) * packed.stride_bytes,
                       (__SIZE_TYPE__)packed.stride_bytes);
        }
        __atomic_store_n(&surface->cpu_valid, 1U, __ATOMIC_RELEASE);
        increment(&device_statistics.downloads);
        __atomic_add_fetch(&device_statistics.download_bytes, bytes, __ATOMIC_RELAXED);
    }
    free(pixels);
    return status == G2D_PENDING ? G2D_UNSUPPORTED : status;
}

void execute_cpu(G2DFence *job)
{
    const G2DCommand &command = job->commands[job->completed_commands];
    // A preceding device-authoritative frame may have left destination pixels
    // only on GPU. Even an overwrite can cover a clipped subrectangle, so the
    // legacy CPU fallback must first restore the complete real destination.
    G2DStatus destination_status = materialize_image(command.dst);
    if (destination_status != G2D_OK)
    {
        finish(job, destination_status);
        return;
    }
    if (command.src)
    {
        G2DStatus status = materialize_image(command.src);
        if (status != G2D_OK)
        {
            finish(job, status);
            return;
        }
    }
    G2DOperation      op      = cpu_operation(command);
    G2DRegion         region  = g2d_clip_region(op);
    G2DStatus         status  = g2d_execute(&op);
    if (status != G2D_OK)
    {
        finish(job, status);
        return;
    }
    if (region.width > 0 && region.height > 0)
    {
        const G2DRect dirty{int32_t(region.dx), int32_t(region.dy), uint32_t(region.width), uint32_t(region.height)};
        g2d_surface_publish_damage(command.dst, &dirty);
    }
    command_completed(job, false);
}

G2DStatus prepare_surface(G2DFence *job, G2DSurface *surface, bool overwrite = false)
{
    SurfaceEntry *entry = entry_for(job, surface);
    if (driver.submit_batch)
    {
        G2DStatus status = attach_resident(job, entry, overwrite);
        if (status != G2D_OK) return status;
        driver.owner = job;
    }
    if (!entry->device_object)
    {
        G2DStatus status = driver.ops.create_surface(driver.context, &surface->view.desc, &entry->device_object);
        if (status != G2D_OK) return status == G2D_PENDING ? G2D_UNSUPPORTED : status;
        if (!entry->device_object) return G2D_DEVICE_LOST;
        driver.owner = job;
    }
    uint64_t version = g2d_surface_content_version(surface);
    // A complete overwrite needs only private device storage. Keep its old
    // version until successful completion: a rejected batch did not publish
    // pixels and must not suppress a later upload of the valid CPU image.
    if (!overwrite && entry->uploaded_version != version)
    {
        if (!__atomic_load_n(&surface->cpu_valid, __ATOMIC_ACQUIRE)) return G2D_DEVICE_LOST;
        G2DSurfaceView source = surface->view;
        source.access         = G2D_ACCESS_READ;
        G2DDamage damage{};
        uint64_t bytes = uint64_t(source.desc.width) * source.desc.height * 4;
        G2DStatus status;
        static_assert(G2D_DISPLAY_MAX_REGIONS <= G2D_UPLOAD_MAX_REGIONS);
        if ((driver.upload_region || driver.upload_regions) &&
            g2d_surface_damage_since(surface, entry->uploaded_version, version, damage) && damage.count)
        {
            const G2DRect bounds = damage.bounds();
            const uint64_t bounding_pixels = g2d_damage_pixels(bounds);
            uint64_t region_pixels = 0;
            for (uint32_t i = 0; i < damage.count; ++i) region_pixels += g2d_damage_pixels(damage.regions[i]);
            if (driver.upload_regions && region_pixels < bounding_pixels)
            {
                bytes = region_pixels * 4;
                status = driver.upload_regions(driver.context, entry->device_object, &source, damage.regions,
                                               damage.count);
            }
            else
            {
                bytes = bounding_pixels * 4;
                status = driver.upload_region ? driver.upload_region(driver.context, entry->device_object, &source,
                                                                      &bounds)
                                              : driver.upload_regions(driver.context, entry->device_object, &source,
                                                                       &bounds, 1);
            }
        }
        else
            status = driver.ops.upload(driver.context, entry->device_object, &source);
        if (status != G2D_OK)
        {
            entry->uploaded_version = 0;
            if (entry->resident) entry->resident->version = 0;
            return status == G2D_PENDING ? G2D_UNSUPPORTED : status;
        }
        entry->uploaded_version = version;
        if (entry->resident) entry->resident->version = version;
        increment(&device_statistics.uploads);
        __atomic_add_fetch(&device_statistics.upload_bytes, bytes, __ATOMIC_RELAXED);
    }
    return G2D_OK;
}

G2DStatus present_device_surface(SurfaceEntry *entry, G2DSurface *surface)
{
    const uint64_t version = g2d_surface_content_version(surface);
    G2DStatus      status;
    if (driver.present_regions || driver.display.present_damage)
    {
        G2DDamage damage{};
        // Damage history belongs to this Surface. Switching display sources
        // must replace the previous source's pixels outside this one's damage.
        if (!entry->resident || last_presented_surface != surface ||
            !g2d_surface_damage_since(surface, entry->resident->presented_version, version, damage) || !damage.count)
            damage = g2d_display_damage(surface->view.desc, nullptr, 0);
        if (driver.present_regions)
            status = driver.present_regions(driver.context, entry->device_object, &surface->view.desc, damage.regions,
                                            damage.count);
        else
        {
            const G2DRect bounds = damage.bounds();
            status = driver.display.present_damage(driver.context, entry->device_object, &surface->view.desc, &bounds);
        }
    }
    else
        status = driver.display.present(driver.context, entry->device_object, &surface->view.desc);
    if (status == G2D_OK && entry->resident)
    {
        entry->resident->presented_version = version;
        set_last_presented_surface(surface);
    }
    else if (status != G2D_BUSY || !driver.display_busy_preserves_scanout)
        set_last_presented_surface(nullptr);
    return status;
}

// A rejection leaves the authoritative CPU copy untouched. Already created device objects stay job-owned.
G2DStatus dispatch_device(G2DFence *job, const G2DCommand &command, const G2DRegion &region)
{
    G2DStatus status = driver.ops.query_op(driver.context, &command);
    if (status != G2D_OK) return status == G2D_PENDING ? G2D_UNSUPPORTED : status;
    status = materialize_image(command.dst);
    if (status != G2D_OK) return status;
    G2DSurfaceDesc staging_desc = {(uint32_t)region.width, (uint32_t)region.height, (uint64_t)region.width * 4,
                                   command.dst->view.desc.format, command.dst->view.desc.alpha_mode};
    uint64_t       span, allocation;
    status = g2d_check_layout(&staging_desc, &span, &allocation);
    if (status != G2D_OK) return status;
    void *pixels = malloc((__SIZE_TYPE__)allocation);
    if (!pixels) return G2D_NO_MEMORY;
    job->staging       = {staging_desc, pixels, allocation, G2D_ACCESS_READ_WRITE};
    job->download_rect = {(int32_t)region.dx, (int32_t)region.dy, (uint32_t)region.width, (uint32_t)region.height};
    status             = prepare_surface(job, command.dst);
    if (status == G2D_OK && command.src) status = prepare_surface(job, command.src);
    if (status != G2D_OK) return status;
    if (driver.sequence == (uint64_t)-1) return G2D_DEVICE_LOST;
    job->ticket           = {driver.generation, ++driver.sequence};
    job->device_operation = {sizeof(G2DDriverOperation),
                             command.type,
                             command.mode,
                             entry_for(job, command.dst)->device_object,
                             command.src ? entry_for(job, command.src)->device_object : nullptr,
                             command.rect,
                             command.dst_x,
                             command.dst_y,
                             command.color,
                             command.alpha_threshold};
    status                = driver.ops.submit(driver.context, &job->device_operation, job->ticket);
    if (status == G2D_OK || status == G2D_PENDING)
    {
        job->device_started_ns = g2d_platform_now();
        set_state(job, G2D_FENCE_DEVICE_PENDING);
        return G2D_PENDING;
    }
    return status;
}

bool covers_surface(G2DRect *rectangles, uint32_t count, int32_t width, int32_t height)
{
    // Sort the clipped writes by top edge so each vertical slice can advance
    // through contiguous y coverage. There are at most G2D_MAX_COMMANDS writes.
    for (uint32_t i = 1; i < count; ++i)
    {
        const G2DRect rect = rectangles[i];
        uint32_t position = i;
        while (position && rectangles[position - 1].y > rect.y)
        {
            rectangles[position] = rectangles[position - 1];
            --position;
        }
        rectangles[position] = rect;
    }
    int32_t x = 0;
    while (x < width)
    {
        int32_t next_x = width, covered_y = 0;
        for (uint32_t i = 0; i < count && covered_y < height; ++i)
        {
            const auto &rect = rectangles[i];
            if (rect.y > covered_y) break;
            const int32_t right = rect.x + int32_t(rect.width), bottom = rect.y + int32_t(rect.height);
            if (rect.x > x || right <= x || bottom <= covered_y) continue;
            covered_y = bottom;
            if (right < next_x) next_x = right;
        }
        if (covered_y != height) return false;
        // The writes that covered this column all reach next_x, exclusive.
        x = next_x;
    }
    return true;
}

bool frame_overwrites_surface(const G2DFence *job, const G2DSurface *surface)
{
    const auto &desc = surface->view.desc;
    // Legacy frames preserve a CPU checkpoint, including row padding. Only
    // packed device-authoritative targets can discard their previous image.
    if (!job->device_only || desc.stride_bytes != uint64_t(desc.width) * 4) return false;
    // Live paint can copy retained pixels and CPU backing strips before a
    // draw that overlaps them. Prove coverage of the prefix before any read.
    G2DRect rectangles[G2D_MAX_COMMANDS];
    uint32_t count = 0;
    for (uint32_t i = 0; i < job->command_count; ++i)
    {
        const auto &command = job->commands[i];
        if (command.src == surface) break;
        if (command.dst != surface) continue;
        if (command.type != G2D_OP_FILL &&
            (command.type != G2D_OP_BLIT ||
             (command.mode != G2D_COPY_RGBA && command.mode != G2D_COPY_RGB_ZERO_ALPHA &&
              command.mode != G2D_COPY_RGB_OPAQUE)))
            break;
        const G2DRegion region = g2d_clip_region(cpu_operation(command));
        if (region.width <= 0 || region.height <= 0) continue;
        if (region.width == desc.width && region.height == desc.height) return true;
        rectangles[count++] = {int32_t(region.dx), int32_t(region.dy), uint32_t(region.width), uint32_t(region.height)};
    }
    return count > 1 && covers_surface(rectangles, count, int32_t(desc.width), int32_t(desc.height));
}

G2DStatus dispatch_frame(G2DFence *job)
{
    // Check the complete frame before allocating storage or publishing any command to the device.
    for (uint32_t i = 0; i < job->command_count; ++i)
    {
        const G2DCommand &command = job->commands[i];
        G2DOperation      op      = cpu_operation(command);
        G2DRegion         region  = g2d_clip_region(op);
        if (!(driver.capabilities & (1ULL << (command.type - 1))) || region.width <= 0 || region.height <= 0)
            return G2D_UNSUPPORTED;
        if (region.dx > 0x7fffffffLL || region.dy > 0x7fffffffLL || region.sx > 0x7fffffffLL ||
            region.sy > 0x7fffffffLL)
            return G2D_UNSUPPORTED;
        G2DStatus status = driver.ops.query_op(driver.context, &command);
        if (status != G2D_OK) return status == G2D_PENDING ? G2D_UNSUPPORTED : status;
        SurfaceEntry *entry = entry_for(job, command.dst);
        G2DRect       rect  = {(int32_t)region.dx, (int32_t)region.dy, (uint32_t)region.width, (uint32_t)region.height};
        entry->dirty_regions.add(rect);
    }
    for (uint32_t i = 0; i < job->surface_count; ++i)
    {
        SurfaceEntry &entry = job->surfaces[i];
        entry.dirty = entry.dirty_regions.bounds();
        if (entry.dirty.width && !job->device_only)
        {
            G2DStatus status = materialize_image(entry.surface);
            if (status != G2D_OK) return status;
            G2DSurfaceDesc desc   = {entry.dirty.width, entry.dirty.height, entry.dirty.width * 4ULL,
                                     entry.surface->view.desc.format, entry.surface->view.desc.alpha_mode};
            uint64_t       bytes  = desc.stride_bytes * desc.height;
            void          *pixels = malloc((__SIZE_TYPE__)bytes);
            if (!pixels) return G2D_NO_MEMORY;
            entry.readback = {desc, pixels, bytes, G2D_ACCESS_READ_WRITE};
        }
        const bool overwrite = entry.dirty.width && frame_overwrites_surface(job, entry.surface);
        G2DStatus status = prepare_surface(job, entry.surface, overwrite);
        if (status != G2D_OK) return status;
    }
    for (uint32_t i = 0; i < job->command_count; ++i)
    {
        const G2DCommand &command = job->commands[i];
        G2DOperation      op      = cpu_operation(command);
        G2DRegion         region  = g2d_clip_region(op);
        // Normalize the coordinates once in the core. Device command encoders receive bounded,
        // nonnegative rectangles, while query_op has checked the original operation's full semantics.
        G2DRect           rect = {(int32_t)(command.type == G2D_OP_FILL ? region.dx : region.sx),
                                  (int32_t)(command.type == G2D_OP_FILL ? region.dy : region.sy), (uint32_t)region.width,
                                  (uint32_t)region.height};
        job->device_batch[i]   = {sizeof(G2DDriverOperation),
                                  command.type,
                                  command.mode,
                                  entry_for(job, command.dst)->device_object,
                                command.src ? entry_for(job, command.src)->device_object : nullptr,
                                  rect,
                                  (int32_t)region.dx,
                                  (int32_t)region.dy,
                                  command.color,
                                  command.alpha_threshold};
    }
    if (driver.sequence == (uint64_t)-1) return G2D_DEVICE_LOST;
    job->ticket      = {driver.generation, ++driver.sequence};
    G2DStatus status = driver.submit_batch(driver.context, job->device_batch, job->command_count, job->ticket);
    if (status != G2D_OK && status != G2D_PENDING) return status;
    if (job->device_only)
        for (uint32_t i = 0; i < job->surface_count; ++i)
            if (job->surfaces[i].dirty.width)
                __atomic_store_n(&job->surfaces[i].surface->cpu_valid, 0U, __ATOMIC_RELEASE);
    job->native_frame      = true;
    job->device_started_ns = g2d_platform_now();
    increment(&device_statistics.native_batches);
    __atomic_add_fetch(&device_statistics.native_commands, job->command_count, __ATOMIC_RELAXED);
    set_state(job, G2D_FENCE_DEVICE_PENDING);
    return G2D_PENDING;
}

void begin_recovery(G2DFence *job, G2DStatus reason)
{
    disable_driver();
    __atomic_store_n(&job->device_status, (int32_t)reason, __ATOMIC_RELEASE);
    job->quiesce_attempted = false;
    set_state(job, G2D_FENCE_QUIESCING);
    increment(&statistics.device_faults);
    if (reason == G2D_TIMED_OUT) increment(&statistics.device_timeouts);
}

void recover(G2DFence *job)
{
    uint64_t now = g2d_platform_now();
    if (job->quiesce_attempted && now - job->last_quiesce_ns < 10000000ULL) return;
    job->quiesce_attempted = true;
    job->last_quiesce_ns   = now;
    if (driver.ops.quiesce(driver.context) != G2D_OK)
    {
        // Quarantine: keep the job, callbacks and all storage pinned. No unsafe reclamation on timeout.
        increment(&statistics.quiesce_failures);
        return;
    }
    release_device_storage(job);
    if (job->presentation || job->device_only)
    {
        // Presentation/device-authoritative work has no CPU replay. Keep the
        // error visible so the owner rebuilds from independent scene state.
        finish(job, (G2DStatus)job->device_status);
        return;
    }
    if (cancelled(job) && !job->frame_started)
        finish(job, G2D_CANCELLED);
    else
    {
        increment(&statistics.fallbacks);
        // An ordinary pending operation or an entire native frame has not touched CPU shadows.
        // After a frame failure, service_head continues its CPU replay without redispatching or cancelling it.
        job->native_frame = false;
        execute_cpu(job);
    }
}

void poll_device(G2DFence *job)
{
    G2DStatus status = driver.ops.poll_fence(driver.context, job->ticket);
    if (status == G2D_PENDING)
    {
        if (g2d_platform_now() - job->device_started_ns >= G2D_DEVICE_TIMEOUT_NS) begin_recovery(job, G2D_TIMED_OUT);
        return;
    }
    if (status != G2D_OK)
    {
        begin_recovery(job, status);
        return;
    }
    if (job->native_frame)
    {
        if (job->timed) job->fence_observed_ns = g2d_platform_now();
        // Legacy frames read back every destination before publication. Device
        // frames keep the completed version resident and publish metadata only.
        // A failed/partial legacy transfer touches private staging only, so its
        // complete frame can be replayed after safe quiesce.
        for (uint32_t i = 0; i < job->surface_count; ++i)
        {
            SurfaceEntry &entry = job->surfaces[i];
            if (!entry.dirty.width || job->device_only) continue;
            status = driver.ops.download(driver.context, entry.device_object, &entry.dirty, &entry.readback);
            if (status != G2D_OK)
            {
                begin_recovery(job, status);
                return;
            }
            increment(&device_statistics.downloads);
            __atomic_add_fetch(&device_statistics.download_bytes, entry.readback.bytes, __ATOMIC_RELAXED);
        }
        for (uint32_t i = 0; i < job->surface_count; ++i)
        {
            SurfaceEntry &entry = job->surfaces[i];
            if (!entry.dirty.width) continue;
            if (!job->device_only)
            {
                auto       *dst = (uint8_t *)entry.surface->view.pixels;
                const auto *src = (const uint8_t *)entry.readback.pixels;
                for (uint32_t y = 0; y < entry.dirty.height; ++y)
                    memcpy(dst + ((uint64_t)entry.dirty.y + y) * entry.surface->view.desc.stride_bytes +
                               (uint64_t)entry.dirty.x * 4,
                           src + (uint64_t)y * entry.readback.desc.stride_bytes, (__SIZE_TYPE__)entry.dirty.width * 4);
            }
            g2d_surface_publish_damage(entry.surface, entry.dirty_regions);
            entry.uploaded_version = g2d_surface_content_version(entry.surface);
            entry.resident->version = entry.uploaded_version;
        }
        __atomic_add_fetch(&job->completed_commands, job->command_count + job->clipped_commands, __ATOMIC_RELEASE);
        __atomic_add_fetch(&job->device_commands, job->command_count, __ATOMIC_RELAXED);
        __atomic_add_fetch(&statistics.device_commands, job->command_count, __ATOMIC_RELAXED);
        finish(job, G2D_OK);
        return;
    }
    const G2DCommand &command = job->commands[job->completed_commands];
    SurfaceEntry     *entry   = entry_for(job, command.dst);
    status = driver.ops.download(driver.context, entry->device_object, &job->download_rect, &job->staging);
    if (status != G2D_OK)
    {
        begin_recovery(job, status);
        return;
    }
    G2DRect staging_rect = {0, 0, job->staging.desc.width, job->staging.desc.height};
    status = g2d_blit(&command.dst->view, job->download_rect.x, job->download_rect.y, &job->staging, &staging_rect,
                      G2D_COPY_RGBA, 0);
    if (status != G2D_OK)
    {
        begin_recovery(job, status);
        return;
    }
    g2d_surface_publish_damage(command.dst, &job->download_rect);
    entry->uploaded_version = g2d_surface_content_version(command.dst);
    if (entry->resident) entry->resident->version = entry->uploaded_version;
    increment(&device_statistics.downloads);
    __atomic_add_fetch(&device_statistics.download_bytes, job->staging.bytes, __ATOMIC_RELAXED);
    discard_staging(job);
    command_completed(job, true);
}

void service_head(G2DFence *job)
{
    if (job->state == G2D_FENCE_DEVICE_PENDING)
    {
        poll_device(job);
        return;
    }
    if (job->state == G2D_FENCE_QUIESCING)
    {
        recover(job);
        return;
    }
    if (cancelled(job) && !job->frame_started)
    {
        finish(job, G2D_CANCELLED);
        return;
    }
    for (uint32_t i = 0; i < job->dependency_count; ++i)
    {
        G2DStatus status = g2d_fence_poll(job->dependencies[i]);
        if (status == G2D_PENDING) return;
        if (status != G2D_OK)
        {
            finish(job, G2D_DEPENDENCY_FAILED);
            return;
        }
    }
    if (job->timed) job->processing_ns = g2d_platform_now();
    // A retained GPU-only image can outlive its original driver. Missing
    // pixels reject this request, not the healthy replacement device. Check
    // before uploads/readbacks so even a legacy frame leaves its current
    // destinations intact; real transfer/submit failures still enter recovery.
    bool pixels_available = true;
    if (job->frame)
    {
        if (!job->frame_started)
            for (uint32_t i = 0; i < job->surface_count && pixels_available; ++i)
            {
                G2DSurface *surface = job->surfaces[i].surface;
                pixels_available = surface_pixels_available(surface) ||
                    (device_target_without_cpu_storage(surface) && frame_overwrites_surface(job, surface));
            }
    }
    else
    {
        const G2DCommand &command = job->commands[job->completed_commands];
        pixels_available = surface_pixels_available(command.dst) &&
                           (!command.src || surface_pixels_available(command.src));
    }
    if (!pixels_available)
    {
        finish(job, G2D_DEVICE_LOST);
        return;
    }
    set_state(job, G2D_FENCE_RUNNING);
    if (job->presentation)
    {
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&job->frame_gate, &expected, 2U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        {
            finish(job, G2D_CANCELLED);
            return;
        }
        job->frame_started = true;
        if (!driver.enabled || job->display_generation != driver.generation)
        {
            finish(job, G2D_DEVICE_LOST);
            return;
        }
        G2DSurface *surface = job->surfaces[0].surface;
        G2DStatus   status  = prepare_surface(job, surface);
        if (status == G2D_OK) status = present_device_surface(&job->surfaces[0], surface);
        if (status == G2D_PENDING) status = G2D_DEVICE_LOST;
        if (status == G2D_DEVICE_LOST || status == G2D_TIMED_OUT)
            begin_recovery(job, status);
        else
            finish(job, status);
        return;
    }
    if (job->frame && !job->frame_started)
    {
        // Linearize frame start against cancellation. Once claimed, the complete frame either
        // finishes on the device or reports a fault. Legacy frames can replay
        // on CPU; cancellation cannot expose an accepted prefix in either mode.
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&job->frame_gate, &expected, 2U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        {
            finish(job, G2D_CANCELLED);
            return;
        }
        job->frame_started = true;
        if (job->device_only && (!driver.enabled || job->display_generation != driver.generation))
        {
            finish(job, G2D_DEVICE_LOST);
            return;
        }
        if (job->device_only && !job->command_count)
        {
            // This frame still obeys FIFO, dependencies, cancellation and
            // device generation. No surface or physical operation is needed.
            __atomic_store_n(&job->completed_commands, job->clipped_commands, __ATOMIC_RELEASE);
            finish(job, G2D_OK);
            return;
        }
        if (driver.enabled && driver.submit_batch)
        {
            G2DStatus status = dispatch_frame(job);
            if (status == G2D_PENDING) return;
            discard_staging(job);
            if (status == G2D_DEVICE_LOST || status == G2D_TIMED_OUT)
            {
                begin_recovery(job, status);
                return;
            }
            if (job->device_only)
            {
                finish(job, status);
                return;
            }
            increment(&statistics.fallbacks);
        }
        else if (job->device_only)
        {
            finish(job, G2D_UNSUPPORTED);
            return;
        }
    }
    const G2DCommand &command = job->commands[job->completed_commands];
    G2DOperation      op      = cpu_operation(command);
    G2DRegion         region  = g2d_clip_region(op);
    if (!job->frame && driver.enabled && (driver.capabilities & (1ULL << (command.type - 1))) && region.width > 0 &&
        region.height > 0)
    {
        G2DStatus status = dispatch_device(job, command, region);
        if (status == G2D_PENDING) return;
        discard_staging(job);
        if (status == G2D_DEVICE_LOST || status == G2D_TIMED_OUT)
        {
            begin_recovery(job, status);
            return;
        }
        increment(&statistics.fallbacks);
    }
    execute_cpu(job);
}
} // namespace

G2DStatus g2d_runtime_start()
{
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&runtime_state, &expected, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return expected == 2 ? G2D_OK : G2D_BUSY;
    G2DStatus status = g2d_platform_start_worker();
    __atomic_store_n(&runtime_state, status == G2D_OK ? 2U : 0U, __ATOMIC_RELEASE);
    return status;
}

static G2DStatus publish_job(G2DFence *job)
{
    G2DStatus status = G2D_OK;
    if (job->timed) job->before_enqueue_ns = g2d_platform_now();
    g2d_state_lock();
    const bool bind_generation = job->device_only || job->presentation;
    if (bind_generation && frame_admission_status != G2D_OK)
        status = frame_admission_status;
    else if (job->presentation && !display_admitted)
        status = G2D_UNSUPPORTED;
    else if (statistics.queued_batches >= G2D_MAX_QUEUED_BATCHES)
        status = G2D_BUSY;
    else if (next_sequence == (uint64_t)-1)
        status = G2D_DEVICE_LOST;
    else
    {
        uint32_t reserved = 0;
        while (reserved < job->surface_count && g2d_surface_reserve(job->surfaces[reserved].surface))
            ++reserved;
        if (reserved != job->surface_count)
        {
            while (reserved)
                g2d_surface_unreserve(job->surfaces[--reserved].surface);
            status = G2D_BUSY;
        }
        else
        {
            if (bind_generation) job->display_generation = frame_admission_generation;
            job->sequence = ++next_sequence;
            g2d_fence_retain(job);
            if (queue_tail)
                queue_tail->next = job;
            else
                queue_head = job;
            queue_tail = job;
            __atomic_add_fetch(&statistics.queued_batches, 1U, __ATOMIC_RELAXED);
            increment(&statistics.submitted);
        }
    }
    g2d_state_unlock();
    if (status == G2D_OK) g2d_platform_notify_worker();
    return status;
}

G2DStatus g2d_submit_external(G2DExternalCallback callback, void *context, G2DExternalRelease release,
                              G2DFence **completion)
{
    if (!completion || !callback || !release) return G2D_INVALID;
    *completion = nullptr;
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    G2DStatus status = g2d_runtime_start();
    if (status != G2D_OK) return status;
    auto *job = static_cast<G2DFence *>(malloc(sizeof(G2DFence)));
    if (!job) return G2D_NO_MEMORY;
    memset(job, 0, sizeof(*job));
    job->references = 1;
    job->status = G2D_PENDING;
    job->external_callback = callback;
    job->external_context = context;
    status = publish_job(job);
    if (status != G2D_OK)
        g2d_fence_release(job);
    else
    {
        // Queue publication transfers ownership only on success. The caller
        // retains its fence reference, so final release cannot race this store.
        job->external_release = release;
        *completion = job;
    }
    return status;
}

static G2DStatus submit_commands(const G2DCommand *commands, uint32_t count, G2DFence *const *dependencies,
                                 uint32_t dependency_count, G2DFence **completion, bool frame, bool device_only = false,
                                 bool timed = false)
{
    if (!completion) return G2D_INVALID;
    *completion = nullptr;
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    if (!commands || !count || count > G2D_MAX_COMMANDS || dependency_count > G2D_MAX_DEPENDENCIES ||
        (dependency_count && !dependencies))
        return G2D_INVALID;
    G2DStatus status = g2d_runtime_start();
    if (status != G2D_OK) return status;
    G2DFence *job = (G2DFence *)malloc(sizeof(G2DFence));
    if (!job) return G2D_NO_MEMORY;
    memset(job, 0, sizeof(*job));
    job->references    = 1;
    job->status        = G2D_PENDING;
    job->frame         = frame;
    job->device_only   = device_only;
    job->timed         = timed;
    job->commands      = (G2DCommand *)malloc(sizeof(G2DCommand) * count);
    job->surfaces      = (SurfaceEntry *)malloc(sizeof(SurfaceEntry) * count * 2);
    if (frame) job->device_batch = (G2DDriverOperation *)malloc(sizeof(G2DDriverOperation) * count);
    if (dependency_count) job->dependencies = (G2DFence **)malloc(sizeof(G2DFence *) * dependency_count);
    if (!job->commands || !job->surfaces || (frame && !job->device_batch) || (dependency_count && !job->dependencies))
        status = G2D_NO_MEMORY;
    else
    {
        memcpy(job->commands, commands, sizeof(G2DCommand) * count);
        for (uint32_t i = 0; i < count && status == G2D_OK; ++i)
        {
            const G2DCommand &command = job->commands[i];
            if (command.struct_size < sizeof(G2DCommand) || !command.dst ||
                (command.type == G2D_OP_FILL ? command.src != nullptr : command.src == nullptr))
                status = G2D_INVALID;
            else
            {
                G2DOperation op = cpu_operation(command);
                status          = g2d_query_operation(&op, true);
                if (status == G2D_OK)
                {
                    if (device_only)
                    {
                        const auto region = g2d_clip_region(op);
                        if (region.width <= 0 || region.height <= 0)
                        {
                            ++job->clipped_commands;
                            continue;
                        }
                    }
                    // Compact the private command copy before taking any
                    // leases. A clipped layer never reads or changes pixels.
                    job->commands[job->command_count++] = command;
                    add_surface(job, command.dst);
                    add_surface(job, command.src);
                }
            }
        }
        for (uint32_t i = 0; i < dependency_count && status == G2D_OK; ++i)
        {
            if (!dependencies[i])
                status = G2D_INVALID;
            else
            {
                g2d_fence_retain(dependencies[i]);
                job->dependencies[job->dependency_count++] = dependencies[i];
            }
        }
    }
    if (status == G2D_OK) status = publish_job(job);
    if (status != G2D_OK)
        g2d_fence_release(job);
    else
        *completion = job;
    return status;
}

namespace {
struct ImageCall
{
    G2DImageSource source;
    G2DSurface *surface;
    G2DSurface *crop;
    G2DRect region;
    bool readback;
};

G2DStatus read_image_region(const ImageCall &call)
{
    // Later FIFO jobs may already reserve the source. Take a matching lease
    // to exclude CPU maps without waiting behind those jobs on the worker.
    g2d_state_lock();
    const bool reserved = g2d_surface_reserve(call.surface);
    g2d_state_unlock();
    if (!reserved) return G2D_BUSY;

    const auto &source = call.surface->view;
    auto &target       = call.crop->view;
    const auto &rect   = call.region;
    G2DStatus status   = G2D_OK;
    if (__atomic_load_n(&call.surface->cpu_valid, __ATOMIC_ACQUIRE))
    {
        const auto *first = static_cast<const uint8_t *>(source.pixels) +
                            uint64_t(rect.y) * source.desc.stride_bytes + uint64_t(rect.x) * 4;
        for (uint32_t y = 0; y < rect.height; ++y)
            memcpy(static_cast<uint8_t *>(target.pixels) + uint64_t(y) * target.desc.stride_bytes,
                   first + uint64_t(y) * source.desc.stride_bytes, (__SIZE_TYPE__)target.desc.stride_bytes);
    }
    else
    {
        const ResidentSurface *resident = find_resident_image(call.surface);
        if (!resident) status = G2D_IMAGE_LOST;
        else if (!driver.enabled || driver.quarantined) status = G2D_DEVICE_LOST;
        else
        {
            status = driver.ops.download(driver.context, resident->object, &rect, &target);
            if (status == G2D_OK)
            {
                increment(&device_statistics.downloads);
                __atomic_add_fetch(&device_statistics.download_bytes, target.bytes, __ATOMIC_RELAXED);
            }
        }
    }
    g2d_state_lock();
    g2d_surface_unreserve(call.surface);
    g2d_state_unlock();
    return status == G2D_PENDING ? G2D_UNSUPPORTED : status;
}

G2DStatus image_call(void *opaque)
{
    auto &call = *static_cast<ImageCall *>(opaque);
    if (call.crop) return read_image_region(call);
    if (call.readback) return materialize_image(call.surface, G2D_IMAGE_LOST);
    if (!driver.enabled || !driver.submit_batch || !driver.image_ops.capture) return G2D_UNSUPPORTED;
    const uint64_t bytes = call.source.desc.stride_bytes * call.source.desc.height;
    if (bytes > G2D_DEVICE_CACHE_BYTES) return G2D_NO_MEMORY;
    // Reserve room before touching the source. Live GPU-only captures cannot
    // be evicted until a CPU image exists; dead captures can be reclaimed.
    reap_orphaned_resident();
    G2DStatus status = make_resident_room(bytes);
    if (status != G2D_OK) return status;
    auto *cached = static_cast<ResidentSurface *>(malloc(sizeof(ResidentSurface)));
    if (!cached) return G2D_NO_MEMORY;
    *cached = {};
    status = driver.image_ops.capture(driver.context, &call.source, &cached->object);
    if (status != G2D_OK || !cached->object)
    {
        free(cached);
        return status == G2D_OK ? G2D_DEVICE_LOST : status == G2D_PENDING ? G2D_UNSUPPORTED : status;
    }
    // The capture callback proved completion. A cache reference now owns the
    // private device copy, independently of the original PRIME/context/FD.
    g2d_surface_retain(call.surface);
    cached->surface = call.surface;
    cached->bytes = bytes;
    cached->version = g2d_surface_content_version(call.surface);
    cached->used = ++driver.resident_clock;
    cached->next = driver.resident;
    driver.resident = cached;
    __atomic_add_fetch(&device_statistics.resident_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_add_fetch(&device_statistics.resident_surfaces, 1U, __ATOMIC_RELAXED);
    return G2D_OK;
}

void release_image_call(void *opaque)
{
    auto *call = static_cast<ImageCall *>(opaque);
    g2d_surface_release(call->surface);
    g2d_surface_release(call->crop);
    free(call);
}

G2DStatus wait_image_call(ImageCall *call)
{
    // The caller's source lease lasts through completion, including observer
    // timeouts. Only copied metadata and a retained surface reach the worker.
    G2DFence *fence = nullptr;
    g2d_surface_retain(call->surface);
    g2d_surface_retain(call->crop);
    G2DStatus status = g2d_submit_external(image_call, call, release_image_call, &fence);
    if (status != G2D_OK)
    {
        release_image_call(call);
        return status;
    }
    while ((status = g2d_fence_poll(fence)) == G2D_PENDING)
        g2d_fence_wait(fence, G2D_DEVICE_TIMEOUT_NS);
    g2d_fence_release(fence);
    return status;
}
} // namespace

G2DStatus g2d_register_image_capture(void *context, const G2DImageOps *ops)
{
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    if (!ops || ops->struct_size < sizeof(*ops) || !ops->capture) return G2D_INVALID;
    if (ops->abi_version != G2D_IMAGE_ABI_VERSION) return G2D_UNSUPPORTED;
    if (!enter_executor()) return G2D_BUSY;
    G2DStatus status = G2D_OK;
    if (!driver.enabled || driver.context != context || !driver.submit_batch)
        status = G2D_UNSUPPORTED;
    else
        driver.image_ops = *ops;
    leave_executor();
    return status;
}

G2DStatus g2d_capture_image(const G2DImageSource *source, G2DSurface **surface)
{
    if (!surface) return G2D_INVALID;
    *surface = nullptr;
    if (!g2d_platform_can_run() || g2d_platform_is_worker()) return G2D_BAD_CONTEXT;
    if (!source || source->abi_version != G2D_IMAGE_ABI_VERSION || source->struct_size < sizeof(*source) ||
        !source->device || !source->generation || !source->resource || (source->flags & ~G2D_IMAGE_Y_INVERTED))
        return G2D_INVALID;
    // Tight rows keep the driver download contract independent of CPU pitch.
    if (source->desc.stride_bytes != uint64_t(source->desc.width) * 4 ||
        source->desc.stride_bytes * source->desc.height > 64ULL * 1024 * 1024)
        return G2D_UNSUPPORTED;
    G2DSurface *result = nullptr;
    G2DStatus status = g2d_surface_create_capture(&source->desc, &result);
    if (status != G2D_OK) return status;
    auto *call = static_cast<ImageCall *>(malloc(sizeof(ImageCall)));
    if (!call)
        status = G2D_NO_MEMORY;
    else
    {
        *call = {*source, result, nullptr, {}, false};
        status = wait_image_call(call);
    }
    if (status == G2D_OK)
        *surface = result;
    else
        g2d_surface_release(result);
    return status;
}

G2DStatus g2d_readback_image_checked(G2DSurface *surface)
{
    if (!surface) return G2D_INVALID;
    if (!g2d_platform_can_run() || g2d_platform_is_worker()) return G2D_BAD_CONTEXT;
    if (__atomic_load_n(&surface->cpu_valid, __ATOMIC_ACQUIRE)) return G2D_OK;
    auto *call = static_cast<ImageCall *>(malloc(sizeof(ImageCall)));
    if (!call) return G2D_NO_MEMORY;
    *call = {{}, surface, nullptr, {}, true};
    return wait_image_call(call);
}

G2DStatus g2d_readback_image(G2DSurface *surface)
{
    const G2DStatus status = g2d_readback_image_checked(surface);
    return status == G2D_IMAGE_LOST ? G2D_DEVICE_LOST : status;
}

G2DStatus g2d_readback_image_region(G2DSurface *surface, const G2DRect *rect, G2DSurface **result)
{
    if (!result) return G2D_INVALID;
    *result = nullptr;
    if (!surface || !rect || !g2d_damage_valid(*rect, surface->view.desc)) return G2D_INVALID;
    if (!g2d_platform_can_run() || g2d_platform_is_worker()) return G2D_BAD_CONTEXT;

    const auto &source = surface->view.desc;
    const G2DSurfaceDesc packed{rect->width, rect->height, uint64_t(rect->width) * 4, source.format, source.alpha_mode};
    G2DSurface *crop = nullptr;
    G2DStatus status = g2d_surface_create(&packed, &crop);
    if (status != G2D_OK) return status;
    auto *call = static_cast<ImageCall *>(malloc(sizeof(ImageCall)));
    if (!call) status = G2D_NO_MEMORY;
    else
    {
        *call = {{}, surface, crop, *rect, true};
        status = wait_image_call(call);
    }
    if (status == G2D_OK) *result = crop;
    else g2d_surface_release(crop);
    return status;
}

G2DStatus g2d_submit(const G2DCommand *commands, uint32_t count, G2DFence *const *dependencies,
                     uint32_t dependency_count, G2DFence **completion)
{
    return submit_commands(commands, count, dependencies, dependency_count, completion, false);
}

G2DStatus g2d_submit_frame(const G2DCommand *commands, uint32_t count, G2DFence *const *dependencies,
                           uint32_t dependency_count, G2DFence **completion)
{
    return submit_commands(commands, count, dependencies, dependency_count, completion, true);
}

G2DStatus g2d_submit_device_frame(const G2DCommand *commands, uint32_t count, G2DFence *const *dependencies,
                                  uint32_t dependency_count, G2DFence **completion)
{
    return submit_commands(commands, count, dependencies, dependency_count, completion, true, true);
}

G2DStatus g2d_submit_device_frame_timed(const G2DCommand *commands, uint32_t count, G2DFence *const *dependencies,
                                       uint32_t dependency_count, G2DFence **completion)
{
    return submit_commands(commands, count, dependencies, dependency_count, completion, true, true, true);
}

G2DStatus g2d_device_frame_timing(const G2DFence *fence, G2DDeviceFrameTiming *timing)
{
    if (!fence || !timing) return G2D_INVALID;
    // Acquire terminal status before reading executor-owned timestamps.
    const auto status = g2d_fence_poll(fence);
    if (status != G2D_OK) return status;
    if (!fence->timed || !fence->command_count) return G2D_UNSUPPORTED;
    const uint64_t now = g2d_platform_now();
    const auto &job = *fence;
    if (job.before_enqueue_ns > job.processing_ns || job.processing_ns > job.device_started_ns ||
        job.device_started_ns > job.fence_observed_ns || job.fence_observed_ns > job.before_publish_ns ||
        job.before_publish_ns > now)
        return G2D_UNSUPPORTED;
    *timing = {job.processing_ns - job.before_enqueue_ns, job.device_started_ns - job.processing_ns,
               job.fence_observed_ns - job.device_started_ns, job.before_publish_ns - job.fence_observed_ns,
               now - job.before_publish_ns};
    return G2D_OK;
}

G2DStatus g2d_submit_present(G2DSurface *surface, G2DFence *const *dependencies, uint32_t dependency_count,
                             G2DFence **completion)
{
    if (!completion) return G2D_INVALID;
    *completion = nullptr;
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    if (!surface || dependency_count > G2D_MAX_DEPENDENCIES || (dependency_count && !dependencies)) return G2D_INVALID;
    G2DStatus status = g2d_runtime_start();
    if (status != G2D_OK) return status;
    G2DFence *job = (G2DFence *)malloc(sizeof(G2DFence));
    if (!job) return G2D_NO_MEMORY;
    memset(job, 0, sizeof(*job));
    job->references = 1;
    job->status     = G2D_PENDING;
    job->frame = job->presentation = true;
    job->surfaces                  = (SurfaceEntry *)malloc(sizeof(SurfaceEntry));
    if (dependency_count) job->dependencies = (G2DFence **)malloc(sizeof(G2DFence *) * dependency_count);
    if (!job->surfaces || (dependency_count && !job->dependencies))
        status = G2D_NO_MEMORY;
    else
    {
        add_surface(job, surface);
        for (uint32_t i = 0; i < dependency_count && status == G2D_OK; ++i)
        {
            if (!dependencies[i])
                status = G2D_INVALID;
            else
            {
                g2d_fence_retain(dependencies[i]);
                job->dependencies[job->dependency_count++] = dependencies[i];
            }
        }
    }
    // A render callback can own the executor for its entire device round trip.
    // Bind the display generation under the FIFO lock, like a device frame.
    // Only the worker invokes the callback, after rechecking that generation.
    if (status == G2D_OK) status = publish_job(job);
    if (status != G2D_OK)
        g2d_fence_release(job);
    else
        *completion = job;
    return status;
}

void g2d_fence_retain(G2DFence *fence)
{
    if (fence) __atomic_add_fetch(&fence->references, 1U, __ATOMIC_RELAXED);
}

void g2d_fence_release(G2DFence *fence)
{
    if (fence && __atomic_sub_fetch(&fence->references, 1U, __ATOMIC_ACQ_REL) == 0)
    {
        release_job_storage(fence);
        if (fence->external_release) fence->external_release(fence->external_context);
        free(fence);
    }
}

G2DStatus g2d_fence_poll(const G2DFence *fence)
{
    return fence ? (G2DStatus)__atomic_load_n(&fence->status, __ATOMIC_ACQUIRE) : G2D_INVALID;
}

G2DStatus g2d_fence_info(const G2DFence *fence, G2DFenceInfo *info)
{
    if (!fence || !info) return G2D_INVALID;
    // Observe terminal publication before its counters. A pending snapshot may advance while being read.
    info->status             = g2d_fence_poll(fence);
    info->sequence           = fence->sequence;
    info->command_count      = fence->command_count + fence->clipped_commands;
    info->state              = __atomic_load_n(&fence->state, __ATOMIC_ACQUIRE);
    info->completed_commands = __atomic_load_n(&fence->completed_commands, __ATOMIC_ACQUIRE);
    info->cpu_commands       = __atomic_load_n(&fence->cpu_commands, __ATOMIC_RELAXED);
    info->device_commands    = __atomic_load_n(&fence->device_commands, __ATOMIC_RELAXED);
    info->device_status      = __atomic_load_n(&fence->device_status, __ATOMIC_ACQUIRE);
    info->cancel_requested   = __atomic_load_n(&fence->cancel_requested, __ATOMIC_ACQUIRE);
    return G2D_OK;
}

G2DStatus g2d_fence_cancel(G2DFence *fence)
{
    if (!fence) return G2D_INVALID;
    G2DStatus status = g2d_fence_poll(fence);
    if (status != G2D_PENDING) return status;
    if (fence->frame)
    {
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&fence->frame_gate, &expected, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return expected == 2 ? G2D_BUSY : G2D_OK;
    }
    __atomic_store_n(&fence->cancel_requested, 1U, __ATOMIC_RELEASE);
    return G2D_OK;
}

G2DStatus g2d_service_step(bool *progress)
{
    if (progress) *progress = false;
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    // An application may disappear while waiting. Accepted jobs and driver callbacks must
    // outlive that caller, so only the dedicated kernel worker can claim the executor here.
    if (!g2d_platform_is_worker()) return G2D_BUSY;
    if (!enter_executor()) return G2D_BUSY;
    reap_orphaned_resident();
    g2d_state_lock();
    G2DFence *job = queue_head;
    const uint64_t sequence  = job ? job->sequence : 0;
    const uint32_t state     = job ? job->state : 0;
    const uint32_t completed = job ? job->completed_commands : 0;
    g2d_state_unlock();
    if (job && job->external_callback)
    {
        // FIFO placement ensures the previous 2D batch has released its fence
        // and context. Driver replacement cannot enter while this gate is held.
        set_state(job, G2D_FENCE_RUNNING);
        G2DStatus status = cancelled(job) ? G2D_CANCELLED : job->external_callback(job->external_context);
        finish(job, status == G2D_PENDING ? G2D_DEVICE_LOST : status);
    }
    else if (job) service_head(job);
    // service_head may have freed job. Re-read the queue under its metadata
    // lock and compare the sequence before examining any current-head fields.
    g2d_state_lock();
    G2DFence *next = queue_head;
    if (progress && job)
        *progress =
            !next || next->sequence != sequence || next->state != state || next->completed_commands != completed;
    g2d_state_unlock();
    leave_executor();
    return job ? G2D_PENDING : G2D_OK;
}

G2DStatus g2d_service()
{
    return g2d_service_step(nullptr);
}

G2DStatus g2d_fence_wait(G2DFence *fence, uint64_t timeout_ns)
{
    if (!fence) return G2D_INVALID;
    if (!timeout_ns) return g2d_fence_poll(fence);
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    const bool wait_for_completion = fence->external_callback && !g2d_platform_is_worker();
    uint64_t started = g2d_platform_now();
    for (;;)
    {
        // Snapshot before polling so a completion racing wait registration changes the word.
        const uint32_t observed = wait_for_completion
                                      ? __atomic_load_n(&fence->completion_event, __ATOMIC_ACQUIRE)
                                      : 0;
        G2DStatus status = g2d_fence_poll(fence);
        if (status != G2D_PENDING) return status;
        g2d_service();
        status = g2d_fence_poll(fence);
        if (status != G2D_PENDING) return status;
        uint64_t elapsed = g2d_platform_now() - started;
        if (elapsed >= timeout_ns) return G2D_TIMED_OUT;
        uint64_t remaining = timeout_ns - elapsed;
        if (!wait_for_completion ||
            !g2d_platform_wait_completion(&fence->completion_event, observed, remaining))
            g2d_platform_sleep(remaining < 1000000ULL ? remaining : 1000000ULL);
    }
}

G2DStatus g2d_cpu_wait_begin(G2DSurface *surface, uint32_t access, G2DSurfaceMap *map, uint64_t timeout_ns)
{
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    uint64_t started = g2d_platform_now();
    for (;;)
    {
        G2DStatus status = g2d_cpu_begin(surface, access, map);
        if (status != G2D_BUSY || !timeout_ns) return status;
        uint64_t elapsed = g2d_platform_now() - started;
        if (elapsed >= timeout_ns) return G2D_TIMED_OUT;
        g2d_service();
        uint64_t remaining = timeout_ns - elapsed;
        g2d_platform_sleep(remaining < 1000000ULL ? remaining : 1000000ULL);
    }
}

G2DStatus g2d_queue_stats(G2DQueueStats *stats)
{
    if (!stats) return G2D_INVALID;
#define READ_STAT(member) stats->member = __atomic_load_n(&statistics.member, __ATOMIC_RELAXED)
    READ_STAT(submitted);
    READ_STAT(completed);
    READ_STAT(cancelled);
    READ_STAT(dependency_failures);
    READ_STAT(cpu_commands);
    READ_STAT(device_commands);
    READ_STAT(fallbacks);
    READ_STAT(device_faults);
    READ_STAT(device_timeouts);
    READ_STAT(quiesce_failures);
    READ_STAT(queued_batches);
#undef READ_STAT
    return G2D_OK;
}

G2DStatus g2d_check_display_ops(const G2DDisplayOps *ops)
{
    constexpr uint32_t required_size = __builtin_offsetof(G2DDisplayOps, present_damage);
    if (!ops || ops->struct_size < required_size || !ops->present) return G2D_INVALID;
    if (ops->abi_version != G2D_DISPLAY_ABI_VERSION) return G2D_UNSUPPORTED;
    return G2D_OK;
}

static void set_driver_display(const G2DDisplayOps &ops)
{
    driver.display = {ops.abi_version, ops.struct_size, ops.present, nullptr};
    if (ops.struct_size >= __builtin_offsetof(G2DDisplayOps, present_damage) + sizeof(ops.present_damage))
        driver.display.present_damage = ops.present_damage;
    if (ops.struct_size >= sizeof(G2DDisplayRegionOps))
        driver.present_regions = reinterpret_cast<const G2DDisplayRegionOps *>(&ops)->present_regions;
    if (driver.present_regions && ops.struct_size >= sizeof(G2DDisplayRegionOps2))
        driver.display_busy_preserves_scanout =
            (reinterpret_cast<const G2DDisplayRegionOps2 *>(&ops)->flags & G2D_DISPLAY_BUSY_PRESERVES_SCANOUT) != 0;
}

static void publish_driver_capabilities()
{
    const uint64_t capabilities = driver.capabilities | (driver.present_regions ? G2D_CAP_PRESENT_REGIONS : 0);
    __atomic_store_n(&published_capabilities, capabilities, __ATOMIC_RELEASE);
}

static G2DStatus install_driver(const G2DDriverDesc &desc, const G2DDriverOps &ops, void *context,
                                G2DStatus (*submit_batch)(void *, const G2DDriverOperation *, uint32_t,
                                                          G2DDriverFence),
                                decltype(G2DDriverOps3::upload_region) upload_region,
                                decltype(G2DDriverOps3::upload_regions) upload_regions,
                                const G2DDisplayOps *display = nullptr)
{
    if (!enter_executor()) return G2D_BUSY;
    G2DStatus status = G2D_OK;
    if (driver.registered)
        status = G2D_BUSY;
    else if (next_device_generation == (uint64_t)-1)
        status = G2D_DEVICE_LOST;
    else
    {
        driver            = {};
        driver.registered = driver.enabled = true;
        driver.generation                  = ++next_device_generation;
        driver.capabilities                = desc.capabilities;
        driver.ops                         = ops;
        driver.submit_batch                = submit_batch;
        driver.upload_region               = upload_region;
        driver.upload_regions              = upload_regions;
        driver.context                     = context;
        uint32_t i                         = 0;
        for (; i + 1 < sizeof(driver.name) && desc.name[i]; ++i)
            driver.name[i] = desc.name[i];
        driver.name[i] = 0;
        if (display) set_driver_display(*display);
        publish_frame_admission(submit_batch ? G2D_OK : G2D_UNSUPPORTED);
        publish_driver_capabilities();
    }
    leave_executor();
    return status;
}

G2DStatus g2d_install_driver(const G2DDriverDesc &desc, const G2DDriverOps &ops, void *context)
{
    return install_driver(desc, ops, context, nullptr, nullptr, nullptr);
}

G2DStatus g2d_install_driver3(const G2DDriverDesc &desc, const G2DDriverOps3 &ops,
                              const G2DDisplayOps *display, void *context)
{
    return install_driver(desc, ops.single, context, ops.submit_batch, ops.upload_region, ops.upload_regions, display);
}

bool g2d_surface_can_recycle(const G2DSurface *surface)
{
    if (!surface || surface->image_capture || !(surface->view.access & G2D_ACCESS_WRITE) ||
        !g2d_platform_can_run())
        return false;
    // Every device use of a writable cache entry holds a queue lease until
    // release_device_storage() drops its user, including synchronous present.
    // A CPU map or a raw Paint/compositor pin must also prevent reuse. No new
    // readers can acquire a private, retired image after the caller's check.
    g2d_state_lock();
    const bool ready = frame_admission_status == G2D_OK && surface->resident_generation == frame_admission_generation &&
                       last_presented_surface != surface &&
                       // A CPU-backed image may be evicted before submission.
                       !__atomic_load_n(&surface->cpu_valid, __ATOMIC_ACQUIRE) &&
                       !__atomic_load_n(&surface->access_state, __ATOMIC_ACQUIRE) &&
                       __atomic_load_n(&surface->references, __ATOMIC_ACQUIRE) == 2;
    g2d_state_unlock();
    return ready;
}

G2DStatus g2d_trim_device_cache()
{
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    if (!enter_executor()) return G2D_BUSY;
    G2DStatus status = driver.owner || driver.quarantined ? G2D_BUSY : G2D_OK;
    if (status == G2D_OK)
        for (ResidentSurface *entry = driver.resident; entry; entry = entry->next)
            if (resident_has_current_pixels(*entry) &&
                !__atomic_load_n(&entry->surface->cpu_valid, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&entry->surface->references, __ATOMIC_ACQUIRE) > 1)
            {
                status = G2D_BUSY;
                break;
            }
    if (status == G2D_OK) clear_resident();
    leave_executor();
    return status;
}

G2DStatus g2d_device_stats(G2DDeviceStats *stats)
{
    if (!stats) return G2D_INVALID;
#define READ_STAT(member) stats->member = __atomic_load_n(&device_statistics.member, __ATOMIC_RELAXED)
    READ_STAT(cache_hits);
    READ_STAT(cache_misses);
    READ_STAT(cache_evictions);
    READ_STAT(uploads);
    READ_STAT(upload_bytes);
    READ_STAT(downloads);
    READ_STAT(download_bytes);
    READ_STAT(native_batches);
    READ_STAT(native_commands);
    READ_STAT(resident_bytes);
    READ_STAT(resident_surfaces);
#undef READ_STAT
    return G2D_OK;
}

G2DStatus g2d_remove_driver(void *context)
{
    if (!enter_executor()) return G2D_BUSY;
    G2DStatus status = G2D_OK;
    if (!driver.registered || driver.context != context)
        status = G2D_INVALID;
    else
    {
        disable_driver();
        if (driver.owner)
            status = G2D_BUSY;
        else
        {
            status = driver.ops.quiesce(driver.context);
            if (status == G2D_OK)
            {
                clear_resident();
                driver = {};
                publish_frame_admission(G2D_UNSUPPORTED);
            }
        }
    }
    leave_executor();
    return status;
}

G2DStatus g2d_register_display(void *context, const G2DDisplayOps *ops)
{
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    const G2DStatus validated = g2d_check_display_ops(ops);
    if (validated != G2D_OK) return validated;
    if (!enter_executor()) return G2D_BUSY;
    G2DStatus status = G2D_OK;
    if (!driver.registered || driver.context != context || !driver.submit_batch)
        status = G2D_INVALID;
    else if (!driver.enabled)
        status = G2D_DEVICE_LOST;
    else if (driver.owner || driver.display.present)
        status = G2D_BUSY;
    else
    {
        set_driver_display(*ops);
        publish_frame_admission(G2D_OK);
        publish_driver_capabilities();
    }
    leave_executor();
    return status;
}

uint64_t g2d_driver_capabilities()
{
    return __atomic_load_n(&published_capabilities, __ATOMIC_ACQUIRE);
}

G2DStatus g2d_present_surface(G2DSurface *surface)
{
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    if (!surface) return G2D_INVALID;
    if (!enter_executor()) return G2D_BUSY;
    G2DStatus status = G2D_OK;
    if (!driver.enabled)
        status = driver.registered ? G2D_DEVICE_LOST : G2D_UNSUPPORTED;
    else if (!driver.display.present)
        status = G2D_UNSUPPORTED;
    else if (!surface_pixels_available(surface))
        status = G2D_DEVICE_LOST;
    else
    {
        g2d_state_lock();
        bool reserved = !queue_head && !driver.owner && g2d_surface_reserve(surface);
        g2d_state_unlock();
        if (!reserved)
            status = G2D_BUSY;
        else
        {
            // Reuse the same cache/version machinery under the executor. The temporary owner
            // cannot escape: display consumes its input synchronously into private scanout storage.
            SurfaceEntry entry{};
            entry.surface = surface;
            G2DFence owner{};
            owner.surfaces      = &entry;
            owner.surface_count = 1;
            status              = prepare_surface(&owner, surface);
            if (status == G2D_OK) status = present_device_surface(&entry, surface);
            if (status == G2D_PENDING || status == G2D_DEVICE_LOST || status == G2D_TIMED_OUT)
            {
                // Unexpected asynchronous acceptance is also a device fault. CPU storage never
                // aliases DMA, but all resident GPU objects must survive an unacknowledged reset.
                disable_driver();
                increment(&statistics.device_faults);
                if (status == G2D_TIMED_OUT) increment(&statistics.device_timeouts);
                driver.quarantined = driver.ops.quiesce(driver.context) != G2D_OK;
                if (driver.quarantined) increment(&statistics.quiesce_failures);
                if (status == G2D_PENDING) status = G2D_DEVICE_LOST;
            }
            release_device_storage(&owner);
            g2d_state_lock();
            g2d_surface_unreserve(surface);
            g2d_state_unlock();
        }
    }
    leave_executor();
    return status;
}
