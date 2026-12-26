#pragma once

#include <cstddef>
#include <cstdint>

namespace so2::damage_bridge {

struct Sample {
    std::uint64_t actor_key = 0;
    std::uint8_t owner = 0;
    std::uint8_t point_id = 0;
    // Shot-to-hit meters / 100, matching GunParameters.ljvi's curve input.
    float distance = 0.f;
};

struct Multipliers {
    float damage = 0.f;
    float armor = 0.f;
};

void start();
void stop();
bool connected();

// Copies a current WeaponDamage identity and normalized target distances. A
// null curve pointer denotes the game's 1.0 fallback; a non-null pointer must
// name a managed curve. The TCP worker queries asynchronously without waiting
// on the render frame. An empty or invalid query clears the cached answer.
void publish(std::uint32_t guest_pid, std::uint64_t damage_object,
             std::uint64_t damage_curve, std::uint64_t armor_curve,
             const Sample* samples, std::size_t count);

// Succeeds only for a recent answer from the same guest process, connection,
// damage object, managed curves, actor, owner, point id and sampled ratio. Unavailable
// or unevaluated multipliers fail closed. Target ranking and unrelated changes
// to the sample count do not invalidate an otherwise matching body-part answer.
bool lookup(std::uint32_t guest_pid, std::uint64_t damage_object,
            std::uint64_t damage_curve, std::uint64_t armor_curve,
            std::uint64_t actor_key, std::uint8_t owner,
            std::uint8_t point_id, float distance,
            Multipliers& output);

} // namespace so2::damage_bridge
