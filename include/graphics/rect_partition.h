#pragma once

#include <graphics/accel2d.h>

namespace gpu {
inline G2DRect intersect_rectangles(const G2DRect &a, const G2DRect &b)
{
    const int64_t ax2 = int64_t(a.x) + a.width, ay2 = int64_t(a.y) + a.height;
    const int64_t bx2 = int64_t(b.x) + b.width, by2 = int64_t(b.y) + b.height;
    const int32_t left = a.x > b.x ? a.x : b.x, top = a.y > b.y ? a.y : b.y;
    const int64_t right = ax2 < bx2 ? ax2 : bx2, bottom = ay2 < by2 ? ay2 : by2;
    if (right <= left || bottom <= top) return {};
    return {left, top, uint32_t(right - left), uint32_t(bottom - top)};
}

// Both rectangles have clipped surface coordinates and inside is nonempty
// and contained in outer. Empty strips are returned with a zero extent.
inline void rectangle_strips(const G2DRect &outer, const G2DRect &inside, G2DRect (&strips)[4])
{
    const uint32_t top = uint32_t(inside.y - outer.y), left = uint32_t(inside.x - outer.x);
    const int32_t bottom = inside.y + int32_t(inside.height), right = inside.x + int32_t(inside.width);
    strips[0] = {outer.x, outer.y, outer.width, top};
    strips[1] = {outer.x, bottom, outer.width, outer.height - top - inside.height};
    strips[2] = {outer.x, inside.y, left, inside.height};
    strips[3] = {right, inside.y, outer.width - left - inside.width, inside.height};
}
} // namespace gpu
