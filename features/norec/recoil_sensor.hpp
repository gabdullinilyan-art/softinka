#pragma once

#include "game/player_equipment.hpp"
#include <cmath>
#include <cstring>

namespace so2::nerest {

struct RecoilSample {
    float yaw_degrees = 0, pitch_degrees = 0, shot_time = 0;
    std::uint64_t weapon = 0, identity = 0, sampled_ms = 0;
};

struct RecoilSource {
    std::uint64_t actor = 0, identity = 0, component = 0, klass = 0, weapon = 0;
    bool operator==(const RecoilSource& other) const {
        return actor == other.actor && identity == other.identity && component == other.component &&
            klass == other.klass && weapon == other.weapon;
    }
};

template <class Read>
bool resolve_recoil_source(const PatchContext& context, std::uint64_t actor,
                           RecoilSource& result, Read&& read, std::uint64_t alternate_base = 0) {
    result = {};
    std::uint64_t identity = 0, parts = 0, array = 0, count = 0;
    if (!equipment_pointer(actor) || !read(context, actor + 0x10, &identity, 8) || !identity ||
        !read(context, actor + 0x28, &parts, 8) || !equipment_pointer(parts) ||
        !read(context, parts + 0x20, &array, 8) || !equipment_pointer(array) ||
        !read(context, array + 0x18, &count, 8) || count == 0 || count > 128) return false;
    std::array<std::uint64_t, 128> entries{};
    if (!read(context, array + 0x20, entries.data(), static_cast<std::size_t>(count) * 8)) return false;
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto component = entries[static_cast<std::size_t>(i)];
        std::uint64_t owner = 0, weapon = 0, gun = 0, identity_after = 0, weapon_after = 0, klass = 0;
        if (!equipment_class_method(context, component, 0x1F0, 0x948953C, alternate_base, read) ||
            !read(context, component, &klass, 8) ||
            !read(context, component + 0x30, &owner, 8) || owner != identity ||
            !read(context, component + 0x78, &weapon, 8) ||
            !equipment_class_method(context, weapon, 0x1E0, 0x972C4B0, alternate_base, read) ||
            !read(context, weapon + 0x60, &gun, 8) ||
            !equipment_class_method(context, gun, 0x330, 0x973104C, alternate_base, read) ||
            !read(context, component + 0x78, &weapon_after, 8) || weapon != weapon_after ||
            !read(context, actor + 0x10, &identity_after, 8) || identity != identity_after) continue;
        result = {actor, identity, component, klass, weapon};
        return true;
    }
    return false;
}

// nrk+30 owns WeaponContext. ELF 9729448/972976C scales ActualPoint by
// RecoilContext.RecoilMult; 97297E4 uses AngleAxis(x,up), AngleAxis(-y,right).
// The result is yaw-right/pitch-up in degrees, independent of mouse movement.
template <class Read>
bool read_recoil_sample(const PatchContext& context, const RecoilSource& source,
                        RecoilSample& result, Read&& read) {
    result = {};
    if (!equipment_pointer(source.component) || !equipment_pointer(source.actor) || !source.weapon) return false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::uint64_t klass = 0, owner = 0, identity = 0, weapon = 0, weapon_after = 0, stats = 0;
        std::uint16_t health = 0;
        std::array<float, 8> state{}, state_after{};
        float multiplier = 0, multiplier_after = 0;
        if (!read(context, source.component, &klass, 8) || klass != source.klass ||
            !read(context, source.actor + 0x10, &identity, 8) || identity != source.identity ||
            !read(context, source.actor + 0x70, &stats, 8) || !equipment_pointer(stats) ||
            !read(context, stats + 0x10, &health, sizeof(health)) || !health ||
            !read(context, source.component + 0x30, &owner, 8) || owner != identity ||
            !read(context, source.component + 0x78, &weapon, 8) || weapon != source.weapon ||
            !read(context, source.component + 0x70, &multiplier, 4) ||
            !read(context, source.component + 0x98, state.data(), sizeof(state)) ||
            !read(context, source.component + 0x98, state_after.data(), sizeof(state_after)) ||
            !read(context, source.component + 0x70, &multiplier_after, 4) ||
            !read(context, source.component + 0x78, &weapon_after, 8) || weapon_after != weapon) return false;
        if (state != state_after || multiplier != multiplier_after) continue;
        for (float value : state) if (!std::isfinite(value)) return false;
        if (!std::isfinite(multiplier) || multiplier < 0.f || multiplier > 10.f || state[7] < 0.f) return false;
        const float yaw = state[4] * multiplier, pitch = state[5] * multiplier;
        if (std::fabs(yaw) > 90.f || std::fabs(pitch) > 90.f) return false;
        if (!read(context, source.actor + 0x10, &identity, 8) || identity != source.identity) return false;
        result.yaw_degrees = yaw; result.pitch_degrees = pitch; result.shot_time = state[7];
        result.weapon = weapon; result.identity = identity;
        return true;
    }
    return false;
}

} // namespace so2::nerest
