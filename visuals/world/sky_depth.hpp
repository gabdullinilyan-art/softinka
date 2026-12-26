#pragma once
#include <algorithm>
#include <cstddef>
#include <cmath>

namespace so2::sky_color {
inline float sky_sample_depth(const float (&samples)[81]) {
    // The fragment shader keeps a pixel only when its centre and the eight
    // horizontal/vertical neighbours at offsets 2 and 4 share one endpoint.
    // A few isolated endpoint pixels cannot produce visible sky fragments.
    for (float depth : samples) {
        if (!std::isfinite(depth) || depth < 0.f || depth > 1.f) return -1.f;
    }
    constexpr int cross[]{40,38,42,36,44,22,58,4,76};
    bool zero = true, one = true;
    for (int index : cross) {
        zero &= samples[index] <= 0.000001f;
        one &= samples[index] >= 0.999999f;
    }
    if (zero) return 0.f;
    if (one) return 1.f;
    return -1.f;
}
inline float patch_median_depth(const float (&samples)[81]) {
    float sorted[81];
    for (int index = 0; index < 81; ++index) {
        if (!std::isfinite(samples[index]) || samples[index] < 0.f || samples[index] > 1.f)
            return -1.f;
        sorted[index] = samples[index];
    }
    std::nth_element(sorted, sorted + 40, sorted + 81);
    return sorted[40];
}
inline float choose_sky_depth(float clear_depth, const float (&upper)[3], const float (&lower)[3]) {
    constexpr float tolerance = 0.000001f;
    if (!std::isfinite(clear_depth) || clear_depth < 0.f || clear_depth > 1.f) return -1.f;
    for (float depth : upper)
        if (!std::isfinite(depth) || depth < 0.f || depth > 1.f ||
            std::fabs(depth - upper[0]) > tolerance) return -1.f;
    const float candidate = upper[0];
    if (std::fabs(candidate - clear_depth) > tolerance &&
        candidate > tolerance && candidate < 1.f - tolerance) return -1.f;
    int separated = 0;
    for (float depth : lower) {
        if (!std::isfinite(depth) || depth < 0.f || depth > 1.f) return -1.f;
        if (std::fabs(depth - candidate) > tolerance) ++separated;
    }
    return separated >= 2 || std::fabs(candidate - clear_depth) > tolerance ? candidate : -1.f;
}
template <std::size_t Count>
inline float choose_sky_depth_mixed(float clear_depth, const float (&upper)[Count], const float (&lower)[3]) {
    constexpr float tolerance=0.000001f;
    if (!std::isfinite(clear_depth) || clear_depth<0.f || clear_depth>1.f)return -1.f;
    int zero_count=0,one_count=0;
    for(float depth:upper){
        if(!std::isfinite(depth) || (depth<0.f && depth!=-1.f) || depth>1.f)return -1.f;
        if(depth==-1.f)continue;
        if(depth<=tolerance)++zero_count;
        else if(depth>=1.f-tolerance)++one_count;
        else return -1.f;
    }
    // One verified 9-pixel patch suffices when every other patch is unknown.
    // Conflicting endpoints indicate that the chosen FBO is not a single sky
    // layer, so leave the scene untouched.
    if((zero_count==0)==(one_count==0))return -1.f;
    const float candidate=zero_count?0.f:1.f;
    int foreground=0;
    for(float depth:lower){
        if(!std::isfinite(depth) || depth<0.f || depth>1.f)return -1.f;
        if(std::fabs(depth-candidate)>tolerance)++foreground;
    }
    return foreground>=2?candidate:-1.f;
}
}
