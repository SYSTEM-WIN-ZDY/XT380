#include <cassert>
#include <climits>
#include <graphics/animation_core.h>

static void test_curves()
{
    XAnimCurve linear = {};
    XAnimCurve eased  = {};
    linear.id        = XANIM_LINEAR;
    eased.id         = XANIM_EASE_OUT_CUBIC;
    assert(animation_curve_supported(linear));
    assert(animation_curve_supported(eased));
    assert(animation_curve_evaluate(linear, 0) == 0);
    assert(animation_curve_evaluate(eased, 0) == 0);
    assert(animation_curve_evaluate(linear, XANIM_PROGRESS_ONE) == XANIM_PROGRESS_ONE);
    assert(animation_curve_evaluate(eased, XANIM_PROGRESS_ONE) == XANIM_PROGRESS_ONE);
    assert(animation_curve_evaluate(linear, 32768) == 32768);
    assert(animation_curve_evaluate(eased, 32768) == 57344);
    assert(animation_curve_evaluate(eased, UINT_MAX) == XANIM_PROGRESS_ONE);

    XAnimI32 previous = 0;
    for (XAnimU32 progress = 0; progress <= XANIM_PROGRESS_ONE; ++progress)
    {
        XAnimI32 value = animation_curve_evaluate(eased, progress);
        assert(value >= previous && value >= (XAnimI32)progress && value <= (XAnimI32)XANIM_PROGRESS_ONE);
        previous = value;
    }

    XAnimCurve invalid = {};
    invalid.id        = 100;
    assert(!animation_curve_supported(invalid));
    invalid.id       = XANIM_LINEAR;
    invalid.reserved = 1;
    assert(!animation_curve_supported(invalid));
    invalid.reserved = 0;
    for (unsigned int index = 0; index < 4; ++index)
    {
        invalid.params[index] = 1;
        assert(!animation_curve_supported(invalid));
        invalid.params[index] = 0;
    }
}

static void test_interpolation()
{
    assert(animation_interpolate(0, 200, 32768) == 100);
    assert(animation_interpolate(0, 200, 57344) == 175);
    assert(animation_interpolate(100, -100, 32768) == 0);
    assert(animation_interpolate(-100, -200, 16384) == -125);
    assert(animation_interpolate(0, 1, 32768) == 1);
    assert(animation_interpolate(0, -1, 32768) == -1);
    assert(animation_interpolate(INT_MIN, INT_MAX, 0) == INT_MIN);
    assert(animation_interpolate(INT_MIN, INT_MAX, 32768) == 0);
    assert(animation_interpolate(INT_MAX, INT_MIN, 32768) == -1);
    assert(animation_interpolate(INT_MAX, INT_MIN, XANIM_PROGRESS_ONE) == INT_MIN);
    assert(animation_interpolate(INT_MIN, INT_MAX, INT_MAX) == INT_MAX);
    assert(animation_interpolate(INT_MIN, INT_MAX, INT_MIN) == INT_MIN);
    assert(animation_interpolate(INT_MAX, INT_MIN, INT_MAX) == INT_MIN);
    assert(animation_interpolate(INT_MAX, INT_MIN, INT_MIN) == INT_MAX);

    // Eased Q16 can extrapolate on either side of the normalized time range;
    // only a property's representable I32 boundary saturates the result.
    assert(animation_interpolate(0, 200, 81920) == 250);
    assert(animation_interpolate(-10, 10, -16384) == -15);
    assert(animation_interpolate(50, 0, 98304) == -25);
    assert(animation_interpolate(INT_MAX - 1, INT_MAX, 131072) == INT_MAX);
    assert(animation_interpolate(INT_MIN + 1, INT_MIN, 131072) == INT_MIN);

    XAnimI32 previous = INT_MIN;
    for (XAnimU32 progress = 0; progress <= XANIM_PROGRESS_ONE; ++progress)
    {
        XAnimI32 value = animation_interpolate(INT_MIN, INT_MAX, progress);
        assert(value >= previous);
        previous = value;
    }
}

static void expect_sample(const AnimationTimeline &timeline, XAnimU64 now_ns, XAnimU32 state,
                          XAnimU64 elapsed_ns, XAnimU32 progress)
{
    AnimationSample sample = animation_timeline_sample(&timeline, now_ns);
    assert(sample.state == state);
    assert(sample.elapsed_ns == elapsed_ns);
    assert(sample.progress == progress);
}

static void test_timeline()
{
    AnimationTimeline timeline = {};
    animation_timeline_start(&timeline, 1000, 100, 1000);
    expect_sample(timeline, 1000, XANIM_PENDING, 0, 0);
    expect_sample(timeline, 1099, XANIM_PENDING, 0, 0);
    expect_sample(timeline, 1100, XANIM_RUNNING, 0, 0);
    expect_sample(timeline, 1600, XANIM_RUNNING, 500, 32768);
    expect_sample(timeline, 2100, XANIM_COMPLETED, 1000, XANIM_PROGRESS_ONE);
    expect_sample(timeline, 9000, XANIM_COMPLETED, 1000, XANIM_PROGRESS_ONE);

    // Skipping samples never stretches duration: sample directly at real time.
    animation_timeline_start(&timeline, 0, 0, 10000);
    expect_sample(timeline, 7500, XANIM_RUNNING, 7500, 49152);
    expect_sample(timeline, 20000, XANIM_COMPLETED, 10000, XANIM_PROGRESS_ONE);

    animation_timeline_start(&timeline, 10, 0, 0);
    expect_sample(timeline, 10, XANIM_COMPLETED, 0, XANIM_PROGRESS_ONE);
    animation_timeline_start(&timeline, 10, 50, 0);
    expect_sample(timeline, 59, XANIM_PENDING, 0, 0);
    expect_sample(timeline, 60, XANIM_COMPLETED, 0, XANIM_PROGRESS_ONE);
}

static void test_pause_resume()
{
    AnimationTimeline timeline = {};
    animation_timeline_start(&timeline, 100, 200, 1000);
    animation_timeline_pause(&timeline, 150);
    expect_sample(timeline, 900, XANIM_PAUSED, 0, 0);
    animation_timeline_pause(&timeline, 1000);
    animation_timeline_resume(&timeline, 1100);
    expect_sample(timeline, 1249, XANIM_PENDING, 0, 0);
    expect_sample(timeline, 1250, XANIM_RUNNING, 0, 0);
    animation_timeline_pause(&timeline, 1750);
    expect_sample(timeline, 9000, XANIM_PAUSED, 500, 32768);
    animation_timeline_resume(&timeline, 10000);
    animation_timeline_resume(&timeline, 10500);
    expect_sample(timeline, 10250, XANIM_RUNNING, 750, 49152);
    expect_sample(timeline, 10500, XANIM_COMPLETED, 1000, XANIM_PROGRESS_ONE);
    animation_timeline_pause(&timeline, 11000);
    expect_sample(timeline, 11000, XANIM_COMPLETED, 1000, XANIM_PROGRESS_ONE);

    animation_timeline_start(&timeline, 0, 1000, 1000);
    animation_timeline_pause(&timeline, 100);
    animation_timeline_finish(&timeline);
    expect_sample(timeline, 101, XANIM_COMPLETED, 1000, XANIM_PROGRESS_ONE);
    animation_timeline_resume(&timeline, 200);
    expect_sample(timeline, 201, XANIM_COMPLETED, 1000, XANIM_PROGRESS_ONE);
}

static void test_large_times()
{
    const XAnimU64 maximum = ~(XAnimU64)0;
    AnimationTimeline timeline = {};
    animation_timeline_start(&timeline, maximum - 30, 10, 100);
    expect_sample(timeline, maximum - 25, XANIM_PENDING, 0, 0);
    expect_sample(timeline, 29, XANIM_RUNNING, 50, 32768);
    expect_sample(timeline, 79, XANIM_COMPLETED, 100, XANIM_PROGRESS_ONE);

    // Extreme direct-core durations still avoid elapsed*65536 overflow.
    animation_timeline_start(&timeline, 0, 0, maximum);
    AnimationSample sample = animation_timeline_sample(&timeline, maximum / 2);
    assert(sample.state == XANIM_RUNNING && sample.progress == 32767);
    sample = animation_timeline_sample(&timeline, maximum - 1);
    assert(sample.state == XANIM_RUNNING && sample.progress == 65535);
    expect_sample(timeline, maximum, XANIM_COMPLETED, maximum, XANIM_PROGRESS_ONE);

    animation_timeline_start(&timeline, 0, maximum - 100, 200);
    sample = animation_timeline_sample(&timeline, maximum);
    assert(sample.state == XANIM_RUNNING && sample.elapsed_ns == 100 && sample.progress == 32768);
    animation_timeline_finish(&timeline);
    expect_sample(timeline, maximum, XANIM_COMPLETED, 200, XANIM_PROGRESS_ONE);
}

static void test_fraction_precision()
{
    XAnimU64 random = 0x9e3779b97f4a7c15ULL;
    for (unsigned int index = 0; index < 8192; ++index)
    {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        XAnimU64 duration = random ? random : 1;
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        XAnimU64 elapsed = random % duration;

        AnimationTimeline timeline = {};
        animation_timeline_start(&timeline, 0, 0, duration);
        AnimationSample sample = animation_timeline_sample(&timeline, elapsed);
        // The host can use 128-bit division as an independent exact reference;
        // production deliberately avoids that freestanding runtime dependency.
        unsigned __int128 numerator = (unsigned __int128)elapsed * XANIM_PROGRESS_ONE;
        assert(sample.progress == (XAnimU32)(numerator / duration));
        assert(sample.elapsed_ns == elapsed && sample.state == XANIM_RUNNING);
    }
}

int main()
{
    test_curves();
    test_interpolation();
    test_timeline();
    test_pause_resume();
    test_large_times();
    test_fraction_precision();
}
