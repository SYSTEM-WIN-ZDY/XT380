#pragma once

#include <graphics/ime.h>
#include <xclipboard.h>

// Key routing is called by the GUI worker with window_lifetime_lock held.
bool        graphics_clipboard_key(WINDOWLS *window, const ImeRawKey &event);
XClipResult graphics_clipboard_syscall(uint64_t operation, uint64_t window, uint64_t a, uint64_t b, uint64_t c);
void        graphics_clipboard_forget_window(WINDOWLS *window);
void        graphics_clipboard_pointer(uint32_t action, int x, int y);
