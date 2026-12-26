#pragma once

#include "visuals/camera/camera_projection.hpp"
#include "game/player_skeleton.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace so2::aim_target {

enum class Bone { head, chest, neck, spine, hips,
    left_upper_arm, left_lower_arm, left_hand,
    right_upper_arm, right_lower_arm, right_hand,
    left_upper_leg, left_lower_leg, left_foot,
    right_upper_leg, right_lower_leg, right_foot,
    upper_chest, left_shoulder, right_shoulder, nearest, count };
inline constexpr nerest::BodyBone kBones[] = {
    nerest::BodyBone::head, nerest::BodyBone::chest, nerest::BodyBone::neck,
    nerest::BodyBone::spine, nerest::BodyBone::hips,
    nerest::BodyBone::left_upper_arm, nerest::BodyBone::left_lower_arm, nerest::BodyBone::left_hand,
    nerest::BodyBone::right_upper_arm, nerest::BodyBone::right_lower_arm, nerest::BodyBone::right_hand,
    nerest::BodyBone::left_upper_leg, nerest::BodyBone::left_lower_leg, nerest::BodyBone::left_foot,
    nerest::BodyBone::right_upper_leg, nerest::BodyBone::right_lower_leg, nerest::BodyBone::right_foot,
    nerest::BodyBone::upper_chest, nerest::BodyBone::left_shoulder, nerest::BodyBone::right_shoulder
};

// Humanoid limb transforms sit at the joint at the start of a collider.
// A ray through that joint can graze the edge even when the hitbox mask says
// the limb has a collider. The child joint gives a pose-correct point inside
// the limb segment without relying on guessed world-space height offsets.
inline Vector3 hitbox_point(const nerest::PlayerSkeleton& skeleton,
                            nerest::BodyBone bone) {
    const Vector3 joint = skeleton.position(bone);
    nerest::BodyBone child = nerest::BodyBone::count;
    switch (bone) {
    case nerest::BodyBone::left_upper_arm: child = nerest::BodyBone::left_lower_arm; break;
    case nerest::BodyBone::left_lower_arm: child = nerest::BodyBone::left_hand; break;
    case nerest::BodyBone::right_upper_arm: child = nerest::BodyBone::right_lower_arm; break;
    case nerest::BodyBone::right_lower_arm: child = nerest::BodyBone::right_hand; break;
    case nerest::BodyBone::left_upper_leg: child = nerest::BodyBone::left_lower_leg; break;
    case nerest::BodyBone::left_lower_leg: child = nerest::BodyBone::left_foot; break;
    case nerest::BodyBone::right_upper_leg: child = nerest::BodyBone::right_lower_leg; break;
    case nerest::BodyBone::right_lower_leg: child = nerest::BodyBone::right_foot; break;
    default: return joint;
    }
    if (!skeleton.has(child)) return joint;
    const Vector3 end = skeleton.position(child);
    if (!camera_projection::finite(joint) || !camera_projection::finite(end))
        return joint;
    const Vector3 segment = end - joint;
    const float length_squared = segment.x * segment.x +
        segment.y * segment.y + segment.z * segment.z;
    if (length_squared < .0025f || length_squared > 1.44f) return joint;
    return joint + segment * .5f;
}

// The reader supplies validated player identity and named bones from the
// current pose. Bounds corners and guessed height offsets are not bones.
struct Candidate {
    std::uint64_t object = 0;
    std::uint32_t owner = 0;
    int team = -1;
    bool valid = false;
    bool local = false;
    bool alive = false;
    std::uint16_t hp = 0;
    std::uint16_t armor = 0;
    bool armor_valid = false;
    bool has_helmet = false;
    bool helmet_valid = false;
    std::uint64_t sampled_ms = 0;
    Vector3 head{};
    Vector3 chest{};
    bool has_head = false;
    bool has_chest = false;
    nerest::PlayerSkeleton skeleton{};
    std::uint64_t hitbox_bone_mask = 0;
    bool hitbox_read_valid = false;
    std::uint16_t instance = 0;
    bool geometry_requested = false;
    std::uint8_t geometry_human_bone = UINT8_MAX;
    Vector3 geometry_hint{};
    float hips_root_delta_m = 0.f;
};

struct Context {
    const float* matrix = nullptr; // Valid Unity/GL column-major view-projection.
    float width = 0.f;
    float height = 0.f;
    std::uint64_t now_ms = 0;
    std::uint64_t local_object = 0;
    std::uint32_t local_owner = 0;
    int local_team = -1;
};

struct Options {
    using VisibilityFilter = bool (*)(void*, const Candidate&, Vector3);
    Bone bone = Bone::head;
    bool team_check = true;
    float fov_px = 120.f;
    float max_distance = 200.f;
    std::uint64_t max_age_ms = 150;
    bool hitbox_center = false;
    VisibilityFilter visibility_filter = nullptr;
    void* visibility_context = nullptr;
    // Optional target retention. A previous actor can win only after passing
    // every normal identity, age, hitbox, LOS, range and FOV check, and only
    // while its screen error remains close to the best current candidate.
    std::uint64_t preferred_object = 0;
    std::uint32_t preferred_owner = 0;
    float switch_margin_px = 0.f;
};

struct Selection {
    bool found = false;
    std::uint64_t object = 0;
    std::uint32_t owner = 0;
    Vector3 world{};
    camera_projection::ScreenPoint screen{};
    float screen_distance = 0.f;
    float distance = 0.f;
    Bone bone = Bone::head;
    bool hitbox_read_valid = false;
    bool selected_bone_has_hitbox = false;
    float hips_root_delta_m = 0.f;
};

inline Selection select(const Candidate* candidates, std::size_t count,
                        const Context& context, const Options& options = {}) {
    Selection result;
    if (!candidates || !count || !context.local_object || !context.local_owner ||
        !context.now_ms || !options.max_age_ms ||
        !std::isfinite(context.width) || !std::isfinite(context.height) ||
        context.width <= 0.f || context.height <= 0.f ||
        !std::isfinite(options.fov_px) || options.fov_px <= 0.f ||
        !std::isfinite(options.max_distance) || options.max_distance <= 0.f ||
        (options.team_check && context.local_team < 0)) return result;
    camera_projection::CameraFrame camera;
    if (!camera_projection::inspect(context.matrix, camera, context.width / context.height))
        return result;

    const double fov_squared = double(options.fov_px) * options.fov_px;
    const double maximum_squared = double(options.max_distance) * options.max_distance;
    double best_screen_squared = 0.0, best_world_squared = 0.0;
    double preferred_screen_squared = 0.0, preferred_world_squared = 0.0;
    Selection preferred{};
    for (std::size_t i = 0; i < count; ++i) {
        const auto& candidate = candidates[i];
        if (!candidate.valid || !candidate.object || !candidate.owner ||
            candidate.local || candidate.object == context.local_object ||
            candidate.owner == context.local_owner || !candidate.alive || !candidate.hp ||
            !candidate.sampled_ms || candidate.sampled_ms > context.now_ms ||
            context.now_ms - candidate.sampled_ms > options.max_age_ms) continue;
        if (options.team_check &&
            (candidate.team < 0 || candidate.team == context.local_team)) continue;

        const int requested = static_cast<int>(options.bone);
        if (requested < 0 || requested >= static_cast<int>(Bone::count)) continue;
        const int first = options.bone == Bone::nearest ? 0 : requested;
        const int end = options.bone == Bone::nearest ? static_cast<int>(Bone::nearest) : first + 1;
        for (int index = first; index < end; ++index) {
        const auto bone = static_cast<Bone>(index);
        const auto human_bone = nerest::kHumanBodyBoneIds[
            static_cast<std::size_t>(kBones[index])];
        const bool backed = candidate.hitbox_read_valid &&
            (candidate.hitbox_bone_mask & (UINT64_C(1) << human_bone)) != 0;
        if (options.hitbox_center && !backed) continue;
        Vector3 aim{};
        if (candidate.skeleton.has(kBones[index])) {
            aim = options.hitbox_center && backed
                ? hitbox_point(candidate.skeleton, kBones[index])
                : candidate.skeleton.position(kBones[index]);
        } else if (bone == Bone::head) {
            if (!candidate.has_head) continue;
            aim = candidate.head;
        } else if (bone == Bone::chest) {
            if (!candidate.has_chest) continue;
            aim = candidate.chest;
        } else continue;
        if (!camera_projection::finite(aim)) continue;
        if (options.visibility_filter &&
            !options.visibility_filter(options.visibility_context, candidate, aim)) continue;
        const double dx = double(aim.x) - camera.eye.x;
        const double dy = double(aim.y) - camera.eye.y;
        const double dz = double(aim.z) - camera.eye.z;
        const double distance_squared = dx * dx + dy * dy + dz * dz;
        if (distance_squared <= .0001 || distance_squared > maximum_squared) continue;

        camera_projection::ScreenPoint screen;
        if (!camera_projection::project(context.matrix, aim,
                context.width, context.height, screen) ||
            screen.x < 0.f || screen.x > context.width ||
            screen.y < 0.f || screen.y > context.height) continue;
        const double sx = double(screen.x) - context.width * .5;
        const double sy = double(screen.y) - context.height * .5;
        const double screen_squared = sx * sx + sy * sy;
        if (screen_squared > fov_squared) continue;

        Selection current{true, candidate.object, candidate.owner, aim, screen,
                          static_cast<float>(std::sqrt(screen_squared)),
                          static_cast<float>(std::sqrt(distance_squared)), bone};
        current.hitbox_read_valid = candidate.hitbox_read_valid;
        current.selected_bone_has_hitbox = backed;
        current.hips_root_delta_m = candidate.hips_root_delta_m;
        if (candidate.object == options.preferred_object &&
            candidate.owner == options.preferred_owner &&
            (!preferred.found || screen_squared < preferred_screen_squared ||
             (screen_squared == preferred_screen_squared &&
              distance_squared < preferred_world_squared))) {
            preferred = current;
            preferred_screen_squared = screen_squared;
            preferred_world_squared = distance_squared;
        }

        // Exact ties use distance then object address, independent of list order.
        if (result.found && (screen_squared > best_screen_squared ||
            (screen_squared == best_screen_squared &&
             (distance_squared > best_world_squared ||
              (distance_squared == best_world_squared && candidate.object >= result.object)))))
            continue;
        best_screen_squared = screen_squared;
        best_world_squared = distance_squared;
        result = current;
        }
    }
    if (result.found && preferred.found &&
        std::isfinite(options.switch_margin_px) && options.switch_margin_px > 0.f &&
        preferred.screen_distance <= result.screen_distance +
            std::min(options.switch_margin_px, 12.f))
        return preferred;
    return result;
}

} // namespace so2::aim_target
