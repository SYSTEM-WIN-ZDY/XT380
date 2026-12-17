#pragma once

#include <task/pcb.h>
#include <xclipboard.h>

// Only the product GUI calls these trusted entry points. Payload operations,
// user copies and reclamation must run with scheduling enabled, outside GUI spin locks.
XClipResult clipboard_publish(const XClipOffer &offer, bool from_user);
XClipResult clipboard_set_text(const char *text, uint64_t bytes);
XClipResult clipboard_begin_paste(pcb_t owner, uint64_t window, uint64_t control, uint32_t formats);
XClipResult clipboard_info(pcb_t owner, uint64_t paste, XClipInfo *info);
XClipResult clipboard_read(pcb_t owner, uint64_t paste, uint32_t format, void *buffer, uint64_t capacity, bool to_user);
XClipResult clipboard_finish(pcb_t owner, uint64_t paste, uint32_t result);
void        clipboard_cancel_window(pcb_t owner, uint64_t window);
void        clipboard_process_exit(pcb_t owner);
void        clipboard_reset_session();
void        clipboard_expire();
XClipResult clipboard_syscall(uint64_t operation, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
