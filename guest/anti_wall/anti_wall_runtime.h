#ifndef SO2_ANTI_WALL_RUNTIME_H
#define SO2_ANTI_WALL_RUNTIME_H

#include "../common/readable_maps.h"
#include "../visibility/visibility_protocol.h"

#include <stdint.h>

typedef struct {
    uint64_t epoch;
    uint64_t sequence;
    uint64_t local_actor_key;
    uint64_t weapon_object;
    uint64_t weapon_part;
    uint64_t damage_object;
    int32_t penetration_power;
    uint16_t weapon_instance;
    uint8_t local_owner;
    uint8_t weapon_id;
    uint64_t target_actor_key;
    uint16_t target_instance;
    uint8_t target_owner;
    uint8_t human_bone;
    uintptr_t target_collider;
    float muzzle[3];
    float center[3];
} so2_anti_wall_input;

typedef struct {
    uint8_t state;
    uint8_t reason;
    float damage_mult;
} so2_anti_wall_result;

/* Both functions are called only on Unity's main thread. prepare installs a
 * passive vrsg observer; the probe itself invokes only ray casts and the
 * penetration configuration lookup, never game shot or hit methods. */
void so2_anti_wall_prepare(uintptr_t unity_base,
                           const so2_memory_ranges *maps);
so2_anti_wall_result so2_anti_wall_probe(
    uintptr_t unity_base, const so2_memory_ranges *maps,
    const so2_anti_wall_input *input);
/* Recheck one generated ray against the same cached, positive target proof.
 * Caller supplies the real Ray.origin from ufv.owsv and the exact center
 * carried by the selected host target. Multi-ray weapons fail closed. */
so2_anti_wall_result so2_anti_wall_recheck_shot(
    uintptr_t unity_base, const so2_memory_ranges *maps,
    uint64_t proof_epoch, uint64_t proof_sequence,
    uint64_t target_actor_key, uint8_t target_owner,
    const float aim_center[3], const void *weapon_context,
    const float ray_origin[3], uint32_t ray_count);

#endif
