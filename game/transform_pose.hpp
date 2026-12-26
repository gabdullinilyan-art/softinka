#pragma once

#include "game/player_skeleton.hpp"

namespace so2::nerest {

struct TransformPose {
    Vector3 position{};
    Quaternion rotation{};
    Vector3 right{}, up{}, forward{};
};

namespace transform_pose_detail {
inline bool quaternion_valid(const Quaternion& q) {
    const float norm = q.x*q.x + q.y*q.y + q.z*q.z + q.w*q.w;
    return std::isfinite(norm) && std::fabs(norm - 1.f) < .01f;
}
inline Quaternion multiply(const Quaternion& parent, const Quaternion& local) {
    return {
        parent.w*local.x + parent.x*local.w + parent.y*local.z - parent.z*local.y,
        parent.w*local.y - parent.x*local.z + parent.y*local.w + parent.z*local.x,
        parent.w*local.z + parent.x*local.y - parent.y*local.x + parent.z*local.w,
        parent.w*local.w - parent.x*local.x - parent.y*local.y - parent.z*local.z,
    };
}
inline Vector3 rotate(const Quaternion& q, const Vector3& v) {
    const Vector3 axis{q.x,q.y,q.z};
    const auto twice_cross = cross(axis, v) * 2.f;
    return v + twice_cross * q.w + cross(axis, twice_cross);
}
} // namespace transform_pose_detail

// Actual Transform.get_rotation path in this ELF:
// 67EECB8 -> registered icall 537FCA0 -> 53763CC -> 554A4C4/554A508.
// The native getter combines parent rotations and reflects the child quaternion
// across negative parent scale axes (554A578..554A5AC). Scale magnitudes do not
// affect the direction basis. Transform.get_forward 67F967C rotates Vector3.forward
// by this quaternion, and get_right/get_up use the same rotation getter.
// Position and orientation share one bounded per-call cache of native TRS data.
template <class Read>
bool read_transform_pose(const PatchContext& context, std::uint64_t transform,
                         TransformPose& output, Read&& read) {
    using namespace skeleton_detail;
    using namespace transform_pose_detail;
    output = {};
    if (!context.cr3 || !pointer(transform)) return false;
    std::uint64_t native = 0;
    TransformAccess access{};
    HierarchyArrays arrays{};
    if (!read(context, transform + 0x10, &native, 8) || !pointer(native) ||
        !read(context, native + 0x28, &access, sizeof(access)) || !pointer(access.hierarchy) ||
        !read(context, access.hierarchy + 0x18, &arrays, sizeof(arrays)) ||
        !pointer(arrays.records) || !pointer(arrays.parents)) return false;
    TransformCache cache{};
    TransformPose current{};
    if (!transform_position(context, transform, current.position, cache, read)) return false;
    CachedRecord record{};
    if (!cache.get(context, arrays, access.index, record, read) ||
        !quaternion_valid(record.value.rotation)) return false;
    Quaternion rotation = record.value.rotation;
    std::array<std::int32_t, 64> visited{};
    visited[0] = access.index;
    std::size_t depth = 1;
    while (record.parent != -1) {
        if (depth == visited.size()) return false;
        const auto parent = record.parent;
        for (std::size_t i = 0; i < depth; ++i) if (visited[i] == parent) return false;
        visited[depth++] = parent;
        if (!cache.get(context, arrays, parent, record, read) ||
            !quaternion_valid(record.value.rotation)) return false;
        const auto& scale = record.value.scale;
        if (!std::isfinite(scale.x) || !std::isfinite(scale.y) || !std::isfinite(scale.z)) return false;
        // Copy sign-bit semantics, including -0, from the native SIMD getter.
        if (std::signbit(scale.y) != std::signbit(scale.z)) rotation.x = -rotation.x;
        if (std::signbit(scale.x) != std::signbit(scale.z)) rotation.y = -rotation.y;
        if (std::signbit(scale.x) != std::signbit(scale.y)) rotation.z = -rotation.z;
        rotation = multiply(record.value.rotation, rotation);
    }
    const float norm = rotation.x*rotation.x + rotation.y*rotation.y +
        rotation.z*rotation.z + rotation.w*rotation.w;
    if (!std::isfinite(norm) || norm < .9f || norm > 1.1f) return false;
    const float inverse_length = 1.f / std::sqrt(norm);
    current.rotation = {rotation.x*inverse_length, rotation.y*inverse_length,
                        rotation.z*inverse_length, rotation.w*inverse_length};
    current.right = rotate(current.rotation, {1.f,0.f,0.f});
    current.up = rotate(current.rotation, {0.f,1.f,0.f});
    current.forward = rotate(current.rotation, {0.f,0.f,1.f});
    std::uint64_t native_after = 0;
    TransformAccess access_after{};
    HierarchyArrays arrays_after{};
    if (!read(context, transform + 0x10, &native_after, 8) || native_after != native ||
        !read(context, native + 0x28, &access_after, sizeof(access_after)) ||
        std::memcmp(&access, &access_after, sizeof(access)) ||
        !read(context, access.hierarchy + 0x18, &arrays_after, sizeof(arrays_after)) ||
        std::memcmp(&arrays, &arrays_after, sizeof(arrays))) return false;
    output = current;
    return true;
}

} // namespace so2::nerest
