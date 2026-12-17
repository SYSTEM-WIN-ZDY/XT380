#include <clipboard.h>
#include <errno.h>
#include <graphics/clipboard.h>
#include <graphics/components/text_input_box.h>
#include <input_method.h>
#include <proto.hpp>
#include <ps2/keyboard.h>
#include <ps2/mouse.h>
#include <syscall/pxapi.h>
#include <syscall/xapi_user.h>
#include <user/user.h>

extern mouse_dec ms_dec;

namespace {

struct Registration
{
    WINDOWLS *window;
    uint32_t  profile, formats;
};

Registration registrations[512];
bool         swallowed[256];
SHEET       *key_sheet;
WINDOWLS    *drag_window;

static Registration *registration(WINDOWLS *window)
{
    for (Registration &item : registrations)
        if (item.window == window) return &item;
    return NULL;
}

static WINDOWLS *owned_window(uint64_t handle)
{
    tcb_t task = get_current_task();
    if (!task || !xwmii) return NULL;
    for (WINDOWLS *window = xwmii->start; window; window = window->next)
        if (window->ime_user_handle == handle && window->w_task && window->w_task->parent_group == task->parent_group)
            return window;
    return NULL;
}

static XClipResult paste(WINDOWLS *window, uint64_t control)
{
    if (!user_session_is_ready() || !window || !window->w_task || !window->w_task->parent_group ||
        window->type == XWIN_LOGIN)
        return -EACCES;
    // Application tasks retain credential snapshots, so session identity uses
    // the same UID policy as clipboard.cpp rather than object addresses.
    if (!current_user || !window->w_task->user_info ||
        user_uid(window->w_task->user_info) != user_uid(current_user)) return -EACCES;
    if (ms_dec.sht_now != window->w_sheet) return -EACCES;
    pcb_t         owner  = window->w_task->parent_group;
    Registration *item   = registration(window);
    uint64_t      native = text_input_box_ime_context(window->w_sheet, NULL, NULL);
    if (!control) control = native;
    if (control && control != native && !item) return -ENOENT;
    uint32_t formats = control && control == native ? XCLIP_FORMAT_BIT(XCLIP_TEXT) : item ? item->formats : 0;
    if (!formats) return -EOPNOTSUPP;
    XClipResult id = clipboard_begin_paste(owner, window->ime_user_handle, control, formats);
    if (id < 0) return id;
    if (native && control == native)
    {
        XClipInfo   info;
        XClipResult result = clipboard_info(owner, (uint64_t)id, &info);
        if (result == 0)
        {
            uint64_t bytes = info.entries[0].bytes;
            char    *text  = (char *)malloc((size_t)bytes + 1);
            if (!text)
                result = -ENOMEM;
            else
            {
                result = clipboard_read(owner, (uint64_t)id, XCLIP_TEXT, text, bytes, false);
                if (result >= 0) result = text_input_box_paste(window->w_sheet, control, text, (size_t)result);
                free(text);
            }
        }
        clipboard_finish(owner, (uint64_t)id, 0);
        return result;
    }
    if (!window->WinMPf || window->w_task->message_pipe_write_fd < 0)
    {
        clipboard_finish(owner, (uint64_t)id, 0);
        return -ENOTCONN;
    }
    do_message_unfiltered(MSG_PASTE, (uint64_t)id, control, window->WinMPf, window->w_task);
    return id;
}

} // namespace

bool graphics_clipboard_key(WINDOWLS *window, const ImeRawKey &event)
{
    if (!window->w_task || !current_user || !window->w_task->user_info ||
        user_uid(window->w_task->user_info) != user_uid(current_user)) return false;
    if (key_sheet != window->w_sheet)
    {
        memset(swallowed, 0, sizeof(swallowed));
        key_sheet = window->w_sheet;
    }
    uint64_t key = event.value;
    if (key >= 256) return false;
    if (event.type == MSG_KEYUP && swallowed[key])
    {
        swallowed[key] = false;
        return true;
    }
    if (event.type != MSG_KEYDOWN || !user_session_is_ready() || window->type == XWIN_LOGIN) return false;
    if (swallowed[key]) return true;
    bool ctrl  = (event.modifiers & XIME_MOD_CTRL) != 0;
    bool shift = (event.modifiers & XIME_MOD_SHIFT) != 0;
    if (event.modifiers & (XIME_MOD_ALT | XIME_MOD_WIN)) return false;
    uint64_t      native = text_input_box_ime_context(window->w_sheet, NULL, NULL);
    Registration *item   = registration(window);
    if (!native && !item) return false;
    if (key >= 'A' && key <= 'Z') key += 'a' - 'A';
    bool     terminal  = !native && item && item->profile == XCLIP_TERMINAL;
    unsigned operation = 0;
    bool     is_paste  = false;
    if (ctrl && shift == terminal)
    {
        if (key == 'c') operation = XCLIP_EDIT_COPY;
        if (key == 'x' && !terminal) operation = XCLIP_EDIT_CUT;
        if (key == 'a' && !terminal) operation = XCLIP_EDIT_SELECT_ALL;
        if (key == 'v') is_paste = true;
    }
    if (!terminal && ctrl && key == KEY_INSERT) operation = XCLIP_EDIT_COPY;
    if (!terminal && !ctrl && shift && key == KEY_INSERT) is_paste = true;
    if (!terminal && !ctrl && shift && key == KEY_DELETE) operation = XCLIP_EDIT_CUT;
    if (operation || is_paste)
    {
        swallowed[event.value] = true;
        ime_reset_input();
        if (is_paste)
            paste(window, native);
        else if (native)
            text_input_box_edit(window->w_sheet, operation, (window->ime_context_flags & XIME_CONTEXT_PASSWORD) != 0);
        else
        {
            XClipResult id =
                clipboard_begin_paste(window->w_task->parent_group, window->ime_user_handle, window->ime_control, 0);
            if (id > 0) do_message_unfiltered(MSG_EDIT, operation, (uint64_t)id, window->WinMPf, window->w_task);
        }
        return true;
    }
    if (native && shift && !ctrl && (key == KEY_LEFT || key == KEY_RIGHT || key == KEY_HOME || key == KEY_END))
    {
        // A selection chord ends preedit and must not look like a standalone
        // Shift tap if Shift is released before the navigation key.
        ime_reset_input();
        process_text_input_box_key_event(window->w_sheet, event.type, key, event.modifiers);
        return true;
    }
    return false;
}

XClipResult graphics_clipboard_syscall(uint64_t operation, uint64_t handle, uint64_t a, uint64_t b, uint64_t c)
{
    window_lifetime_lock();
    WINDOWLS   *window = owned_window(handle);
    XClipResult result = -ENOENT;
    if (window && operation == XCLIP_GUI_ATTACH)
    {
        if ((a != XCLIP_STANDARD && a != XCLIP_TERMINAL) || !b || (b & ~(uint64_t)XCLIP_ALL_FORMATS))
            result = -EINVAL;
        else
        {
            Registration *item = registration(window);
            if (!item)
                for (Registration &slot : registrations)
                    if (!slot.window)
                    {
                        item = &slot;
                        break;
                    }
            if (!item)
                result = -EAGAIN;
            else
            {
                *item  = {window, (uint32_t)a, (uint32_t)b};
                result = 0;
            }
        }
    }
    else if (window && operation == XCLIP_GUI_PASTE)
        result = paste(window, a);
    else if (window && operation == XCLIP_GUI_SELECTION)
    {
        XTextSelection selection = {};
        if (c > 1)
            result = -EINVAL;
        else if (c && !copy_from_user_pagedir(xapi_current_pagedir(), &selection, (void *)b, sizeof(selection)))
            result = -EFAULT;
        else
        {
            result = text_input_box_selection(window->w_sheet, a, &selection, c != 0);
            if (result == 0 && !c &&
                !copy_to_user_pagedir(xapi_current_pagedir(), (void *)b, &selection, sizeof(selection)))
                result = -EFAULT;
        }
    }
    else if (window && operation == XCLIP_GUI_TEXT_FLAGS)
        result = b > 0xffffffffULL ? -EINVAL : text_input_box_flags(window->w_sheet, a, (uint32_t)b);
    window_lifetime_unlock();
    return result;
}

void graphics_clipboard_forget_window(WINDOWLS *window)
{
    Registration *item = registration(window);
    if (item) *item = {};
    if (drag_window == window) drag_window = NULL;
    if (key_sheet == window->w_sheet)
    {
        key_sheet = NULL;
        memset(swallowed, 0, sizeof(swallowed));
    }
    if (window->w_task) clipboard_cancel_window(window->w_task->parent_group, window->ime_user_handle);
}

void graphics_clipboard_pointer(uint32_t action, int x, int y)
{
    window_lifetime_lock();
    WINDOWLS *window = action == 0 ? sht_found_win(xwmii, sht_img, ms_dec.sht_now) : drag_window;
    if (window && window_contains(xwmii, window))
    {
        bool handled =
            text_input_box_pointer(window->w_sheet, action, x - window->w_sheet->bx, y - window->w_sheet->by);
        if (action == 0) drag_window = handled ? window : NULL;
    }
    if (action == 2) drag_window = NULL;
    window_lifetime_unlock();
}
