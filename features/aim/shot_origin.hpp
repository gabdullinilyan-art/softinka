#pragma once

#include "game/player_equipment.hpp"
#include "game/player_skeleton.hpp"

namespace so2::nerest {

struct ShotOriginSource {
    std::uint64_t actor = 0;
    std::uint64_t weapon_part = 0;
    std::uint64_t weapon_object = 0;
    std::uint16_t instance = 0;
    std::uint8_t owner = 0;
    std::uint8_t weapon_id = 0;
};

// ufv.odbo (0x9729404) reads WeaponContext.HitTransform at nrk+40 and
// Transform.get_position for Ray.origin. The existing equipment snapshot gives
// the exact nrk/weapon pair; this read never scans actors or component arrays.
// Identity checks on both sides reject respawn, weapon and transform changes.
template <class Read>
bool read_shot_origin(const PatchContext& context, const ShotOriginSource& source,
                      Vector3 reference, Vector3& output, Read&& read,
                      std::uint64_t alternate_base = 0) {
    output = {};
    if (!context.cr3 || !context.base || !source.owner || source.owner > 63 ||
        !source.weapon_id || !equipment_pointer(source.actor) ||
        !equipment_pointer(source.weapon_part) ||
        !equipment_pointer(source.weapon_object) ||
        !skeleton_detail::position_valid(reference)) return false;
    std::uint64_t identity = 0, part_owner = 0, weapon = 0, transform = 0;
    std::uint8_t weapon_id = 0;
    if (!read(context, source.actor + 0x10, &identity, 8) || !identity ||
        static_cast<std::uint8_t>(identity >> 32) != source.owner ||
        static_cast<std::uint16_t>(identity >> 48) != source.instance ||
        !equipment_class_method(context, source.weapon_part, 0x1F0,
                                0x948953C, alternate_base, read) ||
        !read(context, source.weapon_part + 0x30, &part_owner, 8) ||
        part_owner != identity ||
        !read(context, source.weapon_part + 0x78, &weapon, 8) ||
        weapon != source.weapon_object ||
        !equipment_class_method(context, weapon, 0x1E0,
                                0x972C4B0, alternate_base, read) ||
        !read(context, weapon + 0x10, &weapon_id, 1) ||
        weapon_id != source.weapon_id ||
        !read(context, source.weapon_part + 0x40, &transform, 8) ||
        !equipment_pointer(transform)) return false;
    Vector3 point{};
    if (!read_transform_position(context, transform, point, read) ||
        !skeleton_detail::position_valid(point) || len3(point - reference) > 2.5f)
        return false;
    std::uint64_t identity_after = 0, owner_after = 0, weapon_after = 0,
                  transform_after = 0;
    std::uint8_t weapon_id_after = 0;
    if (!read(context, source.actor + 0x10, &identity_after, 8) ||
        identity_after != identity ||
        !read(context, source.weapon_part + 0x30, &owner_after, 8) ||
        owner_after != identity ||
        !read(context, source.weapon_part + 0x78, &weapon_after, 8) ||
        weapon_after != weapon ||
        !read(context, weapon + 0x10, &weapon_id_after, 1) ||
        weapon_id_after != weapon_id ||
        !read(context, source.weapon_part + 0x40, &transform_after, 8) ||
        transform_after != transform) return false;
    output = point;
    return true;
}

} // namespace so2::nerest
