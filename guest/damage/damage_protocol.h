#ifndef SO2_DAMAGE_PROTOCOL_H
#define SO2_DAMAGE_PROTOCOL_H

#include <stdint.h>

/* Fixed-size little-endian packets exchanged with the host damage bridge. */
#ifndef SO2_DAMAGE_PORT
#define SO2_DAMAGE_PORT 4453u
#endif
#define SO2_DAMAGE_VERSION UINT16_C(2)
#define SO2_DAMAGE_REQUEST_MAGIC UINT32_C(0x31475144)
#define SO2_DAMAGE_RESPONSE_MAGIC UINT32_C(0x31535044)
#define SO2_DAMAGE_MAX_TARGETS 16u

enum {
    SO2_DAMAGE_UNKNOWN = 0,
    SO2_DAMAGE_VALID = 1
};

#pragma pack(push, 1)
typedef struct {
    uint64_t actor_key;
    uint8_t owner;
    uint8_t point_id;       /* Host Bone id 0..20, exact point identity. */
    uint8_t reserved[2];
    /* Euclidean shot-to-hit distance in meters / 100, as GunParameters.ljvi
     * passes to AnimationCurve.Evaluate for gun HP damage. */
    float distance;
} so2_damage_target;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t epoch;
    uint64_t sequence;
    uint32_t guest_pid;
    uint32_t reserved;
    uint64_t damage_object;
    uint64_t damage_curve; /* Nullable managed AnimationCurve*. Null => 1. */
    uint64_t armor_curve;  /* Nullable managed AnimationCurve*. Null => 1. */
    uint8_t target_count;
    uint8_t reserved2[7];
    so2_damage_target targets[SO2_DAMAGE_MAX_TARGETS];
} so2_damage_request;

typedef struct {
    uint64_t actor_key;
    uint8_t owner;
    uint8_t state;
    uint8_t point_id;       /* Echoes request point_id. */
    uint8_t reserved;
    float damage_multiplier;
    float armor_multiplier;
} so2_damage_result;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t epoch;
    uint64_t sequence;
    uint32_t guest_pid;
    uint8_t target_count;
    uint8_t reserved[3];
    uint64_t guest_ms;
    so2_damage_result targets[SO2_DAMAGE_MAX_TARGETS];
} so2_damage_response;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(so2_damage_target) == 16, "damage target layout");
static_assert(sizeof(so2_damage_request) == 320, "damage request layout");
static_assert(sizeof(so2_damage_result) == 20, "damage result layout");
static_assert(sizeof(so2_damage_response) == 360, "damage response layout");
#else
_Static_assert(sizeof(so2_damage_target) == 16, "damage target layout");
_Static_assert(sizeof(so2_damage_request) == 320, "damage request layout");
_Static_assert(sizeof(so2_damage_result) == 20, "damage result layout");
_Static_assert(sizeof(so2_damage_response) == 360, "damage response layout");
#endif

#endif
