// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

#ifndef XJ380_MESA_WAYLAND_SYNC_SERIALS
#error "Mesa sync callback timing requires display serial instrumentation"
#endif

enum Xj380MesaWaylandEvent
{
    XJ380_EGL_SWAP_BEGIN = 1,
    XJ380_EGL_DRAWABLE_FLUSHED,
    XJ380_EGL_THROTTLE_COMPLETE,
    XJ380_EGL_BUFFER_READY,
    XJ380_EGL_COMMIT,
    XJ380_EGL_SYNC_REQUEST,
    XJ380_EGL_SWAP_END,
    XJ380_EGL_SYNC_DONE,
};

#ifdef XJ380_MESA_WAYLAND_CONSUMER
__attribute__((weak, visibility("default")))
#endif
void xj380_mesa_wayland_note(uint32_t event, uint32_t surface, uint32_t callback, uint32_t value);
