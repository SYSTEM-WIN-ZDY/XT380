#include <errno.h>
#include <krlibc.h>
#include <syscall/xapi_user.h>
#include <task/pcb.h>
#include <ttf_font.h>

int64_t ttf_font_lifecycle_user(const XTextRequestV2 *request)
{
    tcb_t task  = get_current_task();
    pcb_t owner = task ? task->parent_group : nullptr;
    if (!owner || !owner->pagedir) return -ESRCH;
    page_directory_t   *image       = owner->pagedir;
    const XTextRequest &base        = request->base;
    const XTextStyle    empty_style = {};
    if (request->font_handle || base.flags || base.handle || base.x || base.y || base.clip_x || base.clip_y ||
        base.clip_width || base.clip_height || base.color || base.byte_offset ||
        memcmp(&base.style, &empty_style, sizeof(empty_style)))
        return -EINVAL;

    XTTF current = {}, empty = {};
    if (!base.result || !copy_from_user_pagedir(image, &current, (void *)base.result, sizeof(current))) return -EFAULT;
    if (base.operation == XTEXT_LOAD_FONT)
    {
        if (memcmp(&current, &empty, sizeof(current))) return -EBUSY;
        char name[64] = {};
        if (!base.text || base.text > (uint64_t)-1 - sizeof(name)) return -EFAULT;
        bool terminated = false;
        for (unsigned i = 0; i < sizeof(name); ++i)
        {
            if (!copy_from_user_pagedir(image, &name[i], (void *)(base.text + i), 1)) return -EFAULT;
            if (!name[i])
            {
                terminated = true;
                break;
            }
        }
        if (!terminated) return -ENAMETOOLONG;
        int result = ttf_font_load(owner, image, base.result, name, &current);
        if (result < 0) return result;
        if (owner->pagedir != image || !copy_to_user_pagedir(image, (void *)base.result, &current, sizeof(current)))
        {
            ttf_font_unload(owner, image, current.handle);
            return owner->pagedir != image ? -EAGAIN : -EFAULT;
        }
        return 0;
    }
    if (base.operation != XTEXT_UNLOAD_FONT || base.text) return -EINVAL;
    if (memcmp(&current, &empty, sizeof(current)) == 0) return 0;
    if (current.size != sizeof(current) || current.version != XTTF_VERSION || !current.handle || current.reserved)
        return -EBADF;
    int result = ttf_font_unload(owner, image, current.handle);
    if (result < 0) return result;
    // The storage belongs to the caller (including stack objects); only its fields are cleared.
    if (owner->pagedir != image) return -EAGAIN;
    return copy_to_user_pagedir(image, (void *)base.result, &empty, sizeof(empty)) ? 0 : -EFAULT;
}
