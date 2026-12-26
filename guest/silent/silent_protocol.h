#ifndef SO2_SILENT_PROTOCOL_H
#define SO2_SILENT_PROTOCOL_H

#include <stdint.h>

#define SO2_SILENT_PORT 4447
#define SO2_SILENT_WIRE_VERSION UINT8_C(6)
#define SO2_SILENT_OWNER_MARKER UINT8_C(0xA9)
#define SO2_SILENT_WALL_FLAG UINT8_C(0x02)
#define SO2_SILENT_FIRE_ARMED_FLAG UINT8_C(0x04)
/* Guest acknowledgement only; never accepted in a host request. */
#define SO2_SILENT_INPUT_READY_FLAG UINT8_C(0x10)
#define SO2_SILENT_NOSPREAD_FLAG UINT8_C(0x01)
#define SO2_SILENT_RECOIL_CONTROL_FLAG UINT8_C(0x02)
#define SO2_SILENT_ASSIST_FLAG_MASK (SO2_SILENT_NOSPREAD_FLAG | \
                                     SO2_SILENT_RECOIL_CONTROL_FLAG)
#define SO2_SILENT_SCOPE_FLAG_MASK (SO2_SILENT_WALL_FLAG | \
                                    SO2_SILENT_FIRE_ARMED_FLAG | \
                                    SO2_SILENT_INPUT_READY_FLAG)
#define SO2_SILENT_MAX_OWNER UINT8_C(63)
/* The guest echoes an applied target packet on the same TCP stream. */
#define SO2_SILENT_ACK_MAX_AGE_MS UINT64_C(120)
#define SO2_SILENT_ACK_POINT_TOLERANCE_M 0.15f
/* The wire magic is not stored in the image: the stub and the host derive it
 * from this seed with the run key, so a plaintext "SLAT" scan finds nothing. */
#define SO2_SILENT_MAGIC_SEED UINT32_C(0x534C4137)
#define SO2_SILENT_MAGIC (SO2_SILENT_MAGIC_SEED ^ 0x6D5A31C7u)

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    /* Monotonic packet sequence; echoed unchanged as the applied ACK. */
    uint32_t tick;
    uint8_t valid;
    /* Scoped target: local shooter, target, v3 format marker.
     * A missing/unknown local owner must never authorize ray rewriting. */
    uint8_t reserved[3];
    float x;
    float y;
    float z;
    /* Verified local head position, or near first-person camera position. */
    float origin_x;
    float origin_y;
    float origin_z;
    /* Exact visibility reply that approved a blocked collider. Zero for a
     * clear LOS target. These bind the shot-time guest replay to that proof. */
    uint64_t proof_epoch;
    uint64_t proof_sequence;
    uint64_t target_actor_key;
    float proof_damage_mult;
    /* Exact current local identity used by the native command-phase gate. */
    uint64_t local_actor_key;
    uint64_t weapon_part_key;
    uint64_t weapon_object_key;
    uint8_t assist_flags;
    uint8_t assist_padding[7];
} so2_silent_target;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(so2_silent_target) == 96, "silent wire size changed");
#elif defined(_MSC_VER)
typedef char so2_silent_wire_size_check[
    sizeof(so2_silent_target) == 96 ? 1 : -1];
#else
_Static_assert(sizeof(so2_silent_target) == 96, "silent wire size changed");
#endif

static inline int so2_silent_assist_flags_valid(
    const so2_silent_target *packet) {
    if (!packet ||
        (packet->assist_flags & (uint8_t)~SO2_SILENT_ASSIST_FLAG_MASK))
        return 0;
    for (unsigned i = 0; i < sizeof(packet->assist_padding); ++i)
        if (packet->assist_padding[i]) return 0;
    return 1;
}

/* Assist-only control packets have no selected target.  They still carry a
 * verified local shooter and exact current actor/weapon identity. */
static inline int so2_silent_assist_scope_valid(
    const so2_silent_target *packet) {
    if (!packet || !so2_silent_assist_flags_valid(packet) ||
        (packet->reserved[2] & (uint8_t)~SO2_SILENT_SCOPE_FLAG_MASK) !=
            SO2_SILENT_OWNER_MARKER ||
        !packet->reserved[0] ||
        packet->reserved[0] > SO2_SILENT_MAX_OWNER ||
        !packet->local_actor_key || !packet->weapon_part_key ||
        !packet->weapon_object_key) return 0;
    if (packet->valid)
        return packet->reserved[1] &&
            packet->reserved[1] <= SO2_SILENT_MAX_OWNER &&
            packet->reserved[1] != packet->reserved[0];
    return packet->reserved[1] == 0 &&
        !(packet->reserved[2] & (SO2_SILENT_WALL_FLAG |
                                  SO2_SILENT_FIRE_ARMED_FLAG));
}

static inline int so2_silent_scope_valid(const so2_silent_target *packet) {
    return packet &&
           (packet->reserved[2] & (uint8_t)~SO2_SILENT_SCOPE_FLAG_MASK) ==
               SO2_SILENT_OWNER_MARKER &&
           packet->reserved[0] != 0 &&
           packet->reserved[0] <= SO2_SILENT_MAX_OWNER &&
           packet->reserved[1] != 0 &&
           packet->reserved[1] <= SO2_SILENT_MAX_OWNER &&
           packet->reserved[0] != packet->reserved[1];
}

static inline int so2_silent_wall_target(const so2_silent_target *packet) {
    return so2_silent_scope_valid(packet) &&
           (packet->reserved[2] & SO2_SILENT_WALL_FLAG) != 0;
}

static inline int so2_silent_fire_armed(const so2_silent_target *packet) {
    return so2_silent_scope_valid(packet) &&
           (packet->reserved[2] & SO2_SILENT_FIRE_ARMED_FLAG) != 0;
}

static inline int so2_silent_input_ready(const so2_silent_target *packet) {
    return so2_silent_scope_valid(packet) &&
           (packet->reserved[2] & SO2_SILENT_INPUT_READY_FLAG) != 0;
}

static inline int so2_silent_fire_request_valid(
    const so2_silent_target *packet) {
    return packet && packet->valid && so2_silent_fire_armed(packet) &&
           !so2_silent_input_ready(packet) && packet->local_actor_key &&
           packet->weapon_part_key && packet->weapon_object_key;
}

static inline int so2_silent_owner_matches(uint8_t local_owner,
                                            uint8_t shooter_owner) {
    return local_owner != 0 && local_owner <= SO2_SILENT_MAX_OWNER &&
           shooter_owner == local_owner;
}

#endif
