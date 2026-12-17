#include <graphics/accel2d_display.h>

#include "internal.h"

G2DStatus g2d_install_driver(const G2DDriverDesc &desc, const G2DDriverOps &ops, void *context);
G2DStatus g2d_install_driver3(const G2DDriverDesc &desc, const G2DDriverOps3 &ops,
                              const G2DDisplayOps *display, void *context);
G2DStatus g2d_check_display_ops(const G2DDisplayOps *ops);
G2DStatus g2d_remove_driver(void *context);

namespace {
bool valid_capabilities(uint64_t capabilities)
{
    constexpr uint64_t allowed = G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE | G2D_CAP_PEEK_MASK;
    return capabilities && !(capabilities & ~allowed) &&
           (!(capabilities & G2D_CAP_PEEK_MASK) || (capabilities & G2D_CAP_COMPOSITE));
}
}

G2DStatus g2d_register_driver(const G2DDriverDesc *desc, const G2DDriverOps *ops, void *context)
{
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    if (!desc || !ops) return G2D_INVALID;
    if (desc->abi_version != G2D_DRIVER_ABI_VERSION || ops->abi_version != G2D_DRIVER_ABI_VERSION)
        return G2D_UNSUPPORTED;
    if (desc->struct_size < sizeof(G2DDriverDesc) || ops->struct_size < sizeof(G2DDriverOps) || !desc->name ||
        !valid_capabilities(desc->capabilities) ||
        !ops->query_op || !ops->create_surface || !ops->release_surface || !ops->upload || !ops->download ||
        !ops->submit || !ops->poll_fence || !ops->quiesce)
        return G2D_INVALID;
    G2DStatus status = g2d_runtime_start();
    return status == G2D_OK ? g2d_install_driver(*desc, *ops, context) : status;
}

G2DStatus g2d_unregister_driver(void *context)
{
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    return g2d_remove_driver(context);
}

G2DStatus g2d_register_driver3(const G2DDriverDesc *desc, const G2DDriverOps3 *ops, void *context)
{
    if (!g2d_platform_can_run()) return G2D_BAD_CONTEXT;
    if (!desc || !ops) return G2D_INVALID;
    if (desc->abi_version != G2D_DRIVER_ABI_VERSION_3 || ops->abi_version != G2D_DRIVER_ABI_VERSION_3)
        return G2D_UNSUPPORTED;
    constexpr uint32_t required_size = __builtin_offsetof(G2DDriverOps3, upload_region);
    if (desc->struct_size < sizeof(*desc) || ops->struct_size < required_size || !ops->submit_batch)
        return G2D_INVALID;
    const G2DDriverOps &single = ops->single;
    if (single.abi_version != G2D_DRIVER_ABI_VERSION) return G2D_UNSUPPORTED;
    if (single.struct_size < sizeof(single) || !desc->name || !valid_capabilities(desc->capabilities) ||
        !single.query_op ||
        !single.create_surface || !single.release_surface || !single.upload || !single.download || !single.submit ||
        !single.poll_fence || !single.quiesce)
        return G2D_INVALID;
    G2DDriverOps3 compatible{};
    compatible.abi_version  = ops->abi_version;
    compatible.struct_size  = ops->struct_size;
    compatible.single       = ops->single;
    compatible.submit_batch = ops->submit_batch;
    if (ops->struct_size >= __builtin_offsetof(G2DDriverOps3, upload_region) + sizeof(ops->upload_region))
        compatible.upload_region = ops->upload_region;
    if (ops->struct_size >= __builtin_offsetof(G2DDriverOps3, upload_regions) + sizeof(ops->upload_regions))
        compatible.upload_regions = ops->upload_regions;
    const auto *display = ops->struct_size >= sizeof(G2DDriverDisplayOps3)
                              ? reinterpret_cast<const G2DDriverDisplayOps3 *>(ops)->display : nullptr;
    if (display)
    {
        const G2DStatus status = g2d_check_display_ops(display);
        if (status != G2D_OK) return status;
    }
    G2DStatus status = g2d_runtime_start();
    return status == G2D_OK ? g2d_install_driver3(*desc, compatible, display, context) : status;
}
