#pragma once

#include <graphics/sheet.h>

using TaskDockIcon = uint64_t;

struct TaskDockIconStats
{
    uint64_t reads, hits, decodes, failures, evictions, longest_decode_ns;
};

// Reads are authorized in the caller's context. The decoder receives immutable
// bytes only, never a process pointer or a path to reopen with kernel rights.
TaskDockIcon prepare_task_dock_icon(const char *path);
void retain_task_dock_icon(TaskDockIcon icon);
void release_task_dock_icon(TaskDockIcon icon);
// The caller must retain the generation while using the returned immutable pixels.
const SHEET_BUFFER *task_dock_icon_pixels(TaskDockIcon icon);
bool process_task_dock_icon();
TaskDockIconStats task_dock_icon_stats();
bool decode_task_dock_icon(const uint8_t *encoded, size_t length, SHEET_BUFFER *pixels);

void task_dock_service_init();
void service_task_dock();
void set_task_dock_background_alpha(uint8_t alpha);

// Called by the serialized graphics input worker under the window lifetime
// guard. Consumed presses also consume their release, including outside clicks.
bool task_dock_pointer(int x, int y, unsigned button, bool pressed, WINDOWLSP *menu_target);
bool task_dock_scroll(int x, int y, int delta);
void reset_task_dock_pointer();
