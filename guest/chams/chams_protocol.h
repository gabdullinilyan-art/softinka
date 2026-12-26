#ifndef SO2_CHAMS_PROTOCOL_H
#define SO2_CHAMS_PROTOCOL_H

#include <stdint.h>

#ifndef SO2_CHAMS_PORT
#define SO2_CHAMS_PORT 4458u
#endif
#define SO2_CHAMS_VERSION UINT16_C(4)
#define SO2_CHAMS_REQUEST_MAGIC UINT32_C(0x314D4843)
#define SO2_CHAMS_RESPONSE_MAGIC UINT32_C(0x31524843)
#define SO2_CHAMS_MAX_TARGETS 16u

enum {
    SO2_CHAMS_PROBE = 0,
    SO2_CHAMS_SKIN_OFFSCREEN = 1u << 0,
    SO2_CHAMS_EXTEND_FAR_CLIP = 1u << 1,
    SO2_CHAMS_FORCE_LOD = 1u << 2,
    SO2_CHAMS_FORCE_RENDERER = 1u << 3
};
enum {
    SO2_CHAMS_VALID_ACTOR = 1u << 0,
    SO2_CHAMS_VALID_BODY = 1u << 1,
    SO2_CHAMS_RENDERER_ENABLED = 1u << 2,
    SO2_CHAMS_OFFSCREEN_WAS_ON = 1u << 3,
    SO2_CHAMS_OFFSCREEN_APPLIED = 1u << 4,
    SO2_CHAMS_LOD_GROUP = 1u << 5,
    SO2_CHAMS_LOD_APPLIED = 1u << 6,
    SO2_CHAMS_LOD_ENABLED = 1u << 7
};
enum {
    SO2_CHAMS_STAGE_UNPROCESSED = 0,
    SO2_CHAMS_STAGE_CLASS = 1,
    SO2_CHAMS_STAGE_READ_IDENTITY = 2,
    SO2_CHAMS_STAGE_IDENTITY = 3,
    SO2_CHAMS_STAGE_STATS = 4,
    SO2_CHAMS_STAGE_HEALTH = 5,
    SO2_CHAMS_STAGE_PARTS = 6,
    SO2_CHAMS_STAGE_BINDINGS = 7,
    SO2_CHAMS_STAGE_BODY = 8,
    SO2_CHAMS_STAGE_BONES = 9,
    SO2_CHAMS_STAGE_READY = 10,
    SO2_CHAMS_STAGE_MODEL_IN_PARTS = 11,
    SO2_CHAMS_STAGE_MODEL_BINDINGS = 12,
    SO2_CHAMS_STAGE_BINDINGS_OBJECT = 13,
    SO2_CHAMS_STAGE_BODY_POINTER = 14,
    SO2_CHAMS_STAGE_BODY_CLASS = 15,
    SO2_CHAMS_STAGE_BODY_NATIVE = 16,
    SO2_CHAMS_STAGE_BODY_NATIVE_READABLE = 17,
    SO2_CHAMS_STAGE_BODY_ALIVE = 18,
    SO2_CHAMS_STAGE_BONES_OBJECT = 19,
    SO2_CHAMS_STAGE_BONES_LENGTH = 20
};
enum {
    SO2_CHAMS_POSITION_UNPROCESSED = 0,
    SO2_CHAMS_POSITION_VIEW = 1,
    SO2_CHAMS_POSITION_TRANSFORM = 2,
    SO2_CHAMS_POSITION_CLASS = 3,
    SO2_CHAMS_POSITION_ALIVE = 4,
    SO2_CHAMS_POSITION_NATIVE = 5,
    SO2_CHAMS_POSITION_FINITE = 6,
    SO2_CHAMS_POSITION_READY = 7
};
enum {
    SO2_CHAMS_CULLING_VALID = 1u << 7,
    SO2_CHAMS_CULLING_OXOV = 1u << 0,
    SO2_CHAMS_CULLING_NKGH = 1u << 1,
    SO2_CHAMS_CULLING_MQPA = 1u << 2,
    SO2_CHAMS_CULLING_LWXT = 1u << 3,
    SO2_CHAMS_CULLING_LDGM = 1u << 4
};
enum {
    SO2_CHAMS_DIAG_POINTER = 1u << 0,
    SO2_CHAMS_DIAG_CLASS_POINTER = 1u << 1,
    SO2_CHAMS_DIAG_CLASS_NAME = 1u << 2,
    SO2_CHAMS_DIAG_NATIVE_POINTER = 1u << 3,
    SO2_CHAMS_DIAG_NATIVE_READABLE = 1u << 4,
    SO2_CHAMS_DIAG_ALIVE = 1u << 5,
    SO2_CHAMS_DIAG_EXTRA_OBJECT = 1u << 6,
    SO2_CHAMS_DIAG_EXTRA_VALID = 1u << 7
};

#pragma pack(push, 1)
typedef struct {
    uint64_t actor_key;
    uint64_t model_key;
    uint64_t bindings_key;
    uint16_t instance;
    uint8_t owner;
    uint8_t reserved;
} so2_chams_target;

typedef struct {
    uint32_t magic;
    uint16_t version, size;
    uint64_t epoch, sequence;
    uint32_t guest_pid;
    uint16_t flags, target_count;
    so2_chams_target targets[SO2_CHAMS_MAX_TARGETS];
} so2_chams_request;

typedef struct {
    uint64_t actor_key;
    uint16_t instance;
    uint8_t owner, state;
    int16_t distance_dm; /* Guest camera distance, -1 if unavailable. */
    int8_t lod_count;    /* -1 if unavailable. */
    uint8_t stage;       /* First failed validation step or READY. */
    uint8_t culling_mode; /* qdp.odxo: 0=None, 1=InFrustumOnly, 2=Always. */
    uint8_t culling_flags; /* qdp booleans and SO2_CHAMS_CULLING_VALID. */
    uint8_t position_stage; /* First failed Transform step or READY. */
    uint8_t body_diagnostics; /* Structural checks without requiring class name. */
    uint8_t transform_diagnostics;
} so2_chams_result;

typedef struct {
    uint32_t magic;
    uint16_t version, size;
    uint64_t epoch, sequence;
    uint32_t guest_pid;
    uint16_t flags, target_count;
    int32_t scene;
    float camera_far_clip;
    uint8_t camera_valid, camera_far_clip_applied;
    uint16_t reserved;
    so2_chams_result targets[SO2_CHAMS_MAX_TARGETS];
} so2_chams_response;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(so2_chams_target) == 28, "chams target layout");
static_assert(sizeof(so2_chams_request) == 480, "chams request layout");
static_assert(sizeof(so2_chams_result) == 21, "chams result layout");
static_assert(sizeof(so2_chams_response) == 380, "chams response layout");
#else
_Static_assert(sizeof(so2_chams_target) == 28, "chams target layout");
_Static_assert(sizeof(so2_chams_request) == 480, "chams request layout");
_Static_assert(sizeof(so2_chams_result) == 21, "chams result layout");
_Static_assert(sizeof(so2_chams_response) == 380, "chams response layout");
#endif

#endif
