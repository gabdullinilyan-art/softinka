#ifndef SO2_ANTI_AIM_RUNTIME_H
#define SO2_ANTI_AIM_RUNTIME_H

#include "../silent/silent_core.h"

#ifdef __cplusplus
extern "C" {
#endif

void so2_anti_aim_start(void);
int so2_anti_aim_prepare_current(
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    float *pitch, float *yaw);
void so2_anti_aim_note_forwarded(uint32_t tick, float pitch, float yaw);
void so2_anti_aim_note_silent_shot(uint32_t tick);
void so2_anti_aim_note_invalid_command(void);

#ifdef __cplusplus
}
#endif

#endif
