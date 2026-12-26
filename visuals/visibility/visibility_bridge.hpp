#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include "visuals/render/renderer.hpp"
#include "guest/visibility/visibility_protocol.h"

namespace so2::visibility_bridge {

struct Candidate {
    std::uint64_t actor_key = 0;
    std::uint8_t owner = 0;
    std::uint8_t point_count = 0;
    std::uint16_t instance = 0;
    std::uint8_t hitbox_point_index = 0;
    std::uint8_t human_bone = 0;
    bool geometry_requested = false;
    Vector3 points[SO2_VISIBILITY_MAX_POINTS]{};
};

struct HitboxGeometry {
    Vector3 center{};
    Vector3 impact{};
    Vector3 origin{};
    SceneVisibility visibility = SceneVisibility::unknown;
    // A verified wall remains invisible to ordinary ESP/aim lookups. Only an
    // explicit weapon-scoped lookup may return it as a fireable geometry.
    bool penetrated = false;
    float damage_ratio = 1.f;
    std::uint64_t proof_epoch = 0;
    std::uint64_t proof_sequence = 0;
};

struct WallScope {
    std::uint64_t local_actor_key = 0;
    std::uint64_t weapon_object = 0;
    std::uint64_t weapon_part = 0;
    std::uint64_t damage_object = 0;
    std::int32_t penetration_power = 0;
    std::uint16_t weapon_instance = 0;
    std::uint8_t weapon_id = 0;
    bool enabled = false;
};

void start();
void stop();
bool connected();

// Called from the host frame; copies the latest world-space query without
// waiting for the guest. An invalid/empty publication clears cached answers.
// WallScope is optional; a change of weapon or Auto Wall mode invalidates the
// preceding reply even when actor and target coordinates remain identical.
void publish(std::uint32_t guest_pid, std::uint8_t local_owner, Vector3 origin,
             const Candidate* targets, std::size_t count,
             bool require_muzzle = false, bool host_muzzle = false,
             const WallScope* wall = nullptr);

// Only the specific queried point is classified. Missing, moved, stale, or
// unchecked points remain unknown; no GL-depth fallback is used here.
SceneVisibility lookup(std::uint32_t guest_pid, std::uint64_t actor_key,
                       std::uint8_t owner, Vector3 current_point);
// Accepts either the origin already verified by the host or the requested
// guest muzzle transform. The host trust bit remains local to this bridge.
SceneVisibility lookup_muzzle(std::uint32_t guest_pid,
                              std::uint64_t actor_key, std::uint8_t owner,
                              Vector3 current_point);
// Visual ESP permits one moving skeleton sample of pose drift while the next
// guest answer is in flight. Aim continues to use strict lookup() above.
SceneVisibility lookup_esp(std::uint32_t guest_pid, std::uint64_t actor_key,
                           std::uint8_t owner, Vector3 current_point);

// Returns a collider-verified point only for the same actor incarnation,
// named bone, muzzle origin and current pose used by the guest raycast.
// Blocked geometry is returned only with a matching WallScope and an explicit
// penetrable result; nullptr preserves the strict clear-LOS behavior.
std::optional<HitboxGeometry> lookup_hitbox(std::uint32_t guest_pid,
    std::uint64_t actor_key, std::uint8_t owner, std::uint16_t instance,
    std::uint8_t human_bone, Vector3 current_hint, Vector3 current_origin,
    const WallScope* wall = nullptr);

} // namespace so2::visibility_bridge
