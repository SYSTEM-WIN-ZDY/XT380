#pragma once

#include <stdint.h>

// One input-owner observation of the native cursor API. Acceptance of the
// request is not a scanout timestamp. No native attempt is made on CPU output.
struct GraphicsCursorObservation
{
    uint64_t begin_ns, end_ns;
    int32_t status;
    bool attempted, visible;
};
