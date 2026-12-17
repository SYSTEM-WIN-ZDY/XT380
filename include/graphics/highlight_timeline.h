#pragma once

#include <graphics/animation_core.h>

struct HighlightSample
{
    XAnimU32 width; // Normalized background width, [0, XANIM_PROGRESS_ONE].
    XAnimU32 alpha;
    bool finished;
};

struct HighlightTimeline
{
    XAnimU64 started_ns;
    XAnimU64 hold_ns;
    XAnimU64 interrupted_ns;
    XAnimU32 interrupted_width;
    XAnimU32 interrupted_alpha;
    bool interrupted;
};

void highlight_timeline_start(HighlightTimeline *timeline, XAnimU64 now_ns, bool warning);
HighlightSample highlight_timeline_sample(const HighlightTimeline *timeline, XAnimU64 now_ns);
bool highlight_timeline_interrupt(HighlightTimeline *timeline, XAnimU64 now_ns);
