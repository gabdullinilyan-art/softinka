#ifndef SO2_GRENADE_PROTOCOL_H
#define SO2_GRENADE_PROTOCOL_H
#include <stdint.h>
#define SO2_GRENADE_MAGIC UINT32_C(0x47525031)
#define SO2_GRENADE_PORT 4455
#define SO2_GRENADE_WIRE_POINTS 208
#define SO2_GRENADE_SOURCE_EXACT 1u
#define SO2_GRENADE_SOURCE_FALLBACK 2u
#define SO2_GRENADE_SOURCE_NATIVE 3u
#pragma pack(push,1)
typedef struct {
    uint32_t magic, sequence, guest_pid, weapon_id;
    float origin[3], velocity[3];
    float gravity, drag, restitution, friction, radius, duration;
    uint32_t impact_detonates;
    uint64_t weapon_context, weapon_object, parameters_object;
    uint32_t near_throw;
} so2_grenade_request;
typedef struct {
    float position[3];
    uint8_t bounce, detonates;
    uint16_t reserved;
} so2_grenade_wire_point;
typedef struct {
    uint32_t magic, sequence, guest_pid, ready, count, bounce_count, source;
    so2_grenade_wire_point points[SO2_GRENADE_WIRE_POINTS];
} so2_grenade_response;
#pragma pack(pop)
#endif
