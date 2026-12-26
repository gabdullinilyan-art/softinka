#ifndef SO2_ANTI_AIM_PROTOCOL_H
#define SO2_ANTI_AIM_PROTOCOL_H

#include <stdint.h>

#define SO2_ANTI_AIM_PORT 4457
#define SO2_ANTI_AIM_MAGIC UINT32_C(0x41413231)
#define SO2_ANTI_AIM_FEEDBACK_MAGIC UINT32_C(0x41414631)
#define SO2_ANTI_AIM_MAX_AGE_MS UINT64_C(200)
#define SO2_ANTI_AIM_STATIONARY_MS UINT64_C(200)

/* The latest guest-side decision at the command serializer boundary.  A
 * connected settings socket alone does not mean a command was rewritten. */
enum so2_anti_aim_gate_reason {
    SO2_AA_GATE_NONE = 0,
    SO2_AA_GATE_FORWARDED = 1,
    SO2_AA_GATE_READY = 2,
    SO2_AA_GATE_DISABLED = 3,
    SO2_AA_GATE_STALE_SETTINGS = 4,
    SO2_AA_GATE_INVALID_COMMAND = 5,
    SO2_AA_GATE_ATTACK = 6,
    SO2_AA_GATE_MOVEMENT = 7,
    SO2_AA_GATE_STATIONARY_WAIT = 8,
    SO2_AA_GATE_INVALID_ANGLES = 9,
    SO2_AA_GATE_NO_MODE = 10,
    SO2_AA_GATE_INVALID_SETTINGS = 11,
    SO2_AA_GATE_NO_CLOCK = 12,
    SO2_AA_GATE_INVALID_ARGUMENT = 13,
};

#pragma pack(push, 1)
typedef struct so2_anti_aim_settings {
    uint32_t magic;
    uint32_t sequence;
    uint8_t enabled;
    uint8_t pitch_mode;
    uint8_t yaw_mode;
    uint8_t reserved;
    uint32_t interval_ms;
    float pitch_a;
    float pitch_b;
    float yaw_a;
    float yaw_b;
    float spin_dps;
} so2_anti_aim_settings;
typedef struct so2_anti_aim_feedback {
    uint32_t magic;
    uint32_t sequence;
    uint32_t shadow_count;
    uint32_t shadow_age_ms;
    float last_pitch;
    float last_yaw;
    uint32_t last_gate_reason;
    uint32_t gate_age_ms;
    uint32_t gate_count;
    uint32_t last_command_tick;
} so2_anti_aim_feedback;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(so2_anti_aim_settings) == 36, "anti-aim wire size changed");
static_assert(sizeof(so2_anti_aim_feedback) == 40, "anti-aim feedback size changed");
#else
_Static_assert(sizeof(so2_anti_aim_settings) == 36, "anti-aim wire size changed");
_Static_assert(sizeof(so2_anti_aim_feedback) == 40, "anti-aim feedback size changed");
#endif

#endif
