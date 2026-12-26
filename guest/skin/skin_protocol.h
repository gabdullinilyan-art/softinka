#ifndef SO2_SKIN_PROTOCOL_H
#define SO2_SKIN_PROTOCOL_H

#include <stdint.h>

#ifndef SO2_SKIN_PORT
#define SO2_SKIN_PORT 4451
#endif
#define SO2_SKIN_MAGIC UINT32_C(0x314E4B53)
#define SO2_SKIN_VERSION UINT16_C(1)
#define SO2_SKIN_WEAPON_COUNT 256
#define SO2_SKIN_UNSET INT32_C(-1)

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t guest_pid;
    uint32_t sequence;
    uint8_t enabled;
    uint8_t reserved[3];
    int32_t skin_ids[SO2_SKIN_WEAPON_COUNT];
} so2_skin_config;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(so2_skin_config) == 1044, "skin wire size changed");
#else
_Static_assert(sizeof(so2_skin_config) == 1044, "skin wire size changed");
#endif

#endif
