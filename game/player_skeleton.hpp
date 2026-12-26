#pragma once

#include "features/norec/recoil_patch.hpp"
#include "game/unity_types.hpp"

#include <array>
#include <cmath>
#include <cstring>

namespace so2::nerest {

enum class BodyBone : std::uint8_t {
    hips, spine, chest, upper_chest, neck, head,
    left_shoulder, left_upper_arm, left_lower_arm, left_hand,
    right_shoulder, right_upper_arm, right_lower_arm, right_hand,
    left_upper_leg, left_lower_leg, left_foot,
    right_upper_leg, right_lower_leg, right_foot, count,
};
inline constexpr std::size_t kBodyBoneCount = static_cast<std::size_t>(BodyBone::count);
// UnityEngine.HumanBodyBones values, dump100.cs TypeDefIndex 20041.
inline constexpr std::array<std::int32_t, kBodyBoneCount> kHumanBodyBoneIds{{
    0, 7, 8, 54, 9, 10, 11, 13, 15, 17, 12, 14, 16, 18, 1, 3, 5, 2, 4, 6,
}};

struct PlayerSkeleton {
    std::array<Vector3, kBodyBoneCount> joints{};
    std::uint32_t mask = 0;
    bool has(BodyBone bone) const {
        const auto index = static_cast<std::size_t>(bone);
        return index < joints.size() && (mask & (1U << index)) != 0;
    }
    Vector3 position(BodyBone bone) const { return joints[static_cast<std::size_t>(bone)]; }
};

// Bones represented by live HitBoxCollider components on the jgi model.
// Unity collider bounds are native data and are not encoded in this mask.
struct HitBoxBoneSnapshot {
    std::uint64_t mask = 0;
    std::uint32_t count = 0;
};

enum class SkeletonReadStage : std::uint8_t {
    context, actor, component_array, component_entries, model, model_getter,
    bindings, bones_dictionary, dictionary, dictionary_state, dictionary_entries,
    duplicate_bone, transforms, snapshot, complete,
};
inline const char* skeleton_read_stage_name(SkeletonReadStage stage) {
    switch (stage) {
    case SkeletonReadStage::context: return "context";
    case SkeletonReadStage::actor: return "actor";
    case SkeletonReadStage::component_array: return "component_array";
    case SkeletonReadStage::component_entries: return "component_entries";
    case SkeletonReadStage::model: return "model";
    case SkeletonReadStage::model_getter: return "model_getter";
    case SkeletonReadStage::bindings: return "bindings";
    case SkeletonReadStage::bones_dictionary: return "bones_dictionary";
    case SkeletonReadStage::dictionary: return "dictionary";
    case SkeletonReadStage::dictionary_state: return "dictionary_state";
    case SkeletonReadStage::dictionary_entries: return "dictionary_entries";
    case SkeletonReadStage::duplicate_bone: return "duplicate_bone";
    case SkeletonReadStage::transforms: return "transforms";
    case SkeletonReadStage::snapshot: return "snapshot";
    case SkeletonReadStage::complete: return "complete";
    }
    return "unknown";
}
// Diagnostics describe the attempted snapshot even when output is rejected.
// valid_mask must never be used to publish a skeleton from a failed read.
struct SkeletonReadDiagnostics {
    SkeletonReadStage stage = SkeletonReadStage::context;
    std::uint64_t parts = 0, components = 0, model = 0, bindings = 0;
    std::uint64_t wrapper = 0, dictionary = 0, entries = 0, component_count = 0;
    std::int32_t entry_count = 0;
    std::uint32_t mapped_mask = 0, valid_mask = 0, valid_joint_count = 0;
};

namespace skeleton_detail {
inline bool pointer(std::uint64_t value) {
    return value >= 0x100000000ULL && value < 0x7FFFFFFFF000ULL && !(value & 7);
}
inline bool position_valid(const Vector3& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z) &&
        std::fabs(value.x) < 1000000.f && std::fabs(value.y) < 1000000.f &&
        std::fabs(value.z) < 1000000.f;
}
template <std::size_t N, class Read>
bool class_named(const PatchContext& context, std::uint64_t object,
                 const char (&expected)[N], Read& read, std::uint64_t* klass_out = nullptr) {
    std::uint64_t klass = 0, name = 0;
    std::array<char, N> bytes{};
    if (!pointer(object) || !read(context, object, &klass, 8) || !pointer(klass) ||
        !read(context, klass + 0x198, &name, 8) || name < 0x100000000ULL ||
        name >= 0x7FFFFFFFF000ULL || !read(context, name, bytes.data(), N) ||
        std::memcmp(bytes.data(), expected, N)) return false;
    if (klass_out) *klass_out = klass;
    return true;
}

struct TransformRecord { Vector4 translation; Quaternion rotation; Vector4 scale; };
static_assert(sizeof(TransformRecord) == 0x30, "Unity transform record layout changed");
struct TransformAccess { std::uint64_t hierarchy; std::int32_t index; std::uint32_t version; };
static_assert(sizeof(TransformAccess) == 0x10, "Unity transform access layout changed");
struct HierarchyArrays { std::uint64_t records; std::uint64_t parents; };
struct CachedRecord {
    HierarchyArrays arrays{};
    std::int32_t index = -1;
    std::int32_t parent = -1;
    TransformRecord value{};
};
// Per-call cache: no stale animation data, heap allocation, or full-memory scan.
struct TransformCache {
    std::array<CachedRecord, 256> records{};
    std::size_t used = 0;
    template <class Read>
    bool get(const PatchContext& context, const HierarchyArrays& arrays,
             std::int32_t index, CachedRecord& result, Read& read) {
        if (index < 0 || index >= 32768) return false;
        for (std::size_t i = 0; i < used; ++i) {
            const auto& record = records[i];
            if (record.index == index && record.arrays.records == arrays.records &&
                record.arrays.parents == arrays.parents) { result = record; return true; }
        }
        if (used == records.size()) return false;
        CachedRecord record{};
        record.arrays = arrays;
        record.index = index;
        if (!read(context, arrays.records + static_cast<std::uint64_t>(index) * 0x30,
                  &record.value, sizeof(record.value)) ||
            !read(context, arrays.parents + static_cast<std::uint64_t>(index) * 4,
                  &record.parent, sizeof(record.parent)) ||
            record.parent < -1 || record.parent >= 32768 ||
            !position_valid({record.value.translation.x, record.value.translation.y,
                             record.value.translation.z})) return false;
        records[used++] = record;
        result = record;
        return true;
    }
};

template <class Read>
bool transform_position(const PatchContext& context, std::uint64_t transform,
                        Vector3& result, TransformCache& cache, Read& read) {
    result = {};
    std::uint64_t native = 0;
    TransformAccess access{};
    HierarchyArrays arrays{};
    if (!context.cr3 || !class_named(context, transform, "Transform", read) ||
        !read(context, transform + 0x10, &native, 8) || !pointer(native) ||
        !read(context, native + 0x28, &access, sizeof(access)) || !pointer(access.hierarchy) ||
        !read(context, access.hierarchy + 0x18, &arrays, sizeof(arrays)) ||
        !pointer(arrays.records) || !pointer(arrays.parents)) return false;
    CachedRecord record{};
    if (!cache.get(context, arrays, access.index, record, read)) return false;
    Vector3 point{record.value.translation.x, record.value.translation.y, record.value.translation.z};
    std::array<std::int32_t, 64> visited{};
    visited[0] = access.index;
    std::size_t depth = 1;
    while (record.parent != -1) {
        if (depth == visited.size()) return false;
        const auto parent = record.parent;
        for (std::size_t i = 0; i < depth; ++i) if (visited[i] == parent) return false;
        visited[depth++] = parent;
        if (!cache.get(context, arrays, parent, record, read)) return false;
        const auto& q = record.value.rotation;
        const auto& scale = record.value.scale;
        const float norm = q.x*q.x + q.y*q.y + q.z*q.z + q.w*q.w;
        if (!std::isfinite(norm) || std::fabs(norm - 1.f) > .05f ||
            !std::isfinite(scale.x) || !std::isfinite(scale.y) || !std::isfinite(scale.z) ||
            std::fabs(scale.x) > 1000.f || std::fabs(scale.y) > 1000.f ||
            std::fabs(scale.z) > 1000.f) return false;
        point = {point.x * scale.x, point.y * scale.y, point.z * scale.z};
        const Vector3 axis{q.x, q.y, q.z};
        const Vector3 twice_cross = cross(axis, point) * 2.f;
        point = point + twice_cross * q.w + cross(axis, twice_cross) +
            Vector3{record.value.translation.x, record.value.translation.y, record.value.translation.z};
        if (!position_valid(point)) return false;
    }
    std::uint64_t native_after = 0;
    TransformAccess access_after{};
    HierarchyArrays arrays_after{};
    if (!read(context, transform + 0x10, &native_after, 8) || native_after != native ||
        !read(context, native + 0x28, &access_after, sizeof(access_after)) ||
        std::memcmp(&access, &access_after, sizeof(access)) ||
        !read(context, access.hierarchy + 0x18, &arrays_after, sizeof(arrays_after)) ||
        std::memcmp(&arrays, &arrays_after, sizeof(arrays))) return false;
    result = point;
    return true;
}

struct DictionaryEntry {
    std::int32_t hash, next, key, padding;
    std::uint64_t transform;
};
static_assert(sizeof(DictionaryEntry) == 0x18, "Dictionary entry layout changed");
struct DictionaryState {
    std::uint64_t entries;
    std::int32_t count, free_list, free_count, version;
};
static_assert(sizeof(DictionaryState) == 0x18, "Dictionary state layout changed");
} // namespace skeleton_detail

// Local ELF 55493A0 loads native+28/+30; 554A890 traverses hierarchy+18 TRS
// records (48-byte stride) and hierarchy+20 int32 parent indices. Each ancestor
// applies scale, then quaternion rotation, then translation; no guessed joints.
template <class Read>
bool read_transform_position(const PatchContext& context, std::uint64_t transform,
                             Vector3& output, Read&& read) {
    skeleton_detail::TransformCache cache{};
    return skeleton_detail::transform_position(context, transform, output, cache, read);
}

// dump100.cs: jgi.gxfc @+0x18 -> HitBoxCollider[]; HitBoxCollider._hitBox
// @+0x20 contains HumanBodyBones at +0, and tljx @+0x28 is its Collider.
// Publish only a complete, stable array. This never changes target selection.
template <class Read>
bool read_model_hitbox_bones(const PatchContext& context, std::uint64_t model,
                             HitBoxBoneSnapshot& output, Read&& read) {
    using namespace skeleton_detail;
    output = {};
    if (!context.cr3 || !class_named(context, model, "jgi", read)) return false;
    std::uint64_t array = 0, count = 0;
    if (!read(context, model + 0x18, &array, 8) || !pointer(array) ||
        !read(context, array + 0x18, &count, 8) || count == 0 || count > 64)
        return false;
    std::array<std::uint64_t, 64> hitboxes{};
    if (!read(context, array + 0x20, hitboxes.data(),
              static_cast<std::size_t>(count) * sizeof(hitboxes[0]))) return false;
    HitBoxBoneSnapshot current{};
    for (std::size_t index = 0; index < count; ++index) {
        const auto hitbox = hitboxes[index];
        std::int32_t bone = -1;
        std::uint64_t collider = 0, native = 0;
        if (!class_named(context, hitbox, "HitBoxCollider", read) ||
            !read(context, hitbox + 0x20, &bone, sizeof(bone)) ||
            bone < 0 || bone > 54 ||
            !read(context, hitbox + 0x28, &collider, 8) || !pointer(collider) ||
            !read(context, collider + 0x10, &native, 8) || !pointer(native))
            return false;
        current.mask |= UINT64_C(1) << bone;
        ++current.count;
    }
    std::uint64_t array_after = 0, count_after = 0;
    std::array<std::uint64_t, 64> hitboxes_after{};
    if (!read(context, model + 0x18, &array_after, 8) || array_after != array ||
        !read(context, array + 0x18, &count_after, 8) || count_after != count ||
        !read(context, array + 0x20, hitboxes_after.data(),
              static_cast<std::size_t>(count) * sizeof(hitboxes_after[0])) ||
        std::memcmp(hitboxes.data(), hitboxes_after.data(),
                    static_cast<std::size_t>(count) * sizeof(hitboxes[0]))) return false;
    output = current;
    return true;
}

// ake+28 -> rct+20 eur[] -> jgi+30 CharacterBindings+20 BonesDictionary.
// jgi.get_fvco (94A3B2C) and CharacterBindings.get_uvct (AB1732C) prove fields.
// SerializableDictionaryBase ctor 91EF55C stores inner Dictionary at +10.
// Dictionary 876B880 uses +18 entries, 24-byte entries, enum key +8; 876B43C
// loads the value at entry+10. 876B344 proves count/freeCount/version fields.
// Callback returns true only for a complete read in this process/session.
template <class Read>
bool read_player_skeleton(const PatchContext& context, std::uint64_t actor,
                          PlayerSkeleton& output, Read&& read,
                          SkeletonReadDiagnostics* diagnostics = nullptr) {
    using namespace skeleton_detail;
    output = {};
    SkeletonReadDiagnostics detail{};
    const auto finish = [&](SkeletonReadStage stage, bool success = false) {
        detail.stage = stage;
        if (diagnostics) *diagnostics = detail;
        return success;
    };
    auto& parts = detail.parts;
    auto& array = detail.components;
    auto& count = detail.component_count;
    std::uint64_t owner = 0;
    if (!context.cr3) return finish(SkeletonReadStage::context);
    if (!pointer(actor) || !read(context, actor + 0x10, &owner, 8) || !owner)
        return finish(SkeletonReadStage::actor);
    if (!read(context, actor + 0x28, &parts, 8) || !pointer(parts) ||
        !read(context, parts + 0x20, &array, 8) || !pointer(array) ||
        !read(context, array + 0x18, &count, 8) || count == 0 || count > 128)
        return finish(SkeletonReadStage::component_array);
    std::array<std::uint64_t, 128> components{};
    if (!read(context, array + 0x20, components.data(), static_cast<std::size_t>(count) * 8))
        return finish(SkeletonReadStage::component_entries);
    std::uint64_t model = 0, bindings = 0, wrapper = 0, dictionary = 0;
    std::size_t model_index = 0;
    detail.stage = SkeletonReadStage::model;
    for (std::size_t i = 0; i < count; ++i) {
        std::uint64_t klass = 0, method = 0;
        if (!class_named(context, components[i], "jgi", read, &klass)) continue;
        bindings = wrapper = dictionary = 0;
        // Keep the deepest matching candidate if another jgi fails earlier.
        const auto candidate = [&](SkeletonReadStage stage) {
            if (stage < detail.stage) return;
            detail.stage = stage;
            detail.model = components[i];
            detail.bindings = bindings;
            detail.wrapper = wrapper;
            detail.dictionary = dictionary;
        };
        if (!read(context, klass + 0x200, &method, 8)) {
            candidate(SkeletonReadStage::model_getter); continue;
        }
        constexpr std::array<std::uint8_t, 8> getter{{0x00,0x18,0x40,0xF9,0xC0,0x03,0x5F,0xD6}};
        std::array<std::uint8_t, 8> code{};
        // This image can have a second executable mapping at runtime.
        if (method != context.base + 0x94A3B2C &&
            (!read(context, method, code.data(), code.size()) || code != getter)) {
            candidate(SkeletonReadStage::model_getter); continue;
        }
        if (!read(context, components[i] + 0x30, &bindings, 8) ||
            !class_named(context, bindings, "CharacterBindings", read)) {
            candidate(SkeletonReadStage::bindings); continue;
        }
        if (!read(context, bindings + 0x20, &wrapper, 8) ||
            !class_named(context, wrapper, "BonesDictionary", read)) {
            candidate(SkeletonReadStage::bones_dictionary); continue;
        }
        if (!read(context, wrapper + 0x10, &dictionary, 8) || !pointer(dictionary)) {
            candidate(SkeletonReadStage::dictionary); continue;
        }
        model = components[i];
        model_index = i;
        candidate(SkeletonReadStage::dictionary);
        break;
    }
    if (!model) return finish(detail.stage);
    DictionaryState state{};
    std::uint64_t capacity = 0;
    if (!read(context, dictionary + 0x18, &state, sizeof(state)))
        return finish(SkeletonReadStage::dictionary_state);
    detail.entries = state.entries;
    detail.entry_count = state.count;
    if (!pointer(state.entries) || state.count <= 0 || state.count > 128 ||
        state.free_count < 0 || state.free_count > state.count ||
        !read(context, state.entries + 0x18, &capacity, 8) ||
        capacity < static_cast<std::uint64_t>(state.count) || capacity > 1024)
        return finish(SkeletonReadStage::dictionary_state);
    std::array<DictionaryEntry, 128> entries{};
    if (!read(context, state.entries + 0x20, entries.data(),
              static_cast<std::size_t>(state.count) * sizeof(DictionaryEntry)))
        return finish(SkeletonReadStage::dictionary_entries);
    std::array<std::uint64_t, kBodyBoneCount> transforms{};
    for (int i = 0; i < state.count; ++i) {
        const auto& entry = entries[static_cast<std::size_t>(i)];
        if (entry.hash < 0) continue;
        for (std::size_t bone = 0; bone < kBodyBoneCount; ++bone) {
            if (entry.key != kHumanBodyBoneIds[bone]) continue;
            if (detail.mapped_mask & (1U << bone))
                return finish(SkeletonReadStage::duplicate_bone);
            detail.mapped_mask |= 1U << bone;
            transforms[bone] = entry.transform;
            break;
        }
    }
    TransformCache cache{};
    PlayerSkeleton current{};
    for (std::size_t bone = 0; bone < transforms.size(); ++bone) {
        if (transform_position(context, transforms[bone], current.joints[bone], cache, read)) {
            current.mask |= 1U << bone;
            ++detail.valid_joint_count;
        }
    }
    detail.valid_mask = current.mask;
    if (!current.has(BodyBone::head) || !current.has(BodyBone::hips))
        return finish(SkeletonReadStage::transforms);
    // Reject model replacement, respawn, or dictionary changes during traversal.
    DictionaryState after{};
    std::uint64_t check = 0;
    if (!read(context, dictionary + 0x18, &after, sizeof(after)) ||
        std::memcmp(&state, &after, sizeof(state)) ||
        !read(context, actor + 0x10, &check, 8) || check != owner ||
        !read(context, actor + 0x28, &check, 8) || check != parts ||
        !read(context, parts + 0x20, &check, 8) || check != array ||
        !read(context, array + 0x20 + model_index * 8, &check, 8) || check != model ||
        !read(context, model + 0x30, &check, 8) || check != bindings ||
        !read(context, bindings + 0x20, &check, 8) || check != wrapper ||
        !read(context, wrapper + 0x10, &check, 8) || check != dictionary)
        return finish(SkeletonReadStage::snapshot);
    output = current;
    return finish(SkeletonReadStage::complete, true);
}

} // namespace so2::nerest
