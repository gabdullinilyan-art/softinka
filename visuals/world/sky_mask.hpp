#pragma once

#include <algorithm>
#include <cmath>

namespace so2::sky_color {

// RGB chromaticity is independent of the brightness gradient across the sky.
// The tolerance is an Euclidean distance in this normalized RGB space.
struct SkyMaskReference {
    float r = 0.f;
    float g = 0.f;
    float b = 0.f;
    float tolerance = 0.f;
    bool valid = false;
};

namespace detail {
struct SkyChroma {
    float r = 0.f;
    float g = 0.f;
    float b = 0.f;
    bool valid = false;
};

inline SkyChroma sky_chroma(unsigned char r, unsigned char g, unsigned char b) {
    const float sum = static_cast<float>(r) + g + b;
    if (sum < 48.f) return {};
    const float high = static_cast<float>(std::max({r, g, b}));
    const float low = static_cast<float>(std::min({r, g, b}));
    // Neutral surfaces and nearly black pixels give no dependable sky hue.
    if ((high - low) / sum < 0.08f) return {};
    return {r / sum, g / sum, b / sum, true};
}

inline float chroma_distance_squared(const SkyChroma& a, const SkyChroma& b) {
    const float dr = a.r - b.r;
    const float dg = a.g - b.g;
    const float db = a.b - b.b;
    return dr * dr + dg * dg + db * db;
}
} // namespace detail

inline SkyMaskReference select_sky_reference(const unsigned char (&samples)[7][4]) {
    constexpr float cluster_radius = 0.075f;
    constexpr float cluster_radius_squared = cluster_radius * cluster_radius;
    detail::SkyChroma chroma[7];
    int chromatic_count = 0;
    for (int i = 0; i < 7; ++i) {
        chroma[i] = detail::sky_chroma(samples[i][0], samples[i][1], samples[i][2]);
        chromatic_count += chroma[i].valid ? 1 : 0;
    }

    int best_center = -1;
    int best_count = 0;
    float best_spread = 0.f;
    for (int i = 0; i < 7; ++i) {
        if (!chroma[i].valid) continue;
        int count = 0;
        float spread = 0.f;
        for (int j = 0; j < 7; ++j) {
            if (!chroma[j].valid) continue;
            const float distance = detail::chroma_distance_squared(chroma[i], chroma[j]);
            if (distance > cluster_radius_squared) continue;
            ++count;
            spread += distance;
        }
        if (count > best_count || (count == best_count && spread < best_spread)) {
            best_center = i;
            best_count = count;
            best_spread = spread;
        }
    }
    // A few colored foreground pixels cannot establish a sky reference.
    if (best_count < 3 || best_count * 2 <= chromatic_count) return {};

    detail::SkyChroma mean{};
    int count = 0;
    for (int j = 0; j < 7; ++j) {
        if (!chroma[j].valid ||
            detail::chroma_distance_squared(chroma[best_center], chroma[j]) > cluster_radius_squared)
            continue;
        mean.r += chroma[j].r;
        mean.g += chroma[j].g;
        mean.b += chroma[j].b;
        ++count;
    }
    mean.r /= count;
    mean.g /= count;
    mean.b /= count;

    float farthest = 0.f;
    for (int j = 0; j < 7; ++j) {
        if (!chroma[j].valid ||
            detail::chroma_distance_squared(chroma[best_center], chroma[j]) > cluster_radius_squared)
            continue;
        farthest = std::max(farthest, std::sqrt(detail::chroma_distance_squared(mean, chroma[j])));
    }
    return {mean.r, mean.g, mean.b,
            std::clamp(farthest * 1.25f + 0.005f, 0.045f, cluster_radius), true};
}

inline bool sky_color_matches(unsigned char r, unsigned char g, unsigned char b,
                              const SkyMaskReference& reference) {
    if (!reference.valid) return false;
    const auto chroma = detail::sky_chroma(r, g, b);
    if (!chroma.valid) return false;
    const detail::SkyChroma target{reference.r, reference.g, reference.b, true};
    return detail::chroma_distance_squared(chroma, target) <=
           reference.tolerance * reference.tolerance;
}

inline bool cool_sky_color_matches(unsigned char r, unsigned char g, unsigned char b,
                                   const SkyMaskReference& reference) {
    const auto chroma = detail::sky_chroma(r, g, b);
    return chroma.valid && chroma.g >= chroma.r + 0.05f &&
           chroma.b >= chroma.g + 0.03f && chroma.b >= chroma.r + 0.11f &&
           sky_color_matches(r, g, b, reference);
}

// A color-only mask has no way to distinguish a warm sky from wood, sandstone,
// or other similarly colored scene geometry.  When the depth pass cannot
// identify the sky, only a clearly cool, broad upper-screen cluster is a
// dependable fallback.  Warm skies need an independently identified sky pass.
inline SkyMaskReference select_color_fallback_reference(const unsigned char (&samples)[7][4]) {
    const SkyMaskReference reference = select_sky_reference(samples);
    if (!reference.valid ||
        reference.g < reference.r + 0.05f ||
        reference.b < reference.g + 0.03f ||
        reference.b < reference.r + 0.11f) return {};
    int matching = 0;
    for (const auto& pixel : samples)
        matching += cool_sky_color_matches(pixel[0], pixel[1], pixel[2], reference) ? 1 : 0;
    return matching >= 3 ? reference : SkyMaskReference{};
}

} // namespace so2::sky_color
