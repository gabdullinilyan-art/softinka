#include "features/aim/auto_fire.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace so2::auto_fire {
namespace {

constexpr std::uint64_t kPartMethodRva = 0x948953C;     // nrk.mxmv, slot 5
constexpr std::uint64_t kWeaponMethodRva = 0x972C4B0;   // qjf.Equals, slot 4
constexpr std::uint64_t kGunDamageMethodRva = 0x972EF30; // GunParameters.get_Damage, slot 21

bool pointer_ok(std::uint64_t value) {
    return value >= UINT64_C(0x100000000) &&
           value < UINT64_C(0x7FFFFFFFFFFF) && !(value & 7);
}

template <class T>
bool read(const MemoryView& memory, std::uint64_t address, T& value) {
    return memory.read && address >= UINT64_C(0x100000000) &&
        address < UINT64_C(0x7FFFFFFFFFFF) &&
        memory.read(memory.context, address, &value, sizeof(value));
}

bool matching_method(const MemoryView& memory, std::uint64_t object,
                     std::uint64_t vtable_offset, std::uint64_t method_rva) {
    std::uint64_t klass = 0, method = 0;
    if (!read(memory, object, klass) || !pointer_ok(klass) ||
        !read(memory, klass + vtable_offset, method)) return false;
    return method == memory.libunity_base + method_rva ||
        (memory.alternate_libunity_base &&
         method == memory.alternate_libunity_base + method_rva);
}

bool preferable(const Decision& candidate, const Decision& best) {
    if (!best.fire) return true;
    if (candidate.lethal != best.lethal) return candidate.lethal;
    if (candidate.predicted_damage != best.predicted_damage)
        return candidate.predicted_damage > best.predicted_damage;
    if (candidate.target.screen_distance != best.target.screen_distance)
        return candidate.target.screen_distance < best.target.screen_distance;
    if (candidate.target.distance != best.target.distance)
        return candidate.target.distance < best.target.distance;
    if (candidate.target.object != best.target.object)
        return candidate.target.object < best.target.object;
    return static_cast<int>(candidate.target.bone) <
           static_cast<int>(best.target.bone);
}

} // namespace

std::optional<WeaponDamageProfile> read_weapon_damage(
    const MemoryView& memory, std::uint64_t local_actor,
    std::uint8_t expected_weapon_id, std::uint64_t weapon_part,
    std::uint64_t expected_weapon_object) {
    if (!memory.read || !memory.guest_pid || !memory.libunity_base ||
        !pointer_ok(local_actor) || !expected_weapon_id ||
        (weapon_part && !pointer_ok(weapon_part)) ||
        (expected_weapon_object && !pointer_ok(expected_weapon_object)))
        return std::nullopt;

    std::uint64_t identity = 0, parts = 0, array = 0, count = 0;
    if (!read(memory, local_actor + 0x10, identity) || !identity)
        return std::nullopt;

    std::array<std::uint64_t, 128> entries{};
    if (weapon_part) {
        // The worker's equipment sample has already resolved this exact nrk.
        // Revalidate it below, without traversing every actor component again.
        entries[0] = weapon_part;
        count = 1;
    } else {
        if (!read(memory, local_actor + 0x28, parts) || !pointer_ok(parts) ||
            !read(memory, parts + 0x20, array) || !pointer_ok(array) ||
            !read(memory, array + 0x18, count) || !count || count > 128 ||
            !memory.read(memory.context, array + 0x20, entries.data(),
                static_cast<std::uint32_t>(count * sizeof(entries[0]))))
            return std::nullopt;
    }

    for (std::uint64_t i = 0; i < count; ++i) {
        const auto part = entries[static_cast<std::size_t>(i)];
        std::uint64_t part_owner = 0, weapon = 0, parameters = 0, damage = 0;
        std::uint8_t weapon_id = 0;
        if (!pointer_ok(part) ||
            !matching_method(memory, part, 0x1F0, kPartMethodRva) ||
            !read(memory, part + 0x30, part_owner) || part_owner != identity ||
            !read(memory, part + 0x78, weapon) || !pointer_ok(weapon) ||
            (expected_weapon_object && weapon != expected_weapon_object) ||
            !matching_method(memory, weapon, 0x1E0, kWeaponMethodRva) ||
            !read(memory, weapon + 0x10, weapon_id) ||
            weapon_id != expected_weapon_id ||
            !read(memory, weapon + 0x60, parameters) ||
            !pointer_ok(parameters) ||
            !matching_method(memory, parameters, 0x2F0, kGunDamageMethodRva) ||
            !read(memory, parameters + 0x60, damage) || !pointer_ok(damage))
            continue;

        WeaponDamageProfile profile{};
        profile.guest_pid = memory.guest_pid;
        profile.weapon_id = weapon_id;
        profile.weapon_object = weapon;
        profile.weapon_part = part;
        profile.parameters_object = parameters;
        profile.damage_object = damage;
        if (!read(memory, parameters + 0x50, profile.range) ||
            !read(memory, damage + 0x10, profile.head) ||
            !read(memory, damage + 0x12, profile.chest_and_arms) ||
            !read(memory, damage + 0x14, profile.stomach) ||
            !read(memory, damage + 0x16, profile.legs) ||
            !read(memory, damage + 0x18, profile.distance_damage_curve) ||
            !read(memory, damage + 0x20, profile.distance_armor_curve) ||
            !read(memory, damage + 0x2C, profile.penetration_power) ||
            !read(memory, damage + 0x30, profile.armor_penetration))
            continue;

        if (!std::isfinite(profile.range) || profile.range <= 0.f ||
            profile.range > 2000.f ||
            profile.head <= 0 || profile.head > 10000 ||
            profile.chest_and_arms <= 0 || profile.chest_and_arms > 10000 ||
            profile.stomach <= 0 || profile.stomach > 10000 ||
            profile.legs <= 0 || profile.legs > 10000 ||
            (profile.distance_damage_curve &&
             !pointer_ok(profile.distance_damage_curve)) ||
            (profile.distance_armor_curve &&
             !pointer_ok(profile.distance_armor_curve)) ||
             profile.penetration_power < 0 || profile.penetration_power > 1000 ||
            profile.armor_penetration < 0 || profile.armor_penetration > 1000)
            continue;

        std::uint64_t identity_after = 0, weapon_after = 0,
                      parameters_after = 0, damage_after = 0;
        std::uint8_t weapon_id_after = 0;
        if (!read(memory, local_actor + 0x10, identity_after) ||
            identity_after != identity ||
            !read(memory, part + 0x78, weapon_after) ||
            weapon_after != weapon ||
            !read(memory, weapon + 0x10, weapon_id_after) ||
            weapon_id_after != weapon_id ||
            !read(memory, weapon + 0x60, parameters_after) ||
            parameters_after != parameters ||
            !read(memory, parameters + 0x60, damage_after) ||
            damage_after != damage)
            return std::nullopt;
        return profile;
    }
    return std::nullopt;
}

bool WeaponIdentity::operator==(const WeaponIdentity& other) const {
    return guest_pid == other.guest_pid && actor == other.actor &&
        weapon_part == other.weapon_part && weapon_object == other.weapon_object &&
        instance == other.instance && weapon_id == other.weapon_id;
}

void WeaponDamageCache::clear() {
    snapshot_ = {};
    attempted_ms_ = base_ = alternate_base_ = 0;
    attempted_ = false;
}

void WeaponDamageCache::refresh(const MemoryView& memory,
    const WeaponIdentity& identity, std::uint64_t now_ms) {
    if (!now_ms || !memory.read || !memory.guest_pid ||
        identity.guest_pid != memory.guest_pid || !pointer_ok(identity.actor) ||
        !pointer_ok(identity.weapon_part) || !pointer_ok(identity.weapon_object) ||
        !identity.weapon_id || !memory.libunity_base) {
        clear();
        return;
    }
    const bool same = snapshot_.identity == identity &&
        base_ == memory.libunity_base && alternate_base_ == memory.alternate_libunity_base;
    if (same && attempted_ && now_ms >= attempted_ms_ &&
        now_ms - attempted_ms_ < 75) return;
    const WeaponDamageSnapshot previous = same ? snapshot_ : WeaponDamageSnapshot{};
    // A new actor, weapon or libunity base invalidates the old profile before
    // any read. For the same identity, one failed guest read may briefly use
    // the last validated values, but never extend their original 150 ms age.
    snapshot_ = {identity, 0, std::nullopt};
    base_ = memory.libunity_base;
    alternate_base_ = memory.alternate_libunity_base;
    attempted_ = true;
    attempted_ms_ = now_ms;
    snapshot_.profile = read_weapon_damage(memory, identity.actor,
        identity.weapon_id, identity.weapon_part, identity.weapon_object);
    if (snapshot_.profile) {
        snapshot_.sampled_ms = now_ms;
    } else if (same && previous.profile && previous.sampled_ms &&
               now_ms >= previous.sampled_ms &&
               now_ms - previous.sampled_ms <= 150) {
        snapshot_ = previous;
    }
}

std::optional<WeaponDamageProfile> WeaponDamageCache::lookup(
    const WeaponDamageSnapshot& snapshot, const WeaponIdentity& identity,
    std::uint64_t now_ms) {
    if (!(snapshot.identity == identity) || !snapshot.profile ||
        !snapshot.sampled_ms || now_ms < snapshot.sampled_ms ||
        now_ms - snapshot.sampled_ms > 150 ||
        snapshot.profile->guest_pid != identity.guest_pid ||
        snapshot.profile->weapon_id != identity.weapon_id ||
        snapshot.profile->weapon_part != identity.weapon_part ||
        snapshot.profile->weapon_object != identity.weapon_object)
        return std::nullopt;
    return snapshot.profile;
}

std::optional<float> damage_curve_argument(const WeaponDamageProfile& profile,
                                           float shot_distance_m) {
    if (!std::isfinite(shot_distance_m) || shot_distance_m <= 0.f ||
        !std::isfinite(profile.range) || profile.range <= 0.f ||
        shot_distance_m > profile.range) return std::nullopt;
    const float argument = shot_distance_m / 100.f;
    if (!std::isfinite(argument) || argument <= 0.f || argument > 8.f)
        return std::nullopt;
    return argument;
}

int estimate_clear_los_hp_damage(const WeaponDamageProfile& profile,
    aim_target::Bone bone, float damage_multiplier, std::uint16_t armor,
    bool armor_valid, bool helmet_valid, bool has_helmet,
    float verified_penetration_ratio) {
    if (!armor_valid || !std::isfinite(damage_multiplier) ||
        damage_multiplier <= 0.f || damage_multiplier > 10.f ||
        !std::isfinite(verified_penetration_ratio) ||
        verified_penetration_ratio <= 0.f ||
        verified_penetration_ratio > 1.f) return 0;
    int base = profile.chest_and_arms;
    switch (bone) {
    case aim_target::Bone::head:
    case aim_target::Bone::neck: base = profile.head; break;
    case aim_target::Bone::spine:
    case aim_target::Bone::hips: base = profile.stomach; break;
    case aim_target::Bone::left_upper_leg:
    case aim_target::Bone::left_lower_leg:
    case aim_target::Bone::left_foot:
    case aim_target::Bone::right_upper_leg:
    case aim_target::Bone::right_lower_leg:
    case aim_target::Bone::right_foot: base = profile.legs; break;
    case aim_target::Bone::nearest:
    case aim_target::Bone::count: return 0;
    default: break;
    }
    const float clear_scaled = static_cast<float>(base) * damage_multiplier;
    const double scaled = static_cast<double>(clear_scaled) *
                          static_cast<double>(verified_penetration_ratio);
    if (base <= 0 || !std::isfinite(scaled) || scaled < 1.f || scaled > 10000.f)
        return 0;
    // The game rounds ties to even. Flooring is a conservative bound when
    // comparing against the requested minimum damage and lethal threshold.
    const int raw = static_cast<int>(std::floor(scaled));
    const int penetration = std::clamp(profile.armor_penetration, 0, 100);
    const int potential_absorb = raw * (100 - penetration) / 100;
    const bool leg = bone >= aim_target::Bone::left_upper_leg &&
                     bone <= aim_target::Bone::right_foot;
    const bool unprotected_head =
        (bone == aim_target::Bone::head || bone == aim_target::Bone::neck) &&
        helmet_valid && !has_helmet;
    const int absorbed = (leg || unprotected_head) ? 0 :
        std::min(static_cast<int>(armor), potential_absorb);
    return raw - absorbed;
}

Decision decide(const Query& query) {
    Decision best{};
    Decision preferred{};
    if (!query.enabled || !query.silent_enabled || !query.candidates ||
        !query.count || !query.predict || !query.aim_options.visibility_filter ||
        (query.exact_geometry_only && !query.resolve_geometry) ||
        query.minimum_damage < 0 || query.minimum_damage > 1000)
        return best;
    const int requested = static_cast<int>(query.body_part);
    if (requested < 0 || requested > static_cast<int>(aim_target::Bone::nearest))
        return best;
    const int first = query.body_part == aim_target::Bone::nearest ? 0 : requested;
    const int end = query.body_part == aim_target::Bone::nearest
        ? static_cast<int>(aim_target::Bone::nearest) : first + 1;
    std::size_t candidates = 0, visible_hitbox_points = 0, predicted_points = 0;
    int highest_predicted_damage = 0;
    camera_projection::CameraFrame camera{};
    if (query.resolve_geometry &&
        !camera_projection::inspect(query.context.matrix, camera,
            query.context.width / query.context.height)) return best;

    for (std::size_t i = 0; i < query.count; ++i) {
        const auto& candidate = query.candidates[i];
        if (candidate.valid && candidate.object && candidate.owner &&
            !candidate.local && candidate.object != query.context.local_object &&
            candidate.owner != query.context.local_owner && candidate.alive &&
            candidate.hp && candidate.sampled_ms &&
            candidate.sampled_ms <= query.context.now_ms &&
            query.context.now_ms - candidate.sampled_ms <= query.aim_options.max_age_ms &&
            (!query.aim_options.team_check ||
             (candidate.team >= 0 && candidate.team != query.context.local_team)))
            ++candidates;
        for (int bone = first; bone < end; ++bone) {
            if (query.exact_geometry_only &&
                (!candidate.geometry_requested ||
                 candidate.geometry_human_bone !=
                     nerest::kHumanBodyBoneIds[static_cast<std::size_t>(
                         aim_target::kBones[bone])]))
                continue;
            auto options = query.aim_options;
            options.bone = static_cast<aim_target::Bone>(bone);
            auto target = aim_target::select(&candidate, 1, query.context, options);
            if (!target.found || !target.hitbox_read_valid ||
                !target.selected_bone_has_hitbox) continue;
            ResolvedGeometry geometry{target.world, {}};
            if (query.resolve_geometry) {
                if (!query.resolve_geometry(query.resolve_context, candidate,
                        target, geometry) ||
                    !camera_projection::finite(geometry.point) ||
                    !camera_projection::finite(geometry.origin)) continue;
                camera_projection::ScreenPoint screen{};
                if (!camera_projection::project(query.context.matrix, geometry.point,
                        query.context.width, query.context.height, screen) ||
                    screen.x < 0.f || screen.x > query.context.width ||
                    screen.y < 0.f || screen.y > query.context.height) continue;
                const double sx = double(screen.x) - query.context.width * .5;
                const double sy = double(screen.y) - query.context.height * .5;
                const double distance_px = std::hypot(sx, sy);
                const double dx = double(geometry.point.x) - camera.eye.x;
                const double dy = double(geometry.point.y) - camera.eye.y;
                const double dz = double(geometry.point.z) - camera.eye.z;
                const double distance_m = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (!std::isfinite(distance_px) ||
                    distance_px > query.aim_options.fov_px ||
                    !std::isfinite(distance_m) || distance_m <= .01 ||
                    distance_m > query.aim_options.max_distance) continue;
                target.world = geometry.point;
                target.screen = screen;
                target.screen_distance = static_cast<float>(distance_px);
                target.distance = static_cast<float>(distance_m);
            }
            ++visible_hitbox_points;
            const auto estimate = query.predict(query.predict_context, candidate,
                                                target, geometry);
            if (!estimate.valid || estimate.damage <= 0 || estimate.damage > 10000)
                continue;
            ++predicted_points;
            highest_predicted_damage = std::max(highest_predicted_damage, estimate.damage);
            const bool lethal = estimate.damage >= candidate.hp;
            if (!lethal && estimate.damage < query.minimum_damage) continue;
            Decision current{};
            current.fire = true;
            current.target = target;
            current.predicted_damage = estimate.damage;
            current.lethal = lethal;
            current.geometry = geometry;
            if (preferable(current, best)) best = current;
            if (candidate.object == query.preferred_object &&
                candidate.owner == query.preferred_owner &&
                preferable(current, preferred)) preferred = current;
        }
    }
    if (best.fire && preferred.fire &&
        std::isfinite(query.switch_margin_px) && query.switch_margin_px > 0.f &&
        query.damage_switch_margin >= 0 &&
        preferred.lethal == best.lethal &&
        preferred.predicted_damage + std::min(query.damage_switch_margin, 5) >=
            best.predicted_damage &&
        preferred.target.screen_distance <= best.target.screen_distance +
            std::min(query.switch_margin_px, 12.f))
        best = preferred;
    best.candidates = candidates;
    best.visible_hitbox_points = visible_hitbox_points;
    best.predicted_points = predicted_points;
    best.highest_predicted_damage = highest_predicted_damage;
    return best;
}

} // namespace so2::auto_fire
