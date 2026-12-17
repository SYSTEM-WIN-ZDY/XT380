#include <graphics/animation.h>
#include <errno.h>
#include <syscall/xapi_user.h>
#include <proto.hpp>

namespace
{

static pcb_t animation_caller()
{
    tcb_t task = get_current_task();
    return task ? task->parent_group : NULL;
}

// Resolve only registered handles. Never dereference the application's numeric
// window handle as a kernel pointer, even when its value is in the kernel range.
static WINDOWLS *find_owned_window(pcb_t owner, uint64_t handle, XAnimResult *result)
{
    *result = -ENOENT;
    for (WINDOWLS *window = xwmii->start; window; window = window->next)
    {
        if (!handle || window->ime_user_handle != handle) continue;
        *result = -EPERM;
        if (window->w_task && window->w_task->parent_group == owner)
        {
            *result = 0;
            return window;
        }
        return NULL;
    }
    return NULL;
}

} // namespace

XAnimResult graphics_animation_start_user(uint64_t address, uint64_t output)
{
    pcb_t owner = animation_caller();
    if (!owner) return -ESRCH;
    if (!xwmii || !sht_img) return -ENODEV;
    XAnimDesc description = {};
    if (!copy_from_user_pagedir(owner->pagedir, &description, (void *)address, sizeof(description)) ||
        !output || !user_range_mapped(owner->pagedir, (void *)output, sizeof(XAnimHandle)))
        return -EFAULT;

    window_lifetime_lock();
    XAnimResult result = 0;
    WINDOWLS *window = find_owned_window(owner, description.window, &result);
    XAnimHandle handle = 0;
    if (window) result = graphics_animation_start(owner, window, description, &handle);
    if (result == 0 && !copy_to_user_pagedir(owner->pagedir, (void *)output, &handle, sizeof(handle)))
    {
        // The compositor cannot activate the reserved entry until this lifetime
        // lock is released. A failed copy therefore cannot move/cancel a window.
        graphics_animation_release(owner, handle);
        result = -EFAULT;
    }
    window_lifetime_unlock();
    return result;
}

XAnimResult graphics_animation_control_user(uint64_t handle, uint64_t operation)
{
    pcb_t owner = animation_caller();
    if (!owner) return -ESRCH;
    if (operation > 0xffffffffULL) return -EINVAL;
    window_lifetime_lock();
    XAnimResult result = graphics_animation_control(owner, handle, (XAnimU32)operation);
    window_lifetime_unlock();
    return result;
}

XAnimResult graphics_animation_query_user(uint64_t handle, uint64_t output)
{
    pcb_t owner = animation_caller();
    if (!owner) return -ESRCH;
    XAnimSnapshot snapshot = {};
    // Validate the caller's extensible record header without reading unused
    // output fields or acknowledging a notification before a successful copy.
    XAnimU32 header[2];
    if (!copy_from_user_pagedir(owner->pagedir, header, (void *)output, sizeof(header))) return -EFAULT;
    if (header[0] != sizeof(snapshot) || header[1] != XANIM_ABI_VERSION) return -EINVAL;

    window_lifetime_lock();
    XAnimResult result = graphics_animation_query(owner, handle, &snapshot);
    if (result == 0)
    {
        if (!copy_to_user_pagedir(owner->pagedir, (void *)output, &snapshot, sizeof(snapshot))) result = -EFAULT;
        else graphics_animation_acknowledge(owner, handle, snapshot.sequence);
    }
    window_lifetime_unlock();
    return result;
}

XAnimResult graphics_animation_release_user(uint64_t handle)
{
    pcb_t owner = animation_caller();
    if (!owner) return -ESRCH;
    window_lifetime_lock();
    XAnimResult result = graphics_animation_release(owner, handle);
    window_lifetime_unlock();
    return result;
}
