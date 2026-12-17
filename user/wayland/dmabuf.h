// SPDX-License-Identifier: Apache-2.0
#pragma once

// Included by the native adapter after its syscall helpers. GPU operations
// happen on the Wayland event-loop thread, outside all desktop spin locks.
namespace native_dmabuf {
struct Image
{
    int            fd, prime_fd;
    GfxRenderImage info;
    void          *mapping;
    bool           inverted, direct;
    uint32_t       format, capture_handle, capture_resource, source_resource;
};

struct Capture
{
    int fd;
    uint32_t width, height;
};

// Imports and presentation run on this service's event-loop thread.
// Overlapping GPU-only images share a render descriptor. The last image
// closes it, even when the service keeps listening for another client.
int      capture_fd = -1;
unsigned direct_images;
bool     prime_query_unavailable;
bool     reported_direct_import;
bool     reported_opaque_view;

int open_render()
{
    return int(call(SYS_OPEN, uint64_t("/dev/dri/renderD128"), 2 | 02000000));
}

int capture_render()
{
    if (capture_fd < 0) capture_fd = open_render();
    return capture_fd;
}

void close_capture_render()
{
    if (capture_fd >= 0) close_fd(nullptr, capture_fd);
    capture_fd = -1;
}

bool window_capture_available()
{
    return call(XAPI_WINDOW_GPU_IMAGE, XWINDOW_GPU_QUERY, 0) == XWINDOW_GPU_VERSION;
}

bool query_prime(int fd, GfxRenderImage &info)
{
    int render = capture_render();
    if (render < 0) return false;
    GfxRenderPrimeImage query{};
    query.prime_fd = fd;
    query.image.version = GFX_RENDER_IMAGE_VERSION;
    int64_t status = call(SYS_IOCTL, render, GFX_RENDER_PRIME_IMAGE_QUERY, uint64_t(&query));
    if (status == -ENOTTY || status == -ENOSYS) prime_query_unavailable = true;
    if (status)
    {
        if (!direct_images || prime_query_unavailable || status == -EIO || status == -ENODEV)
            close_capture_render();
        return false;
    }
    info = query.image;
    return true;
}

void release_capture(void *, void *opaque)
{
    auto *capture = static_cast<Capture *>(opaque);
    if (!capture) return;
    if (capture->fd >= 0) close_fd(nullptr, capture->fd);
    free(capture);
}

void *capture(void *, void *opaque)
{
    auto *image = static_cast<Image *>(opaque);
    if (image->prime_fd < 0 || !window_capture_available()) return nullptr;
    const bool shared = image->fd < 0;
    int fd = shared ? capture_render() : image->fd;
    if (fd < 0) return nullptr;
    auto *result = static_cast<Capture *>(calloc(1, sizeof(Capture)));
    if (!result) return nullptr;
    uint32_t flags = image->inverted ? GFX_RENDER_CAPTURE_Y_INVERTED : 0U;
    if (image->format != image->info.format) flags |= GFX_RENDER_CAPTURE_FORCE_OPAQUE;
    GfxRenderCapture request{GFX_RENDER_CAPTURE_VERSION, flags, image->prime_fd, -1, 0, 0, 0, 0};
    int64_t status = call(SYS_IOCTL, fd, GFX_RENDER_IMAGE_CAPTURE, uint64_t(&request));
    if (status)
    {
        if (shared && (status == -EIO || status == -ENODEV)) close_capture_render();
        free(result);
        return nullptr;
    }
    *result = {request.image_fd, request.width, request.height};
    return result;
}

bool read_capture(void *opaque, uint8_t *pixels)
{
    auto *capture = static_cast<Capture *>(opaque);
    XWindowGpuRead request{XWINDOW_GPU_VERSION, 0, capture->fd, 0, uint64_t(pixels), capture->width, capture->height};
    return !call(XAPI_WINDOW_GPU_IMAGE, XWINDOW_GPU_READ, uint64_t(&request));
}

bool available()
{
    int fd = open_render();
    if (fd < 0) return false;
    GfxRenderImage info = {};
    info.version        = GFX_RENDER_IMAGE_VERSION;
    int64_t result      = call(SYS_IOCTL, fd, GFX_RENDER_IMAGE_QUERY, uint64_t(&info));
    close_fd(nullptr, fd);
    return result == -2; // ENOENT for handle zero proves the metadata query exists.
}

void release_snapshot(Image &image)
{
    if (image.mapping)
        call(SYS_MUNMAP, uint64_t(image.mapping), uint64_t(image.info.stride) * image.info.height);
    if (image.fd >= 0) close_fd(nullptr, image.fd);
    image.fd = -1;
    image.mapping = nullptr;
    image.capture_handle = image.capture_resource = image.source_resource = 0;
}

void destroy(void *, void *opaque)
{
    auto *image = static_cast<Image *>(opaque);
    release_snapshot(*image);
    if (image->prime_fd >= 0) close_fd(nullptr, image->prime_fd);
    if (image->direct && !--direct_images) close_capture_render();
    free(image);
}

bool matches_dmabuf(const GfxRenderImage &i, const xjwayland::Dmabuf &d)
{
    // Mesa can export an alpha-capable allocation as the same byte order
    // with no alpha channel. Accept that opaque view with the original pitch.
    const bool compatible = i.format == d.format ||
                            (i.format == GFX_RENDER_IMAGE_ARGB8888 && d.format == GFX_RENDER_IMAGE_XRGB8888) ||
                            (i.format == GFX_RENDER_IMAGE_ABGR8888 && d.format == GFX_RENDER_IMAGE_XBGR8888);
    return i.version == GFX_RENDER_IMAGE_VERSION &&
           (i.format == GFX_RENDER_IMAGE_ARGB8888 || i.format == GFX_RENDER_IMAGE_XRGB8888 ||
            i.format == GFX_RENDER_IMAGE_ABGR8888 || i.format == GFX_RENDER_IMAGE_XBGR8888) &&
           i.width == d.width && i.height == d.height && i.stride == d.stride && compatible &&
           i.modifier == d.modifier && !d.offset && !(d.flags & ~1U) && !(i.flags & ~GFX_RENDER_IMAGE_STAGING) &&
           ((i.flags & GFX_RENDER_IMAGE_STAGING) || uint64_t(i.stride) * i.height <= i.bytes);
}

bool prepare_snapshot(Image *image, int fd, const xjwayland::Dmabuf &d)
{
    image->fd = open_render();
    GfxRenderImage i{};
    struct
    {
        uint32_t handle, flags;
        int32_t  fd;
    } prime             = {0, 0, fd};
    bool ok    = image->fd >= 0 && !call(SYS_IOCTL, image->fd, 0xc00c642eU, uint64_t(&prime));
    i.version  = GFX_RENDER_IMAGE_VERSION;
    i.handle   = prime.handle;
    ok         = ok && !call(SYS_IOCTL, image->fd, GFX_RENDER_IMAGE_QUERY, uint64_t(&i)) && matches_dmabuf(i, d);
    if (ok && (i.flags & GFX_RENDER_IMAGE_STAGING))
    {
        // The exported texture can have only one byte of guest backing. Keep
        // a private GPU texture with complete backing for the captured frame;
        // never interpret the producer's placeholder allocation as CPU pixels.
        const bool bgra = i.format == GFX_RENDER_IMAGE_ARGB8888 || i.format == GFX_RENDER_IMAGE_XRGB8888;
        const bool opaque_alpha = i.format == GFX_RENDER_IMAGE_XRGB8888 || i.format == GFX_RENDER_IMAGE_XBGR8888;
        struct
        {
            uint32_t handle, resource, bytes, blob;
        } info                 = {i.handle, 0, 0, 0};
        ok                     = ok && !call(SYS_IOCTL, image->fd, 0xc0106445U, uint64_t(&info));
        image->source_resource = info.resource;
        uint32_t size          = i.stride * i.height;
        struct
        {
            uint32_t target, format, bind, width, height, depth, arrays, level, samples, flags;
            uint32_t handle, resource, bytes, stride;
        } create = {2, bgra ? (opaque_alpha ? 2U : 1U) : (opaque_alpha ? 134U : 67U), 10,
                    i.width, i.height, 1, 1, 0, 0, 0, 0, 0, size, i.stride};
        ok                      = ok && !call(SYS_IOCTL, image->fd, 0xc0386444U, uint64_t(&create));
        image->capture_handle   = create.handle;
        image->capture_resource = create.resource;
    }
    struct
    {
        uint64_t offset;
        uint32_t handle, padding;
    } map = {0, image->capture_handle ? image->capture_handle : prime.handle, 0};
    ok    = ok && !call(SYS_IOCTL, image->fd, 0xc0106441U, uint64_t(&map));
    if (ok)
    {
        int64_t address = call(SYS_MMAP, 0, uint64_t(i.stride) * i.height, 1, 1, image->fd, map.offset);
        ok              = address > 0;
        if (ok) image->mapping = reinterpret_cast<void *>(address);
    }
    if (!ok)
    {
        release_snapshot(*image);
        return false;
    }
    image->info = i;
    return true;
}

void *import(void *, int fd, const xjwayland::Dmabuf &d)
{
    auto *image = static_cast<Image *>(calloc(1, sizeof(Image)));
    if (!image) return nullptr;
    image->fd = image->prime_fd = -1;
    image->inverted = d.flags & 1U;
    image->format = d.format;
    const bool try_direct = !prime_query_unavailable && window_capture_available();
    if (try_direct) image->prime_fd = int(call(SYS_DUP, fd));
    image->direct = image->prime_fd >= 0 && query_prime(image->prime_fd, image->info);
    if (image->direct) ++direct_images;
    if (!(image->direct ? matches_dmabuf(image->info, d) : prepare_snapshot(image, fd, d)))
    {
        char message[160];
        snprintf(message, sizeof(message), "WAYLAND_DMABUF_REJECT image=%ux%u stride=%u format=%x actual=%x\n",
                 d.width, d.height, d.stride, d.format, image->info.format);
        serial(message);
        destroy(nullptr, image);
        return nullptr;
    }
    // Old kernels and windows without GPU publication still use the same
    // staging path. A duplicate is optional for these CPU-capable images.
    if (!try_direct) image->prime_fd = int(call(SYS_DUP, fd));
    if (image->format != image->info.format && !reported_opaque_view)
    {
        char message[96];
        snprintf(message, sizeof(message), "WAYLAND_DMABUF_OPAQUE_VIEW format=%x storage=%x\n",
                 image->format, image->info.format);
        serial(message);
        reported_opaque_view = true;
    }
    if (image->direct && !reported_direct_import)
    {
        serial("WAYLAND_DMABUF_PRIME_CAPTURE\n");
        reported_direct_import = true;
    }
    serial("WAYLAND_DMABUF_IMPORT implicit-rgba8 snapshot\n");
    return image;
}

bool snapshot(void *, void *opaque, uint8_t *pixels)
{
    auto *image = static_cast<Image *>(opaque);
    if (!image->mapping)
    {
        const auto &i = image->info;
        const xjwayland::Dmabuf description{i.width, i.height, i.stride, 0, image->format,
                                            uint32_t(image->inverted), i.modifier};
        if (!prepare_snapshot(image, image->prime_fd, description)) return false;
    }
    const auto &i = image->info;
    struct
    {
        uint32_t handle, flags;
    } wait = {i.handle, 0};
    // The queue barrier covers submitted producer work, including other
    // contexts. The fenced transfer completes before we touch its staging RAM.
    if (call(SYS_IOCTL, image->fd, 0xc0086448U, uint64_t(&wait))) return false;
    if (image->capture_handle)
    {
        // RESOURCE_COPY_REGION (opcode 17, 13 payload words). Both resources
        // are retained by this context through the real SUBMIT completion
        // fence. Subsequent readback only touches our private capture texture.
        uint32_t commands[] = {(13U << 16) | 17U, image->capture_resource, 0, 0, 0, 0,
                               image->source_resource, 0, 0, 0, 0, i.width, i.height, 1};
        uint32_t handles[]  = {i.handle, image->capture_handle};
        struct
        {
            uint32_t flags, bytes;
            uint64_t commands, handles;
            uint32_t count;
            int32_t  fence;
        } submit = {0, sizeof(commands), uint64_t(commands), uint64_t(handles), 2, -1};
        if (call(SYS_IOCTL, image->fd, 0xc0206442U, uint64_t(&submit))) return false;
    }
    {
        struct
        {
            uint32_t handle, x, y, z, width, height, depth, level, offset, stride, layer_stride;
        } transfer = {image->capture_handle ? image->capture_handle : i.handle,
                      0, 0, 0, i.width, i.height, 1, 0, 0, i.stride, i.stride * i.height};
        if (call(SYS_IOCTL, image->fd, 0xc02c6446U, uint64_t(&transfer))) return false;
    }
    for (uint32_t y = 0; y < i.height; ++y)
    {
        uint32_t    row    = image->inverted ? i.height - 1 - y : y;
        const auto *source = static_cast<const uint8_t *>(image->mapping) + size_t(row) * i.stride;
        auto       *target = pixels + size_t(y) * i.width * 4;
        const bool bgra = i.format == GFX_RENDER_IMAGE_ARGB8888 || i.format == GFX_RENDER_IMAGE_XRGB8888;
        const bool opaque_alpha = image->format == GFX_RENDER_IMAGE_XRGB8888 ||
                                  image->format == GFX_RENDER_IMAGE_XBGR8888;
        if (bgra && !opaque_alpha)
            memcpy(target, source, i.width * 4);
        else
            for (uint32_t x = 0; x < i.width; ++x)
            {
                target[x * 4]     = source[x * 4 + (bgra ? 0 : 2)];
                target[x * 4 + 1] = source[x * 4 + 1];
                target[x * 4 + 2] = source[x * 4 + (bgra ? 2 : 0)];
                target[x * 4 + 3] = opaque_alpha ? 255 : source[x * 4 + 3];
            }
    }
    return true;
}

const xjwayland::DmabufBackend backend = {import, snapshot, destroy, capture, release_capture};
} // namespace native_dmabuf
