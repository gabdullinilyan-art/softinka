#ifndef SO2_MODEL_RUNTIME_H
#define SO2_MODEL_RUNTIME_H
#include <stdint.h>
void so2_model_game_tick(void);
void so2_model_start(void);
void so2_model_set_unity_base(uintptr_t address);
uint32_t so2_model_local_owner(void);
#endif
