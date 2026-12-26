#pragma once

#include "visuals/render/renderer.hpp"

#include <array>
#include <cmath>
#include <cstdint>

namespace so2::esp_visibility {

// The Physics reply and the player snapshot arrive on different frame cadences.
// Retain only a recent, definitive answer for the same actor incarnation while
// the next query is in flight. A new definitive answer takes effect immediately.
class Hold {
public:
    SceneVisibility resolve(std::uint64_t now_ms, std::uint32_t guest_pid,
                            std::uint64_t actor, std::uint8_t owner,
                            std::uint16_t instance, Vector3 position,
                            SceneVisibility observed, bool connected) {
        if (owner == 0 || owner >= entries_.size()) return SceneVisibility::unknown;
        Entry& entry = entries_[owner];
        if (!connected || !guest_pid || !actor || !instance || !finite(position)) {
            entry = {};
            return SceneVisibility::unknown;
        }
        const bool same_actor = entry.guest_pid == guest_pid && entry.actor == actor &&
            entry.owner == owner && entry.instance == instance;
        if (observed != SceneVisibility::unknown) {
            entry = {guest_pid, actor, owner, instance, position, observed, now_ms};
            return observed;
        }
        if (!same_actor) {
            entry = {};
            return SceneVisibility::unknown;
        }
        if (now_ms < entry.observed_ms ||
            now_ms - entry.observed_ms > 120 ||
            distance_squared(position, entry.position) > .6f * .6f)
            return SceneVisibility::unknown;
        return entry.visibility;
    }

    void clear() { entries_ = {}; }

private:
    struct Entry {
        std::uint32_t guest_pid = 0;
        std::uint64_t actor = 0;
        std::uint8_t owner = 0;
        std::uint16_t instance = 0;
        Vector3 position{};
        SceneVisibility visibility = SceneVisibility::unknown;
        std::uint64_t observed_ms = 0;
    };
    static bool finite(Vector3 point) {
        return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
    }
    static float distance_squared(Vector3 a, Vector3 b) {
        const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
        return dx * dx + dy * dy + dz * dz;
    }
    std::array<Entry, 64> entries_{};
};

} // namespace so2::esp_visibility
