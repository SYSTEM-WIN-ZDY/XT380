// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../../include/graphics/render_image.h"
#include <stdint.h>
#include <string.h>

namespace x11render
{
enum class Request { Automatic, SharedMemory, Glx };
enum class Mode { SharedMemory, Virgl, Unavailable };

inline bool parse(int argc, char **argv, Request &request)
{
    request = Request::Automatic;
    if (argc == 1) return true;
    if (argc != 2) return false;
    if (!strcmp(argv[1], "--glx")) request = Request::Glx;
    else if (!strcmp(argv[1], "--shm")) request = Request::SharedMemory;
    else return false;
    return true;
}

template <class Host> bool profile_available(Host &host)
{
    const char *paths[] = {"/usr/lib/libGLX_mesa.so.0", "/usr/lib/libEGL_mesa.so.0",
                           "/usr/lib/libgbm.so.1", "/usr/lib/dri/virtio_gpu_dri.so",
                           "/usr/lib/libGL.so.1", "/usr/lib/libGLX.so.0",
                           "/usr/lib/libxcb-glx.so.0", "/usr/lib/libXext.so.6"};
    for (const char *path : paths)
        if (!host.readable(path)) return false;
    return true;
}

template <class Host> bool device_available(Host &host)
{
    int fd = host.open_render();
    if (fd < 0) return false;
    // DRM VERSION identifies the provider before selecting the VirtIO Mesa
    // driver. An unrelated future Intel render node must never select VirGL.
    struct Version
    {
        int32_t major, minor, patch, padding;
        uint64_t name_bytes, name, date_bytes, date, description_bytes, description;
    } version = {};
    static_assert(sizeof(Version) == 64, "DRM VERSION x86_64 ABI");
    char name[32] = {};
    version.name_bytes = sizeof(name);
    version.name = uint64_t(name);
    bool supported = host.ioctl(fd, 0xc0406400U, &version) == 0 && version.name_bytes == 10 &&
                     !memcmp(name, "virtio_gpu", 10);
    GfxRenderImage image = {};
    image.version = GFX_RENDER_IMAGE_VERSION;
    // ENOENT for handle zero proves the import metadata query exists.
    supported = supported && host.ioctl(fd, GFX_RENDER_IMAGE_QUERY, &image) == -2;
    host.close(fd);
    return supported;
}

template <class Host> Mode select(Request request, Host &host)
{
    if (request == Request::SharedMemory) return Mode::SharedMemory;
    if (profile_available(host))
    {
        // Device publication is asynchronous. Auto has a short first-start
        // grace period; explicit diagnostics retain the existing ten seconds.
        unsigned attempts = request == Request::Glx ? 500U : 50U;
        for (unsigned attempt = 0; attempt < attempts; ++attempt)
        {
            if (device_available(host)) return Mode::Virgl;
            if (attempt + 1 < attempts) host.sleep(20);
        }
    }
    return request == Request::Glx ? Mode::Unavailable : Mode::SharedMemory;
}
} // namespace x11render
