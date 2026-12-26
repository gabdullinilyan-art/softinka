#ifndef SO2_WORLD_RUNTIME_H
#define SO2_WORLD_RUNTIME_H
#include <stdint.h>
void so2_world_start(void);
void so2_world_set_unity_base(uintptr_t base);
void so2_world_game_tick(void);
#endif
