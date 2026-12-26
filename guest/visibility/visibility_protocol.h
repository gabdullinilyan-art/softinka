#ifndef SO2_VISIBILITY_PROTOCOL_H
#define SO2_VISIBILITY_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>

/* Fixed-size, little-endian host <-> ARM64 packets on a single TCP stream. */
#ifndef SO2_VISIBILITY_PORT
#define SO2_VISIBILITY_PORT 4450
#endif
#define SO2_VISIBILITY_VERSION UINT16_C(6)
#define SO2_VISIBILITY_REQUEST_MAGIC UINT32_C(0x31525356)
#define SO2_VISIBILITY_RESPONSE_MAGIC UINT32_C(0x31505356)
#define SO2_VISIBILITY_MAX_TARGETS 16u
#define SO2_VISIBILITY_MAX_POINTS 20u

/* Version 6 adds a bounded penetration proof tied to the selected exact
 * hitbox and the current weapon. Both peers require this fixed packet layout. */
#define SO2_VISIBILITY_REQUIRE_MUZZLE UINT16_C(0x0001)
#define SO2_VISIBILITY_USED_MUZZLE UINT16_C(0x0001)
#define SO2_VISIBILITY_NO_HITBOX UINT8_C(0xFF)
#define SO2_VISIBILITY_HITBOX_CONFIRMED UINT8_C(1)
#define SO2_VISIBILITY_HITBOX_GEOMETRY UINT8_C(2)

enum {
    SO2_VISIBILITY_PEN_UNKNOWN = 0,
    SO2_VISIBILITY_PEN_SOLID = 1,
    SO2_VISIBILITY_PEN_PENETRABLE = 2
};

enum {
    SO2_VISIBILITY_PEN_DIAG_NONE = 0,
    SO2_VISIBILITY_PEN_DIAG_NOT_REQUESTED = 1,
    SO2_VISIBILITY_PEN_DIAG_NO_CAPTURE = 2,
    SO2_VISIBILITY_PEN_DIAG_PROFILE = 3,
    SO2_VISIBILITY_PEN_DIAG_IDENTITY = 4,
    SO2_VISIBILITY_PEN_DIAG_GEOMETRY = 5,
    SO2_VISIBILITY_PEN_DIAG_MATERIAL = 6,
    SO2_VISIBILITY_PEN_DIAG_RAY = 7,
    SO2_VISIBILITY_PEN_DIAG_BUDGET = 8,
    SO2_VISIBILITY_PEN_DIAG_POWER = 9
};

/* so2_visibility_result.reserved reports why an explicitly requested exact
 * collider was not confirmed. Zero also remains valid for old peers and for
 * a confirmed hitbox; the packet layout does not change. Stages 1..10 match
 * vis_hitbox_geometry's failure_stage. */
enum {
    SO2_VISIBILITY_HITBOX_DIAG_NONE = 0,
    SO2_VISIBILITY_HITBOX_DIAG_PROFILE = 1,
    SO2_VISIBILITY_HITBOX_DIAG_ACTOR_MODEL = 2,
    SO2_VISIBILITY_HITBOX_DIAG_BONE_COLLIDER = 3,
    SO2_VISIBILITY_HITBOX_DIAG_BOUNDS = 4,
    SO2_VISIBILITY_HITBOX_DIAG_POSE_HINT = 5,
    SO2_VISIBILITY_HITBOX_DIAG_CLOSEST_POINT = 6,
    SO2_VISIBILITY_HITBOX_DIAG_DISTANCE = 7,
    SO2_VISIBILITY_HITBOX_DIAG_COLLIDER_RAYCAST = 8,
    SO2_VISIBILITY_HITBOX_DIAG_IMPACT = 9,
    SO2_VISIBILITY_HITBOX_DIAG_IDENTITY = 10,
    SO2_VISIBILITY_HITBOX_DIAG_MUZZLE_DRIFT = 11,
    SO2_VISIBILITY_HITBOX_DIAG_QUERY_BUDGET = 12,
    SO2_VISIBILITY_HITBOX_DIAG_RAYCAST_BUDGET = 13,
    SO2_VISIBILITY_HITBOX_DIAG_BAD_SEGMENT = 14,
    SO2_VISIBILITY_HITBOX_DIAG_WORLD_BLOCKED = 15,
    SO2_VISIBILITY_HITBOX_DIAG_GUEST_UNAVAILABLE = 16,
    SO2_VISIBILITY_HITBOX_DIAG_COUNT = 17
};

enum {
    SO2_VISIBILITY_UNKNOWN = 0,
    SO2_VISIBILITY_VISIBLE = 1,
    SO2_VISIBILITY_INVISIBLE = 2
};

#pragma pack(push, 1)
typedef struct {
    uint64_t actor_key;     /* Live ake actor pointer; echoed verbatim. */
    uint8_t owner;          /* NetObjectId owner, 1..63. */
    uint8_t point_count;    /* 1..20 valid world points. */
    uint16_t instance;      /* NetObjectId instance; 0 for no hitbox query. */
    uint8_t hitbox_point_index; /* Selected point or NO_HITBOX. */
    uint8_t human_bone;     /* HumanBodyBones 0..54 or NO_HITBOX. */
    float points[SO2_VISIBILITY_MAX_POINTS][3];
} so2_visibility_target;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t epoch;        /* New value for each host bridge connection. */
    uint64_t sequence;     /* Increasing within an epoch. */
    uint32_t guest_pid;    /* Expected Android PID, or zero if unavailable. */
    uint8_t local_owner;   /* NetObjectId owner, 1..63. */
    uint8_t target_count;  /* 0..16; unused target slots must be zero. */
    uint16_t reserved;    /* SO2_VISIBILITY_REQUIRE_MUZZLE or zero. */
    float origin[3];       /* Verified local eye/shot origin, world space. */
    uint64_t local_actor_key; /* Current live local ake pointer. */
    uint64_t weapon_object;   /* Current weapon object; validated in guest. */
    uint64_t weapon_part;     /* Current nrk gun component. */
    uint64_t damage_object;   /* WeaponDamage for current gun. */
    int32_t penetration_power; /* WeaponDamage.PenetrationPower. */
    uint16_t weapon_instance; /* Local NetObjectId instance. */
    uint8_t weapon_id;        /* Current WeaponId. */
    uint8_t auto_wall;        /* One selected target at most when nonzero. */
    so2_visibility_target targets[SO2_VISIBILITY_MAX_TARGETS];
} so2_visibility_request;

typedef struct {
    uint64_t actor_key;
    uint8_t owner;
    uint8_t state;         /* SO2_VISIBILITY_* */
    uint32_t checked_mask; /* Bit i: point i was queried. */
    uint32_t blocked_mask; /* Bit i: world layer blocked point i. */
    uint8_t hitbox_point_index; /* Selected point or NO_HITBOX. */
    uint8_t hitbox_status; /* CONFIRMED clear, GEOMETRY exact but blocked. */
    uint16_t reserved;      /* SO2_VISIBILITY_HITBOX_DIAG_* */
    float hitbox_center[3]; /* Valid when status is nonzero. */
    float hitbox_impact[3]; /* Collider.Raycast entry along muzzle->center. */
    uint8_t penetration_state; /* SO2_VISIBILITY_PEN_* */
    uint8_t penetration_reason; /* SO2_VISIBILITY_PEN_DIAG_* */
    float damage_mult;      /* (0,1] only for proven penetration. */
} so2_visibility_result;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t epoch;
    uint64_t sequence;
    uint32_t guest_pid;    /* Actual Android PID for host validation. */
    uint8_t local_owner;
    uint8_t target_count;
    uint16_t reserved;    /* SO2_VISIBILITY_USED_MUZZLE or zero. */
    uint64_t guest_ms;     /* CLOCK_MONOTONIC timestamp for diagnostics. */
    float muzzle_origin[3]; /* Exact Unity-tick muzzle when USED_MUZZLE. */
    so2_visibility_result targets[SO2_VISIBILITY_MAX_TARGETS];
} so2_visibility_response;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(so2_visibility_target) == 254, "visibility target layout");
static_assert(sizeof(so2_visibility_request) == 4148, "visibility request layout");
static_assert(sizeof(so2_visibility_result) == 52, "visibility result layout");
static_assert(sizeof(so2_visibility_response) == 884, "visibility response layout");
static_assert(offsetof(so2_visibility_request, local_actor_key) == 44,
              "visibility v6 actor offset");
static_assert(offsetof(so2_visibility_request, penetration_power) == 76,
              "visibility v6 power offset");
static_assert(offsetof(so2_visibility_request, targets) == 84,
              "visibility v6 targets offset");
static_assert(offsetof(so2_visibility_result, penetration_state) == 46,
              "visibility v6 state offset");
static_assert(offsetof(so2_visibility_result, damage_mult) == 48,
              "visibility v6 multiplier offset");
static_assert(offsetof(so2_visibility_response, targets) == 52,
              "visibility v6 response targets offset");
#else
_Static_assert(sizeof(so2_visibility_target) == 254, "visibility target layout");
_Static_assert(sizeof(so2_visibility_request) == 4148, "visibility request layout");
_Static_assert(sizeof(so2_visibility_result) == 52, "visibility result layout");
_Static_assert(sizeof(so2_visibility_response) == 884, "visibility response layout");
_Static_assert(offsetof(so2_visibility_request, local_actor_key) == 44,
               "visibility v6 actor offset");
_Static_assert(offsetof(so2_visibility_request, penetration_power) == 76,
               "visibility v6 power offset");
_Static_assert(offsetof(so2_visibility_request, targets) == 84,
               "visibility v6 targets offset");
_Static_assert(offsetof(so2_visibility_result, penetration_state) == 46,
               "visibility v6 state offset");
_Static_assert(offsetof(so2_visibility_result, damage_mult) == 48,
               "visibility v6 multiplier offset");
_Static_assert(offsetof(so2_visibility_response, targets) == 52,
               "visibility v6 response targets offset");
#endif

#endif
