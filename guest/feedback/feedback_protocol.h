#ifndef SO2_FEEDBACK_PROTOCOL_H
#define SO2_FEEDBACK_PROTOCOL_H

#include <stdint.h>

/* Guest ARM64 -> host Windows. All fields are little-endian; both peers use
 * IEEE-754 float32. SHOT is visual trajectory only. HIT and DAMAGE must come
 * from game callbacks, never from a predicted target. */
#define SO2_FEEDBACK_PORT 4446
#define SO2_FEEDBACK_MAGIC UINT32_C(0x46423253)
#define SO2_FEEDBACK_VERSION UINT16_C(1)

enum {
    SO2_FEEDBACK_SHOT = 1,
    SO2_FEEDBACK_HIT = 2,
    SO2_FEEDBACK_DAMAGE = 3
};
enum { SO2_FEEDBACK_KILL = 1u, SO2_FEEDBACK_HAS_POINT = 2u };

#pragma pack(push, 1)
typedef struct so2_feedback_packet {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint8_t kind;
    uint8_t flags;
    uint16_t weapon_id;
    uint32_t sequence;
    uint32_t producer_owner;
    uint32_t victim_owner; /* DAMAGE: raw victim_slot argument */
    uint16_t victim_inst;
    int16_t bone;
    int32_t damage;
    float shot[3];         /* SHOT/HIT/DAMAGE: line origin */
    float point[3];        /* SHOT/HIT/DAMAGE: line end, DAMAGE if HAS_POINT */
    uint64_t guest_ms;     /* diagnostics only; host timestamps on receipt */
} so2_feedback_packet;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(so2_feedback_packet) == 64, "feedback wire size changed");
#else
_Static_assert(sizeof(so2_feedback_packet) == 64, "feedback wire size changed");
#endif

#endif
