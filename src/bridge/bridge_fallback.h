#pragma once

#include <cmath>

namespace bridge
{
constexpr bool CanUseDmc5Bridge(bool gameDx12, bool ready, bool failed)
{
    return gameDx12 && ready && !failed;
}

inline float MapDmc5ImageQualityRate(float rate, float customScale)
{
    if (!(rate > 0.1f && rate < 0.999f))
        return rate;
    if (customScale >= 0.33f && customScale <= 0.99f)
        return customScale;
    // Map DMC5's 5 discrete 10% menu slots (<100%) to the 5 standard DLSS/FSR2 quality presets:
    //   50% -> 33.3% (Ultra Performance, 1/3.0)
    //   60% -> 50.0% (Performance,       1/2.0)
    //   70% -> 58.8% (Balanced,          1/1.7)
    //   80% -> 66.7% (Quality,           1/1.5 -> exact 1280x720 at 1080p)
    //   90% -> 76.9% (Ultra Quality,     1/1.3)
    if (std::fabs(rate - 0.50f) < 0.01f)
        return 1.0f / 3.0f;
    if (std::fabs(rate - 0.60f) < 0.01f)
        return 0.50f;
    if (std::fabs(rate - 0.70f) < 0.01f)
        return 1.0f / 1.7f;
    if (std::fabs(rate - 0.80f) < 0.01f)
        return 1.0f / 1.5f;
    if (std::fabs(rate - 0.90f) < 0.01f)
        return 1.0f / 1.3f;
    return rate;
}

template <typename NativePass>
void RunNativeUnlessReplaced(bool replaced, NativePass nativePass)
{
    if (!replaced) nativePass();
}
} // namespace bridge
