#ifndef SO2_SKIN_RUNTIME_H
#define SO2_SKIN_RUNTIME_H

#include <stdint.h>

/* Borrowed for one Unity-main-thread callback only. A zero result means the
 * local live actor, first-person knife and animation owner do not agree. */
typedef struct {
    uintptr_t actor, viewmodel, renderer, animation;
    uint8_t weapon, first_person, alternative_attack;
    int32_t state, attack_index;
    float current_time, state_enter_time;
} so2_knife_view;
int so2_skin_local_knife_view(so2_knife_view *out);

void so2_skin_set_unity_base(uintptr_t address);
void so2_skin_start(void);
void so2_skin_game_tick(void);
int so2_skin_uninstall(void);

#endif
