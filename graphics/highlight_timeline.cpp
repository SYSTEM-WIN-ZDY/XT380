#include <graphics/highlight_timeline.h>

namespace
{

constexpr XAnimU64 kExpandNs = 500000000ULL;
constexpr XAnimU64 kFadeNs = 250000000ULL;
const XAnimCurve ease_out = {XANIM_EASE_OUT_CUBIC, 0, {0, 0, 0, 0}};

static XAnimU32 progress(XAnimU64 elapsed, XAnimU64 duration)
{
    AnimationTimeline phase = {};
    animation_timeline_start(&phase, 0, 0, duration);
    return animation_timeline_sample(&phase, elapsed).progress;
}

static XAnimU32 reverse_width(XAnimU64 elapsed)
{
    // Reversing the ease-out samples yields the exact ease-in exit.
    return (XAnimU32)animation_curve_evaluate(ease_out, XANIM_PROGRESS_ONE - progress(elapsed, kExpandNs));
}

} // namespace

void highlight_timeline_start(HighlightTimeline *timeline, XAnimU64 now_ns, bool warning)
{
    *timeline = {};
    timeline->started_ns = now_ns;
    timeline->hold_ns = warning ? 10000000000ULL : 5000000000ULL;
}

HighlightSample highlight_timeline_sample(const HighlightTimeline *timeline, XAnimU64 now_ns)
{
    XAnimU64 elapsed = now_ns - timeline->started_ns;
    if (timeline->interrupted)
    {
        elapsed = now_ns - timeline->interrupted_ns;
        XAnimU64 fade = kFadeNs * timeline->interrupted_alpha / XANIM_PROGRESS_ONE;
        if (elapsed < fade)
            return {timeline->interrupted_width,
                    (XAnimU32)animation_interpolate((XAnimI32)timeline->interrupted_alpha, 0,
                                                   (XAnimI32)progress(elapsed, fade)), false};
        elapsed -= fade;
        return {(XAnimU32)(((XAnimU64)timeline->interrupted_width * reverse_width(elapsed)) >> 16), 0,
                elapsed >= kExpandNs};
    }
    if (elapsed < kExpandNs)
        return {(XAnimU32)animation_curve_evaluate(ease_out, progress(elapsed, kExpandNs)), 0, false};
    elapsed -= kExpandNs;
    if (elapsed < kFadeNs) return {XANIM_PROGRESS_ONE, progress(elapsed, kFadeNs), false};
    elapsed -= kFadeNs;
    if (elapsed < timeline->hold_ns) return {XANIM_PROGRESS_ONE, XANIM_PROGRESS_ONE, false};
    elapsed -= timeline->hold_ns;
    if (elapsed < kFadeNs) return {XANIM_PROGRESS_ONE, XANIM_PROGRESS_ONE - progress(elapsed, kFadeNs), false};
    elapsed -= kFadeNs;
    return {reverse_width(elapsed), 0, elapsed >= kExpandNs};
}

bool highlight_timeline_interrupt(HighlightTimeline *timeline, XAnimU64 now_ns)
{
    if (timeline->interrupted) return false;
    HighlightSample sample = highlight_timeline_sample(timeline, now_ns);
    if (sample.finished) return false;
    timeline->interrupted = true;
    timeline->interrupted_ns = now_ns;
    timeline->interrupted_width = sample.width;
    timeline->interrupted_alpha = sample.alpha;
    return true;
}
