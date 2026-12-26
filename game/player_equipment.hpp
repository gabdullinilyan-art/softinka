#pragma once

#include "features/norec/recoil_patch.hpp"
#include <array>
#include <cstdint>
#include <cmath>

namespace so2::nerest {

struct PlayerEquipment {
    struct GrenadeThrow {
        float offset[3]{};
        float up_length = 0.f, force = 0.f, lifetime = 0.f;
        float detonation_time = 0.f;
        float movement_gain = 0.f, movement_limit = 0.f;
        float near_offset[3]{}, near_up_length = 0.f, near_force = 0.f;
        std::uint64_t parameters_object = 0;
        bool near_valid = false;
        bool valid = false;
    } grenade;
    std::uint16_t armor = 0;
    std::uint16_t max_armor = 0;
    bool armor_valid = false;
    bool has_helmet = false;
    bool helmet_valid = false;
    std::uint8_t weapon_id = 0;
    bool weapon_valid = false;
    std::uint64_t weapon_part = 0;
    std::uint64_t weapon_object = 0;
};

// dump100.cs: WeaponIds fields, initialized by local libunity.so RVA 0x9733B5C.
// These are gameplay IDs. In particular Hands=71; the legacy yrr skin enum
// calls 71 a bayonet and cannot be used for an actor's active WeaponId.
inline const char* player_weapon_name(std::uint8_t id) {
    switch (id) {
    case 0: return "";
    case 11: return "G22";
    case 12: return "USP";
    case 13: return "P350";
    case 15: return "Desert Eagle";
    case 16: return "TEC-9";
    case 17: return "Five-Seven";
    case 18: return "Dual Berettas";
    case 32: return "UMP45";
    case 33: return "Akimbo Uzi";
    case 34: return "MP7";
    case 35: return "P90";
    case 36: return "MP5";
    case 37: return "MAC10";
    case 42: return "VAL";
    case 43: return "M4A1";
    case 44: return "AKR";
    case 45: return "AKR12";
    case 46: return "M4";
    case 47: return "M16";
    case 48: return "FAMAS";
    case 49: return "FN FAL";
    case 51: return "AWM";
    case 52: return "M40";
    case 53: return "M110";
    case 54: return "Mallard";
    case 62: return "SM1014";
    case 63: return "FabM";
    case 64: return "M60";
    case 65: return "SPAS";
    case 70: return "Knife";
    case 71: return "Hands";
    case 91: return "HE Grenade";
    case 92: return "Smoke";
    case 93: return "Flashbang";
    case 94: return "Molotov";
    case 95: return "Incendiary";
    case 100: return "Bomb";
    case 101: return "Defuser";
    case 102: return "Defuse Kit";
    case 110: return "Vest";
    case 111: return "Vest + Helmet";
    default: return nullptr;
    }
}

inline bool equipment_pointer(std::uint64_t pointer) {
    return pointer >= 0x100000000ULL && pointer < 0x7FFFFFFFFFFFULL && !(pointer & 7);
}

template <class Read>
bool equipment_class_method(const PatchContext& context, std::uint64_t object,
                            std::uint64_t slot, std::uint64_t method,
                            std::uint64_t alternate_base, Read&& read) {
    std::uint64_t klass = 0, actual = 0;
    return equipment_pointer(object) && read(context, object, &klass, 8) &&
        equipment_pointer(klass) && read(context, klass + slot, &actual, 8) &&
        ((context.base && actual == context.base + method) ||
         (alternate_base && actual == alternate_base + method));
}

// Read the same fields for world-list and fallback actors. A successful zero
// armor value is distinct from a failed read; no previous weapon is retained
// across a failed sample or a switch. The reader never writes game memory.
template <class Read>
PlayerEquipment read_player_equipment(const PatchContext& context, std::uint64_t actor,
                                     std::uint64_t stats, Read&& read,
                                     std::uint64_t alternate_base = 0,
                                     bool read_grenade_profile = true) {
    PlayerEquipment result{};
    if (!equipment_pointer(actor)) return result;
    std::uint64_t identity = 0, current_stats = 0;
    if (!read(context, actor + 0x10, &identity, 8) || !identity) return result;

    // ylw+16 current, +18 minimum, +1A maximum: dump100.cs and 03_hp.md.
    std::array<std::uint16_t, 3> armor{};
    if (equipment_pointer(stats) && read(context, stats + 0x16, armor.data(), sizeof(armor)) &&
        armor[1] <= armor[0] && armor[0] <= armor[2] && armor[2] <= 1000 &&
        read(context, actor + 0x70, &current_stats, 8) && current_stats == stats) {
        result.armor = armor[0];
        result.max_armor = armor[2];
        result.armor_valid = true;
        std::uint8_t helmet = 0;
        if (read(context, stats + 0x1C, &helmet, 1) && helmet <= 1) {
            result.has_helmet = helmet != 0;
            result.helmet_valid = true;
        }
    }

    std::uint64_t parts = 0, array = 0, count = 0;
    if (read(context, actor + 0x28, &parts, 8) && equipment_pointer(parts) &&
        read(context, parts + 0x20, &array, 8) && equipment_pointer(array) &&
        read(context, array + 0x18, &count, 8) && count > 0 && count <= 128) {
        std::array<std::uint64_t, 128> entries{};
        if (read(context, array + 0x20, entries.data(), static_cast<std::uint32_t>(count * 8))) {
            for (std::uint64_t i = 0; i < count; ++i) {
                const auto part = entries[static_cast<std::size_t>(i)];
                std::uint64_t owner = 0, weapon = 0, weapon_after = 0;
                // nrk.mxmv returns &WeaponContext at +30; ActiveWeapon is
                // context+48. qjf.neos (RVA 9735590) loads its byte at +10.
                if (!equipment_class_method(context, part, 0x1F0, 0x948953C, alternate_base, read) ||
                    !read(context, part + 0x30, &owner, 8) || owner != identity ||
                    !read(context, part + 0x78, &weapon, 8) ||
                    !equipment_class_method(context, weapon, 0x1E0, 0x972C4B0, alternate_base, read))
                    continue;
                std::uint8_t id = 0, id_after = 0;
                if (!read(context, weapon + 0x10, &id, 1) || !player_weapon_name(id) ||
                    !read(context, part + 0x78, &weapon_after, 8) || weapon_after != weapon ||
                    !read(context, weapon + 0x10, &id_after, 1) || id_after != id) continue;
                result.weapon_id = id;
                result.weapon_valid = true;
                result.weapon_part = part;
                result.weapon_object = weapon;
                if (read_grenade_profile && id >= 91 && id <= 95) {
                    // qjf.fvua is the active built-in weapon parameters.
                    // GrenadeParameters.FarThrowParameters at +0x40, then
                    // ThrowParameters.Offset/UpVectorLength/ThrowForce.
                    std::uint64_t parameters = 0, far_throw = 0;
                    struct ThrowFields {
                        float offset[3], up_length, force, movement_gain,
                              movement_limit, angular_velocity;
                    } values{}, near_values{};
                    std::uint64_t near_throw = 0;
                    float lifetime = 0.f, detonation_time = 0.f;
                    // The base Lifetime controls the grenade object's lifetime.
                    // The fuse used by the trajectory is subtype specific.
                    const std::uint64_t detonation_offset = id == 91 ? 0x84 : 0x74;
                    if (read(context, weapon + 0x60, &parameters, 8) &&
                        equipment_pointer(parameters) &&
                        read(context, parameters + 0x40, &far_throw, 8) &&
                        equipment_pointer(far_throw) &&
                        read(context, far_throw + 0x10, &values, sizeof(values)) &&
                        read(context, parameters + 0x64, &lifetime, 4) &&
                        read(context, parameters + detonation_offset, &detonation_time, 4) &&
                        std::isfinite(values.offset[0]) &&
                        std::isfinite(values.offset[1]) &&
                        std::isfinite(values.offset[2]) &&
                        std::isfinite(values.up_length) &&
                        std::isfinite(values.force) &&
                        std::isfinite(detonation_time) &&
                        values.force >= 2.f && values.force <= 40.f &&
                        values.movement_gain >= 0.f && values.movement_gain <= 5.f &&
                        values.movement_limit >= 0.f && values.movement_limit <= 30.f &&
                        values.up_length >= -.5f && values.up_length <= 2.f &&
                        detonation_time >= .1f && detonation_time <= 10.f &&
                        std::fabs(values.offset[0]) < 3.f &&
                        std::fabs(values.offset[1]) < 3.f &&
                        std::fabs(values.offset[2]) < 3.f) {
                        for (int axis=0;axis<3;++axis)
                            result.grenade.offset[axis]=values.offset[axis];
                        result.grenade.up_length=values.up_length;
                        result.grenade.force=values.force;
                        result.grenade.movement_gain=values.movement_gain;
                        result.grenade.movement_limit=values.movement_limit;
                        result.grenade.lifetime=std::isfinite(lifetime) &&
                            lifetime >= 0.f && lifetime <= 120.f ? lifetime : 0.f;
                        result.grenade.detonation_time=detonation_time;
                        result.grenade.parameters_object=parameters;
                        result.grenade.valid=true;
                        if (read(context,parameters+0x48,&near_throw,8) &&
                            equipment_pointer(near_throw) &&
                            read(context,near_throw+0x10,&near_values,sizeof(near_values)) &&
                            std::isfinite(near_values.force) &&
                            near_values.force>=1.f && near_values.force<=40.f &&
                            std::isfinite(near_values.up_length) &&
                            near_values.up_length>=-.5f && near_values.up_length<=2.f &&
                            std::isfinite(near_values.offset[0]) &&
                            std::isfinite(near_values.offset[1]) &&
                            std::isfinite(near_values.offset[2]) &&
                            std::fabs(near_values.offset[0]) < 3.f &&
                            std::fabs(near_values.offset[1]) < 3.f &&
                            std::fabs(near_values.offset[2]) < 3.f) {
                            for (int axis=0;axis<3;++axis)
                                result.grenade.near_offset[axis]=near_values.offset[axis];
                            result.grenade.near_up_length=near_values.up_length;
                            result.grenade.near_force=near_values.force;
                            result.grenade.near_valid=true;
                        }
                    }
                }
                break;
            }
        }
    }
    std::uint64_t identity_after = 0;
    if (!read(context, actor + 0x10, &identity_after, 8) || identity_after != identity)
        return {};
    return result;
}

} // namespace so2::nerest
