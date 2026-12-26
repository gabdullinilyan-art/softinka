#pragma once

#include "game/unity_types.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>

namespace so2::nerest {

struct PlayerBounds {
    Vector3 feet{};
    float head_y = 0.f;
};

// ake.oeky contains bounding points, not a root joint. A minimum-Y point
// may be any bottom corner: use the horizontal center of the entire bounds.
inline bool player_bounds(const float* xyz, std::size_t count, PlayerBounds& out) {
    out = {};
    if (!xyz || !count || count > 64) return false;
    Vector3 low{xyz[0], xyz[1], xyz[2]}, high = low;
    for (std::size_t i = 0; i < count; ++i) {
        const Vector3 p{xyz[i * 3], xyz[i * 3 + 1], xyz[i * 3 + 2]};
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
            std::fabs(p.x) > 5000.f || std::fabs(p.y) > 5000.f || std::fabs(p.z) > 5000.f)
            return false;
        low.x = (std::min)(low.x, p.x); high.x = (std::max)(high.x, p.x);
        low.y = (std::min)(low.y, p.y); high.y = (std::max)(high.y, p.y);
        low.z = (std::min)(low.z, p.z); high.z = (std::max)(high.z, p.z);
    }
    const Vector3 span = high - low;
    if (span.x > 8.f || span.z > 8.f || span.y > 4.5f) return false;
    if (count > 1 && span.y < .1f) return false;
    if (count == 1 && low.x == 0.f && low.y == 0.f && low.z == 0.f) return false;
    out.feet = {(low.x + high.x) * .5f, low.y, (low.z + high.z) * .5f};
    out.head_y = count == 1 ? low.y + 1.8f : high.y;
    return true;
}

} // namespace so2::nerest
