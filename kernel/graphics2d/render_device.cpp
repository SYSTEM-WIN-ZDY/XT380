// SPDX-License-Identifier: Apache-2.0
// Original, render-only Linux DRM compatibility. Protocol declarations describe
// the public x86-64 syscall ABI; no Linux kernel implementation is incorporated.
#include <device.h>
#include <dlinker.h>
#include <graphics/accel2d_external.h>
#include <graphics/gpu_platform.h>
#include <graphics/render_device.h>
#include <graphics/render_file.h>
#include <graphics/render_image.h>
#include <graphics/render_capture.h>
#include <mm/page.h>
#include <mm/shared_frame.h>
#include <mm/uaccess.h>
#include <mutex.h>
#include <proto.hpp>
#include <syscall/fd_lifetime.h>
#include <task/poll.h>
#include <task/termination.h>
#include <user/permissions.h>

#include "internal.h"

extern bool no_interrupt;
int         gfx_render_publish_info(const GpuPciDevice &pci);

struct GfxCapturedImage
{
    uint32_t    references;
    uint64_t    bytes;
    G2DSurface *surface;
};

namespace {
constexpr uint64_t maximum_bo_bytes   = 64ULL * 1024 * 1024;
constexpr uint64_t maximum_file_bytes = 256ULL * 1024 * 1024;
constexpr uint32_t maximum_commands   = 16U * 1024 * 1024;
constexpr uint64_t map_slot           = 1ULL << 32;
mutex_t            registration_lock  = {SPIN_INIT, MUTEX_UNLOCKED, NULL, NULL, 0, true};
void              *backend;
GfxRenderCallback  backend_callback;
vfs_node_t         endpoint_node;
void              *endpoint_handle;
int                render_fsid;
int                prime_fsid;
int                capture_fsid;
uint32_t           active_submissions;
// Shared captures can survive both their exporting context and their FD.
// Charge the retained image rather than an FD number, including kernel users.
constexpr uint64_t maximum_capture_bytes = 256ULL * 1024 * 1024;
constexpr uint32_t maximum_capture_count = 1024;
uint64_t           capture_bytes;
uint32_t           capture_count;

// One GPU object survives independently of each context binding, exported FD
// and CPU mapping. Mappings retain frames; GEM handles and PRIME FDs retain
// this object. Only the final object reference can unref host DMA storage.
struct Resource
{
    uint32_t          references, active, resource;
    uint64_t          generation;
    GfxRenderResource desc;
    uint64_t         *pages;
    uint32_t          page_count;
};

constexpr uint32_t handle_bucket_count = 256;

struct Buffer
{
    uint32_t  handle;
    Resource *object;
    Buffer   *previous;
    Buffer   *next;
    Buffer   *lookup_next;
};

struct RenderFile
{
    mutex_t  lock;
    uint64_t generation, allocated_bytes;
    uint32_t context, next_handle, capset_mask;
    Buffer  *buffers;
    Buffer  *handle_buckets[handle_bucket_count];
    uint64_t submissions, command_bytes, transfers, resources;
    bool     reported_create_error;
    uint64_t rejected_ioctl_mask[4];
};

struct Call
{
    void             *device;
    GfxRenderCallback callback;
    GfxRenderRequest  request;
    Resource         *retire_after_detach;
    bool              retirement_quarantined;
    bool              submission_pending;
};

// Device ioctls have their own IRQ contract. This scope admits blocking work
// only for this endpoint, and preserves exactly the caller's interrupt state.
class RenderScope {
    KernelOperationScope operation;
    bool                 enabled;

  public:
    RenderScope() : enabled(are_interrupts_enabled())
    {
        if (!no_interrupt && scheduler_is_enabled()) enable_intr();
    }
    ~RenderScope()
    {
        if (enabled && !no_interrupt)
            enable_intr();
        else
            disable_intr();
    }
};

class FileLock {
    mutex_t *lock;

  public:
    explicit FileLock(mutex_t *value) : lock(value)
    {
        mutex_lock(lock);
    }
    ~FileLock()
    {
        mutex_unlock(lock);
    }
};

int failure(int code)
{
    permissions_set_file_error(code);
    return -code;
}

int unsupported_ioctl(RenderFile *file, uint32_t request)
{
    uint32_t number = request & 255;
    uint64_t bit    = 1ULL << (number % 64);
    if (!(__atomic_fetch_or(&file->rejected_ioctl_mask[number / 64], bit, __ATOMIC_RELAXED) & bit))
        write_serial_fmt("render DRM: unsupported ioctl context=%u request=%08x bytes=%u\n", file->context, request,
                         (request >> 16) & 0x3fff);
    return -ENOTTY;
}

void free_resource(Resource *object)
{
    for (uint32_t index = 0; index < object->page_count; ++index)
        if (object->pages[index]) shared_frame_release(object->pages[index]);
    free(object->pages);
    free(object);
}

bool release_detached_resource(Call *call)
{
    Resource *object = call->retire_after_detach;
    if (__atomic_sub_fetch(&object->references, 1U, __ATOMIC_ACQ_REL)) return false;
    GfxRenderRequest request{};
    request.abi_version = GFX_RENDER_ABI_VERSION;
    request.struct_size = sizeof(request);
    request.operation   = GFX_RENDER_UNREF;
    request.generation  = object->generation;
    request.resource    = object->resource;
    // The successful detach and final unref share one FIFO/executor ownership.
    // Do not recursively enqueue from this worker or free DMA backing before
    // unref acknowledges completion. Other PRIME/context references survive.
    if (call->callback(call->device, &request) != G2D_OK) return true;
    free_resource(object);
    return false;
}

void finish_submission(Call &call)
{
    if (!call.submission_pending) return;
    call.submission_pending = false;
    if (!__atomic_sub_fetch(&active_submissions, 1U, __ATOMIC_RELEASE)) poll_notify_readiness();
}

G2DStatus run_call(void *opaque)
{
    auto     *call   = static_cast<Call *>(opaque);
    G2DStatus status = call->callback(call->device, &call->request);
    if (status == G2D_OK)
    {
        if (call->retire_after_detach) call->retirement_quarantined = release_detached_resource(call);
        // The backend confirmed completion. Readiness no longer depends on
        // when the submitting task resumes to collect its executor fence.
        finish_submission(*call);
    }
    return status;
}

void release_call(void *opaque)
{
    auto *call = static_cast<Call *>(opaque);
    // Rejected, cancelled and unsuccessful submissions retain their busy
    // state until the queue or the rejected caller releases the request.
    finish_submission(*call);
    free(call);
}

int execute(GfxRenderRequest &request, Resource *retire_after_detach = NULL)
{
    if (retire_after_detach && request.operation != GFX_RENDER_DETACH) return -EINVAL;
    request.abi_version = GFX_RENDER_ABI_VERSION;
    request.struct_size = sizeof(request);
    auto *call          = static_cast<Call *>(calloc(1, sizeof(Call)));
    if (!call) return -ENOMEM;
    call->device              = backend;
    call->callback            = backend_callback;
    call->request             = request;
    call->retire_after_detach = retire_after_detach;
    if (request.operation == GFX_RENDER_SUBMIT)
    {
        // The handle list is advisory. An opaque VirGL submission can use
        // other attached resources, so readiness remains device-wide.
        call->submission_pending = true;
        __atomic_add_fetch(&active_submissions, 1U, __ATOMIC_ACQ_REL);
    }
    G2DFence *fence = NULL;
    G2DStatus status;
    do
    {
        status = g2d_submit_external(run_call, call, release_call, &fence);
        if (status == G2D_BUSY) scheduler_sleep_ns(1000000);
    } while (status == G2D_BUSY);
    if (status != G2D_OK)
    {
        release_call(call);
        return status == G2D_NO_MEMORY ? -ENOMEM : -ENODEV;
    }
    // KernelOperationScope keeps the producer schedulable until its copied
    // request and pinned file unwind, including process termination. Hardware
    // callbacks have bounded waits and quiesce before retiring backing memory.
    // TIMED_OUT can also be the completed device result, not only an expired
    // observer wait. Poll completion separately so a timed-out GPU job unwinds.
    while ((status = g2d_fence_poll(fence)) == G2D_PENDING)
        g2d_fence_wait(fence, 1000000000ULL);
    request = call->request;
    // Preserve the previous quarantine behavior, but leave potentially blocking
    // serial output on the producer after the worker has published completion.
    if (call->retirement_quarantined)
        write_serial_fmt("render PRIME: quarantined resource=%u generation=%llu\n", request.resource,
                         request.generation);
    g2d_fence_release(fence);
    if (status == G2D_OK) return 0;
    if (status == G2D_NO_MEMORY) return -ENOMEM;
    if (status == G2D_INVALID || status == G2D_UNSUPPORTED) return -EINVAL;
    return -EIO;
}

GfxRenderRequest operation(RenderFile *file, uint32_t kind)
{
    GfxRenderRequest request{};
    request.operation  = kind;
    request.context    = file->context;
    request.generation = file->generation;
    return request;
}

Buffer *find_buffer(RenderFile *file, uint32_t handle)
{
    for (Buffer *buffer = file->handle_buckets[handle & (handle_bucket_count - 1)]; buffer;
         buffer = buffer->lookup_next)
        if (buffer->handle == handle) return buffer;
    return NULL;
}

void link_buffer(RenderFile *file, Buffer *buffer)
{
    Buffer *&bucket     = file->handle_buckets[buffer->handle & (handle_bucket_count - 1)];
    buffer->lookup_next = bucket;
    bucket              = buffer;

    // Keep insertion order for PRIME deduplication and context close.
    buffer->previous = NULL;
    buffer->next     = file->buffers;
    if (buffer->next) buffer->next->previous = buffer;
    file->buffers = buffer;
}

void unlink_buffer(RenderFile *file, Buffer *buffer)
{
    Buffer **link = &file->handle_buckets[buffer->handle & (handle_bucket_count - 1)];
    while (*link && *link != buffer)
        link = &(*link)->lookup_next;
    if (*link) *link = buffer->lookup_next;

    if (buffer->previous)
        buffer->previous->next = buffer->next;
    else
        file->buffers = buffer->next;
    if (buffer->next) buffer->next->previous = buffer->previous;
}

void retain_resource(Resource *object)
{
    __atomic_add_fetch(&object->references, 1U, __ATOMIC_RELAXED);
}

void release_resource(Resource *object)
{
    if (__atomic_sub_fetch(&object->references, 1U, __ATOMIC_ACQ_REL)) return;
    GfxRenderRequest request{};
    request.operation  = GFX_RENDER_UNREF;
    request.generation = object->generation;
    request.resource   = object->resource;
    if (execute(request))
    {
        // No context/FD owns this object now. Retain the DMA backing on an
        // ambiguous reset, just as a failed per-file retirement did before.
        write_serial_fmt("render PRIME: quarantined resource=%u generation=%llu\n", object->resource,
                         object->generation);
        return;
    }
    free_resource(object);
}

int destroy_buffer(RenderFile *file, Buffer *buffer)
{
    auto request     = operation(file, GFX_RENDER_DETACH);
    request.resource = buffer->object->resource;
    // The worker may retire the last object reference before this wait returns.
    // Capture accounting first; never dereference buffer->object afterward.
    uint64_t bytes = uint64_t(buffer->object->page_count) * PAGE_SIZE;
    int      result = execute(request, buffer->object);
    if (result) return result; // Keep every frame pinned on ambiguous completion.
    unlink_buffer(file, buffer);
    file->allocated_bytes -= bytes;
    free(buffer);
    return 0;
}

void close_file(void *opaque)
{
    if (opaque == endpoint_handle) return; // The registered name has boot lifetime.
    RenderScope scope;
    auto       *file = static_cast<RenderFile *>(opaque);
    while (file->buffers)
        if (destroy_buffer(file, file->buffers))
        {
            // A failed device reset must never recycle pages still accessible
            // to DMA. Quarantine this backing until reboot, outside the VFS.
            write_serial_fmt("render DRM: retaining context=%u after failed quiesce\n", file->context);
            return;
        }
    auto request = operation(file, GFX_RENDER_CLOSE);
    execute(request);
    write_serial_fmt("render DRM: context=%u submissions=%llu command_bytes=%llu resources=%llu transfers=%llu\n",
                     file->context, file->submissions, file->command_bytes, file->resources, file->transfers);
    mutex_destroy(&file->lock);
    free(file);
}

void *map_file(void *opaque, void *address, size_t offset, size_t bytes, size_t prot, size_t flags)
{
    RenderScope scope;
    auto       *file = static_cast<RenderFile *>(opaque);
    FileLock    lock(&file->lock);
    auto        error = [](int code) -> void        *{ return reinterpret_cast<void *>(int64_t(failure(code))); };
    if ((flags & 3) != 1 || !bytes || (offset & (PAGE_SIZE - 1)) || !prot || (prot & ~(PROT_READ | PROT_WRITE)))
        return error(EINVAL);
    uint64_t handle = offset / map_slot;
    if (!handle || handle > uint32_t(-1)) return error(EINVAL);
    Buffer   *buffer   = find_buffer(file, uint32_t(handle));
    Resource *object   = buffer ? buffer->object : NULL;
    uint64_t  relative = offset % map_slot;
    if (!object || relative >= uint64_t(object->page_count) * PAGE_SIZE ||
        bytes > uint64_t(object->page_count) * PAGE_SIZE - relative)
        return error(EINVAL);
    auto    *directory   = get_current_task()->parent_group->pagedir;
    uint64_t permissions = PTE_PRESENT | PTE_USER | PTE_NO_EXECUTE | PTE_SHARED_FRAME;
    if (prot & PROT_WRITE) permissions |= PTE_WRITEABLE;
    size_t done = 0;
    for (; done < bytes; done += PAGE_SIZE)
    {
        uint64_t physical = object->pages[(relative + done) / PAGE_SIZE];
        if (!shared_frame_retain(physical)) break;
        if (!page_map_new_user_page(directory, uint64_t(address) + done, physical, permissions))
        {
            shared_frame_release(physical);
            break;
        }
    }
    if (done != bytes)
    {
        unmap_page_range(directory, uint64_t(address), done);
        return error(ENOMEM);
    }
    return address;
}

errno_t invalid_mount(const char *, vfs_node_t)
{
    return -ENODEV;
}
void   ignored(void *) {}
void   ignored_open(void *, const char *, vfs_node_t) {}
size_t invalid_io(void *, void *, size_t, size_t)
{
    failure(EINVAL);
    return size_t(-1);
}
size_t invalid_write(void *, const void *, size_t, size_t)
{
    failure(EINVAL);
    return size_t(-1);
}
size_t invalid_link(vfs_node_t, void *, size_t, size_t)
{
    failure(EINVAL);
    return size_t(-1);
}
errno_t invalid_mk(void *, const char *, vfs_node_t)
{
    return -EOPNOTSUPP;
}
errno_t stat_file(void *, vfs_node_t node)
{
    node->rdev = (226U << 8) | 128U;
    return 0;
}
errno_t invalid_ioctl(void *, size_t, void *)
{
    return -ENOTTY;
}
vfs_node_t invalid_dup(vfs_node_t)
{
    return NULL;
}
errno_t poll_file(void *, size_t events)
{
    return events & 5;
}
void invalid_resize(void *, uint64_t)
{
    failure(EINVAL);
}
errno_t delete_file(void *, vfs_node_t)
{
    return 0;
}
errno_t invalid_rename(void *, const char *)
{
    return -EINVAL;
}

vfs_callback callbacks = {.mount    = invalid_mount,
                          .unmount  = ignored,
                          .open     = ignored_open,
                          .close    = close_file,
                          .read     = invalid_io,
                          .write    = invalid_write,
                          .readlink = invalid_link,
                          .mkdir    = invalid_mk,
                          .mkfile   = invalid_mk,
                          .link     = invalid_mk,
                          .symlink  = invalid_mk,
                          .stat     = stat_file,
                          .ioctl    = invalid_ioctl,
                          .dup      = invalid_dup,
                          .poll     = poll_file,
                          .map      = map_file,
                          .resize   = invalid_resize,
                          .del      = delete_file,
                          .rename   = invalid_rename};

void close_prime(void *opaque)
{
    RenderScope scope;
    release_resource(static_cast<Resource *>(opaque));
}

void *map_prime(void *, void *, size_t, size_t, size_t, size_t)
{
    // Legacy VirGL backing is a transfer staging area, not coherent image
    // storage. A dma-buf CPU map would require format-aware begin/end access.
    // Mesa imports the FD into a DRM handle and uses its existing transfer ABI.
    return reinterpret_cast<void *>(int64_t(failure(EOPNOTSUPP)));
}

errno_t poll_prime(void *opaque, size_t events)
{
    auto *object = static_cast<Resource *>(opaque);
    return (__atomic_load_n(&object->active, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&active_submissions, __ATOMIC_ACQUIRE))
               ? 0
               : events & 5;
}

errno_t stat_prime(void *, vfs_node_t)
{
    return 0;
}

vfs_callback prime_callbacks;

void close_captured_image(void *opaque)
{
    RenderScope scope;
    gfx_captured_image_release(static_cast<GfxCapturedImage *>(opaque));
}

vfs_callback capture_callbacks;

bool reserve_captured_image(GfxCapturedImage *image, uint64_t bytes)
{
    uint32_t count = __atomic_load_n(&capture_count, __ATOMIC_RELAXED);
    do
    {
        if (count >= maximum_capture_count) return false;
    } while (!__atomic_compare_exchange_n(&capture_count, &count, count + 1, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_RELAXED));
    uint64_t used = __atomic_load_n(&capture_bytes, __ATOMIC_RELAXED);
    do
    {
        if (!bytes || bytes > maximum_capture_bytes || used > maximum_capture_bytes - bytes)
        {
            __atomic_sub_fetch(&capture_count, 1U, __ATOMIC_RELEASE);
            return false;
        }
    } while (!__atomic_compare_exchange_n(&capture_bytes, &used, used + bytes, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_RELAXED));
    image->bytes = bytes;
    return true;
}

bool copy_in(void *output, uint64_t pointer, size_t bytes)
{
    mm_op_lock_acquire();
    bool result = !bytes || copy_from_user_pagedir(get_current_task()->parent_group->pagedir, output,
                                                   reinterpret_cast<void *>(pointer), bytes);
    mm_op_lock_release();
    return result;
}

bool copy_out(uint64_t pointer, const void *input, size_t bytes)
{
    mm_op_lock_acquire();
    bool result = !bytes || copy_to_user_pagedir(get_current_task()->parent_group->pagedir,
                                                 reinterpret_cast<void *>(pointer), input, bytes);
    mm_op_lock_release();
    return result;
}

#include "render_sync_file.h"

struct Version
{
    int32_t  major, minor, patch, padding;
    uint64_t name_bytes, name, date_bytes, date, description_bytes, description;
};
struct GemClose
{
    uint32_t handle, padding;
};
struct Pair
{
    uint64_t first, second;
};
struct Prime
{
    uint32_t handle, flags;
    int32_t  fd;
};
struct Map
{
    uint64_t offset;
    uint32_t handle, padding;
};
struct Create
{
    uint32_t target, format, bind, width, height, depth, array_size, last_level, samples, flags;
    uint32_t handle, resource, bytes, stride;
};
struct Info
{
    uint32_t handle, resource, bytes, blob_mem;
};
struct Transfer
{
    uint32_t     handle;
    GfxRenderBox box;
    uint32_t     level, offset, stride, layer_stride;
};
struct Wait
{
    uint32_t handle, flags;
};
struct Caps
{
    uint32_t id, version;
    uint64_t address;
    uint32_t bytes, padding;
};
struct Submit
{
    uint32_t flags, bytes;
    uint64_t commands, handles;
    uint32_t handle_count;
    int32_t  fence_fd;
    uint32_t ring, sync_stride, in_count, out_count;
    uint64_t in_sync, out_sync;
};
static_assert(sizeof(Version) == 64 && sizeof(Create) == 56 && sizeof(Transfer) == 44 && sizeof(Submit) == 64 &&
                  sizeof(Caps) == 24 && sizeof(Prime) == 12,
              "x86-64 DRM syscall layouts");

int export_prime(RenderFile *file, Prime &args, FdOperation &publisher)
{
    if (args.flags & ~(uint32_t(O_CLOEXEC) | 2U)) return -EINVAL;
    Buffer *buffer = find_buffer(file, args.handle);
    if (!buffer) return -ENOENT;
    vfs_node_t node       = vfs_node_alloc(NULL, "dmabuf:virgl");
    auto      *descriptor = static_cast<fd_file_handle *>(calloc(1, sizeof(fd_file_handle)));
    if (!node || !descriptor)
    {
        if (node)
        {
            free(node->name);
            free(node);
        }
        free(descriptor);
        return -ENOMEM;
    }
    retain_resource(buffer->object);
    node->type   = file_stream | file_delete;
    node->mode   = 0600;
    node->owner  = user_uid(task_effective_user());
    node->group  = user_gid(task_effective_user());
    node->fsid   = prime_fsid;
    node->handle = buffer->object;
    node->size   = uint64_t(buffer->object->page_count) * PAGE_SIZE;
    node->flags = descriptor->flags = (args.flags & 2 ? O_RDWR : O_RDONLY) | (args.flags & O_CLOEXEC);
    descriptor->node                = node;
    int result                      = publisher.install(get_current_task()->parent_group, descriptor, 0, false);
    if (result < 0)
        fd_retire_handle(descriptor);
    else
        args.fd = result;
    return result < 0 ? result : 0;
}

int import_prime(RenderFile *file, Prime &args, Resource *object, bool &created)
{
    if (args.flags) return -EINVAL;
    if (object->generation != file->generation) return -EIO;
    for (Buffer *buffer = file->buffers; buffer; buffer = buffer->next)
        if (buffer->object == object)
        {
            args.handle = buffer->handle;
            return 0; // Repeated imports are the same GEM handle, not an extra handle reference.
        }
    if (file->next_handle == uint32_t(-1)) return -ENOSPC;
    uint64_t bytes = uint64_t(object->page_count) * PAGE_SIZE;
    if (bytes > maximum_file_bytes - file->allocated_bytes) return -ENOMEM;
    auto *buffer = static_cast<Buffer *>(calloc(1, sizeof(Buffer)));
    if (!buffer) return -ENOMEM;
    retain_resource(object);
    buffer->handle         = ++file->next_handle;
    buffer->object         = object;
    link_buffer(file, buffer);
    file->allocated_bytes += bytes;
    auto request           = operation(file, GFX_RENDER_ATTACH);
    request.resource       = object->resource;
    int result             = execute(request);
    if (result)
    {
        // Partial attachment has the same retirement/quarantine rules as a
        // failed create. Do not publish a handle whose import did not finish.
        destroy_buffer(file, buffer);
        return result;
    }
    args.handle = buffer->handle;
    created     = true;
    return 0;
}

void resource_busy(Resource *object)
{
    __atomic_add_fetch(&object->active, 1U, __ATOMIC_ACQ_REL);
}

void resource_idle(Resource *object)
{
    __atomic_sub_fetch(&object->active, 1U, __ATOMIC_RELEASE);
    poll_notify_readiness();
}

int create_buffer(RenderFile *file, Create &args)
{
    if (args.handle || args.resource || !args.bytes || args.bytes > maximum_bo_bytes || args.target > 8 ||
        !args.width || !args.height || !args.depth || args.last_level > 15 || args.samples > 16 || (args.flags & ~1U) ||
        file->next_handle == uint32_t(-1))
        return -EINVAL;
    if (args.target == 0)
    {
        if (args.width > maximum_bo_bytes || args.height != 1 || args.depth != 1 || args.last_level) return -EINVAL;
    }
    else if (args.width > 16384 || args.height > 16384 || args.depth > 2048 || args.array_size > 2048)
        return -EINVAL;
    uint64_t bytes = (uint64_t(args.bytes) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (bytes > maximum_file_bytes - file->allocated_bytes) return -ENOMEM;
    auto *buffer = static_cast<Buffer *>(calloc(1, sizeof(Buffer)));
    auto *object = static_cast<Resource *>(calloc(1, sizeof(Resource)));
    if (!buffer || !object)
    {
        free(buffer);
        free(object);
        return -ENOMEM;
    }
    buffer->object     = object;
    object->references = 1;
    object->generation = file->generation;
    object->page_count = bytes / PAGE_SIZE;
    object->pages      = static_cast<uint64_t *>(calloc(object->page_count, sizeof(uint64_t)));
    if (!object->pages)
    {
        free(object);
        free(buffer);
        return -ENOMEM;
    }
    for (uint32_t index = 0; index < object->page_count; ++index)
        if (!(object->pages[index] = shared_frame_allocate()))
        {
            free_resource(object);
            free(buffer);
            return -ENOMEM;
        }
    object->desc           = {args.target,     args.format,     args.bind,    args.width, args.height, args.depth,
                              args.array_size, args.last_level, args.samples, args.flags, args.bytes,  args.stride};
    auto request           = operation(file, GFX_RENDER_CREATE);
    request.desc           = object->desc;
    request.pages          = object->pages;
    request.page_count     = object->page_count;
    int result             = execute(request);
    object->resource       = request.resource;
    buffer->handle         = ++file->next_handle;
    link_buffer(file, buffer);
    file->allocated_bytes += bytes;
    if (result)
    {
        // A partial attach may still own frames. Destruction either proves
        // retirement or retains this unpublished buffer for close/quarantine.
        destroy_buffer(file, buffer);
        return result;
    }
    args.handle   = buffer->handle;
    args.resource = object->resource;
    ++file->resources;
    return 0;
}

bool valid_submit(const Submit &args)
{
    return !(args.flags & ~3U) && !args.ring && !args.sync_stride && !args.in_count && !args.out_count && !args.in_sync &&
           !args.out_sync && args.bytes && !(args.bytes & 3) && args.bytes <= maximum_commands &&
           args.handle_count <= 16384;
}

int submit(RenderFile *file, const Submit &args, void *commands, const uint32_t *handles)
{
    for (uint32_t index = 0; index < args.handle_count; ++index)
        if (!find_buffer(file, handles[index])) return -ENOENT;

    auto request  = operation(file, GFX_RENDER_SUBMIT);
    request.data  = commands;
    request.bytes = args.bytes;
    int result    = execute(request);
    if (!result)
    {
        ++file->submissions;
        file->command_bytes += args.bytes;
    }
    return result;
}
} // namespace

G2DStatus gfx_render_register(void *device, GfxRenderCallback callback, const GpuPciDevice *pci, uint32_t abi_version,
                              uint32_t request_size)
{
    if (abi_version != GFX_RENDER_ABI_VERSION || request_size != sizeof(GfxRenderRequest)) return G2D_UNSUPPORTED;
    if (!device || !callback || !pci) return G2D_INVALID;
    RenderScope scope;
    FileLock    lock(&registration_lock);
    if (backend) return backend == device && backend_callback == callback ? G2D_OK : G2D_BUSY;
    if (gfx_render_publish_info(*pci)) return G2D_DEVICE_LOST;
    if (register_sync_files()) return G2D_NO_MEMORY;
    if (!prime_fsid)
    {
        prime_callbacks       = callbacks;
        prime_callbacks.close = close_prime;
        prime_callbacks.map   = map_prime;
        prime_callbacks.poll  = poll_prime;
        prime_callbacks.stat  = stat_prime;
        int id                = 0;
        if (vfs_regist_checked("prime", &prime_callbacks, -1, 0x01021994, &id)) return G2D_NO_MEMORY;
        __atomic_store_n(&prime_fsid, id, __ATOMIC_RELEASE);
    }
    if (!capture_fsid)
    {
        capture_callbacks       = callbacks;
        capture_callbacks.close = close_captured_image;
        capture_callbacks.map   = map_prime;
        capture_callbacks.stat  = stat_prime;
        int id                  = 0;
        if (vfs_regist_checked("gpu-image", &capture_callbacks, -1, 0x01021994, &id)) return G2D_NO_MEMORY;
        __atomic_store_n(&capture_fsid, id, __ATOMIC_RELEASE);
    }
    int id = 0;
    if (vfs_regist_checked("render", &callbacks, -1, 0x01021994, &id)) return G2D_NO_MEMORY;
    vfs_node_t directory = vfs_open("/dev/dri");
    if (directory)
        vfs_close(directory);
    else if (vfs_mkdir("/dev/dri"))
        return G2D_NO_MEMORY;
    device_t registration{};
    registration.flag = 1;
    registration.type = DEVICE_STREAM;
    strcpy(registration.drive_name, "renderD128");
    if (regist_device("dri", registration) < 0) return G2D_NO_MEMORY;
    auto *node = vfs_open("/dev/dri/renderD128");
    if (!node) return G2D_DEVICE_LOST;
    node->mode       = 0666;
    endpoint_handle  = node->handle;
    node->fsid       = id;
    node->type       = file_stream;
    node->rdev       = (226U << 8) | 128U;
    render_fsid      = id;
    backend          = device;
    backend_callback = callback;
    __atomic_store_n(&endpoint_node, node, __ATOMIC_RELEASE);
    write_serial_fmt("render DRM: /dev/dri/renderD128 registered (virtio-gpu, render only)\n");
    return G2D_OK;
}

bool gfx_render_is_endpoint(vfs_node_t node)
{
    return node && node == __atomic_load_n(&endpoint_node, __ATOMIC_ACQUIRE);
}

bool gfx_render_is_file(vfs_node_t node)
{
    // Sync files share the checked user-copy ioctl route. Their mmap callback
    // rejects mapping; no common syscall or VFS ABI change is required.
    return (render_fsid && node && node->fsid == render_fsid) || is_sync_file(node);
}

bool gfx_prime_is_file(vfs_node_t node)
{
    int id = __atomic_load_n(&prime_fsid, __ATOMIC_ACQUIRE);
    return id && node && node->fsid == id;
}

int64_t gfx_prime_seek(vfs_node_t node, int64_t offset, size_t whence)
{
    if (!gfx_prime_is_file(node)) return -ESPIPE;
    if (offset || (whence != 0 && whence != 2)) return -EINVAL;
    return whence == 2 ? int64_t(node->size) : 0;
}

int gfx_render_open_file(vfs_node_t endpoint, uint64_t flags, vfs_node_t *result)
{
    if (!result || !gfx_render_is_endpoint(endpoint)) return -ENODEV;
    *result = NULL;
    if ((flags & O_ACCMODE) != O_RDWR || (flags & (O_PATH | O_TRUNC))) return -EACCES;
    RenderScope scope;
    auto       *file = static_cast<RenderFile *>(calloc(1, sizeof(RenderFile)));
    vfs_node_t  node = vfs_node_alloc(NULL, "renderD128");
    if (!file || !node)
    {
        free(file);
        if (node)
        {
            free(node->name);
            free(node);
        }
        return -ENOMEM;
    }
    mutex_create(&file->lock, false);
    GfxRenderRequest request{};
    request.operation = GFX_RENDER_OPEN;
    int error         = execute(request);
    if (error)
    {
        mutex_destroy(&file->lock);
        free(file);
        free(node->name);
        free(node);
        return error;
    }
    file->context     = request.context;
    file->generation  = request.generation;
    file->capset_mask = request.capset_mask;
    node->type        = file_stream | file_delete;
    node->fsid        = render_fsid;
    node->mode        = endpoint->mode;
    node->owner       = endpoint->owner;
    node->group       = endpoint->group;
    node->rdev        = (226U << 8) | 128U;
    node->handle      = file;
    *result           = node;
    return 0;
}

// Metadata comes from the retained GPU resource, never from a Wayland client.
static int describe_image(Resource *object, GfxRenderImage &image)
{
    if (image.version != GFX_RENDER_IMAGE_VERSION) return -EINVAL;
    const auto &d = object->desc;
    if (d.target != 2 || d.depth != 1 || d.array_size != 1 || d.last_level || d.samples > 1 ||
        d.flags || !d.width || !d.height || d.width > 8192 || d.height > 8192 ||
        (d.format != 1 && d.format != 2 && d.format != 67 && d.format != 134) ||
        uint64_t(d.width) * 4 * d.height > maximum_bo_bytes ||
        (d.stride && d.stride != d.width * 4))
    {
        write_serial_fmt("render image: unsupported target=%u format=%u dimensions=%ux%ux%u array=%u "
                         "level=%u samples=%u flags=%x bytes=%u stride=%u\n", d.target, d.format,
                         d.width, d.height, d.depth, d.array_size, d.last_level, d.samples, d.flags, d.bytes, d.stride);
        return -EOPNOTSUPP;
    }
    // Preserve the resource's real alpha semantics. Xwayland's depth-24
    // buffers are XRGB/XBGR; their unused byte must never become transparency.
    uint32_t format = d.format == 1 ? GFX_RENDER_IMAGE_ARGB8888 :
                      d.format == 2 ? GFX_RENDER_IMAGE_XRGB8888 :
                      d.format == 67 ? GFX_RENDER_IMAGE_ABGR8888 : GFX_RENDER_IMAGE_XBGR8888;
    image = {GFX_RENDER_IMAGE_VERSION, image.handle, d.width, d.height, d.width * 4, format,
             d.bytes, uint64_t(d.width) * 4 * d.height > d.bytes ? GFX_RENDER_IMAGE_STAGING : 0U,
             GFX_RENDER_IMAGE_IMPLICIT};
    return 0;
}

static int query_image(RenderFile *file, GfxRenderImage &image)
{
    if (image.version != GFX_RENDER_IMAGE_VERSION) return -EINVAL;
    Buffer *buffer = find_buffer(file, image.handle);
    return buffer ? describe_image(buffer->object, image) : -ENOENT;
}

// Both ioctls use metadata from the same pinned, immutable resource.
static int describe_prime_image(RenderFile *file, int fd, FdOperation &pin, GfxRenderImage &image)
{
    int result = pin.acquire(fd);
    if (result) return result;
    auto *source = pin.get();
    if (!source || !gfx_prime_is_file(source->node) || !source->node->handle) return -EINVAL;
    auto *object = static_cast<Resource *>(source->node->handle);
    if (object->generation != file->generation) return -EIO;
    return describe_image(object, image);
}

static int query_prime_image(RenderFile *file, GfxRenderPrimeImage &args)
{
    if (args.reserved || args.image.handle || args.image.version != GFX_RENDER_IMAGE_VERSION) return -EINVAL;
    FdOperation pin;
    return describe_prime_image(file, args.prime_fd, pin, args.image);
}

static uint32_t capture_format(uint32_t format, uint32_t flags)
{
    if (!(flags & GFX_RENDER_CAPTURE_FORCE_OPAQUE)) return format;
    if (format == GFX_RENDER_IMAGE_ARGB8888) return GFX_RENDER_IMAGE_XRGB8888;
    if (format == GFX_RENDER_IMAGE_ABGR8888) return GFX_RENDER_IMAGE_XBGR8888;
    return format;
}

static int capture_image_file(RenderFile *file, GfxRenderCapture &args, uint64_t user)
{
    constexpr uint32_t supported = GFX_RENDER_CAPTURE_Y_INVERTED | GFX_RENDER_CAPTURE_FORCE_OPAQUE;
    if (args.version != GFX_RENDER_CAPTURE_VERSION || (args.flags & ~supported))
        return -EINVAL;
    FdOperation source_pin, publisher;
    GfxRenderImage description{};
    description.version = GFX_RENDER_IMAGE_VERSION;
    int result = describe_prime_image(file, args.prime_fd, source_pin, description);
    if (result) return result;

    auto *image = static_cast<GfxCapturedImage *>(calloc(1, sizeof(GfxCapturedImage)));
    if (!image) return -ENOMEM;
    image->references = 1;
    if (!reserve_captured_image(image, uint64_t(description.stride) * description.height))
    {
        gfx_captured_image_release(image);
        return -ENOMEM;
    }
    vfs_node_t node = vfs_node_alloc(NULL, "gpu-image");
    auto *descriptor = static_cast<fd_file_handle *>(calloc(1, sizeof(fd_file_handle)));
    if (!node || !descriptor)
    {
        if (node)
        {
            free(node->name);
            free(node);
        }
        free(descriptor);
        gfx_captured_image_release(image);
        return -ENOMEM;
    }
    node->type   = file_stream | file_delete;
    node->mode   = 0400;
    node->owner  = user_uid(task_effective_user());
    node->group  = user_gid(task_effective_user());
    node->fsid   = __atomic_load_n(&capture_fsid, __ATOMIC_ACQUIRE);
    node->handle = image;
    node->size   = image->bytes;
    node->flags = descriptor->flags = O_RDONLY | O_CLOEXEC;
    descriptor->node = node;

    // No file/window/VM mutex spans capture. The source FD operation pins its
    // resource while the existing permanent FIFO worker completes the copy.
    // User submissions preceding this call have synchronous completion; callers
    // must not overwrite the source until the ioctl returns, as with commit.
    G2DStatus status = gfx_prime_capture(source_pin.get()->node, args.flags, &image->surface);
    if (status != G2D_OK)
    {
        fd_retire_handle(descriptor);
        return status == G2D_NO_MEMORY ? -ENOMEM
               : status == G2D_UNSUPPORTED ? -EOPNOTSUPP
               : status == G2D_BUSY ? -EBUSY
               : status == G2D_TIMED_OUT ? -ETIMEDOUT
                                        : -EIO;
    }
    result = publisher.install(get_current_task()->parent_group, descriptor, 0, false);
    if (result < 0)
    {
        fd_retire_handle(descriptor);
        return result;
    }
    args.image_fd = result;
    args.width    = description.width;
    args.height   = description.height;
    args.stride   = description.stride;
    args.format   = capture_format(description.format, args.flags);
    if (!copy_out(user, &args, sizeof(args)))
    {
        // A competing close/dup2 may already have replaced this FD number.
        // Detach only our exact published description; publisher pins cleanup.
        auto *removed = fd_detach_descriptor_if(get_current_task()->parent_group, result, publisher.get());
        if (removed) fd_retire_handle(removed);
        return -EFAULT;
    }
    return 0;
}

G2DStatus gfx_captured_image_from_surface(G2DSurface *surface, GfxCapturedImage **image)
{
    if (!image) return G2D_INVALID;
    *image = nullptr;
    G2DSurfaceDesc desc{};
    if (g2d_surface_describe(surface, &desc) != G2D_OK) return G2D_INVALID;
    auto *value = static_cast<GfxCapturedImage *>(calloc(1, sizeof(GfxCapturedImage)));
    if (!value) return G2D_NO_MEMORY;
    value->references = 1;
    if (!reserve_captured_image(value, desc.stride_bytes * desc.height))
    {
        gfx_captured_image_release(value);
        return G2D_NO_MEMORY;
    }
    g2d_surface_retain(surface);
    value->surface = surface;
    *image = value;
    return G2D_OK;
}

int gfx_captured_image_acquire(vfs_node_t node, GfxCapturedImage **image)
{
    if (!image) return -EINVAL;
    *image = nullptr;
    int id = __atomic_load_n(&capture_fsid, __ATOMIC_ACQUIRE);
    if (!id || !node || node->fsid != id || !node->handle) return -EINVAL;
    auto *value = static_cast<GfxCapturedImage *>(node->handle);
    gfx_captured_image_retain(value);
    *image = value;
    return 0;
}

void gfx_captured_image_retain(GfxCapturedImage *image)
{
    if (image) __atomic_add_fetch(&image->references, 1U, __ATOMIC_RELAXED);
}

int gfx_captured_image_acquire_fd(int fd, GfxCapturedImage **image)
{
    if (!image) return -EINVAL;
    *image = nullptr;
    FdOperation pin;
    int result = pin.acquire(fd);
    if (result) return result;
    auto *file = pin.get();
    return file ? gfx_captured_image_acquire(file->node, image) : -EBADF;
}

void gfx_captured_image_release(GfxCapturedImage *image)
{
    if (!image || __atomic_sub_fetch(&image->references, 1U, __ATOMIC_ACQ_REL)) return;
    g2d_surface_release(image->surface);
    if (image->bytes)
    {
        __atomic_sub_fetch(&capture_bytes, image->bytes, __ATOMIC_RELEASE);
        __atomic_sub_fetch(&capture_count, 1U, __ATOMIC_RELEASE);
    }
    free(image);
}

G2DSurface *gfx_captured_image_surface(const GfxCapturedImage *image)
{
    return image ? image->surface : nullptr;
}

bool gfx_captured_image_can_recycle(const GfxCapturedImage *image)
{
    return image && __atomic_load_n(&image->references, __ATOMIC_ACQUIRE) == 1 &&
           g2d_surface_can_recycle(image->surface);
}

G2DStatus gfx_prime_capture(vfs_node_t node, uint32_t flags, G2DSurface **surface)
{
    if (!surface) return G2D_INVALID;
    *surface = nullptr;
    constexpr uint32_t supported = GFX_RENDER_CAPTURE_Y_INVERTED | GFX_RENDER_CAPTURE_FORCE_OPAQUE;
    if (!gfx_prime_is_file(node) || (flags & ~supported)) return G2D_INVALID;
    RenderScope scope;
    auto *object = static_cast<Resource *>(node->handle);
    GfxRenderImage image{};
    image.version = GFX_RENDER_IMAGE_VERSION;
    if (describe_image(object, image)) return G2D_UNSUPPORTED;
    const uint32_t format = capture_format(image.format, flags);
    const uint32_t orientation = flags & GFX_RENDER_CAPTURE_Y_INVERTED ? G2D_IMAGE_Y_INVERTED : 0U;
    // The pinned vnode keeps this resource alive while the FIFO completes its
    // private copy. No resource reference is released on the GPU worker.
    G2DImageSource source{G2D_IMAGE_ABI_VERSION, sizeof(G2DImageSource), backend,
        object->generation, object->resource, orientation,
        {image.width, image.height, image.stride,
         format == GFX_RENDER_IMAGE_ARGB8888 || format == GFX_RENDER_IMAGE_XRGB8888 ?
             G2D_BGRA8888 : G2D_RGBA8888,
         format == GFX_RENDER_IMAGE_XRGB8888 || format == GFX_RENDER_IMAGE_XBGR8888 ?
             G2D_ALPHA_OPAQUE : G2D_ALPHA_STRAIGHT}};
    return g2d_capture_image(&source, surface);
}

int gfx_render_ioctl(vfs_node_t node, uint32_t request, void *user_argument)
{
    if (!gfx_render_is_file(node)) return -ENOTTY;
    RenderScope scope;
    if (is_sync_file(node)) return sync_file_ioctl(node, request, uint64_t(user_argument));
    auto       *file      = static_cast<RenderFile *>(node->handle);
    if (request == GFX_RENDER_PRIME_IMAGE_QUERY)
    {
        GfxRenderPrimeImage args{};
        uint64_t user = uint64_t(user_argument);
        if (!copy_in(&args, user, sizeof(args))) return -EFAULT;
        int result = query_prime_image(file, args);
        if (result) return result;
        return copy_out(user, &args, sizeof(args)) ? 0 : -EFAULT;
    }
    if (request == GFX_RENDER_IMAGE_CAPTURE)
    {
        GfxRenderCapture args{};
        if (!copy_in(&args, uint64_t(user_argument), sizeof(args))) return -EFAULT;
        return capture_image_file(file, args, uint64_t(user_argument));
    }
    uint32_t    bytes     = (request >> 16) & 0x3fff;
    uint32_t    number    = request & 255;
    uint32_t    direction = number == 9 ? 1U : 3U;
    if (((request >> 8) & 255) != 'd' || (request >> 30) != direction || !bytes || bytes > 64)
        return unsupported_ioctl(file, request);
    union Arguments
    {
        Version  version;
        GemClose close;
        Pair     pair;
        Map      map;
        Create   create;
        Info     info;
        Transfer transfer;
        Wait     wait;
        Caps     caps;
        Submit   submit;
        Prime    prime;
        GfxRenderImage image;
    } args{};
    uint32_t expected = number == 0                        ? sizeof(Version)
                        : number == 9                      ? sizeof(GemClose)
                        : number == 0x0c || number == 0x43 ? sizeof(Pair)
                        : number == 0x41                   ? sizeof(Map)
                        : number == 0x42                   ? sizeof(Submit)
                        : number == 0x44                   ? sizeof(Create)
                        : number == 0x45                   ? sizeof(Info)
                        : number == 0x46 || number == 0x47 ? sizeof(Transfer)
                        : number == 0x48                   ? sizeof(Wait)
                        : number == 0x49                   ? sizeof(Caps)
                        : number == 0x7a                   ? sizeof(GfxRenderImage)
                        : number == 0x2d || number == 0x2e ? sizeof(Prime)
                                                           : 0;
    if (!expected || (bytes != expected && !(number == 0x42 && bytes == 32))) return unsupported_ioctl(file, request);
    uint64_t user = uint64_t(user_argument);
    if (!copy_in(&args, user, bytes)) return -EFAULT;
    int result = 0;
    // User copies can fault and acquire the VM gate. Always perform them
    // outside the per-file mutex: mmap takes VM gate -> file mutex.
    if (number == 0)
    {
        // Version 0.1 enables Mesa fence FDs. Every successful submission is
        // complete before its sync-file is published; unsupported newer flags
        // and syncobj features remain rejected.
        const char name[] = "virtio_gpu", date[] = "20261122", description[] = "XJ380 VirtIO render node";
        Version   &version    = args.version;
        auto       string_out = [](uint64_t pointer, uint64_t &length, const char *text, size_t size) -> bool {
            size_t count = length < size ? length : size;
            bool   ok    = !length || copy_out(pointer, text, count);
            length       = size;
            return ok;
        };
        if (!string_out(version.name, version.name_bytes, name, sizeof(name) - 1) ||
            !string_out(version.date, version.date_bytes, date, sizeof(date) - 1) ||
            !string_out(version.description, version.description_bytes, description, sizeof(description) - 1))
            return -EFAULT;
        version.major = version.minor = version.patch = version.padding = 0;
        version.minor = 1;
        return copy_out(user, &args, bytes) ? 0 : -EFAULT;
    }
    if (number == 0x43)
    {
        // CAPSET_QUERY_FIX describes bounded growable GET_CAPS support, not
        // host GL features. The actual supported ID mask comes from this
        // device's enumerated capsets, fixed to the open file's generation.
        uint64_t value = args.pair.first == 1 || args.pair.first == 2 ? 1
                         : args.pair.first == 7                       ? file->capset_mask
                                                                      : 0;
        return copy_out(args.pair.second, &value, sizeof(value)) ? 0 : -EFAULT;
    }
    if (number == 0x48 && (args.wait.flags & 1))
    {
        if (args.wait.flags & ~1U) return -EINVAL;
        if (mutex_trylock(&file->lock)) return -EBUSY;
        Buffer *buffer = find_buffer(file, args.wait.handle);
        bool    valid  = buffer != NULL;
        bool    busy   = valid && (__atomic_load_n(&buffer->object->active, __ATOMIC_ACQUIRE) ||
                              __atomic_load_n(&active_submissions, __ATOMIC_ACQUIRE));
        mutex_unlock(&file->lock);
        if (!valid) return -EINVAL;
        if (busy) return -EBUSY;
        return copy_out(user, &args, bytes) ? 0 : -EFAULT;
    }
    void       *commands = NULL, *nested_output = NULL;
    uint32_t    nested_bytes = 0;
    uint32_t   *handles      = NULL;
    FdOperation prime_pin, publisher, input_fence, output_fence;
    Resource   *imported       = NULL;
    bool        created_import = false;
    if (number == 0x2e)
    {
        if (args.prime.flags) return -EINVAL;
        result = prime_pin.acquire(args.prime.fd);
        if (result) return result;
        auto *source = prime_pin.get();
        if (!source || !gfx_prime_is_file(source->node)) return -EINVAL;
        imported = static_cast<Resource *>(source->node->handle);
    }
    if (number == 0x42)
    {
        if (!valid_submit(args.submit)) return -EINVAL;
        if (args.submit.flags & 1U)
        {
            // Pin before acquiring the rendering mutex. All fences this
            // provider accepts are immutable completed submissions, including
            // those exported by another context or retained across a reset.
            result = pin_completed_sync(args.submit.fence_fd, input_fence);
            if (result) return result;
        }
        commands = malloc(args.submit.bytes);
        handles  = static_cast<uint32_t *>(malloc(size_t(args.submit.handle_count) * 4 + 1));
        if (!commands || !handles)
            result = -ENOMEM;
        else if (!copy_in(commands, args.submit.commands, args.submit.bytes) ||
                 !copy_in(handles, args.submit.handles, size_t(args.submit.handle_count) * 4))
            result = -EFAULT;
        if (result)
        {
            free(commands);
            free(handles);
            return result;
        }
    }
    {
        FileLock lock(&file->lock);
        switch (number)
        {
        case 9: {
            Buffer *buffer = find_buffer(file, args.close.handle);
            result         = args.close.padding ? -EINVAL : buffer ? destroy_buffer(file, buffer) : -ENOENT;
            break;
        }
        case 0x7a: result = query_image(file, args.image); break;
        case 0x0c: args.pair.second = args.pair.first == 5 ? 3 : 0; break; // DRM_CAP_PRIME: import/export.
        case 0x2d: result = export_prime(file, args.prime, publisher); break;
        case 0x2e: result = import_prime(file, args.prime, imported, created_import); break;
        case 0x41:
            if (!find_buffer(file, args.map.handle) || args.map.padding) return -EINVAL;
            args.map.offset = uint64_t(args.map.handle) * map_slot;
            break;
        case 0x42: result = submit(file, args.submit, commands, handles); break;
        case 0x44:
            result = create_buffer(file, args.create);
            if (result && !file->reported_create_error)
            {
                file->reported_create_error = true;
                const auto &d               = args.create;
                write_serial_fmt("render DRM: create rejected context=%u status=%d target=%u format=%u bind=%x "
                                 "width=%u height=%u depth=%u array=%u level=%u samples=%u flags=%x bytes=%u\n",
                                 file->context, result, d.target, d.format, d.bind, d.width, d.height, d.depth,
                                 d.array_size, d.last_level, d.samples, d.flags, d.bytes);
            }
            break;
        case 0x45: {
            Buffer *buffer = find_buffer(file, args.info.handle);
            if (!buffer) return -ENOENT;
            args.info.resource = buffer->object->resource;
            args.info.bytes    = buffer->object->desc.bytes;
            args.info.blob_mem = 0;
            break;
        }
        case 0x46:
        case 0x47: {
            const auto &transfer = args.transfer;
            Buffer     *buffer   = find_buffer(file, transfer.handle);
            Resource   *object   = buffer ? buffer->object : NULL;
            if (!object || transfer.level > object->desc.last_level || transfer.offset >= object->desc.bytes ||
                !transfer.box.width || !transfer.box.height || !transfer.box.depth ||
                transfer.stride > object->desc.bytes || transfer.layer_stride > object->desc.bytes)
                return -EINVAL;
            const auto &desc   = object->desc;
            uint32_t    width  = desc.width >> transfer.level;
            uint32_t    height = desc.height >> transfer.level;
            uint32_t    depth  = desc.depth >> transfer.level;
            if (!width) width = 1;
            if (!height) height = 1;
            if (!depth) depth = 1;
            if (desc.target == 6 && desc.array_size > height) height = desc.array_size;
            if (desc.array_size > depth) depth = desc.array_size;
            if ((desc.target == 4 || desc.target == 8) && depth < 6) depth = 6;
            const auto &box = transfer.box;
            if (box.x >= width || box.y >= height || box.z >= depth || box.width > width - box.x ||
                box.height > height - box.y || box.depth > depth - box.z)
                return -EINVAL;
            auto command         = operation(file, GFX_RENDER_TRANSFER);
            command.resource     = object->resource;
            command.box          = transfer.box;
            command.level        = transfer.level;
            command.offset       = transfer.offset;
            command.stride       = transfer.stride;
            command.layer_stride = transfer.layer_stride;
            command.to_host      = number == 0x47;
            resource_busy(object);
            result = execute(command);
            resource_idle(object);
            if (!result) ++file->transfers;
            break;
        }
        case 0x48: {
            if (args.wait.flags & ~1U) return -EINVAL;
            Buffer *buffer = find_buffer(file, args.wait.handle);
            if (!buffer) return -EINVAL;
            Resource *object = buffer->object;
            while (__atomic_load_n(&object->active, __ATOMIC_ACQUIRE) ||
                   __atomic_load_n(&active_submissions, __ATOMIC_ACQUIRE))
                scheduler_sleep_ns(1000000);
            auto command = operation(file, GFX_RENDER_BARRIER);
            result       = execute(command);
            break;
        }
        case 0x49: {
            if (args.caps.id < 1 || args.caps.id > 2 || args.caps.version > 1 || !args.caps.bytes ||
                args.caps.bytes > 1024 * 1024 || args.caps.padding)
                return -EINVAL;
            nested_output = calloc(1, args.caps.bytes);
            if (!nested_output) return -ENOMEM;
            auto command           = operation(file, GFX_RENDER_CAPS);
            command.capset         = args.caps.id;
            command.capset_version = args.caps.version;
            command.data           = nested_output;
            command.bytes          = args.caps.bytes;
            result                 = execute(command);
            nested_bytes           = command.bytes;
            break;
        }
        default: return unsupported_ioctl(file, request);
        }
    }
    free(commands);
    free(handles);
    if (!result && number == 0x42 && (args.submit.flags & 2U))
    {
        CompletedSync completed{};
        completed.timestamp_ns = bootNanoTime();
        const char name[] = "virgl-submit";
        memcpy(completed.name, name, sizeof(name));
        int fd = publish_completed_sync(completed, output_fence);
        if (fd < 0)
            result = fd;
        else
            args.submit.fence_fd = fd;
    }
    if (nested_output)
    {
        if (!result && !copy_out(args.caps.address, nested_output, nested_bytes)) result = -EFAULT;
        free(nested_output);
    }
    if (!result && (direction & 2) && !copy_out(user, &args, bytes))
    {
        if (number == 0x44 || (number == 0x2e && created_import))
        {
            FileLock lock(&file->lock);
            Buffer  *buffer = find_buffer(file, number == 0x44 ? args.create.handle : args.prime.handle);
            if (buffer) destroy_buffer(file, buffer);
        }
        if (number == 0x2d)
        {
            auto *removed = fd_detach_descriptor_if(get_current_task()->parent_group, args.prime.fd, publisher.get());
            if (removed) fd_retire_handle(removed);
        }
        if (number == 0x42 && (args.submit.flags & 2U))
            withdraw_sync_file(args.submit.fence_fd, output_fence);
        result = -EFAULT;
    }
    return result;
}

EXPORT_SYMBOL(gfx_render_register);
