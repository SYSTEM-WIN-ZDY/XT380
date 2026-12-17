#include <graphics/animation_core.h>

namespace
{

typedef bool (*CurveValidator)(const XAnimCurve &curve);
typedef XAnimI32 (*CurveEvaluator)(const XAnimCurve &curve, XAnimU32 progress);

struct CurveDefinition
{
    XAnimU32       id;
    CurveValidator validate;
    CurveEvaluator evaluate;
};

static bool no_curve_parameters(const XAnimCurve &curve)
{
    for (unsigned int i = 0; i < sizeof(curve.params) / sizeof(curve.params[0]); ++i)
    {
        if (curve.params[i] != 0) return false;
    }
    return true;
}

static XAnimI32 linear_curve(const XAnimCurve &, XAnimU32 progress)
{
    return progress;
}

static XAnimI32 ease_out_cubic_curve(const XAnimCurve &, XAnimU32 progress)
{
    XAnimU64 remaining = XANIM_PROGRESS_ONE - progress;
    // Q16 cubed fits in 49 bits, so no floating point or 128-bit division is
    // needed by this freestanding graphics module.
    return XANIM_PROGRESS_ONE - (XAnimU32)((remaining * remaining * remaining) >> 32);
}

// Adding a curve only adds an evaluator and a table entry. Timeline and target
// application code do not need to know which curve is selected.
static const CurveDefinition curve_definitions[] = {
    {XANIM_LINEAR, no_curve_parameters, linear_curve},
    {XANIM_EASE_OUT_CUBIC, no_curve_parameters, ease_out_cubic_curve},
};

static const CurveDefinition *find_curve(XAnimU32 id)
{
    for (unsigned int i = 0; i < sizeof(curve_definitions) / sizeof(curve_definitions[0]); ++i)
    {
        if (curve_definitions[i].id == id) return &curve_definitions[i];
    }
    return 0;
}

static XAnimU64 saturating_add(XAnimU64 left, XAnimU64 right)
{
    const XAnimU64 maximum = ~(XAnimU64)0;
    return right > maximum - left ? maximum : left + right;
}

static XAnimU64 total_elapsed(const AnimationTimeline *timeline, XAnimU64 now_ns)
{
    if (timeline->paused) return timeline->held_ns;
    // Unsigned subtraction also handles a monotonic counter wrapping at U64.
    // A clock moving backwards for any other reason violates the contract.
    return saturating_add(timeline->held_ns, now_ns - timeline->anchor_ns);
}

static XAnimU32 normalized_progress(XAnimU64 elapsed_ns, XAnimU64 duration_ns)
{
    if (duration_ns == 0 || elapsed_ns >= duration_ns) return XANIM_PROGRESS_ONE;

    // Divide elapsed * 65536 without overflowing U64 or emitting __udivti3.
    // At each step remainder < duration; subtraction tests whether doubling
    // would cross duration without actually overflowing the remainder.
    XAnimU64 remainder = elapsed_ns;
    XAnimU32 progress  = 0;
    for (unsigned int bit = 0; bit < 16; ++bit)
    {
        progress <<= 1;
        if (remainder >= duration_ns - remainder)
        {
            remainder -= duration_ns - remainder;
            progress |= 1;
        }
        else
        {
            remainder += remainder;
        }
    }
    return progress;
}

} // namespace

bool animation_curve_supported(const XAnimCurve &curve)
{
    const CurveDefinition *definition = find_curve(curve.id);
    return curve.reserved == 0 && definition != 0 && definition->validate(curve);
}

XAnimI32 animation_curve_evaluate(const XAnimCurve &curve, XAnimU32 progress)
{
    // Public entry points reject unsupported records. Returning zero here also
    // prevents an invalid internal ID from silently selecting a different curve.
    if (!animation_curve_supported(curve)) return 0;
    if (progress > XANIM_PROGRESS_ONE) progress = XANIM_PROGRESS_ONE;
    return find_curve(curve.id)->evaluate(curve, progress);
}

XAnimI32 animation_interpolate(XAnimI32 from, XAnimI32 to, XAnimI32 progress)
{
    if (progress == 0) return from;
    if (progress == (XAnimI32)XANIM_PROGRESS_ONE) return to;

    // Even the full I32 endpoint difference times signed I32 Q16 fits in I64,
    // including rounding. Preserve curve overshoot; clamp the property result
    // instead of the eased progress so future back/elastic curves remain useful.
    long long difference = (long long)to - (long long)from;
    long long scaled     = difference * progress;
    long long half       = XANIM_PROGRESS_ONE / 2;
    long long rounded    = scaled >= 0 ? scaled + half : scaled - half;
    long long value      = (long long)from + rounded / XANIM_PROGRESS_ONE;
    if (value > 2147483647LL) return 2147483647;
    if (value < -2147483647LL - 1) return -2147483647 - 1;
    return (XAnimI32)value;
}

void animation_timeline_start(AnimationTimeline *timeline, XAnimU64 now_ns, XAnimU64 delay_ns,
                              XAnimU64 duration_ns)
{
    timeline->anchor_ns   = now_ns;
    timeline->held_ns     = 0;
    timeline->delay_ns    = delay_ns;
    timeline->duration_ns = duration_ns;
    timeline->paused     = 0;
    timeline->finished   = 0;
}

AnimationSample animation_timeline_sample(const AnimationTimeline *timeline, XAnimU64 now_ns)
{
    AnimationSample sample = {};
    if (timeline->finished)
    {
        sample.elapsed_ns = timeline->duration_ns;
        sample.progress   = XANIM_PROGRESS_ONE;
        sample.state      = XANIM_COMPLETED;
        return sample;
    }

    XAnimU64 elapsed = total_elapsed(timeline, now_ns);
    if (elapsed < timeline->delay_ns)
    {
        sample.state = timeline->paused ? XANIM_PAUSED : XANIM_PENDING;
        return sample;
    }

    // Subtract the delay instead of adding delay + duration to a deadline;
    // neither timestamp wrap nor a large duration can overflow that deadline.
    sample.elapsed_ns = elapsed - timeline->delay_ns;
    if (sample.elapsed_ns >= timeline->duration_ns)
    {
        sample.elapsed_ns = timeline->duration_ns;
        sample.progress   = XANIM_PROGRESS_ONE;
        sample.state      = XANIM_COMPLETED;
        return sample;
    }

    sample.progress = normalized_progress(sample.elapsed_ns, timeline->duration_ns);
    sample.state    = timeline->paused ? XANIM_PAUSED : XANIM_RUNNING;
    return sample;
}

void animation_timeline_pause(AnimationTimeline *timeline, XAnimU64 now_ns)
{
    if (timeline->paused || timeline->finished) return;
    if (animation_timeline_sample(timeline, now_ns).state == XANIM_COMPLETED) return;
    timeline->held_ns = total_elapsed(timeline, now_ns);
    timeline->paused  = 1;
}

void animation_timeline_resume(AnimationTimeline *timeline, XAnimU64 now_ns)
{
    if (!timeline->paused || timeline->finished) return;
    timeline->anchor_ns = now_ns;
    timeline->paused    = 0;
}

void animation_timeline_finish(AnimationTimeline *timeline)
{
    timeline->finished = 1;
    timeline->paused   = 0;
}
