#pragma once

#include "features/aim/aim_target.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace so2::auto_fire {

// Damage values and curve references are read from the *current* game's
// WeaponDamage object. A curve reference alone is not an evaluated multiplier.
struct WeaponDamageProfile {
    std::uint32_t guest_pid = 0;
    std::uint8_t weapon_id = 0;
    std::uint64_t weapon_object = 0;
    std::uint64_t weapon_part = 0;
    std::uint64_t parameters_object = 0;
    std::uint64_t damage_object = 0;
    std::uint64_t distance_damage_curve = 0;
    std::uint64_t distance_armor_curve = 0;
    std::int16_t head = 0;
    std::int16_t chest_and_arms = 0;
    std::int16_t stomach = 0;
    std::int16_t legs = 0;
    std::int32_t penetration_power = 0;
    std::int32_t armor_penetration = 0;
    float range = 0.f;
};

using ReadMemoryFn = bool (*)(void* context, std::uint64_t address,
                              void* destination, std::uint32_t size);

struct MemoryView {
    void* context = nullptr;
    ReadMemoryFn read = nullptr;
    std::uint64_t libunity_base = 0;
    std::uint64_t alternate_libunity_base = 0;
    std::uint32_t guest_pid = 0;
};

// Resolves the active qjf weapon from the local actor's validated nrk part,
// then reads GunParameters -> WeaponDamage. If any identity or pointer changes
// during the read, no profile is returned. The caller should cache only for a
// short interval and re-check weapon identity before using the profile.
std::optional<WeaponDamageProfile> read_weapon_damage(
    const MemoryView& memory, std::uint64_t local_actor,
    std::uint8_t expected_weapon_id, std::uint64_t weapon_part = 0,
    std::uint64_t expected_weapon_object = 0);

struct WeaponIdentity {
    std::uint32_t guest_pid = 0;
    std::uint64_t actor = 0;
    std::uint64_t weapon_part = 0;
    std::uint64_t weapon_object = 0;
    std::uint16_t instance = 0;
    std::uint8_t weapon_id = 0;

    bool operator==(const WeaponIdentity& other) const;
};

struct WeaponDamageSnapshot {
    WeaponIdentity identity{};
    std::uint64_t sampled_ms = 0;
    std::optional<WeaponDamageProfile> profile;
};

// The engine worker owns this cache. Neither snapshot publication nor lookup
// performs guest reads, and unsuccessful reads receive the same retry backoff
// as successful reads. A new actor, spawn, PID or active weapon invalidates it.
class WeaponDamageCache {
public:
    void clear();
    void refresh(const MemoryView& memory, const WeaponIdentity& identity,
                 std::uint64_t now_ms);
    const WeaponDamageSnapshot& snapshot() const { return snapshot_; }
    static std::optional<WeaponDamageProfile> lookup(
        const WeaponDamageSnapshot& snapshot, const WeaponIdentity& identity,
        std::uint64_t now_ms);

private:
    WeaponDamageSnapshot snapshot_{};
    std::uint64_t attempted_ms_ = 0;
    std::uint64_t base_ = 0;
    std::uint64_t alternate_base_ = 0;
    bool attempted_ = false;
};

// GunParameters.ljvi divides shot distance in meters by the fixed constant
// 100 before evaluating WeaponDamage.DistanceDamageMult. Distance is also the
// weapon's maximum hit range, not the curve's normalization scale.
std::optional<float> damage_curve_argument(const WeaponDamageProfile& profile,
                                           float shot_distance_m);

// Conservative HP estimate for a clear shot after Unity evaluated the current
// weapon's distance curve. The optional ratio is the verified remaining
// penetration power divided by initial power from the game's shot path. It
// scales raw damage before armor; 1 preserves the clear-LOS estimate. A zero
// result means the threshold cannot be proven.
int estimate_clear_los_hp_damage(const WeaponDamageProfile& profile,
    aim_target::Bone bone, float damage_multiplier, std::uint16_t armor,
    bool armor_valid, bool helmet_valid, bool has_helmet,
    float verified_penetration_ratio = 1.f);

// The caller must supply a trustworthy estimate that includes distance and
// armor. `valid=false` means no shot, including when a curve is unevaluated.
struct Prediction {
    bool valid = false;
    int damage = 0;
};
struct ResolvedGeometry {
    Vector3 point{};
    Vector3 origin{};
    float damage_ratio = 1.f;
};
using ResolveGeometryFn = bool (*)(void* context,
    const aim_target::Candidate& candidate,
    const aim_target::Selection& selection, ResolvedGeometry& geometry);
using PredictDamageFn = Prediction (*)(void* context,
    const aim_target::Candidate& candidate,
    const aim_target::Selection& selection,
    const ResolvedGeometry& geometry);

struct Query {
    bool enabled = false;
    bool silent_enabled = false;
    const aim_target::Candidate* candidates = nullptr;
    std::size_t count = 0;
    aim_target::Context context{};
    aim_target::Options aim_options{};
    // Bone::nearest means any named part whose exact point is visible.
    aim_target::Bone body_part = aim_target::Bone::nearest;
    // The guest confirms one collider per actor in each visibility reply.
    // When set, evaluate damage only for that named collider, even if two
    // skeleton joints have coincident world positions.
    bool exact_geometry_only = false;
    int minimum_damage = 0;
    // Optional retention of the previously acknowledged actor. It applies
    // only between fully verified shots with the same lethal status. The
    // bounds prevent a stale target from displacing a materially better one.
    std::uint64_t preferred_object = 0;
    std::uint32_t preferred_owner = 0;
    float switch_margin_px = 0.f;
    int damage_switch_margin = 0;
    // Resolve the exact collider centre and shot origin before pricing it.
    // Required when exact_geometry_only is true. A stale or moved collider
    // leaves this point unevaluated rather than reusing skeleton damage.
    ResolveGeometryFn resolve_geometry = nullptr;
    void* resolve_context = nullptr;
    PredictDamageFn predict = nullptr;
    void* predict_context = nullptr;
};

struct Decision {
    bool fire = false;
    aim_target::Selection target{};
    int predicted_damage = 0;
    bool lethal = false;
    ResolvedGeometry geometry{};
    // Diagnostic stages: live opposing snapshots, strict visible confirmed
    // hitbox points inside FOV, then evaluated positive damage predictions.
    // highest_predicted_damage includes points rejected by minimum_damage.
    std::size_t candidates = 0;
    std::size_t visible_hitbox_points = 0;
    std::size_t predicted_points = 0;
    int highest_predicted_damage = 0;
};

// Requires aim_options.visibility_filter to check *strict* guest raycast
// visibility. Unknown, occluded and missing hitbox readings all wait.
// Lethal shots override the configured minimum damage; otherwise the estimate
// must meet or exceed the threshold. Among valid points, lethal comes first,
// then greater damage, then proximity to the crosshair.
Decision decide(const Query& query);

} // namespace so2::auto_fire
