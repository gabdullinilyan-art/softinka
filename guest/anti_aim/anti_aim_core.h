#ifndef SO2_ANTI_AIM_CORE_H
#define SO2_ANTI_AIM_CORE_H

#include "anti_aim_protocol.h"
#include "../silent/silent_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct so2_anti_aim_phase {
    so2_anti_aim_settings settings;
    uint64_t epoch_ms;
    uint64_t previous_ms;
    uint64_t last_movement_ms;
    uint32_t cached_tick;
    float cached_pitch;
    float cached_yaw;
    uint8_t started;
    uint8_t cached;
    uint8_t movement_seen;
} so2_anti_aim_phase;

int so2_anti_aim_settings_valid(const so2_anti_aim_settings *settings);
void so2_anti_aim_reset(so2_anti_aim_phase *phase);

/* Build a serializer-only owv copy. Returns zero for shot commands, stale
 * settings, malformed input or disabled mode. The source object is untouched. */
int so2_anti_aim_prepare_shadow(
    so2_anti_aim_phase *phase,
    const so2_anti_aim_settings *settings,
    uint64_t settings_age_ms,
    uint64_t now_ms,
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    float *wire_pitch,
    float *wire_yaw);

/* Identical decision with a reason for guest feedback. */
int so2_anti_aim_prepare_shadow_ex(
    so2_anti_aim_phase *phase,
    const so2_anti_aim_settings *settings,
    uint64_t settings_age_ms,
    uint64_t now_ms,
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    float *wire_pitch,
    float *wire_yaw,
    uint32_t *gate_reason);

#ifdef __cplusplus
}
#endif

#endif
