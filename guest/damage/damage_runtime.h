#ifndef SO2_DAMAGE_RUNTIME_H
#define SO2_DAMAGE_RUNTIME_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void so2_damage_set_unity_base(uintptr_t address);
void so2_damage_start(void);
/* Called from the existing UnityMain dispatcher. Never performs socket I/O. */
void so2_damage_game_tick(void);

#ifdef __cplusplus
}
#endif

#endif
