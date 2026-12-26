#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ABI used by Unity's Span<Ray> at the shot-generation boundary.
 * The first word is the Ray buffer, the second word is the 32-bit length.
 */
typedef struct so2_ray_span {
    void *data;
    uint32_t length;
    uint32_t padding;
} so2_ray_span;

typedef struct so2_ray {
    float origin[3];
    float direction[3];
} so2_ray;

/* Correct one already generated odbo ray. basis rows are the shot
 * HitTransform's Right, Up, Forward axes. Leaves origin and invalid input
 * untouched; this is ray correction, not command-angle compensation. */
int so2_correct_single_ray(so2_ray *ray, const float basis[3][3],
                           float recoil_x_degrees, float recoil_y_degrees,
                           uint8_t assist_flags, float before_local[3],
                           float after_local[3]);

/* Solve the outgoing view that maps the game's measured local shot ray onto
 * the direction that its unmodified view would give the desired local ray.
 * This is command-angle compensation; callers must bind both vectors to the
 * same shot and command tick before using the result on the wire. */
int so2_inverse_shot_angles(float original_pitch, float original_yaw,
                            const float actual_local[3],
                            const float desired_local[3],
                            float *wire_pitch, float *wire_yaw);
/* Express a measured world ray in the source command's view frame. Applying
 * this offset to a new view assumes the weapon transform rotates with the
 * command view; the server result still requires runtime verification. */
int so2_world_to_view_local(float pitch, float yaw,
                            const float world[3], float local[3]);

/* Complete owv object image through its final Nullable<NetObjectId> field.
 * A serializer receives this temporary copy only for the duration of a call. */
#define SO2_COMMAND_SHADOW_BYTES 0x50u

/* Returns the number of rewritten rays. Leaves invalid/stale spans untouched. */
int so2_rewrite_rays(void *span, const float target[3], uint64_t now_ms,
                     uint64_t updated_ms, int valid);

/* Steer the engine's original aim basis toward the command's immutable aim
 * point, retaining each generated ray's recoil/spread and its actual origin.
 * Basis vectors are Unity Transform right/up/forward, in that order. */
int so2_redirect_rays(void *span, const float command_origin[3],
                       const float target[3], const float original_basis[3][3],
                       uint64_t now_ms, uint64_t updated_ms, int valid);

/* The game's Euler X pitch is positive down, and Euler Y yaw is positive
 * toward +X. Returns zero if the target cannot be represented as a view. */
int so2_command_target_angles(const float origin[3], const float target[3],
                              float *pitch, float *yaw);

/* Copy an attacking owv command, changing only the nullable view angles.
 * The caller passes the copied image to Write/Compress, leaving the live
 * command and camera untouched. */
int so2_prepare_command_shadow(
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    const float origin[3], const float target[3],
    float *pitch, float *yaw);

/* Copy an attacking command with already computed, bounded wire angles. */
int so2_prepare_command_shadow_angles(
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    float pitch, float yaw);
/* A locally generated shot may belong to a command whose Attack bit was
 * still clear. Forward the matching shot with Attack set only in this copy. */
int so2_prepare_command_shot_shadow_angles(
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    float pitch, float yaw);
/* Compression baseline may be a non-attacking command. */
int so2_prepare_command_baseline_angles(
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    float pitch, float yaw);

/* Caller serializes access to this bounded tick table. A command written
 * before its local shot is blocked, so retransmission cannot change it. */
#define SO2_WIRE_SLOT_COUNT 512u
typedef struct so2_wire_slot {
    uint32_t tick;
    uint8_t state; /* 0=empty, 1=already serialized, 2=ready, 3=blocked */
    uint8_t reserved[3];
    uint64_t shot_ms;
    float source_pitch;
    float source_yaw;
    float wire_pitch;
    float wire_yaw;
} so2_wire_slot;
typedef struct so2_wire_sync {
    so2_wire_slot slots[SO2_WIRE_SLOT_COUNT];
} so2_wire_sync;

/* Returns 1 for a new exact-tick record. Previously serialized, ambiguous,
 * malformed, or unsolvable shots return zero without a usable wire record. */
int so2_wire_store_shot(so2_wire_sync *sync, uint32_t tick, uint64_t now_ms,
                        float source_pitch, float source_yaw,
                        const float actual_local[3],
                        const float desired_local[3],
                        float *wire_pitch, float *wire_yaw);
/* Must be called on every attacking serializer entry, including when no shot
 * record exists yet. Returns one only for a fresh, matching tick record. */
int so2_wire_forward_angles(so2_wire_sync *sync, uint32_t tick,
                            uint64_t now_ms, float source_pitch,
                            float source_yaw, float *wire_pitch,
                            float *wire_yaw);

/* Preserve the first actual serializer view for each tick. Compress uses
 * this history when its baseline was previously sent with shadowed angles. */
typedef struct so2_view_slot {
    uint32_t tick;
    uint8_t valid;
    uint8_t attack_known;
    uint8_t source_attack;
    uint8_t forwarded_attack;
    float source_pitch;
    float source_yaw;
    float forwarded_pitch;
    float forwarded_yaw;
} so2_view_slot;
typedef struct so2_view_history {
    so2_view_slot slots[SO2_WIRE_SLOT_COUNT];
} so2_view_history;
int so2_view_history_get(const so2_view_history *history, uint32_t tick,
                         float source_pitch, float source_yaw,
                         float *forwarded_pitch, float *forwarded_yaw);
int so2_view_history_note(so2_view_history *history, uint32_t tick,
                          float source_pitch, float source_yaw,
                          float forwarded_pitch, float forwarded_yaw);
/* Attack-aware accessors preserve the first forwarded command for a tick,
 * including whether it actually carried a shot. Angle-only history entries
 * do not have a known Attack bit and cannot satisfy get_command. */
int so2_view_history_get_command(const so2_view_history *history,
                                 uint32_t tick, float source_pitch,
                                 float source_yaw, float *forwarded_pitch,
                                 float *forwarded_yaw,
                                 uint8_t *forwarded_attack);
int so2_view_history_note_command(so2_view_history *history, uint32_t tick,
                                  float source_pitch, float source_yaw,
                                  uint8_t source_attack,
                                  float forwarded_pitch,
                                  float forwarded_yaw,
                                  uint8_t forwarded_attack);

#ifdef __cplusplus
}
#endif
