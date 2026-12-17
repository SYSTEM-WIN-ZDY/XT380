#pragma once

#include <stdint.h>

// Host-only hooks injected identically into historical sources. No logging or
// clock changes in production loops; host wall time and model time stay apart.
uint64_t ablation_wall_ns();
uint64_t ablation_device_ns();
void ablation_poll_record(uint64_t first, uint64_t last);
void ablation_alpha_record(uint64_t pixels, uint64_t ns);

struct AblationPollScope
{
    uint64_t first = ablation_device_ns();
    ~AblationPollScope() { ablation_poll_record(first, ablation_device_ns()); }
};

struct AblationAlphaScope
{
    uint64_t pixels = 0, first = ablation_wall_ns();
    ~AblationAlphaScope() { ablation_alpha_record(pixels, ablation_wall_ns() - first); }
};
