#pragma once

#include <cassert>
#include <cstring>
#include <graphics/accel2d_driver3.h>
#include <vector>

// Private device pixels and controllable completion exercise the production
// queue's reservations/readbacks; this adapter makes no timing claims.
struct GraphicsDelayedDevice
{
    struct Surface
    {
        G2DSurfaceView       view{};
        std::vector<uint8_t> pixels;
    };
    bool                      complete{}, fail_download{}, active{};
    bool                      reject_peek_resolve{};
    int32_t                   reject_fill_x{-1}, reject_blit_x{-1};
    unsigned                  live{}, batches{}, executed{}, quiesces{}, downloads{};
    const G2DDriverOperation *commands{};
    uint32_t                  count{};
    G2DDriverFence            ticket{};

    static GraphicsDelayedDevice &self(void *context)
    {
        return *static_cast<GraphicsDelayedDevice *>(context);
    }

    static G2DStatus query(void *context, const G2DCommand *command)
    {
        const auto &device = self(context);
        if (device.reject_fill_x >= 0 && command->type == G2D_OP_FILL && command->rect.x == device.reject_fill_x)
            return G2D_UNSUPPORTED;
        if (device.reject_blit_x >= 0 && command->type == G2D_OP_BLIT && command->dst_x == device.reject_blit_x)
            return G2D_UNSUPPORTED;
        if (device.reject_peek_resolve && command->type == G2D_OP_COMPOSITE &&
            command->mode == G2D_BLEND_LEGACY_PEEK_RESOLVE)
            return G2D_UNSUPPORTED;
        return G2D_OK;
    }

    static G2DStatus create(void *context, const G2DSurfaceDesc *desc, void **object)
    {
        auto *surface = new Surface;
        surface->pixels.resize(desc->stride_bytes * desc->height);
        surface->view = {*desc, surface->pixels.data(), surface->pixels.size(), G2D_ACCESS_READ_WRITE};
        ++self(context).live;
        *object = surface;
        return G2D_OK;
    }

    static void release(void *context, void *object)
    {
        assert(!self(context).active && self(context).live);
        --self(context).live;
        delete static_cast<Surface *>(object);
    }

    static G2DStatus upload(void *context, void *object, const G2DSurfaceView *view)
    {
        assert(!self(context).active);
        auto &target = static_cast<Surface *>(object)->view;
        assert(target.pixels != view->pixels);
        const G2DRect area{0, 0, view->desc.width, view->desc.height};
        return g2d_blit(&target, 0, 0, view, &area, G2D_COPY_RGBA, 0);
    }

    static G2DStatus download(void *context, void *object, const G2DRect *area, G2DSurfaceView *view)
    {
        auto &device = self(context);
        assert(!device.active);
        ++device.downloads;
        if (device.fail_download)
        {
            std::memset(view->pixels, 0xb7, view->bytes / 2);
            return G2D_DEVICE_LOST;
        }
        return g2d_blit(view, 0, 0, &static_cast<Surface *>(object)->view, area, G2D_COPY_RGBA, 0);
    }

    static G2DStatus batch(void *context, const G2DDriverOperation *commands, uint32_t count, G2DDriverFence ticket)
    {
        auto &device = self(context);
        assert(!device.active && count && ticket.sequence && ticket.device_generation);
        device.commands = commands;
        device.count    = count;
        device.ticket   = ticket;
        device.active   = true;
        ++device.batches;
        return G2D_PENDING;
    }

    static G2DStatus submit(void *context, const G2DDriverOperation *command, G2DDriverFence ticket)
    {
        return batch(context, command, 1, ticket);
    }

    static G2DStatus poll(void *context, G2DDriverFence ticket)
    {
        auto &device = self(context);
        assert(device.active && ticket.device_generation == device.ticket.device_generation &&
               ticket.sequence == device.ticket.sequence);
        if (!device.complete) return G2D_PENDING;
        for (uint32_t i = 0; i < device.count; ++i)
        {
            const auto  &command = device.commands[i];
            G2DOperation operation{command.type,
                                   command.mode,
                                   &static_cast<Surface *>(command.dst)->view,
                                   command.src ? &static_cast<Surface *>(command.src)->view : nullptr,
                                   command.rect,
                                   command.dst_x,
                                   command.dst_y,
                                   command.color,
                                   command.alpha_threshold};
            assert(g2d_execute(&operation) == G2D_OK);
            ++device.executed;
        }
        device.active   = false;
        device.commands = nullptr;
        return G2D_OK;
    }

    static G2DStatus quiesce(void *context)
    {
        auto &device    = self(context);
        device.active   = false;
        device.commands = nullptr;
        ++device.quiesces;
        return G2D_OK;
    }

    void install(uint64_t capabilities = G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE,
                 decltype(G2DDriverOps3::upload_regions) upload_regions = nullptr)
    {
        const G2DDriverDesc desc{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverDesc), "delayed-test-device", capabilities};
        const G2DDriverOps3 ops{
            G2D_DRIVER_ABI_VERSION_3,
            sizeof(G2DDriverOps3),
            {G2D_DRIVER_ABI_VERSION, sizeof(G2DDriverOps), query, create, release, upload, download, submit, poll,
                             quiesce},
            batch,
            nullptr,
            upload_regions
        };
        assert(g2d_register_driver3(&desc, &ops, this) == G2D_OK);
    }

    void remove()
    {
        assert(g2d_unregister_driver(this) == G2D_OK);
        assert(!active && !live);
    }
};
