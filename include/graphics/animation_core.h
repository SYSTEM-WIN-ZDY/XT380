#pragma once

#include <xanimation.h>

// The timeline owns no memory and reads no system clock. Callers supply the
// same monotonic timestamp for every animation in a frame.
struct AnimationTimeline
{
    XAnimU64 anchor_ns;
    XAnimU64 held_ns;
    XAnimU64 delay_ns;
    XAnimU64 duration_ns;
    XAnimU32 paused;
    XAnimU32 finished;
};

struct AnimationSample
{
    XAnimU64 elapsed_ns; // Active time, excluding the delay, capped at duration.
    XAnimU32 progress;   // Normalized time in Q16; apply the curve separately.
    XAnimU32 state;
};

// Built-in curves currently accept no parameters. This validates the entire
// curve record, including reserved fields, before an animation is published.
bool animation_curve_supported(const XAnimCurve &curve);
// Time progress is [0, ONE], but an eased result is signed Q16 so future back
// and elastic curves can overshoot. Only the target's legal value range clamps.
XAnimI32 animation_curve_evaluate(const XAnimCurve &curve, XAnimU32 progress);
XAnimI32 animation_interpolate(XAnimI32 from, XAnimI32 to, XAnimI32 progress);

void animation_timeline_start(AnimationTimeline *timeline, XAnimU64 now_ns, XAnimU64 delay_ns,
                              XAnimU64 duration_ns);
AnimationSample animation_timeline_sample(const AnimationTimeline *timeline, XAnimU64 now_ns);
void animation_timeline_pause(AnimationTimeline *timeline, XAnimU64 now_ns);
void animation_timeline_resume(AnimationTimeline *timeline, XAnimU64 now_ns);
void animation_timeline_finish(AnimationTimeline *timeline);
