#pragma once

#include <graphics/accel2d_queue.h>

namespace gpu {
namespace command_order {
inline bool render(const G2DCommand &command)
{
    return command.type == G2D_OP_COMPOSITE || command.mode;
}

inline bool depends(const G2DCommand &before, const G2DCommand &after)
{
    // Surface identity also protects read-after-write and write-after-read.
    // Be conservative for source aliases, including overlapping self copies.
    if ((after.type != G2D_OP_FILL && before.dst == after.src) ||
        (before.type != G2D_OP_FILL && before.src == after.dst))
        return true;
    if (before.dst != after.dst) return false;
    const int64_t ax = before.type == G2D_OP_FILL ? before.rect.x : before.dst_x;
    const int64_t ay = before.type == G2D_OP_FILL ? before.rect.y : before.dst_y;
    const int64_t bx = after.type == G2D_OP_FILL ? after.rect.x : after.dst_x;
    const int64_t by = after.type == G2D_OP_FILL ? after.rect.y : after.dst_y;
    // Unclipped rectangles contain their clipped write footprints. Signed
    // 64-bit endpoints handle negative positions and overlarge client input.
    return before.rect.width && before.rect.height && after.rect.width && after.rect.height &&
           ax < bx + after.rect.width && bx < ax + before.rect.width &&
           ay < by + after.rect.height && by < ay + before.rect.height;
}
} // namespace command_order

// Regroup only independent draws. Every original resource/read/write ordering
// edge is retained, including alpha destinations; no pixel or fence semantics
// change. Intended for the compositor's native RGBA copy/blend batches. Other
// formats may have a different physical engine assignment, but remain correct.
// Bounded O(n^2) work, fixed stack storage, no allocation or device access.
inline bool group_independent_commands(G2DCommand *commands, uint32_t count)
{
    if (!commands || count < 3 || count > G2D_MAX_COMMANDS) return false;
    uint32_t original_groups = 1;
    for (uint32_t i = 0; i < count; ++i)
    {
        if (commands[i].type < G2D_OP_FILL || commands[i].type > G2D_OP_COMPOSITE) return false;
        if (i && command_order::render(commands[i]) != command_order::render(commands[i - 1]))
            ++original_groups;
    }
    if (original_groups < 3) return false;
    constexpr uint32_t words = (G2D_MAX_COMMANDS + 63) / 64;
    uint64_t edges[G2D_MAX_COMMANDS][words]{};
    uint16_t predecessors[G2D_MAX_COMMANDS]{}, order[G2D_MAX_COMMANDS]{};
    bool     emitted[G2D_MAX_COMMANDS]{};
    for (uint32_t i = 0; i < count; ++i)
    {
        for (uint32_t j = 0; j < i; ++j)
            if (command_order::depends(commands[j], commands[i]))
            {
                edges[j][i / 64] |= uint64_t(1) << (i % 64);
                ++predecessors[i];
            }
    }
    bool engine = command_order::render(commands[0]);
    uint32_t groups = 1;
    for (uint32_t at = 0; at < count; ++at)
    {
        uint32_t chosen = count;
        for (uint32_t i = 0; i < count; ++i)
        {
            if (emitted[i] || predecessors[i]) continue;
            if (chosen == count) chosen = i;
            if (command_order::render(commands[i]) == engine)
            {
                chosen = i;
                break;
            }
        }
        if (chosen == count) return false; // Defensive: forward edges cannot form a cycle.
        const bool next_engine = command_order::render(commands[chosen]);
        if (next_engine != engine) ++groups;
        engine = next_engine;
        order[at] = uint16_t(chosen);
        emitted[chosen] = true;
        for (uint32_t i = chosen + 1; i < count; ++i)
            if (edges[chosen][i / 64] & (uint64_t(1) << (i % 64))) --predecessors[i];
    }
    // This greedy order need not be optimal. Never accept a tie or an increase
    // in estimated transitions over the caller's original order.
    if (groups >= original_groups) return false;
    for (uint32_t at = 0; at < count; ++at)
    {
        if (order[at] == at) continue;
        G2DCommand saved = commands[at];
        uint32_t current = at;
        while (order[current] != at)
        {
            const uint32_t next = order[current];
            commands[current] = commands[next];
            order[current] = uint16_t(current);
            current = next;
        }
        commands[current] = saved;
        order[current] = uint16_t(current);
    }
    return true;
}
} // namespace gpu
