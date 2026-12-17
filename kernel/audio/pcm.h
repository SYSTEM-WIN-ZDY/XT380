#pragma once
#include <stdint.h>

namespace audio_pcm
{
static constexpr uint32_t rate = 48000;
static constexpr uint32_t period = 1024;
static constexpr uint32_t rates[] = {8000, 11025, 16000, 22050, 24000, 32000, 44100, 48000};

inline bool supported(uint32_t value)
{
    for (uint32_t r : rates)
        if (value == r) return true;
    return false;
}

inline int32_t interpolate(int16_t a, int16_t b, uint32_t phase, uint32_t output_rate = rate)
{
    return (int32_t)a + ((int64_t)((int32_t)b - a) * phase) / output_rate;
}

inline int16_t saturate(int64_t value)
{
    return value > 32767 ? 32767 : value < -32768 ? -32768 : (int16_t)value;
}
}
