#pragma once
#include <graphics/window/window.h>
#include <stdint.h>
#include <graphics/raw_input.h>

void          graphics_ime_initialize();
void          graphics_ime_poll();
void          graphics_ime_dispatch_key(const ImeRawKey &event);
bool          graphics_ime_filter_wayland_key(WINDOWLS *window, const ImeRawKey &event);
bool          graphics_ime_pointer(int x, int y, bool pressed);
bool          graphics_ime_hit(int x, int y);
void          graphics_ime_text(uint64_t type, uint64_t value, uint64_t callback, tcb_t task);
uint64_t      graphics_ime_set_context(uint64_t address);
extern SHEET *ime_ct_sheet_img;
