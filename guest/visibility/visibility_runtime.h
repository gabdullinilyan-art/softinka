#ifndef SO2_VISIBILITY_RUNTIME_H
#define SO2_VISIBILITY_RUNTIME_H

#include "../common/readable_maps.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Socket I/O stays on a detached worker. Only game_tick calls Unity Physics. */
void so2_visibility_set_unity_base(uintptr_t address);
void so2_visibility_start(void);
void so2_visibility_game_tick(void);
/* Unity main thread only. Revalidates actor, selected bone collider and
 * current bounds without relying on an earlier visibility response. */
int so2_visibility_revalidate_hitbox(
    uintptr_t unity_base, const so2_memory_ranges *maps,
    uint64_t actor_key, uint8_t owner, uint16_t instance,
    uint8_t human_bone, uintptr_t expected_collider,
    const float aim_center[3], const float ray_origin[3]);

#ifdef __cplusplus
}
#endif

#endif
