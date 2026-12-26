#pragma once

#include "visuals/camera/camera_projection.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace so2::scene_depth {

enum class Visibility : unsigned char { unknown, visible, invisible };
inline constexpr std::uint64_t maximum_age_ms = 80;

inline bool fresh(std::uint64_t sampled, std::uint64_t now) {
    return sampled && now >= sampled && now - sampled <= maximum_age_ms;
}

inline bool clears_depth(unsigned buffer) {
    return buffer == 0x1801 /* GL_DEPTH */ || buffer == 0x84F9 /* GL_DEPTH_STENCIL */;
}

struct Image {
    int width = 0, height = 0;
    std::size_t stride = 0;
    const float* pixels = nullptr;
    const float* matrix = nullptr;
    float range_near = 0.f, range_far = 1.f;
    float clear_depth = 1.f;
    int depth_bits = 24;
    bool zero_to_one = false;
    bool upper_left = false;
};

inline float window_depth(const Image& image, float z, float w) {
    if (!std::isfinite(w) || w <= .0001f) return std::numeric_limits<float>::quiet_NaN();
    const float ndc = z / w;
    const float unit = image.zero_to_one ? ndc : ndc * .5f + .5f;
    return image.range_near + unit * (image.range_far - image.range_near);
}

inline float point_depth(const Image& image, Vector3 point) {
    const float* m = image.matrix;
    return window_depth(image, m[2]*point.x + m[6]*point.y + m[10]*point.z + m[14],
                        m[3]*point.x + m[7]*point.y + m[11]*point.z + m[15]);
}

inline Visibility sample(const Image& image, const Vector3* points, std::size_t count) {
    if (!image.pixels || !image.matrix || !points || !count || image.width <= 0 ||
        image.height <= 0 || image.stride < static_cast<std::size_t>(image.width) ||
        !std::isfinite(image.range_near) || !std::isfinite(image.range_far) ||
        std::fabs(image.range_far - image.range_near) < .000001f ||
        !std::isfinite(image.clear_depth) || image.clear_depth<0.f || image.clear_depth>1.f)
        return Visibility::unknown;
    camera_projection::CameraFrame camera;
    if (!camera_projection::inspect(image.matrix, camera,
            static_cast<float>(image.width) / image.height)) return Visibility::unknown;
    const float near_depth = point_depth(image, camera.eye + camera.forward * .2f);
    const float far_depth = point_depth(image, camera.eye + camera.forward * 100.f);
    if (!std::isfinite(near_depth) || !std::isfinite(far_depth) ||
        std::fabs(far_depth - near_depth) < .000001f) return Visibility::unknown;
    const bool increasing = far_depth > near_depth;
    const float expected_clear = increasing ? (std::max)(image.range_near, image.range_far)
                                           : (std::min)(image.range_near, image.range_far);
    // glClearDepth is not transformed by glDepthRange. A clear beyond a
    // restricted range is valid; one on the near side of the range is not.
    if (increasing ? image.clear_depth+.000001f<expected_clear
                   : image.clear_depth-.000001f>expected_clear) return Visibility::unknown;
    // A fixed window-depth epsilon becomes metres through walls at distance.
    // Bias the joint to the player's skin in world units, then allow only
    // two depth quantization steps (float depth has 24 significant bits).
    const float tolerance = 2.f / float((1u << std::clamp(image.depth_bits, 16, 24)) - 1u);
    bool blocked = false;
    const float* m = image.matrix;
    for (std::size_t i = 0; i < (std::min)(count, std::size_t(32)); ++i) {
        if (!camera_projection::finite(points[i])) continue;
        const Vector3 point = points[i] - normalize(points[i] - camera.eye) * .18f;
        const float w = m[3]*point.x + m[7]*point.y + m[11]*point.z + m[15];
        if (!std::isfinite(w) || w <= .0001f) continue;
        const float x = (m[0]*point.x + m[4]*point.y + m[8]*point.z + m[12]) / w;
        const float y = (m[1]*point.x + m[5]*point.y + m[9]*point.z + m[13]) / w;
        const float depth = point_depth(image, point);
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(depth) ||
            x < -1.f || x >= 1.f || y < -1.f || y >= 1.f || depth < 0.f || depth > 1.f) continue;
        // GL readback has a bottom-left origin; clip control can invert Y.
        const int px = std::clamp(int((x*.5f + .5f) * image.width), 0, image.width-1);
        const float raster_y=image.upper_left?-y:y;
        const int py = std::clamp(int((raster_y*.5f + .5f) * image.height), 0, image.height-1);
        int valid = 0, matches = 0;
        for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
            const int sx = px+dx, sy = py+dy;
            if (sx < 0 || sx >= image.width || sy < 0 || sy >= image.height) continue;
            const float surface = image.pixels[static_cast<std::size_t>(sy)*image.stride + sx];
            if (!std::isfinite(surface) || surface < 0.f || surface > 1.f) continue;
            ++valid;
            // Cleared far-plane pixels are unobstructed, not missing samples.
            if (increasing ? surface + tolerance >= depth : surface - tolerance <= depth) ++matches;
        }
        if (matches >= 2) return Visibility::visible;
        if (valid >= 2 && matches == 0) blocked = true;
    }
    return blocked ? Visibility::invisible : Visibility::unknown;
}

} // namespace so2::scene_depth
