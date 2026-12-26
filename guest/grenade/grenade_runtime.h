#ifndef SO2_GRENADE_RUNTIME_H
#define SO2_GRENADE_RUNTIME_H
#include <stdint.h>
void so2_grenade_start(void);
void so2_grenade_set_unity_base(uintptr_t address);
void so2_grenade_game_tick(void);
#endif
