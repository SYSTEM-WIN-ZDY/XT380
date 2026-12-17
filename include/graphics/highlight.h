#pragma once

#include <graphics/sheet.h>
#include <stdint.h>

void graphics_highlight_initialize();

// Both calls run only inside the compositor's serialized frame transaction.
// Tick precedes damage collection. Compose modifies the Dock snapshot after
// the sheet manager lock has been released, never the application's buffer.
void graphics_highlight_tick(uint64_t now_ns);
void graphics_highlight_compose(SHEET_BUFFER *pixels, int x, int y, int width, int height);
