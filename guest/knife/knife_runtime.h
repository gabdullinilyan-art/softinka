#ifndef SO2_KNIFE_RUNTIME_H
#define SO2_KNIFE_RUNTIME_H
#include <stdint.h>
void so2_knife_set_unity_base(uintptr_t address);
void so2_knife_start(void);
void so2_knife_game_tick(void);
#endif
