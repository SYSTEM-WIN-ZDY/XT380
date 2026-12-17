#include "virtio_gpu.h"
#include "../display_patch.h"
#include "virgl_pixel.h"
#include <graphics/accel2d_driver3.h>
extern void write_serial_fmt(const char *, ...);

extern "C" void *malloc(__SIZE_TYPE__);
extern "C" void  free(void *);
extern "C" void *memcpy(void *, const void *, __SIZE_TYPE__);

namespace gpu {
namespace {
// Wire definitions follow the OASIS VirtIO 1.2 GPU protocol. See NOTICE and docs/GRAPHICS_GPU.md.
constexpr uint64_t kVirglFeature = 1ULL << 0;
constexpr uint64_t kCaptureSpareBytes = 8ULL * 1024 * 1024;
constexpr uint64_t kDesktopSpareBytes = 8ULL * 1024 * 1024;

struct Header
{
    uint32_t type, flags;
    uint64_t fence;
    uint32_t context, reserved;
};
struct Rect
{
    uint32_t x, y, width, height;
};
struct ResourceCommand
{
    Header   h;
    uint32_t id, padding;
};
struct Create2D
{
    Header   h;
    uint32_t id, format, width, height;
};
struct Create3D
{
    Header   h;
    uint32_t id, target, format, bind, width, height, depth, array_size, level, samples, flags, padding;
};
struct Attach
{
    Header   h;
    uint32_t id, entries;
    uint64_t address;
    uint32_t bytes, padding;
};
struct Transfer2D
{
    Header   h;
    Rect     rect;
    uint64_t offset;
    uint32_t id, padding;
};
struct Transfer3D
{
    Header   h;
    uint32_t x, y, z, width, height, depth;
    uint64_t offset;
    uint32_t id, level, stride, layer_stride;
};
struct Scanout
{
    Header   h;
    Rect     rect;
    uint32_t scanout, id;
};
struct Flush
{
    Header   h;
    Rect     rect;
    uint32_t id, padding;
};
struct DisplayInfo
{
    Header h;
    struct
    {
        Rect     rect;
        uint32_t enabled, flags;
    } outputs[16];
};
struct CapsetInfo
{
    Header   h;
    uint32_t id, version, bytes, padding;
};
struct ContextCreate
{
    Header   h;
    uint32_t length, flags;
    char     name[64];
};
struct Submit3D
{
    Header   h;
    uint32_t bytes, padding;
};
static_assert(sizeof(Header) == 24 && sizeof(Create3D) == 72 && sizeof(Transfer3D) == 72 && sizeof(Attach) == 48 &&
                  sizeof(DisplayInfo) == 408 && sizeof(ContextCreate) == 96,
              "VirtIO GPU wire layouts");

bool same_ticket(G2DDriverFence a, G2DDriverFence b)
{
    return a.sequence == b.sequence && a.device_generation == b.device_generation;
}

bool valid_rect(const VirtioResource &resource, const G2DRect &rect)
{
    return rect.x >= 0 && rect.y >= 0 && rect.width && rect.height && uint32_t(rect.x) < resource.desc.width &&
           uint32_t(rect.y) < resource.desc.height && rect.width <= resource.desc.width - uint32_t(rect.x) &&
           rect.height <= resource.desc.height - uint32_t(rect.y);
}

Transfer3D transfer_3d_request(const VirtioResource &resource, const G2DRect &rect, bool to_host, uint32_t context)
{
    const uint32_t stride = resource.desc.width * 4;
    return {{to_host ? 0x205U : 0x206U, 0, 0, context, 0}, uint32_t(rect.x), uint32_t(rect.y), 0,
            rect.width, rect.height, 1, uint64_t(rect.y) * stride + uint64_t(rect.x) * 4,
            resource.id, 0, stride, stride * resource.desc.height};
}

bool valid_upload_view(const VirtioResource *resource, const G2DSurfaceView &host)
{
    return resource && resource->backing.data && host.pixels && (host.access & G2D_ACCESS_READ) &&
           host.desc.width == resource->desc.width && host.desc.height == resource->desc.height && host.desc.height &&
           host.desc.format == resource->desc.format && host.desc.stride_bytes >= uint64_t(host.desc.width) * 4 &&
           host.desc.stride_bytes <= uint64_t(-1) / host.desc.height &&
           host.bytes >= host.desc.stride_bytes * (host.desc.height - 1) + uint64_t(host.desc.width) * 4;
}

void stage_upload(VirtioResource &resource, const G2DSurfaceView &host, const G2DRect &rect)
{
    auto *backing = static_cast<uint8_t *>(resource.backing.data);
    const auto *pixels = static_cast<const uint8_t *>(host.pixels);
    const uint64_t stride = uint64_t(host.desc.width) * 4;
    const uint64_t x_offset = uint64_t(rect.x) * 4;
    const uint64_t row_bytes = uint64_t(rect.width) * 4;
    for (uint32_t y = uint32_t(rect.y); y < uint32_t(rect.y) + rect.height; ++y)
        memcpy(backing + y * stride + x_offset, pixels + y * host.desc.stride_bytes + x_offset, row_bytes);
}
} // namespace

G2DStatus VirtioGpu::rpc(void *request, uint32_t bytes, uint32_t expected, void *response, uint32_t capacity,
                        bool user_command)
{
    if (stopped_ || pending_token_ || bytes < sizeof(Header) || next_fence_ == uint64_t(-1)) return G2D_DEVICE_LOST;
    auto *header       = static_cast<Header *>(request);
    header->flags      = 1;
    header->fence      = ++next_fence_;
    uint64_t  fence    = header->fence;
    uint32_t  received = 0;
    // Only a primary GL scanout switch has both frequent use and a measured
    // short host reply. Leave resource work, flush and basic VirtIO unchanged.
    const bool short_reply = header->type == 0x103 && header->context == 0 && !user_command && has_3d() && context_ == 2;
    VirtioReplyWait wait = VirtioReplyWait::Timed;
    if (header->type == 0x207 && header->context > 2 && user_command)
        wait = VirtioReplyWait::FencedRender;
    else if (short_reply)
        wait = VirtioReplyWait::Scanout;
    G2DStatus status = transport_.exchange(request, bytes, response, capacity, &received,
                                           G2D_DEVICE_TIMEOUT_NS, wait);
    if (status == G2D_OK)
    {
        auto *reply = static_cast<const Header *>(response);
        // A well-formed device rejection of an application command does not
        // invalidate the shared desktop. Transport/fence mismatches still do.
        if (user_command && received == sizeof(Header) && capacity == sizeof(Header) &&
            (reply->flags & 1) && reply->fence == fence && reply->type >= 0x1200 && reply->type <= 0x1205)
            return G2D_INVALID;
        if (received < capacity || reply->type != expected || !(reply->flags & 1) || reply->fence != fence)
            status = G2D_DEVICE_LOST;
    }
    if (status != G2D_OK)
    {
        write_serial_fmt("gpu virtio: command=%x context=%u fence=%llu status=%d bytes=%u\n", header->type,
                         header->context, fence, int(status), received);
        healthy_ = false;
        // This RPC can be one step of a resource or scanout transaction. Once
        // it poisons the device, callers must quiesce; BUSY would invite replay.
        if (status == G2D_BUSY) status = G2D_DEVICE_LOST;
    }
    return status;
}

G2DStatus VirtioGpu::command(void *request, uint32_t bytes, bool user_command)
{
    Header response{};
    return rpc(request, bytes, 0x1100, &response, sizeof(response), user_command);
}

G2DStatus VirtioGpu::start(const GpuPciDevice &pci, bool enable_3d)
{
    startup_display_query_timed_out_ = false;
    if (!stopped_ || resources_ || capset_) return G2D_BUSY;
    set_render_online(false);
    G2DStatus status = transport_.initialize(pci, 0, enable_3d ? kVirglFeature : 0);
    if (status != G2D_OK) return status;
    return finish_start();
}

G2DStatus VirtioGpu::restart(bool enable_3d)
{
    startup_display_query_timed_out_ = false;
    if (!stopped_ || capset_ || pending_token_) return G2D_BUSY;
    set_render_online(false);
    if (!transport_.reset_complete()) return G2D_DEVICE_LOST;
    for (auto *resource = resources_; resource; resource = resource->next)
        if (resource->exposed) return G2D_BUSY;
    // Failed creates can leave unpublished orphans after an ambiguous reset.
    // Reclaim only now, after acknowledgement and outside any release callback.
    while (resources_)
    {
        auto *orphan = resources_;
        resources_   = orphan->next;
        gpu_dma_release(&orphan->backing);
        free(orphan);
    }
    const G2DStatus status = transport_.restart(0, enable_3d ? kVirglFeature : 0);
    if (status != G2D_OK) return status;
    return finish_start();
}

G2DStatus VirtioGpu::finish_start()
{
    if (render_generation_ == uint64_t(-1)) return G2D_DEVICE_LOST;
    __atomic_add_fetch(&render_generation_, 1ULL, __ATOMIC_RELEASE);
    stopped_ = false;
    healthy_ = true;
    Header      request{0x100, 0, 0, 0, 0};
    DisplayInfo info{};
    G2DStatus   status = rpc(&request, sizeof(request), 0x1101, &info, sizeof(info));
    if (status != G2D_OK)
    {
        startup_display_query_timed_out_ = status == G2D_TIMED_OUT && (transport_.features() & kVirglFeature);
        return status;
    }
    status = transport_.config32(8, &scanouts_);
    if (status != G2D_OK || !scanouts_ || scanouts_ > 16)
    {
        healthy_ = false;
        return G2D_DEVICE_LOST;
    }
    if (info.outputs[0].enabled && info.outputs[0].rect.width && info.outputs[0].rect.height)
    {
        width_  = info.outputs[0].rect.width;
        height_ = info.outputs[0].rect.height;
    }
    // Reset already invalidates firmware resources. Claim the native display path before
    // issuing rendering commands so the emulated legacy VGA frontend cannot keep replacing
    // GL scanout/context state while the new renderer is being initialized. The caller must
    // have prepared display takeover/fallback before start(); automatic startup is gated on it.
    Scanout disabled{
        {0x103, 0, 0, 0, 0},
        {0, 0, 0, 0},
        0, 0
    };
    status = command(&disabled, sizeof(disabled));
    if (status != G2D_OK) return status;
    if (!(transport_.features() & kVirglFeature)) return G2D_OK; // Standard 2D supports display and transfers only.
    uint32_t capsets = 0;
    status           = transport_.config32(12, &capsets);
    if (status != G2D_OK || capsets > 64)
    {
        healthy_ = false;
        return G2D_DEVICE_LOST;
    }
    for (uint32_t i = 0; i < capsets; ++i)
    {
        ResourceCommand get_info{
            {0x108, 0, 0, 0, 0},
            i, 0
        };
        CapsetInfo caps{};
        status = rpc(&get_info, sizeof(get_info), 0x1102, &caps, sizeof(caps));
        if (status != G2D_OK) return status;
        if (caps.id < 1 || caps.id > 2 || !caps.bytes || caps.bytes > 1024 * 1024 - sizeof(Header)) continue;
        auto &bounds = capset_bounds_[caps.id - 1];
        if (bounds.bytes) return G2D_DEVICE_LOST;
        bounds = {caps.version, caps.bytes};
    }
    // Enumerate the complete list, including capset 2 after capset 1. The
    // compositor continues using precisely its previous capset/context path.
    const auto &legacy = capset_bounds_[0];
    if (!legacy.bytes || !legacy.version) return G2D_OK;
    capset_ = malloc(legacy.bytes + sizeof(Header));
    if (!capset_) return G2D_NO_MEMORY;
    ResourceCommand get_caps{
        {0x109, 0, 0, 0, 0},
        1, 1
    };
    status = rpc(&get_caps, sizeof(get_caps), 0x1103, capset_, legacy.bytes + sizeof(Header));
    if (status != G2D_OK) return status;
    capset_bytes_ = legacy.bytes;
    auto *payload = static_cast<uint8_t *>(capset_);
    for (uint32_t n = 0; n < legacy.bytes; ++n)
        payload[n] = payload[n + sizeof(Header)];
    ContextCreate create{
        {0x200, 0,   0,   1,   0  },
        5, 0, {'X',   'J', '3', '8', '0'}
    };
    status = command(&create, sizeof(create));
    if (status == G2D_OK)
    {
        context_  = 1;
        contexts_ = 1;
    }
    return status;
}

G2DStatus VirtioGpu::open_context(uint32_t id)
{
    if (!has_3d() || pending_token_) return G2D_DEVICE_LOST;
    if (id < 1 || id > 2) return G2D_INVALID;
    if (contexts_ & (1U << (id - 1))) return G2D_OK;
    ContextCreate create{
        {0x200, 0,   0,   id,  0  },
        5, 0, {'X',   'J', '3', '8', '0'}
    };
    G2DStatus status = command(&create, sizeof(create));
    if (status == G2D_OK) contexts_ |= 1U << (id - 1);
    return status;
}

G2DStatus VirtioGpu::select_context(uint32_t id)
{
    if (!healthy_ || stopped_ || pending_token_) return G2D_DEVICE_LOST;
    if (id < 1 || id > 2 || !(contexts_ & (1U << (id - 1)))) return G2D_INVALID;
    context_ = id;
    return G2D_OK;
}

G2DStatus VirtioGpu::attach_context(VirtioResource *resource)
{
    if (!has_3d() || pending_token_) return G2D_DEVICE_LOST;
    if (!resource || !resource->three_dimensional) return G2D_INVALID;
    uint32_t bit = 1U << (context_ - 1);
    if (resource->context_mask & bit) return G2D_OK;
    ResourceCommand attach{
        {0x202, 0, 0, context_, 0},
        resource->id, 0
    };
    G2DStatus status = command(&attach, sizeof(attach));
    if (status == G2D_OK) resource->context_mask |= bit;
    return status;
}

G2DStatus VirtioGpu::create(const G2DSurfaceDesc &desc, bool three_dimensional, uint32_t bind,
                            VirtioResource **resource)
{
    if (!resource) return G2D_INVALID;
    *resource = nullptr;
    if (!healthy_ || stopped_ || pending_token_) return G2D_DEVICE_LOST;
    if (!desc.width || !desc.height || desc.width > 16384 || desc.height > 16384 ||
        (desc.format != G2D_RGBA8888 && desc.format != G2D_BGRA8888) || (three_dimensional && !has_3d()))
        return G2D_UNSUPPORTED;
    if (next_resource_ == uint32_t(-1)) return G2D_DEVICE_LOST;
    auto *entry = static_cast<VirtioResource *>(malloc(sizeof(VirtioResource)));
    if (!entry) return G2D_NO_MEMORY;
    *entry                   = {};
    entry->desc              = desc;
    entry->id                = ++next_resource_;
    entry->three_dimensional = three_dimensional;
    entry->top_origin        = three_dimensional && (bind & (1U << 18));
    const uint64_t bytes = uint64_t(desc.width) * 4 * desc.height;
    G2DStatus status = gpu_dma_allocate(bytes, &entry->backing);
    if (status == G2D_NO_MEMORY && (desktop_spare_ || capture_spares_))
    {
        retire_spare(desktop_spare_);
        retire_capture_spares();
        status = healthy_ ? gpu_dma_allocate(bytes, &entry->backing) : G2D_DEVICE_LOST;
    }
    if (status != G2D_OK)
    {
        free(entry);
        return status;
    }
    // Track backing before any command can attach it. Failure/reset paths own and pin orphaned resources.
    entry->next     = resources_;
    resources_      = entry;
    uint32_t format = desc.format == G2D_BGRA8888 ? 1 : 67;
    if (three_dimensional)
    {
        Create3D create{
            {0x204, 0, 0, 0, 0},
            entry->id, 2, format, bind, desc.width, desc.height, 1, 1, 0, 0,
            entry->top_origin ? 1U : 0U, 0
        };
        status = command(&create, sizeof(create));
    }
    else
    {
        Create2D create{
            {0x101, 0, 0, 0, 0},
            entry->id, format, desc.width, desc.height
        };
        status = command(&create, sizeof(create));
    }
    if (status == G2D_OK)
    {
        Attach attach{
            {0x106, 0, 0, 0, 0},
            entry->id,
            1,
            entry->backing.physical,
            uint32_t(uint64_t(desc.width) * 4 * desc.height),
            0
        };
        status = command(&attach, sizeof(attach));
    }
    if (status == G2D_OK && three_dimensional) { status = attach_context(entry); }
    if (status != G2D_OK)
    {
        release(entry);
        return status;
    }
    entry->exposed = true;
    *resource      = entry;
    return G2D_OK;
}

G2DStatus VirtioGpu::create_desktop_surface(const G2DSurfaceDesc &desc, VirtioResource **resource)
{
    if (!resource) return G2D_INVALID;
    *resource = nullptr;
    if (!healthy_ || stopped_ || pending_token_) return G2D_DEVICE_LOST;
    if (context_ == 1 && desktop_spare_)
    {
        if (desktop_spare_->matches_layout(desc))
        {
            *resource = desktop_spare_;
            desktop_spare_ = nullptr;
            return G2D_OK;
        }
        // A different desktop layout must be able to refill the single slot.
        retire_spare(desktop_spare_);
    }
    return create(desc, true, 10, resource);
}

bool VirtioGpu::cache_desktop_surface(VirtioResource *resource)
{
    if (!resource || !healthy_ || stopped_ || pending_token_ || desktop_spare_ || resource->capture_target ||
        resource->top_origin || !resource->render_view[0] || !resource->sampler_view[0] ||
        resource->desc.stride_bytes != uint64_t(resource->desc.width) * 4 || resource->backing.bytes > kDesktopSpareBytes)
        return false;
    // The executor has retired the last user. Keep the texture and its views
    // private until a new surface initializes every pixel.
    desktop_spare_ = resource;
    return true;
}

G2DStatus VirtioGpu::detach_capture_source(uint32_t resource)
{
    for (unsigned index = 0; index < kCaptureSources; ++index)
    {
        if (capture_sources_[index] != resource) continue;
        ResourceCommand detach{{0x203, 0, 0, 1, 0}, resource, 0};
        G2DStatus status = command(&detach, sizeof(detach));
        if (status != G2D_OK) return status;
        for (; index + 1 < kCaptureSources; ++index) capture_sources_[index] = capture_sources_[index + 1];
        capture_sources_[index] = 0;
        break;
    }
    return G2D_OK;
}

G2DStatus VirtioGpu::bind_capture_source(uint32_t resource)
{
    unsigned index = 0;
    while (index < kCaptureSources && capture_sources_[index] && capture_sources_[index] != resource) ++index;
    if (index == kCaptureSources)
    {
        G2DStatus status = detach_capture_source(capture_sources_[--index]);
        if (status != G2D_OK) return status;
    }
    if (!capture_sources_[index])
    {
        ResourceCommand attach{{0x202, 0, 0, 1, 0}, resource, 0};
        G2DStatus status = command(&attach, sizeof(attach));
        if (status != G2D_OK) return status;
    }
    // Keep the most recently used bindings ahead of the eviction slot. The
    // executor also detaches a source before its owner sends RESOURCE_UNREF.
    for (; index > 0; --index) capture_sources_[index] = capture_sources_[index - 1];
    capture_sources_[0] = resource;
    return G2D_OK;
}

G2DStatus VirtioGpu::capture_image(const G2DImageSource &source, VirtioResource **resource)
{
    if (!resource) return G2D_INVALID;
    *resource = nullptr;
    if (source.device != this || source.generation != render_generation_ ||
        !__atomic_load_n(&render_online_, __ATOMIC_ACQUIRE) || !healthy_ || stopped_ || pending_token_)
        return G2D_DEVICE_LOST;
    if (!source.resource || (source.flags & ~G2D_IMAGE_Y_INVERTED) ||
        source.desc.stride_bytes != uint64_t(source.desc.width) * 4)
        return G2D_INVALID;
    const uint32_t previous = context_;
    G2DStatus status = select_context(1);
    VirtioResource *target = nullptr;
    if (status == G2D_OK && capture_spares_)
    {
        for (auto &spare : capture_spares_->slots)
        {
            if (!spare || !spare->matches_layout(source.desc)) continue;
            target = spare;
            spare = nullptr;
            break;
        }
    }
    if (status == G2D_OK && !target) status = create(source.desc, true, 10, &target);
    // PRIME pins the source through the copy. The compositor binding stays
    // private, and the window only receives the fenced copy in the target.
    bool attached = false;
    if (status == G2D_OK)
    {
        status = bind_capture_source(source.resource);
        attached = status == G2D_OK;
    }
    if (status == G2D_OK)
    {
        if (source.flags & G2D_IMAGE_Y_INVERTED)
        {
            const uint32_t format = source.desc.format == G2D_BGRA8888 ? 1U : 67U;
            // VirGL BLIT: RGBA mask, nearest, no blend/scissor/condition.
            // A negative source height normalizes bottom-up application FBOs.
            const uint32_t words[] = {16U | (21U << 16), 15, 0, 0,
                target->id, 0, format, 0, 0, 0, source.desc.width, source.desc.height, 1,
                source.resource, 0, format, 0, source.desc.height, 0, source.desc.width,
                uint32_t(-int32_t(source.desc.height)), 1};
            status = execute_3d(words, sizeof(words) / sizeof(words[0]));
        }
        else
        {
            const uint32_t words[] = {17U | (13U << 16), target->id, 0, 0, 0, 0,
                source.resource, 0, 0, 0, 0, source.desc.width, source.desc.height, 1};
            status = execute_3d(words, sizeof(words) / sizeof(words[0]));
        }
    }
    if (status != G2D_OK)
    {
        // Reset proof precedes cleanup when bindings or copies are ambiguous.
        if (attached || !healthy_) stop();
        // The target has no client owner, even if a failed reset retains DMA.
        if (target) target->exposed = false;
        release(target);
    }
    else
    {
        capture_reuse_enabled_ = true;
        target->capture_target = true;
        *resource = target;
    }
    select_context(previous);
    return status;
}

bool VirtioGpu::cache_capture_target(VirtioResource *resource)
{
    if (!resource || !resource->capture_target || !capture_reuse_enabled_ || !healthy_ || pending_token_ ||
        resource->backing.bytes > kCaptureSpareBytes)
        return false;

    if (!capture_spares_)
    {
        capture_spares_ = static_cast<CaptureSpares *>(malloc(sizeof(CaptureSpares)));
        if (!capture_spares_) return false;
        *capture_spares_ = {};
    }
    uint64_t available = kCaptureSpareBytes;
    VirtioResource **slot = nullptr;
    for (auto &spare : capture_spares_->slots)
    {
        if (spare) available -= spare->backing.bytes;
        else if (!slot) slot = &spare;
    }
    if (!slot || resource->backing.bytes > available) return false;

    // A composition can retire several captures after observing the fence.
    // Keep their context-local views for the next full copy.
    *slot = resource;
    return true;
}

void VirtioGpu::retire_capture_spares()
{
    auto *cache = capture_spares_;
    capture_spares_ = nullptr; // release() may stop the device.
    if (!cache) return;
    for (auto &spare : cache->slots) retire_spare(spare);
    free(cache);
}

void VirtioGpu::retire_spare(VirtioResource *&slot)
{
    auto *spare = slot;
    slot = nullptr; // release() can enter stop() on a transport failure.
    if (!spare) return;
    spare->exposed = false;
    release(spare);
}

G2DStatus VirtioGpu::retire_views(VirtioResource &resource)
{
    const uint32_t previous = context_;
    G2DStatus status = G2D_OK;
    for (uint32_t slot = 0; slot < 2 && status == G2D_OK; ++slot)
    {
        uint32_t &render = resource.render_view[slot];
        uint32_t &sampler = resource.sampler_view[slot];
        if (!render && !sampler) continue;
        status = select_context(slot + 1);
        if (status == G2D_OK)
        {
            // Bound objects hold references too. Release bindings and retire
            // both views on this context before any resource detach or UNREF.
            uint32_t storage[VirglPixelPipeline::kUnbindWords + 4];
            uint32_t *out = VirglPixelPipeline::append_unbind(storage);
            if (render)
            {
                *out++ = 3 | (8 << 8) | (1 << 16);
                *out++ = render;
            }
            if (sampler)
            {
                *out++ = 3 | (6 << 8) | (1 << 16);
                *out++ = sampler;
            }
            status = execute_3d(storage, uint32_t(out - storage));
        }
        if (status == G2D_OK)
            render = sampler = 0;
        else
            write_serial_fmt("gpu virgl: retiring resource=%u context=%u views status=%d\n", resource.id, slot + 1,
                             int(status));
    }
    context_ = previous;
    return status;
}

void VirtioGpu::release(VirtioResource *resource)
{
    if (!resource) return;
    if (!stopped_ && (!healthy_ || pending_token_ || retire_views(*resource) != G2D_OK))
    {
        if (stop() != G2D_OK) return;
    }
    if (!stopped_)
    {
        for (uint32_t id = 1; id <= 2 && !stopped_; ++id)
        {
            uint32_t bit = 1U << (id - 1);
            if (!(resource->context_mask & bit)) continue;
            ResourceCommand detach{
                {0x203, 0, 0, id, 0},
                resource->id, 0
            };
            if (command(&detach, sizeof(detach)) != G2D_OK && stop() != G2D_OK) return;
            resource->context_mask &= ~bit;
        }
        ResourceCommand unref{
            {0x102, 0, 0, 0, 0},
            resource->id, 0
        };
        if (!stopped_ && command(&unref, sizeof(unref)) != G2D_OK && stop() != G2D_OK) return;
    }
    VirtioResource **link = &resources_;
    while (*link && *link != resource)
        link = &(*link)->next;
    if (!*link) return;
    *link = resource->next;
    gpu_dma_release(&resource->backing);
    free(resource);
}

G2DStatus VirtioGpu::transfer(VirtioResource *resource, const G2DRect &rect, bool to_host)
{
    if (!resource || !valid_rect(*resource, rect) || !healthy_) return G2D_INVALID;
    if (resource->three_dimensional)
    {
        auto transfer = transfer_3d_request(*resource, rect, to_host, context_);
        return command(&transfer, sizeof(transfer));
    }
    if (!to_host) return G2D_UNSUPPORTED;
    const uint64_t offset = (uint64_t(rect.y) * resource->desc.width + uint32_t(rect.x)) * 4;
    Transfer2D transfer{
        {0x105, 0, 0, 0, 0},
        {uint32_t(rect.x), uint32_t(rect.y), rect.width, rect.height},
        offset, resource->id, 0
    };
    return command(&transfer, sizeof(transfer));
}

G2DStatus VirtioGpu::upload(VirtioResource *resource, const G2DSurfaceView &host, const DisplayPatch *patch)
{
    return upload_pixels(resource, host, {0, 0, host.desc.width, host.desc.height}, patch);
}

G2DStatus VirtioGpu::upload_region(VirtioResource *resource, const G2DSurfaceView &host, const G2DRect &rect)
{
    return upload_pixels(resource, host, rect, nullptr);
}

G2DStatus VirtioGpu::upload_regions(VirtioResource *resource, const G2DSurfaceView &host, const G2DRect *regions,
                                   uint32_t count)
{
    if (!healthy_ || stopped_ || pending_token_ || uint64_t(-1) - next_fence_ < count) return G2D_DEVICE_LOST;
    if (!valid_upload_view(resource, host) || !regions || !count || count > G2D_UPLOAD_MAX_REGIONS)
        return G2D_INVALID;
    if (count == 1) return upload_region(resource, host, regions[0]);
    if (!resource->three_dimensional) return G2D_UNSUPPORTED;
    for (uint32_t i = 0; i < count; ++i)
        if (!valid_rect(*resource, regions[i])) return G2D_INVALID;

    Transfer3D requests[G2D_UPLOAD_MAX_REGIONS];
    Header replies[G2D_UPLOAD_MAX_REGIONS];
    for (uint32_t i = 0; i < count; ++i)
    {
        stage_upload(*resource, host, regions[i]);
        requests[i] = transfer_3d_request(*resource, regions[i], true, context_);
        requests[i].h.flags = 1;
        requests[i].h.fence = ++next_fence_;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    G2DStatus status = transport_.exchange_batch(requests, sizeof(requests[0]), replies, sizeof(replies[0]), count);
    if (status == G2D_OK)
        for (uint32_t i = 0; i < count; ++i)
            if (replies[i].type != 0x1100 || !(replies[i].flags & 1) || replies[i].fence != requests[i].h.fence)
                status = G2D_DEVICE_LOST;
    if (status == G2D_DEVICE_LOST || status == G2D_TIMED_OUT)
    {
        healthy_ = false;
        write_serial_fmt("gpu virtio: upload regions=%u context=%u status=%d\n", count, context_, int(status));
    }
    return status;
}

G2DStatus VirtioGpu::upload_pixels(VirtioResource *resource, const G2DSurfaceView &host, const G2DRect &rect,
                                   const DisplayPatch *patch)
{
    if (!healthy_ || stopped_ || pending_token_) return G2D_DEVICE_LOST;
    if (!valid_upload_view(resource, host) || !valid_rect(*resource, rect) ||
        (patch && !patch->fits(host.desc)))
        return G2D_INVALID;
    stage_upload(*resource, host, rect);
    if (patch)
    {
        auto *backing = static_cast<uint8_t *>(resource->backing.data);
        const uint64_t stride = uint64_t(host.desc.width) * 4;
        for (uint32_t y = uint32_t(patch->y); y < uint32_t(patch->y) + patch->source.desc.height; ++y)
            memcpy(backing + y * stride + uint64_t(patch->x) * 4, patch->row(y),
                   uint64_t(patch->source.desc.width) * 4);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return transfer(resource, rect, true);
}

G2DStatus VirtioGpu::download(VirtioResource *resource, const G2DRect &rect, G2DSurfaceView &host)
{
    if (!healthy_ || stopped_ || pending_token_) return G2D_DEVICE_LOST;
    if (!resource || !valid_rect(*resource, rect) || !host.pixels || !(host.access & G2D_ACCESS_WRITE) ||
        host.desc.width != rect.width || host.desc.height != rect.height || host.desc.format != resource->desc.format ||
        host.desc.stride_bytes != uint64_t(rect.width) * 4 || host.bytes < uint64_t(rect.width) * 4 * rect.height)
        return G2D_INVALID;
    G2DStatus status = transfer(resource, rect, false);
    if (status != G2D_OK) return status;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    for (uint32_t y = 0; y < rect.height; ++y)
        memcpy(static_cast<uint8_t *>(host.pixels) + uint64_t(y) * host.desc.stride_bytes,
               static_cast<const uint8_t *>(resource->backing.data) +
                   (uint64_t(uint32_t(rect.y) + y) * resource->desc.width + uint32_t(rect.x)) * 4,
               (__SIZE_TYPE__)rect.width * 4);
    return G2D_OK;
}

G2DStatus VirtioGpu::present(VirtioResource *resource, uint32_t scanout, VirtioScanoutTiming *timing)
{
    if (timing) *timing = {};
    if (!resource || scanout >= scanouts_ || !healthy_) return G2D_INVALID;
    Scanout set{
        {0x103, 0, 0, 0, 0},
        {0, 0, resource->desc.width, resource->desc.height},
        scanout, resource->id
    };
    const uint64_t before_set = timing ? gpu_now_ns() : 0;
    G2DStatus status = command(&set, sizeof(set));
    const uint64_t after_set = timing ? gpu_now_ns() : 0;
    if (timing && after_set >= before_set) timing->set_ns = after_set - before_set;
    if (status != G2D_OK) return status;
    Flush flush{
        {0x104, 0, 0, 0, 0},
        set.rect, resource->id, 0
    };
    status = command(&flush, sizeof(flush));
    if (timing)
    {
        const uint64_t after_flush = gpu_now_ns();
        if (after_flush >= after_set) timing->flush_ns = after_flush - after_set;
    }
    return status;
}

G2DStatus VirtioGpu::submit_3d(const uint32_t *words, uint32_t count, G2DDriverFence ticket)
{
    if (!has_3d() || pending_token_) return G2D_DEVICE_LOST;
    if (!words || !count || count > (16U * 1024 * 1024 - sizeof(Submit3D)) / 4 || !ticket.sequence ||
        !ticket.device_generation || next_fence_ == uint64_t(-1))
        return G2D_INVALID;
    uint32_t bytes  = sizeof(Submit3D) + count * 4;
    auto    *submit = static_cast<Submit3D *>(malloc(bytes));
    if (!submit) return G2D_NO_MEMORY;
    *submit = {
        {0x207, 1, ++next_fence_, context_, 0},
        count * 4, 0
    };
    memcpy(submit + 1, words, count * 4);
    uint64_t  token  = 0;
    G2DStatus status = transport_.submit(0, submit, bytes, sizeof(Header), &token);
    if (status == G2D_OK)
    {
        pending_ticket_ = ticket;
        pending_fence_  = submit->h.fence;
        pending_token_  = token;
        status          = G2D_PENDING;
    }
    free(submit);
    return status;
}

G2DStatus VirtioGpu::poll(G2DDriverFence ticket)
{
    if (!pending_token_ || !same_ticket(ticket, pending_ticket_)) return G2D_INVALID;
    Header    response{};
    uint32_t  bytes  = 0;
    G2DStatus status = transport_.collect(0, pending_token_, &response, sizeof(response), &bytes);
    if (status == G2D_PENDING) return status;
    if (status == G2D_OK && (bytes != sizeof(response) || response.type != 0x1100 || !(response.flags & 1) ||
                             response.fence != pending_fence_))
        status = G2D_DEVICE_LOST;
    if (status != G2D_OK)
        healthy_ = false;
    else
        pending_token_ = 0;
    return status;
}

G2DStatus VirtioGpu::execute_3d(const uint32_t *words, uint32_t count, uint64_t timeout_ns, VirtioDrawTiming *timing)
{
    if (timing) *timing = {};
    G2DDriverFence ticket{uint64_t(-1), next_fence_ + 1};
    G2DStatus      status = submit_3d(words, count, ticket);
    if (status != G2D_PENDING) return status;
    if (timing) timing->fence = pending_fence_;
    uint64_t started = gpu_now_ns();
    do
    {
        status = poll(ticket);
        if (status != G2D_PENDING) return status;
        const uint64_t before_sleep = gpu_now_ns();
        if (before_sleep - started >= timeout_ns)
        {
            healthy_ = false;
            return G2D_TIMED_OUT;
        }
        gpu_sleep_ns(100000ULL);
        if (timing)
        {
            const uint64_t after_sleep = gpu_now_ns();
            ++timing->sleeps;
            if (after_sleep >= before_sleep) timing->sleep_ns += after_sleep - before_sleep;
        }
    } while (true);
}

G2DStatus VirtioGpu::stop()
{
    set_render_online(false);
    capture_reuse_enabled_ = false;
    healthy_         = false;
    G2DStatus status = transport_.stop();
    if (status != G2D_OK) return status;
    __atomic_store_n(&render_retired_generation_, __atomic_load_n(&render_generation_, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    stopped_        = true;
    context_        = 0;
    contexts_       = 0;
    pending_token_  = 0;
    pending_fence_  = 0;
    pending_ticket_ = {};
    for (auto &resource : capture_sources_) resource = 0;
    free(capset_);
    capset_       = nullptr;
    capset_bytes_ = 0;
    for (auto &bounds : capset_bounds_)
        bounds = {};
    // Reset proved idle, and cached resources have no client owner.
    retire_capture_spares();
    retire_spare(desktop_spare_);
    // Other CPU wrapper handles survive reset for release by their core/cache owner.
    // Do not reclaim even unpublished orphans here: stop may be nested inside
    // release(resource). Restart can reap those only after release has returned.
    return G2D_OK;
}

G2DStatus VirtioGpu::render_request(void *opaque, GfxRenderRequest *request)
{
    auto &device = *static_cast<VirtioGpu *>(opaque);
    if (!request || request->abi_version != GFX_RENDER_ABI_VERSION || request->struct_size != sizeof(*request))
        return G2D_INVALID;
    const bool retiring = request->operation == GFX_RENDER_DESTROY || request->operation == GFX_RENDER_CLOSE ||
                          request->operation == GFX_RENDER_DETACH || request->operation == GFX_RENDER_UNREF;
    // A changed generation is published only after an acknowledged reset. Old
    // handles can retire backing, but can never address a replacement context.
    if (retiring && request->generation &&
        request->generation <= __atomic_load_n(&device.render_retired_generation_, __ATOMIC_ACQUIRE))
        return G2D_OK;
    // Startup, self-tests and recovery run outside the executor while no 2D
    // driver is installed. Do not touch transport/context state until install
    // explicitly publishes it. Retirement above needs only the reset proof.
    if (!__atomic_load_n(&device.render_online_, __ATOMIC_ACQUIRE)) return G2D_DEVICE_LOST;
    if (!device.has_3d() || device.stopped_ || device.pending_token_) return G2D_DEVICE_LOST;
    if (request->operation != GFX_RENDER_OPEN && request->generation != device.render_generation_)
        return G2D_DEVICE_LOST;
    if (request->operation != GFX_RENDER_OPEN && request->operation != GFX_RENDER_UNREF &&
        request->context <= 2) return G2D_INVALID;
    G2DStatus status = G2D_INVALID;
    switch (request->operation)
    {
    case GFX_RENDER_OPEN:
    {
        if (device.next_render_context_ == uint32_t(-1)) return G2D_DEVICE_LOST;
        const uint32_t id = ++device.next_render_context_;
        ContextCreate create{{0x200, 0, 0, id, 0}, 10, 0, {'X', 'J', '3', '8', '0', '-', 'M', 'e', 's', 'a'}};
        status = device.command(&create, sizeof(create), true);
        if (status == G2D_OK)
        {
            request->context = id;
            request->generation  = device.render_generation_;
            request->capset_mask = 0;
            for (uint32_t index = 0; index < 2; ++index)
                if (device.capset_bounds_[index].bytes) request->capset_mask |= 1U << (index + 1);
            // Make the close report describe this render-node session rather
            // than startup/display traffic that preceded it.
            device.transport_.reset_stats();
            write_serial_fmt("render virtio: context=%u generation=%llu opened\n", id, request->generation);
        }
        break;
    }
    case GFX_RENDER_CLOSE:
    {
        Header destroy{0x201, 0, 0, request->context, 0};
        status = device.command(&destroy, sizeof(destroy), true);
        if (status == G2D_OK)
        {
            // Close can arrive before the last window reference retires. Only
            // another successful capture may start caching released textures.
            device.capture_reuse_enabled_ = false;
            device.retire_capture_spares();
        }
        const auto stats = device.transport_.stats();
        write_serial_fmt("render virtio: context=%u requests=%llu notifications=%llu batch_groups=%llu "
                         "batch_requests=%llu close_status=%d\n",
                         request->context, stats.requests, stats.notifications, stats.batch_groups,
                         stats.batch_requests, int(status));
        if (stats.render_waits)
            write_serial_fmt("render virtio wait: context=%u waits=%llu pci_status_reads=%llu sleeps=%llu\n",
                             request->context, stats.render_waits, stats.render_status_reads, stats.render_sleeps);
        break;
    }
    case GFX_RENDER_CAPS: {
        if (request->capset < 1 || request->capset > 2 || !request->data || !request->bytes) return G2D_INVALID;
        const auto &bounds = device.capset_bounds_[request->capset - 1];
        if (!bounds.bytes || request->capset_version > bounds.version) return G2D_INVALID;
        const uint32_t copied = request->bytes < bounds.bytes ? request->bytes : bounds.bytes;
        if (request->capset == 1 && request->capset_version == 1)
        {
            memcpy(request->data, device.capset(), copied);
            request->bytes = copied;
            return G2D_OK;
        }
        // Query the requested wire version, not a fabricated superset. A
        // larger Mesa structure retains its own defaults beyond host bytes.
        void *response = malloc(sizeof(Header) + bounds.bytes);
        if (!response) return G2D_NO_MEMORY;
        ResourceCommand get_caps{
            {0x109, 0, 0, 0, 0},
            request->capset, request->capset_version
        };
        status = device.rpc(&get_caps, sizeof(get_caps), 0x1103, response, sizeof(Header) + bounds.bytes);
        if (status == G2D_OK)
        {
            memcpy(request->data, static_cast<uint8_t *>(response) + sizeof(Header), copied);
            request->bytes = copied;
        }
        free(response);
        break;
    }
    case GFX_RENDER_CREATE: {
        if (device.next_resource_ == uint32_t(-1) || !request->pages || !request->page_count ||
            request->page_count > 16384) return G2D_INVALID;
        const auto &d = request->desc;
        struct MemoryEntry { uint64_t address; uint32_t bytes, padding; };
        const uint32_t bytes = sizeof(ResourceCommand) + request->page_count * sizeof(MemoryEntry);
        // The common Mesa vertex-buffer case is one 4 KiB page. Keep its
        // fixed-size wire packet on the stack; multi-page resources retain
        // the existing heap-backed packet and ABI layout.
        Attach inline_attach{};
        void *attach_storage = nullptr;
        ResourceCommand *attach = nullptr;
        if (request->page_count == 1)
        {
            inline_attach = {{0x106, 0, 0, 0, 0}, 0, 1, request->pages[0], 4096, 0};
            attach       = reinterpret_cast<ResourceCommand *>(&inline_attach);
        }
        else
        {
            attach_storage = malloc(bytes);
            if (!attach_storage) return G2D_NO_MEMORY;
            attach = static_cast<ResourceCommand *>(attach_storage);
            *attach = {{0x106, 0, 0, 0, 0}, 0, request->page_count};
            auto *entries = reinterpret_cast<MemoryEntry *>(attach + 1);
            for (uint32_t index = 0; index < request->page_count; ++index)
                entries[index] = {request->pages[index], 4096, 0};
        }
        request->resource = ++device.next_resource_;
        Create3D create{{0x204, 0, 0, 0, 0}, request->resource, d.target, d.format, d.bind, d.width, d.height,
                        d.depth, d.array_size, d.last_level, d.samples, d.flags, 0};
        attach->id = request->resource;
        ResourceCommand attach_context{{0x202, 0, 0, request->context, 0}, request->resource, 0};

        // Mesa creates a render resource in three ordered control requests.
        // Keep independent fences and replies, but publish all descriptors with
        // one doorbell so every 80-byte vertex buffer avoids two extra queue
        // wakeups and scheduler round trips. This is render-node only; the
        // desktop 2D path continues to use command() unchanged.
        if (device.next_fence_ > uint64_t(-1) - 3)
            status = G2D_DEVICE_LOST;
        else
        {
            Header replies[3]{};
            create.h.flags         = 1;
            create.h.fence         = ++device.next_fence_;
            attach->h.flags        = 1;
            attach->h.fence        = ++device.next_fence_;
            attach_context.h.flags = 1;
            attach_context.h.fence = ++device.next_fence_;
            const VirtioBatchRequest batch[] = {
                {&create, sizeof(create), &replies[0], sizeof(replies[0])},
                {attach, bytes, &replies[1], sizeof(replies[1])},
                {&attach_context, sizeof(attach_context), &replies[2], sizeof(replies[2])}
            };
            status = device.transport_.exchange_batchv(batch, 3);
            bool resource_created = false;
            if (status == G2D_OK)
            {
                for (uint32_t index = 0; index < 3; ++index)
                {
                    const Header &reply = replies[index];
                    const Header &sent  = index == 0 ? create.h : index == 1 ? attach->h : attach_context.h;
                    // Keep the resource ID after CREATE3D succeeds so the
                    // core can issue DETACH/UNREF when a later attachment is
                    // rejected.
                    if (index == 0 && reply.type == 0x1100 && (reply.flags & 1) && reply.fence == sent.fence)
                        resource_created = true;
                    if ((reply.flags & 1) && reply.fence == sent.fence && reply.type >= 0x1200 && reply.type <= 0x1205)
                    {
                        status = G2D_INVALID;
                        break;
                    }
                    if (reply.type != 0x1100 || !(reply.flags & 1) || reply.fence != sent.fence)
                    {
                        status = G2D_DEVICE_LOST;
                        break;
                    }
                }
            }
            if (!resource_created) request->resource = 0; // No acknowledged host resource exists to retire.
        }
        free(attach_storage);
        break;
    }
    case GFX_RENDER_BARRIER:
        // The existing executor has already retired every preceding request.
        // Admission above still checks online state and the device generation.
        return G2D_OK;
    case GFX_RENDER_ATTACH:
    case GFX_RENDER_DETACH:
    {
        if (!request->resource) return request->operation == GFX_RENDER_DETACH ? G2D_OK : G2D_INVALID;
        ResourceCommand binding{{request->operation == GFX_RENDER_ATTACH ? 0x202U : 0x203U,
                                  0, 0, request->context, 0}, request->resource, 0};
        status = device.command(&binding, sizeof(binding), true);
        // A failed create/attach can leave an unattached resource. Detaching
        // that association is harmless; global UNREF remains a separate proof.
        if (request->operation == GFX_RENDER_DETACH && status == G2D_INVALID) status = G2D_OK;
        break;
    }
    case GFX_RENDER_UNREF:
    case GFX_RENDER_DESTROY:
    {
        if (!request->resource) return G2D_OK;
        if (request->operation == GFX_RENDER_DESTROY)
        {
            ResourceCommand detach{{0x203, 0, 0, request->context, 0}, request->resource, 0};
            status = device.command(&detach, sizeof(detach), true);
            // A create may have failed before its producer context attachment.
            if (status != G2D_OK && status != G2D_INVALID) break;
        }
        status = device.detach_capture_source(request->resource);
        ResourceCommand unref{{0x102, 0, 0, 0, 0}, request->resource, 0};
        // The core can retire the backing only after global UNREF completes.
        if (status == G2D_OK) status = device.command(&unref, sizeof(unref), true);
        break;
    }
    case GFX_RENDER_TRANSFER:
    {
        const auto &b = request->box;
        Transfer3D transfer{{request->to_host ? 0x205U : 0x206U, 0, 0, request->context, 0},
                            b.x, b.y, b.z, b.width, b.height, b.depth, request->offset, request->resource,
                            request->level, request->stride, request->layer_stride};
        status = device.command(&transfer, sizeof(transfer), true);
        if (status == G2D_OK) __atomic_thread_fence(__ATOMIC_SEQ_CST);
        break;
    }
    case GFX_RENDER_SUBMIT:
    {
        if (!request->data || !request->bytes || (request->bytes & 3) || request->bytes > 16U * 1024 * 1024)
            return G2D_INVALID;
        const uint32_t bytes = sizeof(Submit3D) + request->bytes;
        auto *submit = static_cast<Submit3D *>(malloc(bytes));
        if (!submit) return G2D_NO_MEMORY;
        *submit = {{0x207, 0, 0, request->context, 0}, request->bytes, 0};
        memcpy(submit + 1, request->data, request->bytes);
        status = device.command(submit, bytes, true);
        free(submit);
        break;
    }
    default: return G2D_UNSUPPORTED;
    }
    // Preserve the shared driver's failure policy: failed rendering cannot be
    // replayed as 2D, and no new user work may enter an ambiguous transport.
    // Acknowledged reset is the only proof allowing attached frames to retire.
    if (status == G2D_DEVICE_LOST || status == G2D_TIMED_OUT) device.stop();
    return status;
}
} // namespace gpu
