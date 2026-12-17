// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <graphics/raw_input.h>
#include <graphics/window/window.h>
#include <xpointer_capture.h>

// The recursive window lifetime gate serializes all lease state. No producer,
// IRQ handler, compositor spin lock or second input consumer enters this API.
int64_t graphics_pointer_capabilities();
int64_t graphics_pointer_control(WINDOWLS *window, uint64_t operation, uint64_t token);
bool graphics_pointer_capture_input(const GraphicsRawInput &event);
void graphics_pointer_cancel(WINDOWLS *window, uint32_t reason);
void graphics_pointer_cancel_all(uint32_t reason);
void graphics_pointer_focus_changing(WINDOWLS *target);
