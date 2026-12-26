#pragma once

#include "visuals/camera/camera_projection.hpp"
#include "game/player_skeleton.hpp"
#include <limits>

namespace so2::camera_projection {

// Bones are joint centers, not mesh edges. Include scalp/sole padding and
// both sides of the pose; choosing one foot shifts a running player's box.
template<class Project>
bool player_box(Vector3 root, float top_y, const nerest::PlayerSkeleton& pose,
                Vector3 camera_right, float width, float height, float width_scale,
                Project&& project_point, ScreenBox& output) {
    output = {};
    if (!finite(root) || !finite(camera_right) || !std::isfinite(width_scale) ||
        width_scale < .1f || width_scale > 1.f || width <= 0.f || height <= 0.f)
        return false;
    float left = INFINITY, top = INFINITY, right = -INFINITY, bottom = -INFINITY;
    std::size_t samples = 0;
    auto include = [&](Vector3 point) {
        ScreenPoint screen;
        if (!project_point(point, screen) || !std::isfinite(screen.x) ||
            !std::isfinite(screen.y) || screen.depth <= 0.f) return;
        left = std::min(left, screen.x); right = std::max(right, screen.x);
        top = std::min(top, screen.y); bottom = std::max(bottom, screen.y);
        ++samples;
    };
    include(root);
    bool has_head = false;
    for (std::size_t i = 0; i < nerest::kBodyBoneCount; ++i) {
        const auto bone = static_cast<nerest::BodyBone>(i);
        if (!pose.has(bone)) continue;
        const auto joint = pose.position(bone);
        if (!finite(joint) || len3(joint - root) > 4.f) continue;
        const bool head = bone == nerest::BodyBone::head;
        const float radius = head ? .15f : .06f;
        has_head |= head;
        // Four silhouette samples around each joint, in camera/world axes.
        include(joint + camera_right * radius);
        include(joint - camera_right * radius);
        include(joint + Vector3{0.f, radius, 0.f});
        include(joint - Vector3{0.f, radius, 0.f});
    }
    if (!has_head) {
        const float stature = std::isfinite(top_y) && top_y > root.y + .3f &&
                              top_y < root.y + 3.f ? top_y - root.y : 1.8f;
        include(root + Vector3{0.f, stature, 0.f});
    }
    if (samples < 2 || !std::isfinite(bottom - top) || bottom - top < .1f)
        return false;
    const float center = (left + right) * .5f;
    const float half = std::max((right - left) * .5f, (bottom - top) * width_scale * .5f);
    output = {center - half, top, center + half, bottom};
    return output.right >= 0.f && output.left <= width &&
           output.bottom >= 0.f && output.top <= height;
}

} // namespace so2::camera_projection
