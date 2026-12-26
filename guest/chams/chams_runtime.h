#ifndef SO2_CHAMS_RUNTIME_H
#define SO2_CHAMS_RUNTIME_H

#include <stdint.h>

void so2_chams_set_unity_base(uintptr_t address);
void so2_chams_start(void);
void so2_chams_game_tick(void);

#endif
